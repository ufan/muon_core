#include "muon/monitoring/metrics_registry.hh"

#include <boost/histogram.hpp>

#include <cmath>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <utility>

namespace muon::monitoring {

namespace bh = boost::histogram;

struct BoostHist1D::Impl {
  using AxisT = bh::axis::regular<double>;
  using HistT = decltype(bh::make_histogram(AxisT(1U, 0.0, 1.0)));

  mutable std::mutex mu{};
  std::size_t n_bins{1U};
  double min_edge{0.0};
  double max_edge{1.0};
  std::uint64_t total{0U};
  HistT hist;

  Impl(std::size_t bins, double lo, double hi)
      : n_bins(bins > 0U ? bins : 1U),
        min_edge(lo),
        max_edge(hi > lo ? hi : (lo + 1.0)),
        hist(bh::make_histogram(AxisT(static_cast<unsigned>(n_bins), min_edge, max_edge))) {}
};

BoostHist1D::BoostHist1D(std::size_t n_bins, double min_edge, double max_edge)
    : impl_(std::make_unique<Impl>(n_bins, min_edge, max_edge)) {}

BoostHist1D::~BoostHist1D() = default;

void BoostHist1D::Fill(double value) noexcept {
  if (!std::isfinite(value) || !impl_) {
    return;
  }
  std::lock_guard<std::mutex> lk(impl_->mu);
  impl_->hist(value);
  ++impl_->total;
}

std::uint64_t BoostHist1D::BinCount(std::size_t idx) const noexcept {
  if (!impl_ || idx >= impl_->n_bins) {
    return 0U;
  }
  std::lock_guard<std::mutex> lk(impl_->mu);
  return static_cast<std::uint64_t>(impl_->hist.at(static_cast<int>(idx)));
}

std::uint64_t BoostHist1D::Underflow() const noexcept {
  if (!impl_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lk(impl_->mu);
  return static_cast<std::uint64_t>(impl_->hist.at(-1));
}

std::uint64_t BoostHist1D::Overflow() const noexcept {
  if (!impl_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lk(impl_->mu);
  return static_cast<std::uint64_t>(impl_->hist.at(static_cast<int>(impl_->n_bins)));
}

std::uint64_t BoostHist1D::Total() const noexcept {
  if (!impl_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->total;
}

double BoostHist1D::min_edge() const noexcept { return impl_ ? impl_->min_edge : 0.0; }
double BoostHist1D::max_edge() const noexcept { return impl_ ? impl_->max_edge : 1.0; }
std::size_t BoostHist1D::num_bins() const noexcept { return impl_ ? impl_->n_bins : 0U; }

void BoostHist1D::Reset() noexcept {
  if (!impl_) {
    return;
  }
  std::lock_guard<std::mutex> lk(impl_->mu);
  impl_->hist.reset();
  impl_->total = 0U;
}

muon::pipeline::ExportedHist1D BoostHist1D::Snapshot(std::string id,
                                                     std::string axis_name,
                                                     std::string unit) const {
  muon::pipeline::ExportedHist1D out{};
  out.id = std::move(id);
  if (!impl_) {
    return out;
  }
  std::lock_guard<std::mutex> lk(impl_->mu);
  out.axis.name = std::move(axis_name);
  out.axis.unit = std::move(unit);
  out.axis.n_bins = static_cast<std::uint32_t>(impl_->n_bins);
  out.axis.min_val = impl_->min_edge;
  out.axis.max_val = impl_->max_edge;
  out.entries = impl_->total;
  out.underflow = static_cast<std::uint64_t>(impl_->hist.at(-1));
  out.overflow = static_cast<std::uint64_t>(impl_->hist.at(static_cast<int>(impl_->n_bins)));
  out.counts.resize(impl_->n_bins, 0.0);
  for (std::size_t i = 0U; i < impl_->n_bins; ++i) {
    out.counts[i] = static_cast<double>(impl_->hist.at(static_cast<int>(i)));
  }
  return out;
}

namespace {

std::string EscapeLabelValue(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (const char c : value) {
    if (c == '\\') {
      out += "\\\\";
    } else if (c == '"') {
      out += "\\\"";
    } else if (c == '\n') {
      out += "\\n";
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string FormatDouble(double value) {
  if (!std::isfinite(value)) {
    return "0";
  }
  std::ostringstream oss;
  oss << std::setprecision(9) << value;
  return oss.str();
}

}  // namespace

MetricsRegistry::MetricsRegistry() = default;

AtomicCounter& MetricsRegistry::RegisterCounter(Scope scope,
                                                std::string name,
                                                std::string help) {
  std::lock_guard<std::mutex> lock(custom_mu_);
  for (auto& entry : custom_counters_) {
    if (entry.name == name) {
      return *entry.metric;
    }
  }
  CustomCounterEntry entry{};
  entry.scope = scope;
  entry.name = std::move(name);
  entry.help = std::move(help);
  entry.metric = std::make_unique<AtomicCounter>();
  AtomicCounter* ptr = entry.metric.get();
  custom_counters_.push_back(std::move(entry));
  return *ptr;
}

AtomicGauge& MetricsRegistry::RegisterGauge(Scope scope,
                                            std::string name,
                                            std::string help) {
  std::lock_guard<std::mutex> lock(custom_mu_);
  for (auto& entry : custom_gauges_) {
    if (entry.name == name) {
      return *entry.metric;
    }
  }
  CustomGaugeEntry entry{};
  entry.scope = scope;
  entry.name = std::move(name);
  entry.help = std::move(help);
  entry.metric = std::make_unique<AtomicGauge>();
  AtomicGauge* ptr = entry.metric.get();
  custom_gauges_.push_back(std::move(entry));
  return *ptr;
}

void MetricsRegistry::SetMeta(RegistryMeta meta) {
  std::lock_guard<std::mutex> lock(meta_mu_);
  meta_ = std::move(meta);
}

void MetricsRegistry::SetRegime(std::string regime) {
  std::lock_guard<std::mutex> lock(meta_mu_);
  meta_.regime = std::move(regime);
}

void MetricsRegistry::SetHealth(std::string health) {
  std::lock_guard<std::mutex> lock(meta_mu_);
  meta_.health = std::move(health);
}

RegistryMeta MetricsRegistry::MetaSnapshot() const {
  std::lock_guard<std::mutex> lock(meta_mu_);
  return meta_;
}

void MetricsRegistry::ResetAll() {
  daq_.frames.Reset();
  daq_.valid_frames.Reset();
  daq_.invalid_frames.Reset();
  daq_.bytes.Reset();
  daq_.crc_errors.Reset();
  daq_.sync_mismatches.Reset();
  daq_.index_gaps.Reset();
  daq_.dropped_chunks.Reset();
  daq_.validated_live_time_seconds.Reset();

  event_.triggers.Reset();
  event_.coincidence_0p.Reset();
  event_.coincidence_1p.Reset();
  event_.coincidence_2p.Reset();
  event_.coincidence_3p.Reset();
  event_.trigger_rate_hz.Reset();
  event_.rolling_10s_rate_hz.Reset();
  event_.burst_count.Reset();
  event_.coherent_burst_count.Reset();
  event_.active_alerts.Reset();
  event_.alerts_emitted.Reset();
  event_.multiplicity_hist.Reset();

  for (std::size_t l = 0; l < kMaxLayers; ++l) {
    for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
      layers_[l][a].hits.Reset();
      layers_[l][a].triggers_seen.Reset();
      layers_[l][a].occupancy.Reset();
      layers_[l][a].strip_multiplicity.Reset();
      layers_[l][a].coherent_burst_count.Reset();
      layers_[l][a].hot_strip_count.Reset();
    }
  }

  for (std::size_t adm = 0; adm < kMaxAdms; ++adm) {
    for (std::size_t chip = 0; chip < kMaxChipsPerAdm; ++chip) {
      chips_[adm][chip].frames.Reset();
      chips_[adm][chip].hits.Reset();
      chips_[adm][chip].underflow_hits.Reset();
      chips_[adm][chip].error_frames.Reset();
      chips_[adm][chip].temp_raw.Reset();
      chips_[adm][chip].vt_raw.Reset();
      chips_[adm][chip].seu_cr0_mismatches.Reset();
      chips_[adm][chip].seu_cr1_mismatches.Reset();
      chips_[adm][chip].last_sr_raw.Reset();
      chips_[adm][chip].last_cr0_raw.Reset();
      chips_[adm][chip].last_cr1_raw.Reset();
    }
  }

  std::lock_guard<std::mutex> lock(custom_mu_);
  for (auto& entry : custom_counters_) {
    entry.metric->Reset();
  }
  for (auto& entry : custom_gauges_) {
    entry.metric->Reset();
  }
}

std::string MetricsRegistry::RenderOpenMetrics() const {
  const RegistryMeta meta = MetaSnapshot();
  std::ostringstream oss;

  // Service info metric (OpenMetrics 1.0 `info` type).
  oss << "# TYPE muon_dqm info\n"
      << "# HELP muon_dqm Muon read-only DQM service identity, health, and microphonics regime.\n"
      << "muon_dqm_info{instance=\"" << EscapeLabelValue(meta.instance_id) << "\",mode=\""
      << EscapeLabelValue(meta.mode) << "\",regime=\"" << EscapeLabelValue(meta.regime)
      << "\",health=\"" << EscapeLabelValue(meta.health) << "\"} 1\n";

  // Scope::kDaq
  oss << "# TYPE muon_mon_daq_frames counter\n"
      << "# HELP muon_mon_daq_frames Total decoded board frames observed.\n"
      << "muon_mon_daq_frames_total{scope=\"daq\"} " << daq_.frames.Load() << "\n"
      << "# TYPE muon_mon_daq_valid_frames counter\n"
      << "# HELP muon_mon_daq_valid_frames Total structurally valid decoded frames.\n"
      << "muon_mon_daq_valid_frames_total{scope=\"daq\"} " << daq_.valid_frames.Load() << "\n"
      << "# TYPE muon_mon_daq_invalid_frames counter\n"
      << "# HELP muon_mon_daq_invalid_frames Total invalid decoded frames.\n"
      << "muon_mon_daq_invalid_frames_total{scope=\"daq\"} " << daq_.invalid_frames.Load() << "\n"
      << "# TYPE muon_mon_daq_bytes counter\n"
      << "# HELP muon_mon_daq_bytes Total raw acquisition bytes observed.\n"
      << "muon_mon_daq_bytes_total{scope=\"daq\"} " << daq_.bytes.Load() << "\n"
      << "# TYPE muon_mon_daq_crc_errors counter\n"
      << "# HELP muon_mon_daq_crc_errors Total CRC mismatch errors.\n"
      << "muon_mon_daq_crc_errors_total{scope=\"daq\"} " << daq_.crc_errors.Load() << "\n"
      << "# TYPE muon_mon_daq_sync_mismatches counter\n"
      << "# HELP muon_mon_daq_sync_mismatches Total DCM/ADM sync ID mismatches.\n"
      << "muon_mon_daq_sync_mismatches_total{scope=\"daq\"} " << daq_.sync_mismatches.Load() << "\n"
      << "# TYPE muon_mon_daq_index_gaps counter\n"
      << "# HELP muon_mon_daq_index_gaps Total DCM frame_index continuity gaps.\n"
      << "muon_mon_daq_index_gaps_total{scope=\"daq\"} " << daq_.index_gaps.Load() << "\n"
      << "# TYPE muon_mon_daq_dropped_chunks counter\n"
      << "# HELP muon_mon_daq_dropped_chunks Total dropped stream chunks reported.\n"
      << "muon_mon_daq_dropped_chunks_total{scope=\"daq\"} " << daq_.dropped_chunks.Load() << "\n"
      << "# TYPE muon_mon_daq_validated_live_time_seconds gauge\n"
      << "# HELP muon_mon_daq_validated_live_time_seconds Validated detector live time in seconds.\n"
      << "muon_mon_daq_validated_live_time_seconds{scope=\"daq\"} "
      << FormatDouble(daq_.validated_live_time_seconds.Load()) << "\n";

  // Scope::kEvent
  oss << "# TYPE muon_mon_event_triggers counter\n"
      << "# HELP muon_mon_event_triggers Total assembled trigger events.\n"
      << "muon_mon_event_triggers_total{scope=\"event\"} " << event_.triggers.Load() << "\n"
      << "# TYPE muon_mon_event_coincidence counter\n"
      << "# HELP muon_mon_event_coincidence Assembled triggers by hit plane multiplicity.\n"
      << "muon_mon_event_coincidence_total{scope=\"event\",planes=\"0\"} "
      << event_.coincidence_0p.Load() << "\n"
      << "muon_mon_event_coincidence_total{scope=\"event\",planes=\"1\"} "
      << event_.coincidence_1p.Load() << "\n"
      << "muon_mon_event_coincidence_total{scope=\"event\",planes=\"2\"} "
      << event_.coincidence_2p.Load() << "\n"
      << "muon_mon_event_coincidence_total{scope=\"event\",planes=\"3\"} "
      << event_.coincidence_3p.Load() << "\n"
      << "# TYPE muon_mon_event_trigger_rate_hz gauge\n"
      << "# HELP muon_mon_event_trigger_rate_hz Latest 1-second trigger rate in Hz.\n"
      << "muon_mon_event_trigger_rate_hz{scope=\"event\"} "
      << FormatDouble(event_.trigger_rate_hz.Load()) << "\n"
      << "# TYPE muon_mon_event_rolling_10s_rate_hz gauge\n"
      << "# HELP muon_mon_event_rolling_10s_rate_hz Rolling 10-second average trigger rate in Hz.\n"
      << "muon_mon_event_rolling_10s_rate_hz{scope=\"event\"} "
      << FormatDouble(event_.rolling_10s_rate_hz.Load()) << "\n"
      << "# TYPE muon_mon_event_bursts counter\n"
      << "# HELP muon_mon_event_bursts Total 1-second high-rate burst intervals.\n"
      << "muon_mon_event_bursts_total{scope=\"event\"} " << event_.burst_count.Load() << "\n"
      << "# TYPE muon_mon_event_coherent_bursts counter\n"
      << "# HELP muon_mon_event_coherent_bursts Total coherent whole-plane microphonic burst triggers.\n"
      << "muon_mon_event_coherent_bursts_total{scope=\"event\"} "
      << event_.coherent_burst_count.Load() << "\n"
      << "# TYPE muon_mon_event_active_alerts gauge\n"
      << "# HELP muon_mon_event_active_alerts Current active DQM alert count.\n"
      << "muon_mon_event_active_alerts{scope=\"event\"} "
      << FormatDouble(event_.active_alerts.Load()) << "\n"
      << "# TYPE muon_mon_event_alerts counter\n"
      << "# HELP muon_mon_event_alerts Total DQM alert CloudEvents emitted.\n"
      << "muon_mon_event_alerts_total{scope=\"event\"} " << event_.alerts_emitted.Load() << "\n";

  // Scope::kLayer
  bool any_layer = false;
  for (std::size_t l = 0; l < kMaxLayers && !any_layer; ++l) {
    for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
      if (layers_[l][a].hits.Load() > 0U || layers_[l][a].triggers_seen.Load() > 0U ||
          layers_[l][a].coherent_burst_count.Load() > 0U) {
        any_layer = true;
        break;
      }
    }
  }
  if (any_layer) {
    oss << "# TYPE muon_mon_layer_hits counter\n"
        << "# HELP muon_mon_layer_hits Total strip hits per detector layer and axis.\n";
    for (std::size_t l = 0; l < kMaxLayers; ++l) {
      for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
        const auto& lm = layers_[l][a];
        if (lm.hits.Load() == 0U && lm.triggers_seen.Load() == 0U &&
            lm.coherent_burst_count.Load() == 0U) {
          continue;
        }
        const char axis_ch = (a == 0U) ? 'X' : 'Y';
        oss << "muon_mon_layer_hits_total{scope=\"layer\",layer=\"" << l << "\",axis=\"" << axis_ch
            << "\"} " << lm.hits.Load() << "\n";
      }
    }

    oss << "# TYPE muon_mon_layer_occupancy gauge\n"
        << "# HELP muon_mon_layer_occupancy Mean strip occupancy fraction per plane.\n";
    for (std::size_t l = 0; l < kMaxLayers; ++l) {
      for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
        const auto& lm = layers_[l][a];
        if (lm.hits.Load() == 0U && lm.triggers_seen.Load() == 0U &&
            lm.coherent_burst_count.Load() == 0U) {
          continue;
        }
        const char axis_ch = (a == 0U) ? 'X' : 'Y';
        oss << "muon_mon_layer_occupancy{scope=\"layer\",layer=\"" << l << "\",axis=\"" << axis_ch
            << "\"} " << FormatDouble(lm.occupancy.Load()) << "\n";
      }
    }

    oss << "# TYPE muon_mon_layer_strip_multiplicity_mean gauge\n"
        << "# HELP muon_mon_layer_strip_multiplicity_mean Mean fired strip multiplicity per trigger.\n";
    for (std::size_t l = 0; l < kMaxLayers; ++l) {
      for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
        const auto& lm = layers_[l][a];
        if (lm.hits.Load() == 0U && lm.triggers_seen.Load() == 0U &&
            lm.coherent_burst_count.Load() == 0U) {
          continue;
        }
        const char axis_ch = (a == 0U) ? 'X' : 'Y';
        const StatSnapshot mult = lm.strip_multiplicity.Snapshot();
        oss << "muon_mon_layer_strip_multiplicity_mean{scope=\"layer\",layer=\"" << l
            << "\",axis=\"" << axis_ch << "\"} " << FormatDouble(mult.mean) << "\n";
      }
    }

    oss << "# TYPE muon_mon_layer_coherent_bursts counter\n"
        << "# HELP muon_mon_layer_coherent_bursts Total coherent high-multiplicity bursts per plane.\n";
    for (std::size_t l = 0; l < kMaxLayers; ++l) {
      for (std::size_t a = 0; a < kAxesPerLayer; ++a) {
        const auto& lm = layers_[l][a];
        if (lm.hits.Load() == 0U && lm.triggers_seen.Load() == 0U &&
            lm.coherent_burst_count.Load() == 0U) {
          continue;
        }
        const char axis_ch = (a == 0U) ? 'X' : 'Y';
        oss << "muon_mon_layer_coherent_bursts_total{scope=\"layer\",layer=\"" << l
            << "\",axis=\"" << axis_ch << "\"} " << lm.coherent_burst_count.Load() << "\n";
      }
    }
  }

  // Scope::kChip
  bool any_chip = false;
  for (std::size_t adm = 0; adm < kMaxAdms && !any_chip; ++adm) {
    for (std::size_t chip = 0; chip < kMaxChipsPerAdm; ++chip) {
      if (chips_[adm][chip].frames.Load() > 0U || chips_[adm][chip].hits.Load() > 0U) {
        any_chip = true;
        break;
      }
    }
  }
  if (any_chip) {
    oss << "# TYPE muon_mon_chip_hits counter\n"
        << "# HELP muon_mon_chip_hits Total decoded hits per ADM and chip.\n";
    for (std::size_t adm = 0; adm < kMaxAdms; ++adm) {
      for (std::size_t chip = 0; chip < kMaxChipsPerAdm; ++chip) {
        const auto& cm = chips_[adm][chip];
        if (cm.frames.Load() == 0U && cm.hits.Load() == 0U) {
          continue;
        }
        oss << "muon_mon_chip_hits_total{scope=\"chip\",adm=\"" << adm << "\",chip=\"" << chip
            << "\"} " << cm.hits.Load() << "\n";
      }
    }

    oss << "# TYPE muon_mon_chip_temp_mean gauge\n"
        << "# HELP muon_mon_chip_temp_mean Mean ADAS1128 raw TEMP word per chip.\n";
    for (std::size_t adm = 0; adm < kMaxAdms; ++adm) {
      for (std::size_t chip = 0; chip < kMaxChipsPerAdm; ++chip) {
        const auto& cm = chips_[adm][chip];
        if (cm.frames.Load() == 0U && cm.hits.Load() == 0U) {
          continue;
        }
        const StatSnapshot ts = cm.temp_raw.Snapshot();
        oss << "muon_mon_chip_temp_mean{scope=\"chip\",adm=\"" << adm << "\",chip=\"" << chip
            << "\"} " << FormatDouble(ts.mean) << "\n";
      }
    }

    oss << "# TYPE muon_mon_chip_temp_std gauge\n"
        << "# HELP muon_mon_chip_temp_std Standard deviation of ADAS1128 raw TEMP word per chip.\n";
    for (std::size_t adm = 0; adm < kMaxAdms; ++adm) {
      for (std::size_t chip = 0; chip < kMaxChipsPerAdm; ++chip) {
        const auto& cm = chips_[adm][chip];
        if (cm.frames.Load() == 0U && cm.hits.Load() == 0U) {
          continue;
        }
        const StatSnapshot ts = cm.temp_raw.Snapshot();
        oss << "muon_mon_chip_temp_std{scope=\"chip\",adm=\"" << adm << "\",chip=\"" << chip
            << "\"} " << FormatDouble(ts.stddev) << "\n";
      }
    }

    oss << "# TYPE muon_mon_chip_vt_mean gauge\n"
        << "# HELP muon_mon_chip_vt_mean Mean ADAS1128 raw VT word per chip.\n";
    for (std::size_t adm = 0; adm < kMaxAdms; ++adm) {
      for (std::size_t chip = 0; chip < kMaxChipsPerAdm; ++chip) {
        const auto& cm = chips_[adm][chip];
        if (cm.frames.Load() == 0U && cm.hits.Load() == 0U) {
          continue;
        }
        const StatSnapshot vs = cm.vt_raw.Snapshot();
        oss << "muon_mon_chip_vt_mean{scope=\"chip\",adm=\"" << adm << "\",chip=\"" << chip
            << "\"} " << FormatDouble(vs.mean) << "\n";
      }
    }

    oss << "# TYPE muon_mon_chip_vt_std gauge\n"
        << "# HELP muon_mon_chip_vt_std Standard deviation of ADAS1128 raw VT word per chip.\n";
    for (std::size_t adm = 0; adm < kMaxAdms; ++adm) {
      for (std::size_t chip = 0; chip < kMaxChipsPerAdm; ++chip) {
        const auto& cm = chips_[adm][chip];
        if (cm.frames.Load() == 0U && cm.hits.Load() == 0U) {
          continue;
        }
        const StatSnapshot vs = cm.vt_raw.Snapshot();
        oss << "muon_mon_chip_vt_std{scope=\"chip\",adm=\"" << adm << "\",chip=\"" << chip
            << "\"} " << FormatDouble(vs.stddev) << "\n";
      }
    }

    oss << "# TYPE muon_mon_chip_seu_mismatches counter\n"
        << "# HELP muon_mon_chip_seu_mismatches Total CR0/CR1 register SEU readback mismatches.\n";
    for (std::size_t adm = 0; adm < kMaxAdms; ++adm) {
      for (std::size_t chip = 0; chip < kMaxChipsPerAdm; ++chip) {
        const auto& cm = chips_[adm][chip];
        if (cm.frames.Load() == 0U && cm.hits.Load() == 0U) {
          continue;
        }
        oss << "muon_mon_chip_seu_mismatches_total{scope=\"chip\",adm=\"" << adm << "\",chip=\""
            << chip << "\",reg=\"cr0\"} " << cm.seu_cr0_mismatches.Load() << "\n"
            << "muon_mon_chip_seu_mismatches_total{scope=\"chip\",adm=\"" << adm << "\",chip=\""
            << chip << "\",reg=\"cr1\"} " << cm.seu_cr1_mismatches.Load() << "\n";
      }
    }
  }

  // Custom registered scalar metrics.
  {
    std::lock_guard<std::mutex> lock(custom_mu_);
    for (const auto& entry : custom_counters_) {
      oss << "# TYPE " << entry.name << " counter\n"
          << "# HELP " << entry.name << " " << entry.help << "\n"
          << entry.name << "_total{scope=\"" << ToString(entry.scope) << "\"} "
          << entry.metric->Load() << "\n";
    }
    for (const auto& entry : custom_gauges_) {
      oss << "# TYPE " << entry.name << " gauge\n"
          << "# HELP " << entry.name << " " << entry.help << "\n"
          << entry.name << "{scope=\"" << ToString(entry.scope) << "\"} "
          << FormatDouble(entry.metric->Load()) << "\n";
    }
  }

  oss << "# EOF\n";
  return oss.str();
}

}  // namespace muon::monitoring
