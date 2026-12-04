#include "muon/monitoring/dqm_analyzer.hh"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <ctime>
#include <deque>
#include <iomanip>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace muon::monitoring {

namespace {

using json = nlohmann::json;
using muon::mon::kAxesPerLayer;
using muon::mon::kMaxAdms;
using muon::mon::kMaxChipsPerAdm;
using muon::mon::kMaxLayers;
using muon::preprocess::DecodedBoardFrame;
using muon::preprocess::DecodedValidationFlags;
using muon::preprocess::kFx3TickPeriodNs;

constexpr std::size_t kMaxRecentEvents = 256U;
constexpr std::size_t kMaxActiveAlerts = 128U;
constexpr std::uint64_t kMaxSyntheticIdleSeconds = 3600ULL;

[[nodiscard]] constexpr std::size_t PopCount8(std::uint8_t mask) noexcept {
  std::size_t count = 0;
  while (mask != 0U) {
    count += static_cast<std::size_t>(mask & 1U);
    mask >>= 1U;
  }
  return count;
}

[[nodiscard]] std::int64_t NowUtcNs() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

[[nodiscard]] std::uint64_t NowMonoNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

[[nodiscard]] std::string UtcNsToIso8601(std::int64_t utc_ns) {
  const std::time_t tt = static_cast<std::time_t>(utc_ns / 1000000000LL);
  std::tm utc_tm{};
  ::gmtime_r(&tt, &utc_tm);
  std::ostringstream oss;
  oss << std::put_time(&utc_tm, "%Y-%m-%dT%H:%M:%SZ");
  return oss.str();
}

[[nodiscard]] std::uint64_t FrameTimeNs(const DecodedBoardFrame& frame) noexcept {
  if (frame.unwrapped_device_ticks != 0U) {
    return frame.unwrapped_device_ticks * static_cast<std::uint64_t>(kFx3TickPeriodNs);
  }
  if (frame.recorded_mono_ns != 0U) {
    return frame.recorded_mono_ns;
  }
  return frame.host_receive_mono_ns;
}

[[nodiscard]] constexpr std::uint32_t EncodeChannelKey(std::uint8_t adm,
                                                       std::uint8_t chip,
                                                       std::uint8_t ch0) noexcept {
  return (static_cast<std::uint32_t>(adm & 0x7U) << 11U) |
         (static_cast<std::uint32_t>(chip & 0xFU) << 7U) |
         static_cast<std::uint32_t>(ch0 & 0x7FU);
}

constexpr void DecodeChannelKey(std::uint32_t key,
                                std::uint8_t& adm,
                                std::uint8_t& chip,
                                std::uint8_t& ch0) noexcept {
  adm = static_cast<std::uint8_t>((key >> 11U) & 0x7U);
  chip = static_cast<std::uint8_t>((key >> 7U) & 0xFU);
  ch0 = static_cast<std::uint8_t>(key & 0x7FU);
}

struct ProjectedStrip {
  bool valid{false};
  std::uint8_t layer{0};
  std::uint8_t axis_idx{0};  // 0 = X, 1 = Y
  std::int16_t strip{-1};
};

struct ActiveTrigger {
  std::uint8_t adm_present_mask{0};
  std::uint8_t adm_hit_mask{0};
  std::uint64_t min_time_ns{0};
  // Unique fired strips per [layer][axis] in this trigger.
  std::array<std::array<std::vector<std::int16_t>, kAxesPerLayer>, kMaxLayers> plane_strips{};
  // Unique fired electronic channels (adm, chip, ch0) in this trigger.
  std::vector<std::uint32_t> fired_channels{};
};

struct PlaneSecStats {
  std::uint64_t triggers_with_hits{0};
  std::uint64_t total_strips_fired{0};
  std::uint64_t coherent_bursts{0};
};

struct SecBucket {
  std::uint64_t sec{0};
  std::uint64_t trigger_count{0};
  std::uint64_t non_coherent_trigger_count{0};
  std::uint64_t coherent_burst_triggers{0};
  std::array<std::array<PlaneSecStats, kAxesPerLayer>, kMaxLayers> plane_stats{};
  std::unordered_map<std::uint32_t, std::uint32_t> non_coherent_ch_hits{};
};

struct ChipMonitorState {
  bool has_expected_cr0{false};
  std::uint32_t expected_cr0{0};
  bool has_expected_cr1{false};
  std::uint32_t expected_cr1{0};

  double temp_baseline_sum{0.0};
  std::uint64_t temp_baseline_n{0};
  bool has_temp_baseline{false};
  double temp_baseline{0.0};
  std::uint64_t temp_drift_consec{0};

  double vt_baseline_sum{0.0};
  std::uint64_t vt_baseline_n{0};
  bool has_vt_baseline{false};
  double vt_baseline{0.0};
  std::uint64_t vt_drift_consec{0};

  bool drift_flagged{false};
};

}  // namespace

struct DqmAnalyzer::Impl {
  DqmAnalyzerConfig cfg;
  muon::mon::MetricsRegistry registry;

  std::array<std::array<std::uint32_t, kAxesPerLayer>, kMaxLayers> mapped_strips{};

  mutable std::mutex state_mu;

  // Trigger assembly state
  std::unordered_map<std::uint64_t, ActiveTrigger> active_triggers;
  std::deque<std::uint64_t> active_order;

  // 1-second sliding buckets
  std::map<std::uint64_t, SecBucket> open_buckets;
  std::deque<SecBucket> finalized_window;
  bool has_last_finalized_sec{false};
  std::uint64_t last_finalized_sec{0};
  std::uint64_t first_seen_sec{0};
  bool has_first_seen_sec{false};

  // Microphonics regime state
  MicrophonicsRegime regime{MicrophonicsRegime::kQuiet};
  std::int64_t regime_since_utc_ns{NowUtcNs()};
  std::string regime_source{"detector"};
  std::uint32_t consecutive_excavating_secs{0};
  std::uint32_t consecutive_quiet_secs{0};

  // External telemetry state
  bool has_external_telemetry{false};
  bool external_tbm_active{false};
  ExternalTelemetryHint last_external_telemetry{};

  // Rate monitor state (separate baselines for QUIET vs EXCAVATING)
  double latest_rate_1s_hz{0.0};
  double latest_rate_10s_hz{0.0};
  double baseline_rate_quiet_hz{0.0};
  std::uint64_t baseline_samples_quiet{0};
  double baseline_rate_excavating_hz{0.0};
  std::uint64_t baseline_samples_excavating{0};
  std::uint32_t consecutive_rate_anom_secs{0};
  std::uint32_t consecutive_runaway_secs{0};

  // Hot-strip detector state (QUIET only)
  std::unordered_map<std::uint32_t, std::uint32_t> ch_hot_streak;
  std::map<std::uint32_t, HotStripCandidate> hot_strips;

  // Per-chip drift & SEU state
  std::array<std::array<ChipMonitorState, kMaxChipsPerAdm>, kMaxAdms> chip_monitor{};

  // Alert cooldown map (key -> last detector second emitted)
  std::unordered_map<std::string, std::uint64_t> last_alert_sec;
  std::uint64_t event_seq{0};
  std::vector<DqmCloudEvent> pending_events;
  std::vector<RegimeTransition> pending_transitions;
  std::deque<DqmCloudEvent> recent_events;
  std::map<std::string, DqmAlertSummary> active_alerts;  // keyed by alert key

  mutable std::mutex wake_mu;
  std::function<void()> wake_cb;

  explicit Impl(DqmAnalyzerConfig config) : cfg(std::move(config)) {
    muon::mon::RegistryMeta meta{};
    meta.instance_id = cfg.instance_id;
    meta.mode = cfg.mode;
    meta.regime = ToString(regime);
    meta.health = "ok";
    registry.SetMeta(std::move(meta));

    // Precompute mapped strip counts per [layer][axis].
    for (std::size_t l = 0; l < kMaxLayers; ++l) {
      for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
        mapped_strips[l][a] = 0U;
      }
    }
    if (cfg.channel_map.has_value()) {
      for (std::size_t l = 0; l < kMaxLayers; ++l) {
        mapped_strips[l][0] = static_cast<std::uint32_t>(
            cfg.channel_map->PlaneChannels(static_cast<std::int8_t>(l), 'X').size());
        mapped_strips[l][1] = static_cast<std::uint32_t>(
            cfg.channel_map->PlaneChannels(static_cast<std::int8_t>(l), 'Y').size());
      }
    } else {
      for (std::size_t l = 0; l < kMaxLayers; ++l) {
        mapped_strips[l][0] = 384U;
        mapped_strips[l][1] = 384U;
      }
    }
  }

  void NotifyWake() const {
    std::function<void()> cb;
    {
      std::lock_guard<std::mutex> lock(wake_mu);
      cb = wake_cb;
    }
    if (cb) {
      cb();
    }
  }

  ProjectedStrip ProjectChannel(std::uint8_t adm,
                                std::uint8_t chip,
                                std::uint8_t ch0) const noexcept {
    ProjectedStrip out{};
    if (cfg.channel_map.has_value()) {
      const auto* entry = cfg.channel_map->Lookup(adm, chip, ch0);
      if (entry == nullptr || !entry->connected || entry->layer < 0 ||
          static_cast<std::size_t>(entry->layer) >= kMaxLayers ||
          (entry->axis != 'X' && entry->axis != 'Y')) {
        return out;
      }
      out.valid = true;
      out.layer = static_cast<std::uint8_t>(entry->layer);
      out.axis_idx = (entry->axis == 'X') ? 0U : 1U;
      out.strip = entry->strip;
      return out;
    }

    // Fallback when no ChannelMap is provided: adm -> layer, chip 0..2 -> X, chip 3..5 -> Y.
    if (adm >= kMaxLayers || chip >= kMaxChipsPerAdm) {
      return out;
    }
    out.valid = true;
    out.layer = adm;
    out.axis_idx = (chip < 3U) ? 0U : 1U;
    out.strip = static_cast<std::int16_t>((chip % 3U) * 128U + ch0);
    return out;
  }

  std::string ComputeHealthLocked() const {
    bool has_critical = false;
    bool has_warning = false;
    for (const auto& kv : active_alerts) {
      if (kv.second.severity == "critical") {
        has_critical = true;
      } else if (kv.second.severity == "warning") {
        has_warning = true;
      }
    }
    if (has_critical) {
      return "fault";
    }
    if (has_warning || regime == MicrophonicsRegime::kExcavating ||
        registry.daq().crc_errors.Load() > 0U || registry.daq().index_gaps.Load() > 0U) {
      return "degraded";
    }
    return "ok";
  }

  void UpdateRegistryHealthAndAlertCountsLocked() {
    registry.event().active_alerts.Set(static_cast<double>(active_alerts.size()));
    registry.SetRegime(ToString(regime));
    registry.SetHealth(ComputeHealthLocked());
  }

  bool EmitCloudEventLocked(const std::string& cooldown_key,
                            std::uint64_t det_sec,
                            const std::string& event_type,
                            const std::string& severity,
                            const std::string& subject,
                            const std::string& message,
                            const json& data_obj,
                            bool track_as_active_alert,
                            bool bypass_cooldown = false) {
    if (!bypass_cooldown && !cooldown_key.empty() && cfg.alert_cooldown_seconds > 0U) {
      const auto it = last_alert_sec.find(cooldown_key);
      if (it != last_alert_sec.end() && det_sec >= it->second &&
          (det_sec - it->second) < cfg.alert_cooldown_seconds) {
        return false;
      }
      last_alert_sec[cooldown_key] = det_sec;
    }

    const std::int64_t ts_ns = NowUtcNs();
    const std::uint64_t seq = ++event_seq;
    const std::string data_str = data_obj.dump();

    DqmCloudEvent ev{};
    ev.seq = seq;
    ev.id = "dqm-evt-" + std::to_string(seq);
    ev.source = "/muon/monitoring/" + cfg.instance_id;
    ev.type = event_type;
    ev.subject = subject;
    ev.time_iso8601 = UtcNsToIso8601(ts_ns);
    ev.ts_utc_ns = ts_ns;
    ev.severity = severity;
    ev.data_json = data_str;

    pending_events.push_back(ev);
    if (recent_events.size() >= kMaxRecentEvents) {
      recent_events.pop_front();
    }
    recent_events.push_back(ev);
    registry.event().alerts_emitted.Inc();

    if (track_as_active_alert && !cooldown_key.empty()) {
      DqmAlertSummary summary{};
      summary.alarm_type = event_type;
      summary.severity = severity;
      summary.message = message;
      summary.ts_utc_ns = ts_ns;
      summary.detail_json = data_str;
      if (active_alerts.size() >= kMaxActiveAlerts &&
          active_alerts.find(cooldown_key) == active_alerts.end()) {
        active_alerts.erase(active_alerts.begin());
      }
      active_alerts[cooldown_key] = std::move(summary);
    }

    UpdateRegistryHealthAndAlertCountsLocked();
    return true;
  }

  void TransitionRegimeLocked(MicrophonicsRegime next_regime,
                              const std::string& reason_source,
                              std::uint64_t det_sec,
                              bool& should_wake) {
    if (next_regime == regime) {
      return;
    }
    const MicrophonicsRegime prev = regime;
    const std::int64_t now_ns = NowUtcNs();

    RegimeTransition tr{};
    tr.campaign_id = cfg.campaign_id;
    tr.from_regime = prev;
    tr.to_regime = next_regime;
    tr.start_utc_ns = regime_since_utc_ns;
    tr.end_utc_ns = now_ns;
    tr.source = reason_source;
    pending_transitions.push_back(tr);

    // Also record the start of the new open-ended interval? Wait: recording the completed
    // previous interval OR the transition to the new regime: let's record the new regime
    // interval with start_utc_ns = now_ns (and end_utc_ns = nullopt) so queries for
    // regime="EXCAVATING" immediately find the entered EXCAVATING interval!
    RegimeTransition entered{};
    entered.campaign_id = cfg.campaign_id;
    entered.from_regime = prev;
    entered.to_regime = next_regime;
    entered.start_utc_ns = now_ns;
    entered.end_utc_ns = std::nullopt;
    entered.source = reason_source;
    pending_transitions.back() = entered;

    regime = next_regime;
    regime_since_utc_ns = now_ns;
    regime_source = reason_source;
    consecutive_excavating_secs = 0U;
    consecutive_quiet_secs = 0U;

    if (regime == MicrophonicsRegime::kExcavating) {
      // Strictly never trigger or retain single-strip hot masking during EXCAVATING.
      ch_hot_streak.clear();
      hot_strips.clear();
      for (std::size_t l = 0; l < kMaxLayers; ++l) {
        for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
          registry.layer(l, a).hot_strip_count.Set(0.0);
        }
      }
    }

    const json data = {
        {"previous_regime", ToString(prev)},
        {"regime", ToString(regime)},
        {"source", reason_source},
        {"detector_sec", det_sec},
        {"external_tbm_active", external_tbm_active},
    };
    const std::string msg = std::string("Microphonics regime changed: ") + ToString(prev) +
                            " -> " + ToString(regime) + " (source=" + reason_source + ")";
    EmitCloudEventLocked("regime:" + std::string(ToString(regime)),
                         det_sec,
                         "muon.dqm.regime.changed",
                         regime == MicrophonicsRegime::kExcavating ? "warning" : "info",
                         "regime",
                         msg,
                         data,
                         /*track_as_active_alert=*/false,
                         /*bypass_cooldown=*/true);
    should_wake = true;
  }

  void UpdateHotStripCountsOnRegistryLocked() {
    std::array<std::array<std::uint32_t, kAxesPerLayer>, kMaxLayers> counts{};
    for (const auto& kv : hot_strips) {
      const auto& hs = kv.second;
      if (hs.layer >= 0 && static_cast<std::size_t>(hs.layer) < kMaxLayers &&
          (hs.axis == 'X' || hs.axis == 'Y')) {
        const std::size_t a = (hs.axis == 'X') ? 0U : 1U;
        ++counts[static_cast<std::size_t>(hs.layer)][a];
      }
    }
    for (std::size_t l = 0; l < kMaxLayers; ++l) {
      for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
        registry.layer(l, a).hot_strip_count.Set(static_cast<double>(counts[l][a]));
      }
    }
  }

  void FinalizeSecondLocked(const SecBucket& bucket, bool& should_wake) {
    const std::uint32_t hold_secs = std::max<std::uint32_t>(1U, cfg.hot_strip_hold_seconds);
    const std::size_t max_window = std::max<std::size_t>(10U, static_cast<std::size_t>(hold_secs));

    finalized_window.push_back(bucket);
    while (finalized_window.size() > max_window) {
      finalized_window.pop_front();
    }

    // Compute 1 s and rolling 10 s trigger rates.
    latest_rate_1s_hz = static_cast<double>(bucket.trigger_count);
    const std::size_t rate_span = std::min<std::size_t>(finalized_window.size(), 10U);
    std::uint64_t triggers_10s = 0U;
    for (std::size_t i = finalized_window.size() - rate_span; i < finalized_window.size(); ++i) {
      triggers_10s += finalized_window[i].trigger_count;
    }
    latest_rate_10s_hz =
        (rate_span > 0U) ? (static_cast<double>(triggers_10s) / static_cast<double>(rate_span))
                         : 0.0;

    registry.event().trigger_rate_hz.Set(latest_rate_1s_hz);
    registry.event().rolling_10s_rate_hz.Set(latest_rate_10s_hz);
    if (cfg.campaign.rate_bands.abs_max_hz > 0.0 &&
        latest_rate_1s_hz >= cfg.campaign.rate_bands.abs_max_hz) {
      registry.event().burst_count.Inc();
    }
    if (has_first_seen_sec && bucket.sec >= first_seen_sec) {
      registry.daq().validated_live_time_seconds.Set(
          static_cast<double>((bucket.sec - first_seen_sec) + 1U));
    }

    // 1. Coherent TBM microphonics regime classifier (QUIET <-> EXCAVATING) with hysteresis.
    const auto& mp = cfg.campaign.microphonics;
    const double burst_rate_thresh =
        (mp.excavating_burst_rate_hz > 0.0) ? mp.excavating_burst_rate_hz : 1.0;
    const bool sec_is_coherent_excavating =
        (static_cast<double>(bucket.coherent_burst_triggers) >= burst_rate_thresh);

    if (regime == MicrophonicsRegime::kQuiet) {
      if (external_tbm_active) {
        TransitionRegimeLocked(MicrophonicsRegime::kExcavating,
                               last_external_telemetry.source.empty()
                                   ? "external_tbm"
                                   : last_external_telemetry.source,
                               bucket.sec,
                               should_wake);
      } else if (sec_is_coherent_excavating) {
        ++consecutive_excavating_secs;
        consecutive_quiet_secs = 0U;
        const std::uint32_t enter_req = std::max<std::uint32_t>(1U, mp.excavating_enter_seconds);
        if (consecutive_excavating_secs >= enter_req) {
          TransitionRegimeLocked(MicrophonicsRegime::kExcavating,
                                 "detector",
                                 bucket.sec,
                                 should_wake);
        }
      } else {
        consecutive_excavating_secs = 0U;
      }
    } else {
      // Currently EXCAVATING: require sustained quiet hysteresis AND no external TBM active.
      if (!external_tbm_active && !sec_is_coherent_excavating &&
          bucket.coherent_burst_triggers == 0U) {
        ++consecutive_quiet_secs;
        const std::uint32_t exit_req = std::max<std::uint32_t>(1U, mp.quiet_exit_seconds);
        if (consecutive_quiet_secs >= exit_req) {
          TransitionRegimeLocked(MicrophonicsRegime::kQuiet, "detector", bucket.sec, should_wake);
        }
      } else {
        consecutive_quiet_secs = 0U;
      }
    }

    // 2. Single stuck/hot strip detector (STRICTLY QUIET regime only; non-coherent events only).
    if (regime == MicrophonicsRegime::kQuiet) {
      // Aggregate non-coherent counts over the last `hold_secs` seconds.
      const std::size_t hs_span =
          std::min<std::size_t>(finalized_window.size(), static_cast<std::size_t>(hold_secs));
      const std::size_t hs_start = finalized_window.size() - hs_span;

      std::uint64_t win_non_coh_triggers = 0U;
      std::unordered_map<std::uint32_t, std::uint64_t> win_ch_hits;
      std::array<std::array<std::uint64_t, kAxesPerLayer>, kMaxLayers> win_plane_strips{};
      std::array<std::array<std::uint64_t, kAxesPerLayer>, kMaxLayers> win_plane_trigs{};

      for (std::size_t i = hs_start; i < finalized_window.size(); ++i) {
        const auto& wb = finalized_window[i];
        win_non_coh_triggers += wb.non_coherent_trigger_count;
        for (const auto& kv : wb.non_coherent_ch_hits) {
          win_ch_hits[kv.first] += kv.second;
        }
        for (std::size_t l = 0; l < kMaxLayers; ++l) {
          for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
            win_plane_strips[l][a] += wb.plane_stats[l][a].total_strips_fired;
            win_plane_trigs[l][a] += wb.plane_stats[l][a].triggers_with_hits;
          }
        }
      }

      if (bucket.non_coherent_trigger_count > 0U) {
        // Update per-channel hot streaks for channels observed this second.
        std::set<std::uint32_t> seen_this_sec;
        for (const auto& kv : bucket.non_coherent_ch_hits) {
          const std::uint32_t key = kv.first;
          seen_this_sec.insert(key);
          std::uint8_t adm = 0;
          std::uint8_t chip = 0;
          std::uint8_t ch0 = 0;
          DecodeChannelKey(key, adm, chip, ch0);

          const ProjectedStrip proj = ProjectChannel(adm, chip, ch0);
          double sec_plane_mean_mult = 0.0;
          double win_plane_mean_mult = 0.0;
          if (proj.valid) {
            const auto& ps = bucket.plane_stats[proj.layer][proj.axis_idx];
            if (ps.triggers_with_hits > 0U) {
              sec_plane_mean_mult =
                  static_cast<double>(ps.total_strips_fired) /
                  static_cast<double>(ps.triggers_with_hits);
            }
            const auto wt = win_plane_trigs[proj.layer][proj.axis_idx];
            if (wt > 0U) {
              win_plane_mean_mult =
                  static_cast<double>(win_plane_strips[proj.layer][proj.axis_idx]) /
                  static_cast<double>(wt);
            }
          }

          const double sec_occ =
              static_cast<double>(kv.second) /
              static_cast<double>(bucket.non_coherent_trigger_count);
          const double win_occ =
              (win_non_coh_triggers > 0U)
                  ? (static_cast<double>(win_ch_hits[key]) /
                     static_cast<double>(win_non_coh_triggers))
                  : 0.0;
          const bool not_coherent =
              (sec_plane_mean_mult < static_cast<double>(mp.coherent_strip_threshold)) &&
              (win_plane_mean_mult < static_cast<double>(mp.coherent_strip_threshold));

          if (not_coherent &&
              (sec_occ > cfg.hot_strip_occupancy_frac ||
               (ch_hot_streak.count(key) > 0U && win_occ > cfg.hot_strip_occupancy_frac))) {
            ++ch_hot_streak[key];
          } else {
            ch_hot_streak.erase(key);
          }
        }

        // Decay streaks for channels that did not fire in this non-coherent second.
        for (auto it = ch_hot_streak.begin(); it != ch_hot_streak.end();) {
          if (seen_this_sec.count(it->first) == 0U) {
            const double win_occ =
                (win_non_coh_triggers > 0U && win_ch_hits.count(it->first) > 0U)
                    ? (static_cast<double>(win_ch_hits[it->first]) /
                       static_cast<double>(win_non_coh_triggers))
                    : 0.0;
            if (win_occ <= cfg.hot_strip_occupancy_frac) {
              hot_strips.erase(it->first);
              it = ch_hot_streak.erase(it);
              continue;
            }
          }
          ++it;
        }
      }

      // Evaluate channels reaching hot_strip_hold_seconds.
      for (const auto& kv : ch_hot_streak) {
        const std::uint32_t key = kv.first;
        const std::uint32_t streak = kv.second;
        if (streak < hold_secs || win_non_coh_triggers < cfg.hot_strip_min_triggers) {
          continue;
        }
        const double win_occ =
            static_cast<double>(win_ch_hits[key]) / static_cast<double>(win_non_coh_triggers);
        if (win_occ <= cfg.hot_strip_occupancy_frac) {
          continue;
        }

        std::uint8_t adm = 0;
        std::uint8_t chip = 0;
        std::uint8_t ch0 = 0;
        DecodeChannelKey(key, adm, chip, ch0);
        const ProjectedStrip proj = ProjectChannel(adm, chip, ch0);
        if (proj.valid) {
          const auto wt = win_plane_trigs[proj.layer][proj.axis_idx];
          const double win_plane_mean_mult =
              (wt > 0U) ? (static_cast<double>(win_plane_strips[proj.layer][proj.axis_idx]) /
                           static_cast<double>(wt))
                        : 0.0;
          if (win_plane_mean_mult >= static_cast<double>(mp.coherent_strip_threshold)) {
            continue;
          }
        }

        HotStripCandidate cand{};
        cand.adm = adm;
        cand.chip = chip;
        cand.ch = ch0;
        cand.layer = proj.valid ? static_cast<std::int8_t>(proj.layer) : static_cast<std::int8_t>(-1);
        cand.axis = proj.valid ? (proj.axis_idx == 0U ? 'X' : 'Y') : '-';
        cand.strip = proj.valid ? proj.strip : static_cast<std::int16_t>(-1);
        cand.occupancy = win_occ;
        cand.hold_seconds = static_cast<double>(streak);
        hot_strips[key] = cand;

        const std::string alert_key =
            "hot_strip:" + std::to_string(adm) + ":" + std::to_string(chip) + ":" +
            std::to_string(ch0);
        const json data = {
            {"adm", adm},
            {"chip", chip},
            {"ch", ch0},
            {"layer", cand.layer},
            {"axis", std::string(1U, cand.axis)},
            {"strip", cand.strip},
            {"occupancy", cand.occupancy},
            {"hold_seconds", cand.hold_seconds},
            {"regime", ToString(regime)},
        };
        const std::string msg = "Hot strip detected at adm=" + std::to_string(adm) +
                                " chip=" + std::to_string(chip) + " ch=" + std::to_string(ch0) +
                                " (occ=" + std::to_string(cand.occupancy) + ")";
        if (EmitCloudEventLocked(alert_key,
                                 bucket.sec,
                                 "muon.dqm.hot_strip.detected",
                                 "warning",
                                 alert_key,
                                 msg,
                                 data,
                                 /*track_as_active_alert=*/true)) {
          should_wake = true;
        }
      }

      UpdateHotStripCountsOnRegistryLocked();
    }

    // 3. Two-layer regime-aware trigger-rate monitor (ignores brief 1 s sparks!).
    const auto& rb = cfg.campaign.rate_bands;
    const std::uint32_t rate_hold_req =
        (cfg.rate_anomaly_hold_seconds > 0U)
            ? std::max<std::uint32_t>(2U, cfg.rate_anomaly_hold_seconds)
            : std::max<std::uint32_t>(2U, rb.canary_duration_seconds);
    const std::uint32_t runaway_hold_req = std::max<std::uint32_t>(2U, rb.runaway_hold_seconds);

    double& regime_baseline =
        (regime == MicrophonicsRegime::kQuiet) ? baseline_rate_quiet_hz : baseline_rate_excavating_hz;
    std::uint64_t& regime_samples =
        (regime == MicrophonicsRegime::kQuiet) ? baseline_samples_quiet : baseline_samples_excavating;

    const bool is_runaway = (rb.runaway_hz > 0.0 && latest_rate_1s_hz > rb.runaway_hz);
    const bool is_abs_viol =
        (latest_rate_1s_hz < rb.abs_min_hz) ||
        (rb.abs_max_hz > 0.0 && latest_rate_1s_hz > rb.abs_max_hz);
    const bool is_rel_viol =
        (regime_samples >= 5U && regime_baseline > 0.0 && rb.relative_warn_ratio > 1.0) &&
        (latest_rate_1s_hz > regime_baseline * rb.relative_warn_ratio ||
         latest_rate_1s_hz < regime_baseline / rb.relative_warn_ratio);

    if (is_runaway) {
      ++consecutive_runaway_secs;
    } else {
      consecutive_runaway_secs = 0U;
    }
    if (is_abs_viol || is_rel_viol) {
      ++consecutive_rate_anom_secs;
    } else {
      consecutive_rate_anom_secs = 0U;
    }

    if (consecutive_runaway_secs >= runaway_hold_req) {
      const json data = {
          {"regime", ToString(regime)},
          {"rate_1s_hz", latest_rate_1s_hz},
          {"rate_10s_hz", latest_rate_10s_hz},
          {"baseline_hz", regime_baseline},
          {"runaway_hz", rb.runaway_hz},
          {"hold_seconds", consecutive_runaway_secs},
          {"reason", "runaway"},
      };
      if (EmitCloudEventLocked("rate_anomaly:runaway",
                               bucket.sec,
                               "muon.dqm.rate.anomaly",
                               "critical",
                               "rate",
                               "Sustained runaway trigger rate detected",
                               data,
                               /*track_as_active_alert=*/true)) {
        should_wake = true;
      }
    } else if (consecutive_rate_anom_secs >= rate_hold_req) {
      const std::string reason = is_abs_viol ? "abs_band" : "relative_ratio";
      const json data = {
          {"regime", ToString(regime)},
          {"rate_1s_hz", latest_rate_1s_hz},
          {"rate_10s_hz", latest_rate_10s_hz},
          {"baseline_hz", regime_baseline},
          {"abs_min_hz", rb.abs_min_hz},
          {"abs_max_hz", rb.abs_max_hz},
          {"relative_warn_ratio", rb.relative_warn_ratio},
          {"hold_seconds", consecutive_rate_anom_secs},
          {"reason", reason},
      };
      if (EmitCloudEventLocked("rate_anomaly:" + reason,
                               bucket.sec,
                               "muon.dqm.rate.anomaly",
                               "warning",
                               "rate",
                               "Sustained trigger rate anomaly (" + reason + ")",
                               data,
                               /*track_as_active_alert=*/true)) {
        should_wake = true;
      }
    }

    // Update rolling baseline for the active regime on normal (non-anomalous) seconds.
    if (!is_runaway && (!is_abs_viol || regime_samples < 5U) && !is_rel_viol) {
      if (regime_samples == 0U) {
        regime_baseline = latest_rate_1s_hz;
      } else if (regime_samples < 5U) {
        regime_baseline =
            (regime_baseline * static_cast<double>(regime_samples) + latest_rate_1s_hz) /
            static_cast<double>(regime_samples + 1U);
      } else {
        regime_baseline = 0.9 * regime_baseline + 0.1 * latest_rate_1s_hz;
      }
      ++regime_samples;
    }

    last_finalized_sec = bucket.sec;
    has_last_finalized_sec = true;
  }

  void DrainBucketsBeforeLocked(std::uint64_t cutoff_sec, bool flush_all, bool& should_wake) {
    while (!open_buckets.empty()) {
      auto it = open_buckets.begin();
      if (!flush_all && it->first >= cutoff_sec) {
        break;
      }
      const std::uint64_t target_sec = it->first;
      SecBucket bucket = std::move(it->second);
      open_buckets.erase(it);

      if (has_last_finalized_sec && target_sec > last_finalized_sec + 1U) {
        const std::uint64_t gap = target_sec - last_finalized_sec - 1U;
        if (gap <= kMaxSyntheticIdleSeconds) {
          for (std::uint64_t s = last_finalized_sec + 1U; s < target_sec; ++s) {
            SecBucket empty{};
            empty.sec = s;
            FinalizeSecondLocked(empty, should_wake);
          }
        }
      }
      FinalizeSecondLocked(bucket, should_wake);
    }
  }

  void RetireTriggerLocked(std::uint64_t key, bool& should_wake) {
    auto it = active_triggers.find(key);
    if (it == active_triggers.end()) {
      return;
    }
    ActiveTrigger trig = std::move(it->second);
    active_triggers.erase(it);

    registry.event().triggers.Inc();
    const std::size_t hit_planes = PopCount8(trig.adm_hit_mask);
    if (hit_planes == 0U) {
      registry.event().coincidence_0p.Inc();
    } else if (hit_planes == 1U) {
      registry.event().coincidence_1p.Inc();
    } else if (hit_planes == 2U) {
      registry.event().coincidence_2p.Inc();
    } else {
      registry.event().coincidence_3p.Inc();
    }

    const std::uint64_t sec = trig.min_time_ns / 1000000000ULL;
    if (!has_first_seen_sec) {
      first_seen_sec = sec;
      has_first_seen_sec = true;
    }
    auto& bucket = open_buckets[sec];
    bucket.sec = sec;
    ++bucket.trigger_count;

    const std::uint32_t coh_thresh =
        std::max<std::uint32_t>(1U, cfg.campaign.microphonics.coherent_strip_threshold);
    bool is_coherent_burst = false;
    std::size_t total_event_strips = 0U;

    for (std::size_t l = 0; l < kMaxLayers; ++l) {
      for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
        auto& strips = trig.plane_strips[l][a];
        if (strips.empty()) {
          continue;
        }
        std::sort(strips.begin(), strips.end());
        strips.erase(std::unique(strips.begin(), strips.end()), strips.end());
        const std::size_t mult = strips.size();
        total_event_strips += mult;

        auto& lm = registry.layer(l, a);
        lm.hits.Add(mult);
        lm.triggers_seen.Inc();
        lm.strip_multiplicity.Add(static_cast<double>(mult));
        const std::uint32_t denom = (mapped_strips[l][a] > 0U) ? mapped_strips[l][a] : 384U;
        const auto ms = lm.strip_multiplicity.Snapshot();
        lm.occupancy.Set(ms.mean / static_cast<double>(denom));

        auto& ps = bucket.plane_stats[l][a];
        ++ps.triggers_with_hits;
        ps.total_strips_fired += mult;

        if (mult >= coh_thresh) {
          is_coherent_burst = true;
          lm.coherent_burst_count.Inc();
          ++ps.coherent_bursts;
        }
      }
    }

    registry.event().multiplicity_hist.Fill(static_cast<double>(total_event_strips));

    if (is_coherent_burst) {
      ++bucket.coherent_burst_triggers;
      registry.event().coherent_burst_count.Inc();
    } else {
      ++bucket.non_coherent_trigger_count;
      std::sort(trig.fired_channels.begin(), trig.fired_channels.end());
      trig.fired_channels.erase(
          std::unique(trig.fired_channels.begin(), trig.fired_channels.end()),
          trig.fired_channels.end());
      for (const std::uint32_t ch_key : trig.fired_channels) {
        ++bucket.non_coherent_ch_hits[ch_key];
      }
    }

    if (sec > 0U) {
      DrainBucketsBeforeLocked(sec, /*flush_all=*/false, should_wake);
    }
  }

  void RetireOldestLocked(bool& should_wake) {
    if (active_order.empty()) {
      return;
    }
    const std::uint64_t key = active_order.front();
    active_order.pop_front();
    RetireTriggerLocked(key, should_wake);
  }
};

DqmAnalyzer::DqmAnalyzer(DqmAnalyzerConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

DqmAnalyzer::~DqmAnalyzer() = default;

void DqmAnalyzer::OnDecodedFrame(const DecodedBoardFrame& frame) {
  auto& d = *impl_;

  // 1. Lock-free Scope::kDaq updates.
  d.registry.daq().frames.Inc();
  d.registry.daq().bytes.Add(frame.raw_byte_length);
  const bool crc_err =
      !frame.crc_ok || ((frame.validation_flags & DecodedValidationFlags::kErrCrcMismatch) != 0U);
  const bool sync_err =
      ((frame.validation_flags & DecodedValidationFlags::kErrSyncMismatch) != 0U);
  const bool idx_gap =
      frame.index_gap || ((frame.validation_flags & DecodedValidationFlags::kErrIndexGap) != 0U);
  if (crc_err) {
    d.registry.daq().crc_errors.Inc();
  }
  if (sync_err) {
    d.registry.daq().sync_mismatches.Inc();
  }
  if (idx_gap) {
    d.registry.daq().index_gaps.Inc();
  }
  if (frame.validation_flags == DecodedValidationFlags::kValidOk && frame.crc_ok) {
    d.registry.daq().valid_frames.Inc();
  } else {
    d.registry.daq().invalid_frames.Inc();
  }

  // 2. Lock-free Scope::kChip updates (outside state_mu).
  const std::uint8_t adm = frame.source_index;
  std::uint64_t frame_hits = 0U;
  for (const auto& chip : frame.chips) {
    frame_hits += chip.hits.size();
    if (adm < kMaxAdms && chip.chip_id < kMaxChipsPerAdm) {
      auto& cm = d.registry.chip(adm, chip.chip_id);
      cm.frames.Inc();
      cm.hits.Add(chip.hits.size());
      if (chip.chip_error_flags != DecodedValidationFlags::kValidOk) {
        cm.error_frames.Inc();
      }
      for (const auto& h : chip.hits) {
        if (h.underflow_wrapped) {
          cm.underflow_hits.Inc();
        }
      }
      if (chip.has_temp) {
        cm.temp_raw.Add(static_cast<double>(chip.temp_raw));
      }
      if (chip.has_vt) {
        cm.vt_raw.Add(static_cast<double>(chip.vt_raw));
      }
      cm.last_sr_raw.Set(static_cast<double>(chip.sr_raw));
      if (chip.has_cr0) {
        cm.last_cr0_raw.Set(static_cast<double>(chip.cr0_raw));
      }
      if (chip.has_cr1) {
        cm.last_cr1_raw.Set(static_cast<double>(chip.cr1_raw));
      }
    }
  }

  // 3. Stateful trigger assembly, chip drift/SEU checks, and sliding-window detectors.
  bool should_wake = false;
  {
    std::lock_guard<std::mutex> lock(d.state_mu);
    const std::uint64_t frame_time_ns = FrameTimeNs(frame);
    const std::uint64_t frame_sec = frame_time_ns / 1000000000ULL;

    // Chip TEMP/VT drift & CR0/CR1 SEU readback checks.
    if (adm < kMaxAdms) {
      for (const auto& chip : frame.chips) {
        if (chip.chip_id >= kMaxChipsPerAdm) {
          continue;
        }
        auto& st = d.chip_monitor[adm][chip.chip_id];

        if (chip.has_cr0) {
          if (!st.has_expected_cr0) {
            st.expected_cr0 = d.cfg.expected_cr0.value_or(chip.cr0_raw);
            st.has_expected_cr0 = true;
          }
          if (chip.cr0_raw != st.expected_cr0) {
            d.registry.chip(adm, chip.chip_id).seu_cr0_mismatches.Inc();
            const std::string key =
                "seu:cr0:" + std::to_string(adm) + ":" + std::to_string(chip.chip_id);
            const json data = {
                {"adm", adm},
                {"chip", chip.chip_id},
                {"register", "CR0"},
                {"expected", st.expected_cr0},
                {"observed", chip.cr0_raw},
            };
            if (d.EmitCloudEventLocked(key,
                                       frame_sec,
                                       "muon.dqm.seu.mismatch",
                                       "critical",
                                       key,
                                       "CR0 register SEU readback mismatch",
                                       data,
                                       /*track_as_active_alert=*/true)) {
              should_wake = true;
            }
          }
        }

        if (chip.has_cr1) {
          if (!st.has_expected_cr1) {
            st.expected_cr1 = d.cfg.expected_cr1.value_or(chip.cr1_raw);
            st.has_expected_cr1 = true;
          }
          if (chip.cr1_raw != st.expected_cr1) {
            d.registry.chip(adm, chip.chip_id).seu_cr1_mismatches.Inc();
            const std::string key =
                "seu:cr1:" + std::to_string(adm) + ":" + std::to_string(chip.chip_id);
            const json data = {
                {"adm", adm},
                {"chip", chip.chip_id},
                {"register", "CR1"},
                {"expected", st.expected_cr1},
                {"observed", chip.cr1_raw},
            };
            if (d.EmitCloudEventLocked(key,
                                       frame_sec,
                                       "muon.dqm.seu.mismatch",
                                       "critical",
                                       key,
                                       "CR1 register SEU readback mismatch",
                                       data,
                                       /*track_as_active_alert=*/true)) {
              should_wake = true;
            }
          }
        }

        if (chip.has_temp) {
          const double v = static_cast<double>(chip.temp_raw);
          if (!st.has_temp_baseline) {
            st.temp_baseline_sum += v;
            ++st.temp_baseline_n;
            if (st.temp_baseline_n >= std::max<std::uint64_t>(1U, d.cfg.chip_baseline_samples)) {
              st.temp_baseline = st.temp_baseline_sum / static_cast<double>(st.temp_baseline_n);
              st.has_temp_baseline = true;
            }
          } else if (std::fabs(v - st.temp_baseline) > d.cfg.temp_drift_threshold_raw) {
            ++st.temp_drift_consec;
            if (st.temp_drift_consec >= std::max<std::uint64_t>(1U, d.cfg.chip_drift_min_samples)) {
              st.drift_flagged = true;
              const std::string key =
                  "drift:temp:" + std::to_string(adm) + ":" + std::to_string(chip.chip_id);
              const json data = {
                  {"adm", adm},
                  {"chip", chip.chip_id},
                  {"metric", "TEMP"},
                  {"baseline_raw", st.temp_baseline},
                  {"observed_raw", v},
                  {"delta_raw", v - st.temp_baseline},
              };
              if (d.EmitCloudEventLocked(key,
                                         frame_sec,
                                         "muon.dqm.chip.drift",
                                         "warning",
                                         key,
                                         "Chip TEMP drift exceeded threshold",
                                         data,
                                         /*track_as_active_alert=*/true)) {
                should_wake = true;
              }
            }
          } else {
            st.temp_drift_consec = 0U;
          }
        }

        if (chip.has_vt) {
          const double v = static_cast<double>(chip.vt_raw);
          if (!st.has_vt_baseline) {
            st.vt_baseline_sum += v;
            ++st.vt_baseline_n;
            if (st.vt_baseline_n >= std::max<std::uint64_t>(1U, d.cfg.chip_baseline_samples)) {
              st.vt_baseline = st.vt_baseline_sum / static_cast<double>(st.vt_baseline_n);
              st.has_vt_baseline = true;
            }
          } else if (std::fabs(v - st.vt_baseline) > d.cfg.vt_drift_threshold_raw) {
            ++st.vt_drift_consec;
            if (st.vt_drift_consec >= std::max<std::uint64_t>(1U, d.cfg.chip_drift_min_samples)) {
              st.drift_flagged = true;
              const std::string key =
                  "drift:vt:" + std::to_string(adm) + ":" + std::to_string(chip.chip_id);
              const json data = {
                  {"adm", adm},
                  {"chip", chip.chip_id},
                  {"metric", "VT"},
                  {"baseline_raw", st.vt_baseline},
                  {"observed_raw", v},
                  {"delta_raw", v - st.vt_baseline},
              };
              if (d.EmitCloudEventLocked(key,
                                         frame_sec,
                                         "muon.dqm.chip.drift",
                                         "warning",
                                         key,
                                         "Chip VT drift exceeded threshold",
                                         data,
                                         /*track_as_active_alert=*/true)) {
                should_wake = true;
              }
            }
          } else {
            st.vt_drift_consec = 0U;
          }
        }
      }
    }

    // Baseline calibration frames (0x0F) intentionally read out all 2,304 channels per frame;
    // keep DAQ + chip telemetry active above, but do not feed 0x0F frames into cosmic trigger
    // rate, hot-strip, or TBM microphonics EXCAVATING classifiers.
    if (frame.trigger_mode == 0x0FU) {
      d.UpdateRegistryHealthAndAlertCountsLocked();
      return;
    }

    // Assemble trigger by event_key.
    auto it = d.active_triggers.find(frame.event_key);
    if (it == d.active_triggers.end()) {
      ActiveTrigger trig{};
      trig.min_time_ns = frame_time_ns;
      auto inserted = d.active_triggers.emplace(frame.event_key, std::move(trig));
      it = inserted.first;
      d.active_order.push_back(frame.event_key);
    }

    ActiveTrigger& trig = it->second;
    if (adm < kMaxAdms) {
      const auto bit = static_cast<std::uint8_t>(1U << adm);
      trig.adm_present_mask |= bit;
      if (frame_hits > 0U) {
        trig.adm_hit_mask |= bit;
      }
    }
    if (frame_time_ns < trig.min_time_ns) {
      trig.min_time_ns = frame_time_ns;
    }

    for (const auto& chip : frame.chips) {
      if (chip.chip_id >= kMaxChipsPerAdm) {
        continue;
      }
      for (const auto& hit : chip.hits) {
        if (hit.channel_id < 1U || hit.channel_id > 128U) {
          continue;
        }
        const auto ch0 = static_cast<std::uint8_t>(hit.channel_id - 1U);
        if (adm < kMaxAdms) {
          trig.fired_channels.push_back(EncodeChannelKey(adm, chip.chip_id, ch0));
        }
        const ProjectedStrip proj = d.ProjectChannel(adm, chip.chip_id, ch0);
        if (proj.valid) {
          trig.plane_strips[proj.layer][proj.axis_idx].push_back(proj.strip);
        }
      }
    }

    // Retire triggers whose time is strictly > 1 second older than current frame_sec, or when
    // active window capacity is exceeded.
    while (!d.active_order.empty()) {
      const std::uint64_t oldest_key = d.active_order.front();
      const auto oldest_it = d.active_triggers.find(oldest_key);
      if (oldest_it == d.active_triggers.end()) {
        d.active_order.pop_front();
        continue;
      }
      const std::uint64_t oldest_sec = oldest_it->second.min_time_ns / 1000000000ULL;
      const bool too_old = (frame_sec > oldest_sec + 1U);
      const bool over_window = (d.active_order.size() > std::max<std::size_t>(1U, d.cfg.active_trigger_window));
      if (!too_old && !over_window) {
        break;
      }
      d.RetireOldestLocked(should_wake);
    }

    if (crc_err || idx_gap) {
      d.UpdateRegistryHealthAndAlertCountsLocked();
    }
  }

  if (should_wake) {
    d.NotifyWake();
  }
}

void DqmAnalyzer::RecordDroppedChunks(std::uint64_t dropped) noexcept {
  if (dropped > 0U) {
    impl_->registry.daq().dropped_chunks.Add(dropped);
  }
}

void DqmAnalyzer::Flush() {
  bool should_wake = false;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mu);
    while (!impl_->active_order.empty()) {
      impl_->RetireOldestLocked(should_wake);
    }
    impl_->DrainBucketsBeforeLocked(0U, /*flush_all=*/true, should_wake);
  }
  if (should_wake) {
    impl_->NotifyWake();
  }
}

void DqmAnalyzer::IngestExternalTelemetry(const ExternalTelemetryHint& hint) {
  bool should_wake = false;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mu);
    ExternalTelemetryHint stored = hint;
    if (stored.received_utc_ns <= 0) {
      stored.received_utc_ns = NowUtcNs();
    }
    if (stored.source.empty()) {
      stored.source = "external";
    }
    impl_->has_external_telemetry = true;
    impl_->last_external_telemetry = stored;

    const bool vib_active = (impl_->cfg.external_vibration_threshold_g > 0.0 &&
                             stored.vibration_rms_g >= impl_->cfg.external_vibration_threshold_g);
    impl_->external_tbm_active = stored.tbm_excavating || vib_active;

    const std::uint64_t det_sec =
        impl_->has_last_finalized_sec ? impl_->last_finalized_sec : 0U;
    if (impl_->external_tbm_active && impl_->regime == MicrophonicsRegime::kQuiet) {
      impl_->TransitionRegimeLocked(
          MicrophonicsRegime::kExcavating, stored.source, det_sec, should_wake);
    }
  }
  if (should_wake) {
    impl_->NotifyWake();
  }
}

DqmStatusSnapshot DqmAnalyzer::BuildStatusSnapshot() const {
  const auto& d = *impl_;
  DqmStatusSnapshot out{};
  out.instance_id = d.cfg.instance_id;
  out.mode = d.cfg.mode;
  out.observed_utc_ns = NowUtcNs();
  out.observed_mono_ns = NowMonoNs();

  out.frames = d.registry.daq().frames.Load();
  out.valid_frames = d.registry.daq().valid_frames.Load();
  out.invalid_frames = d.registry.daq().invalid_frames.Load();
  out.bytes = d.registry.daq().bytes.Load();
  out.crc_errors = d.registry.daq().crc_errors.Load();
  out.sync_mismatches = d.registry.daq().sync_mismatches.Load();
  out.index_gaps = d.registry.daq().index_gaps.Load();
  out.dropped_chunks = d.registry.daq().dropped_chunks.Load();

  out.triggers = d.registry.event().triggers.Load();
  out.coincidence_0p = d.registry.event().coincidence_0p.Load();
  out.coincidence_1p = d.registry.event().coincidence_1p.Load();
  out.coincidence_2p = d.registry.event().coincidence_2p.Load();
  out.coincidence_3p = d.registry.event().coincidence_3p.Load();
  out.burst_count = d.registry.event().burst_count.Load();
  out.coherent_burst_count = d.registry.event().coherent_burst_count.Load();
  out.total_alerts_emitted = d.registry.event().alerts_emitted.Load();

  std::lock_guard<std::mutex> lock(d.state_mu);
  out.regime = d.regime;
  out.regime_since_utc_ns = d.regime_since_utc_ns;
  out.regime_source = d.regime_source;
  out.health = d.ComputeHealthLocked();
  out.trigger_rate_1s_hz = d.latest_rate_1s_hz;
  out.trigger_rate_10s_hz = d.latest_rate_10s_hz;
  out.baseline_rate_quiet_hz = d.baseline_rate_quiet_hz;
  out.baseline_rate_excavating_hz = d.baseline_rate_excavating_hz;
  out.has_external_telemetry = d.has_external_telemetry;
  out.last_external_telemetry = d.last_external_telemetry;

  out.hot_strips.reserve(d.hot_strips.size());
  for (const auto& kv : d.hot_strips) {
    out.hot_strips.push_back(kv.second);
  }
  out.active_alerts.reserve(d.active_alerts.size());
  for (const auto& kv : d.active_alerts) {
    out.active_alerts.push_back(kv.second);
  }
  return out;
}

std::vector<PlaneMetricsSnapshot> DqmAnalyzer::BuildPlaneSnapshots() const {
  const auto& d = *impl_;
  std::vector<PlaneMetricsSnapshot> out;
  for (std::size_t l = 0; l < kMaxLayers; ++l) {
    for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
      const auto& lm = d.registry.layer(l, a);
      const std::uint64_t hits = lm.hits.Load();
      const std::uint64_t trigs = lm.triggers_seen.Load();
      const std::uint64_t coh = lm.coherent_burst_count.Load();
      const bool mapped = d.cfg.channel_map.has_value() && d.mapped_strips[l][a] > 0U;
      if (!mapped && hits == 0U && trigs == 0U && coh == 0U) {
        continue;
      }
      const auto mult = lm.strip_multiplicity.Snapshot();
      PlaneMetricsSnapshot snap{};
      snap.layer = static_cast<std::int8_t>(l);
      snap.axis = (a == 0U) ? 'X' : 'Y';
      snap.mapped_strips = d.mapped_strips[l][a];
      snap.hits = hits;
      snap.triggers_seen = trigs;
      snap.occupancy = lm.occupancy.Load();
      snap.strip_multiplicity_mean = mult.mean;
      snap.strip_multiplicity_std = mult.stddev;
      snap.strip_multiplicity_max = mult.max_val;
      snap.coherent_burst_count = coh;
      snap.hot_strip_count = static_cast<std::uint32_t>(lm.hot_strip_count.Load());
      out.push_back(snap);
    }
  }
  return out;
}

std::vector<ChipMetricsSnapshot> DqmAnalyzer::BuildChipSnapshots() const {
  const auto& d = *impl_;
  std::vector<ChipMetricsSnapshot> out;
  std::lock_guard<std::mutex> lock(d.state_mu);
  for (std::size_t adm = 0; adm < kMaxAdms; ++adm) {
    for (std::size_t chip = 0; chip < kMaxChipsPerAdm; ++chip) {
      const auto& cm = d.registry.chip(adm, chip);
      const std::uint64_t frames = cm.frames.Load();
      const std::uint64_t hits = cm.hits.Load();
      if (frames == 0U && hits == 0U) {
        continue;
      }
      const auto ts = cm.temp_raw.Snapshot();
      const auto vs = cm.vt_raw.Snapshot();
      ChipMetricsSnapshot snap{};
      snap.adm = static_cast<std::uint8_t>(adm);
      snap.chip = static_cast<std::uint8_t>(chip);
      snap.frames = frames;
      snap.hits = hits;
      snap.underflow_hits = cm.underflow_hits.Load();
      snap.error_frames = cm.error_frames.Load();
      snap.temp_count = ts.count;
      snap.temp_mean = ts.mean;
      snap.temp_std = ts.stddev;
      snap.vt_count = vs.count;
      snap.vt_mean = vs.mean;
      snap.vt_std = vs.stddev;
      snap.last_sr_raw = static_cast<std::uint8_t>(cm.last_sr_raw.Load());
      snap.last_cr0_raw = static_cast<std::uint32_t>(cm.last_cr0_raw.Load());
      snap.last_cr1_raw = static_cast<std::uint32_t>(cm.last_cr1_raw.Load());
      snap.seu_cr0_mismatches = cm.seu_cr0_mismatches.Load();
      snap.seu_cr1_mismatches = cm.seu_cr1_mismatches.Load();
      snap.drift_flagged = d.chip_monitor[adm][chip].drift_flagged;
      out.push_back(snap);
    }
  }
  return out;
}

std::string DqmAnalyzer::RenderOpenMetrics() const {
  return impl_->registry.RenderOpenMetrics();
}

std::vector<DqmCloudEvent> DqmAnalyzer::DrainPendingEvents() {
  std::lock_guard<std::mutex> lock(impl_->state_mu);
  std::vector<DqmCloudEvent> out;
  out.swap(impl_->pending_events);
  return out;
}

std::vector<RegimeTransition> DqmAnalyzer::DrainPendingRegimeTransitions() {
  std::lock_guard<std::mutex> lock(impl_->state_mu);
  std::vector<RegimeTransition> out;
  out.swap(impl_->pending_transitions);
  return out;
}

std::vector<DqmCloudEvent> DqmAnalyzer::RecentEvents() const {
  std::lock_guard<std::mutex> lock(impl_->state_mu);
  return std::vector<DqmCloudEvent>(impl_->recent_events.begin(), impl_->recent_events.end());
}

void DqmAnalyzer::SetWakeCallback(std::function<void()> cb) {
  std::lock_guard<std::mutex> lock(impl_->wake_mu);
  impl_->wake_cb = std::move(cb);
}

DqmServerCallbacks DqmAnalyzer::MakeServerCallbacks() {
  DqmServerCallbacks cbs{};
  cbs.get_status = [this]() { return BuildStatusSnapshot(); };
  cbs.get_planes = [this]() { return BuildPlaneSnapshots(); };
  cbs.get_chips = [this]() { return BuildChipSnapshots(); };
  cbs.render_openmetrics = [this]() { return RenderOpenMetrics(); };
  cbs.on_external_telemetry = [this](const ExternalTelemetryHint& hint) {
    IngestExternalTelemetry(hint);
  };
  return cbs;
}

const muon::mon::MetricsRegistry& DqmAnalyzer::registry() const noexcept {
  return impl_->registry;
}

muon::mon::MetricsRegistry& DqmAnalyzer::registry() noexcept {
  return impl_->registry;
}

std::string BuildDqmReportJson(const DqmAnalyzer& analyzer, bool pretty) {
  const DqmStatusSnapshot st = analyzer.BuildStatusSnapshot();
  const auto planes = analyzer.BuildPlaneSnapshots();
  const auto chips = analyzer.BuildChipSnapshots();
  const auto events = analyzer.RecentEvents();

  json hot_arr = json::array();
  for (const auto& hs : st.hot_strips) {
    hot_arr.push_back(json{
        {"adm", hs.adm},
        {"chip", hs.chip},
        {"ch", hs.ch},
        {"layer", hs.layer},
        {"axis", std::string(1U, hs.axis)},
        {"strip", hs.strip},
        {"occupancy", hs.occupancy},
        {"hold_seconds", hs.hold_seconds},
    });
  }

  json planes_arr = json::array();
  for (const auto& p : planes) {
    planes_arr.push_back(json{
        {"layer", p.layer},
        {"axis", std::string(1U, p.axis)},
        {"mapped_strips", p.mapped_strips},
        {"hits", p.hits},
        {"triggers_seen", p.triggers_seen},
        {"occupancy", p.occupancy},
        {"strip_multiplicity_mean", p.strip_multiplicity_mean},
        {"strip_multiplicity_std", p.strip_multiplicity_std},
        {"strip_multiplicity_max", p.strip_multiplicity_max},
        {"coherent_burst_count", p.coherent_burst_count},
        {"hot_strip_count", p.hot_strip_count},
    });
  }

  json chips_arr = json::array();
  for (const auto& c : chips) {
    chips_arr.push_back(json{
        {"adm", c.adm},
        {"chip", c.chip},
        {"frames", c.frames},
        {"hits", c.hits},
        {"underflow_hits", c.underflow_hits},
        {"error_frames", c.error_frames},
        {"temp_count", c.temp_count},
        {"temp_mean", c.temp_mean},
        {"temp_std", c.temp_std},
        {"vt_count", c.vt_count},
        {"vt_mean", c.vt_mean},
        {"vt_std", c.vt_std},
        {"last_sr_raw", c.last_sr_raw},
        {"last_cr0_raw", c.last_cr0_raw},
        {"last_cr1_raw", c.last_cr1_raw},
        {"seu_cr0_mismatches", c.seu_cr0_mismatches},
        {"seu_cr1_mismatches", c.seu_cr1_mismatches},
        {"drift_flagged", c.drift_flagged},
    });
  }

  json events_arr = json::array();
  for (const auto& ev : events) {
    json parsed_data = json::parse(ev.data_json, nullptr, false);
    if (parsed_data.is_discarded()) {
      parsed_data = json::object();
    }
    events_arr.push_back(json{
        {"specversion", "1.0"},
        {"id", ev.id},
        {"source", ev.source},
        {"type", ev.type},
        {"time", ev.time_iso8601},
        {"datacontenttype", "application/json"},
        {"muonseqno", ev.seq},
        {"data", std::move(parsed_data)},
    });
  }

  const json doc = {
      {"instance_id", st.instance_id},
      {"mode", st.mode},
      {"health", st.health},
      {"regime", ToString(st.regime)},
      {"regime_source", st.regime_source},
      {"daq",
       {
           {"frames", st.frames},
           {"valid_frames", st.valid_frames},
           {"invalid_frames", st.invalid_frames},
           {"bytes", st.bytes},
           {"crc_errors", st.crc_errors},
           {"sync_mismatches", st.sync_mismatches},
           {"index_gaps", st.index_gaps},
           {"dropped_chunks", st.dropped_chunks},
       }},
      {"event",
       {
           {"triggers", st.triggers},
           {"coincidence_0p", st.coincidence_0p},
           {"coincidence_1p", st.coincidence_1p},
           {"coincidence_2p", st.coincidence_2p},
           {"coincidence_3p", st.coincidence_3p},
           {"trigger_rate_1s_hz", st.trigger_rate_1s_hz},
           {"trigger_rate_10s_hz", st.trigger_rate_10s_hz},
           {"baseline_rate_quiet_hz", st.baseline_rate_quiet_hz},
           {"baseline_rate_excavating_hz", st.baseline_rate_excavating_hz},
           {"burst_count", st.burst_count},
           {"coherent_burst_count", st.coherent_burst_count},
       }},
      {"hot_strips", std::move(hot_arr)},
      {"planes", std::move(planes_arr)},
      {"chips", std::move(chips_arr)},
      {"recent_events", std::move(events_arr)},
  };

  return pretty ? doc.dump(2) : doc.dump();
}

}  // namespace muon::monitoring
