#include "muon/preprocess/hit_calibrator.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "muon/conditions/tabular_csv.hh"

namespace muon::preprocess {
namespace {

constexpr std::uint32_t PackKey(std::uint8_t adm, std::uint8_t chip, std::uint8_t ch) noexcept {
  return (static_cast<std::uint32_t>(adm) << 16U) |
         (static_cast<std::uint32_t>(chip) << 8U) |
         static_cast<std::uint32_t>(ch);
}

constexpr std::uint32_t PackStripKey(std::int8_t layer, char axis, std::int16_t strip) noexcept {
  const std::uint32_t l = static_cast<std::uint8_t>(layer);
  const std::uint32_t a = (axis == 'Y' || axis == 'y') ? 1U : 0U;
  const std::uint32_t s = static_cast<std::uint16_t>(strip);
  return (l << 24U) | (a << 16U) | s;
}

struct PedestalEntry {
  double mean{16384.0};
  double sigma{32.0};
  bool masked{false};
};

using PedestalTable = std::unordered_map<std::uint32_t, PedestalEntry>;

std::string NormalizeLower(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) {
    if (!std::isspace(c)) {
      out.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  return out;
}

bool IsMaskedChannelQuality(std::string_view q_raw) {
  const std::string q = NormalizeLower(q_raw);
  return !q.empty() && q != "good" && q != "ok";
}

bool ParsePedestalBlob(const muon::conditions::BlobRecord& blob,
                       PedestalTable& out,
                       std::string& error_out) {
  out.clear();
  muon::conditions::TabularCsvDocument doc{};
  // Empty expected_headers accepts any header-containing canonical pedestal CSV and looks up by name.
  if (!muon::conditions::DecodeCanonicalCsvPayload(
          blob.bytes, blob.payload_format, {}, doc, error_out)) {
    return false;
  }

  int idx_adm = -1;
  int idx_chip = -1;
  int idx_ch = -1;
  int idx_mean = -1;
  int idx_sigma = -1;
  int idx_quality = -1;
  int idx_masked = -1;
  for (std::size_t i = 0; i < doc.headers.size(); ++i) {
    const std::string h = NormalizeLower(doc.headers[i]);
    if (h == "adm") idx_adm = static_cast<int>(i);
    else if (h == "chip") idx_chip = static_cast<int>(i);
    else if (h == "ch") idx_ch = static_cast<int>(i);
    else if (h == "fit_mean" || h == "mean") idx_mean = static_cast<int>(i);
    else if (h == "fit_sigma" || h == "sigma") idx_sigma = static_cast<int>(i);
    else if (h == "quality" || h == "quality_flag") idx_quality = static_cast<int>(i);
    else if (h == "masked" || h == "mask") idx_masked = static_cast<int>(i);
  }
  if (idx_adm < 0 || idx_chip < 0 || idx_ch < 0 || idx_mean < 0 || idx_sigma < 0) {
    error_out = "pedestal CSV missing required columns (adm,chip,ch,fit_mean,fit_sigma)";
    return false;
  }

  for (const auto& row : doc.rows) {
    std::int64_t adm = 0;
    std::int64_t chip = 0;
    std::int64_t ch = 0;
    double mean = 0.0;
    double sigma = 0.0;
    if (!muon::conditions::ParseInt64Classic(row[static_cast<std::size_t>(idx_adm)], adm) ||
        !muon::conditions::ParseInt64Classic(row[static_cast<std::size_t>(idx_chip)], chip) ||
        !muon::conditions::ParseInt64Classic(row[static_cast<std::size_t>(idx_ch)], ch) ||
        !muon::conditions::ParseDoubleClassic(row[static_cast<std::size_t>(idx_mean)], mean) ||
        !muon::conditions::ParseDoubleClassic(row[static_cast<std::size_t>(idx_sigma)], sigma)) {
      continue;
    }
    if (adm < 0 || adm > 255 || chip < 0 || chip > 255 || ch < 0 || ch > 255) {
      continue;
    }
    bool masked = (!std::isfinite(mean) || !std::isfinite(sigma) || sigma <= 0.0);
    if (idx_quality >= 0 && static_cast<std::size_t>(idx_quality) < row.size() &&
        IsMaskedChannelQuality(row[static_cast<std::size_t>(idx_quality)])) {
      masked = true;
    }
    if (idx_masked >= 0 && static_cast<std::size_t>(idx_masked) < row.size()) {
      const std::string m_str = NormalizeLower(row[static_cast<std::size_t>(idx_masked)]);
      if (m_str == "1" || m_str == "true" || m_str == "yes") {
        masked = true;
      }
    }
    out[PackKey(static_cast<std::uint8_t>(adm),
                static_cast<std::uint8_t>(chip),
                static_cast<std::uint8_t>(ch))] =
        PedestalEntry{mean, std::max(1.0, sigma), masked};
  }
  return true;
}

bool ParseGasGainBlob(const muon::conditions::BlobRecord& blob,
                      GasGainEnvSnapshot& out,
                      std::string& error_out) {
  try {
    const auto j = nlohmann::json::parse(blob.bytes.begin(), blob.bytes.end());
    out.box_temperature_c = j.value("box_temperature_c", 25.0);
    out.box_humidity_rh = j.value("box_humidity_rh", 40.0);
    out.box_pressure_gauge_kpa = j.value("box_pressure_gauge_kpa", 0.0);
    out.ambient_baro_kpa = j.value("ambient_baro_kpa", 101.325);
    out.drift_voltage_v = j.value("drift_voltage_v", 980.0);
    if (j.contains("mesh_voltages_v") && j["mesh_voltages_v"].is_array() &&
        !j["mesh_voltages_v"].empty()) {
      double sum = 0.0;
      for (const auto& v : j["mesh_voltages_v"]) {
        sum += v.get<double>();
      }
      out.mean_mesh_voltage_v = sum / static_cast<double>(j["mesh_voltages_v"].size());
    }
    if (j.contains("gain_scale_factor")) {
      out.gain_scale_factor = std::max(0.05, j.at("gain_scale_factor").get<double>());
    } else {
      out.gain_scale_factor = ComputeTownsendGainScaleFactor(out.box_temperature_c,
                                                             out.box_pressure_gauge_kpa,
                                                             out.ambient_baro_kpa,
                                                             out.mean_mesh_voltage_v);
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("failed parsing GasGainEnv blob: ") + ex.what();
    return false;
  }
}

}  // namespace

double ComputeTownsendGainScaleFactor(double box_temperature_c,
                                      double box_pressure_gauge_kpa,
                                      double ambient_baro_kpa,
                                      double mean_mesh_voltage_v,
                                      double ref_temperature_c,
                                      double ref_abs_pressure_kpa,
                                      double ref_mesh_voltage_v) noexcept {
  // Effective Micromegas Townsend gain scaling:
  //   ln(G / G_ref) = alpha_v * (V - V_ref) - alpha_rho * (rho / rho_ref - 1)
  // with gas density ratio rho / rho_ref = (P_abs / P_ref) * (T_ref_K / T_K).
  // Typical Ar/CO2 (93/7) Micromegas coefficients:
  //   alpha_v ~= 0.022 V^-1 (~doubling every ~31.5 V), alpha_rho ~= 6.5.
  constexpr double kAlphaVoltagePerV = 0.022;
  constexpr double kAlphaDensity = 6.5;

  const double t_k = std::max(200.0, box_temperature_c + 273.15);
  const double t_ref_k = std::max(200.0, ref_temperature_c + 273.15);
  const double p_abs_kpa = std::max(50.0, ambient_baro_kpa + box_pressure_gauge_kpa);
  const double p_ref_kpa = std::max(50.0, ref_abs_pressure_kpa);

  const double rho_ratio = (p_abs_kpa / p_ref_kpa) * (t_ref_k / t_k);
  const double ln_gain =
      kAlphaVoltagePerV * (mean_mesh_voltage_v - ref_mesh_voltage_v) -
      kAlphaDensity * (rho_ratio - 1.0);
  const double clamped_ln = std::clamp(ln_gain, -2.5, 2.5);
  return std::exp(clamped_ln);
}

struct HitCalibrator::Impl {
  HitCalibratorOptions opts;
  const muon::conditions::IConditionsStore* store{nullptr};
  std::optional<muon::conditions::ChannelMap> cmap;

  std::unordered_map<std::string, PedestalTable> pedestal_cache;
  std::unordered_map<std::string, GasGainEnvSnapshot> gas_gain_cache;

  std::uint64_t frames_calibrated{0};
  std::uint64_t frames_without_pedestal_iov{0};
  std::uint64_t raw_hits_seen{0};
  std::uint64_t calibrated_hits_selected{0};

  Impl(HitCalibratorOptions o,
       const muon::conditions::IConditionsStore* s,
       std::optional<muon::conditions::ChannelMap> cm)
      : opts(std::move(o)), store(s), cmap(std::move(cm)) {}

  const PedestalTable* LoadOrGetPedestal(const std::string& sha256, std::string& error_out) {
    const auto it = pedestal_cache.find(sha256);
    if (it != pedestal_cache.end()) {
      return &it->second;
    }
    if (store == nullptr || !store->IsOpen()) {
      return nullptr;
    }
    muon::conditions::BlobRecord blob{};
    if (!store->GetBlob(sha256, blob, error_out)) {
      return nullptr;
    }
    PedestalTable parsed{};
    if (!ParsePedestalBlob(blob, parsed, error_out)) {
      return nullptr;
    }
    if (pedestal_cache.size() >= 16U) {
      pedestal_cache.clear();
    }
    auto [ins_it, _] = pedestal_cache.emplace(sha256, std::move(parsed));
    return &ins_it->second;
  }

  const GasGainEnvSnapshot* LoadOrGetGasGain(const std::string& sha256, std::string& error_out) {
    const auto it = gas_gain_cache.find(sha256);
    if (it != gas_gain_cache.end()) {
      return &it->second;
    }
    if (store == nullptr || !store->IsOpen()) {
      return nullptr;
    }
    muon::conditions::BlobRecord blob{};
    if (!store->GetBlob(sha256, blob, error_out)) {
      return nullptr;
    }
    GasGainEnvSnapshot parsed{};
    if (!ParseGasGainBlob(blob, parsed, error_out)) {
      return nullptr;
    }
    if (gas_gain_cache.size() >= 32U) {
      gas_gain_cache.clear();
    }
    auto [ins_it, _] = gas_gain_cache.emplace(sha256, parsed);
    return &ins_it->second;
  }
};

HitCalibrator::HitCalibrator(HitCalibratorOptions options,
                             const muon::conditions::IConditionsStore* store,
                             std::optional<muon::conditions::ChannelMap> channel_map)
    : impl_(std::make_unique<Impl>(std::move(options), store, std::move(channel_map))) {}

HitCalibrator::~HitCalibrator() = default;

bool HitCalibrator::CalibrateFrame(const DecodedBoardFrame& frame,
                                   std::int64_t event_time_utc_ns,
                                   CalibratedBoardFrame& out,
                                   std::string& error_out) {
  error_out.clear();
  out = CalibratedBoardFrame{};
  out.run_id = frame.run_id;
  out.source_index = frame.source_index;
  out.event_key = frame.event_key;
  out.unwrapped_device_ticks = frame.unwrapped_device_ticks;
  out.event_time_utc_ns = event_time_utc_ns;
  out.conditions_mode = impl_->opts.thresholds.conditions_mode;
  out.gain_scale_factor = 1.0;

  // Baseline calibration frames (0x0F) bypass cosmic hit selection.
  if (!frame.crc_ok || frame.trigger_mode == 0x0FU) {
    ++impl_->frames_calibrated;
    return true;
  }

  const auto iov_mode =
      (impl_->opts.thresholds.conditions_mode == ConditionsMode::kOnlineCausal)
          ? muon::conditions::IovResolutionMode::kOnlineCausal
          : muon::conditions::IovResolutionMode::kReconciledHighestRevision;

  const PedestalTable* ped_before = nullptr;
  const PedestalTable* ped_after = nullptr;
  double interp_alpha = 0.0;

  if (impl_->store != nullptr && impl_->store->IsOpen()) {
    if (impl_->opts.thresholds.conditions_mode == ConditionsMode::kOfflineBracketed) {
      std::optional<muon::conditions::IovRecord> iov_b;
      std::optional<muon::conditions::IovRecord> iov_a;
      if (!impl_->store->ResolveBracketedIovsAt(impl_->opts.pedestal_subsystem,
                                                impl_->opts.pedestal_tag,
                                                event_time_utc_ns,
                                                iov_b,
                                                iov_a,
                                                error_out,
                                                iov_mode)) {
        return false;
      }
      if (iov_b.has_value()) {
        out.pedestal_before_sha256 = iov_b->blob_sha256;
        ped_before = impl_->LoadOrGetPedestal(iov_b->blob_sha256, error_out);
        if (ped_before == nullptr && !error_out.empty()) {
          return false;
        }
      }
      if (iov_a.has_value()) {
        out.pedestal_after_sha256 = iov_a->blob_sha256;
        ped_after = impl_->LoadOrGetPedestal(iov_a->blob_sha256, error_out);
        if (ped_after == nullptr && !error_out.empty()) {
          return false;
        }
      }
      if (iov_b.has_value() && iov_a.has_value() && iov_a->valid_from_ns > iov_b->valid_from_ns) {
        const double num = static_cast<double>(event_time_utc_ns - iov_b->valid_from_ns);
        const double den = static_cast<double>(iov_a->valid_from_ns - iov_b->valid_from_ns);
        interp_alpha = std::clamp(num / den, 0.0, 1.0);
      }
    } else {
      std::optional<muon::conditions::IovRecord> iov_b;
      if (!impl_->store->ResolveIovAt(impl_->opts.pedestal_subsystem,
                                      impl_->opts.pedestal_tag,
                                      event_time_utc_ns,
                                      iov_b,
                                      error_out,
                                      iov_mode)) {
        return false;
      }
      if (iov_b.has_value()) {
        out.pedestal_before_sha256 = iov_b->blob_sha256;
        ped_before = impl_->LoadOrGetPedestal(iov_b->blob_sha256, error_out);
        if (ped_before == nullptr && !error_out.empty()) {
          return false;
        }
      }
    }

    if (impl_->opts.thresholds.apply_gas_gain_correction) {
      std::optional<muon::conditions::IovRecord> gain_iov;
      if (!impl_->store->ResolveIovAt(impl_->opts.gas_gain_subsystem,
                                      impl_->opts.gas_gain_tag,
                                      event_time_utc_ns,
                                      gain_iov,
                                      error_out,
                                      iov_mode)) {
        return false;
      }
      if (gain_iov.has_value()) {
        out.gas_gain_sha256 = gain_iov->blob_sha256;
        const GasGainEnvSnapshot* gs = impl_->LoadOrGetGasGain(gain_iov->blob_sha256, error_out);
        if (gs == nullptr && !error_out.empty()) {
          return false;
        }
        if (gs != nullptr) {
          out.gain_scale_factor = std::max(0.05, gs->gain_scale_factor);
        }
      }
    }
  }

  if (ped_before == nullptr && ped_after == nullptr) {
    // No PedestalCalibration(t) resolved: hits fall back to static defaults. Count it so
    // integrations can detect a disconnected conditions pipeline instead of passing silently.
    out.pedestal_fallback = true;
    ++impl_->frames_without_pedestal_iov;
  }

  std::vector<CalibratedHit> candidates;
  std::unordered_set<std::uint32_t> seed_strip_keys;
  std::unordered_set<std::uint32_t> seed_chan_keys;

  for (const auto& chip : frame.chips) {
    for (const auto& hit : chip.hits) {
      if (hit.channel_id < kFx3MinChannelId || hit.channel_id > kFx3MaxChannelId) {
        continue;
      }
      ++out.raw_hit_count;
      ++impl_->raw_hits_seen;

      const std::uint8_t ch0 = static_cast<std::uint8_t>(hit.channel_id - 1U);
      std::int8_t layer = static_cast<std::int8_t>(frame.source_index);
      char axis = (chip.chip_id < 3U) ? 'X' : 'Y';
      std::int16_t strip = static_cast<std::int16_t>((chip.chip_id % 3U) * 128U + ch0);

      if (impl_->cmap.has_value()) {
        const auto* mapped = impl_->cmap->Lookup(frame.source_index, chip.chip_id, ch0);
        if (mapped == nullptr || !mapped->connected) {
          continue;
        }
        layer = mapped->layer;
        axis = mapped->axis;
        strip = mapped->strip;
      }

      double mean = impl_->opts.default_pedestal_mean_adc;
      double sigma = impl_->opts.default_pedestal_sigma_adc;
      bool ch_masked = false;
      const std::uint32_t key = PackKey(frame.source_index, chip.chip_id, ch0);

      if (ped_before != nullptr) {
        const auto it0 = ped_before->find(key);
        if (it0 != ped_before->end()) {
          mean = it0->second.mean;
          sigma = it0->second.sigma;
          ch_masked = it0->second.masked;
        }
        if (ped_after != nullptr && interp_alpha > 0.0) {
          const auto it1 = ped_after->find(key);
          if (it1 != ped_after->end()) {
            ch_masked = ch_masked || it1->second.masked;
            mean = (1.0 - interp_alpha) * mean + interp_alpha * it1->second.mean;
            sigma = (1.0 - interp_alpha) * sigma + interp_alpha * it1->second.sigma;
          }
        }
      } else if (ped_after != nullptr) {
        const auto it1 = ped_after->find(key);
        if (it1 != ped_after->end()) {
          mean = it1->second.mean;
          sigma = it1->second.sigma;
          ch_masked = it1->second.masked;
        }
      }
      if (ch_masked) {
        continue;
      }
      sigma = std::max(1.0, sigma);

      double raw_delta = 0.0;
      switch (impl_->opts.thresholds.polarity) {
        case SignalPolarity::kSymmetricMagnitude:
          raw_delta = std::fabs(static_cast<double>(hit.adc_signed) - mean);
          break;
        case SignalPolarity::kPositiveGoing:
          raw_delta = static_cast<double>(hit.adc_signed) - mean;
          break;
        case SignalPolarity::kNegativeGoing:
          raw_delta = mean - static_cast<double>(hit.adc_signed);
          break;
      }

      const double sn = raw_delta / sigma;
      const double cal_q = raw_delta / out.gain_scale_factor;
      if (sn < impl_->opts.thresholds.neighbor_sn_sigma) {
        continue;
      }

      CalibratedHit ch_hit{};
      ch_hit.adm = frame.source_index;
      ch_hit.chip = chip.chip_id;
      ch_hit.ch = ch0;
      ch_hit.layer = layer;
      ch_hit.axis = axis;
      ch_hit.strip = strip;
      ch_hit.adc_signed = hit.adc_signed;
      ch_hit.pedestal_mean_adc = mean;
      ch_hit.pedestal_sigma_adc = sigma;
      ch_hit.raw_delta_adc = raw_delta;
      ch_hit.gain_scale_factor = out.gain_scale_factor;
      ch_hit.calibrated_charge_adc = cal_q;
      ch_hit.signal_to_noise = sn;
      ch_hit.is_seed = (sn >= impl_->opts.thresholds.seed_sn_sigma &&
                        cal_q >= impl_->opts.thresholds.min_seed_charge_adc);

      if (ch_hit.is_seed) {
        if (ch_hit.layer >= 0 && ch_hit.strip >= 0) {
          seed_strip_keys.insert(PackStripKey(ch_hit.layer, ch_hit.axis, ch_hit.strip));
        }
        seed_chan_keys.insert(key);
      }
      candidates.push_back(ch_hit);
    }
  }

  // Second pass: retain all seeds plus immediate neighbor strips (|strip - strip_seed| == 1)
  // passing neighbor_sn_sigma!
  for (const auto& cand : candidates) {
    bool keep = cand.is_seed;
    if (!keep && cand.layer >= 0 && cand.strip >= 0) {
      if (cand.strip > 0 &&
          seed_strip_keys.count(PackStripKey(
              cand.layer, cand.axis, static_cast<std::int16_t>(cand.strip - 1))) > 0U) {
        keep = true;
      }
      if (!keep &&
          seed_strip_keys.count(PackStripKey(
              cand.layer, cand.axis, static_cast<std::int16_t>(cand.strip + 1))) > 0U) {
        keep = true;
      }
    } else if (!keep) {
      if (cand.ch > 0U &&
          seed_chan_keys.count(PackKey(
              cand.adm, cand.chip, static_cast<std::uint8_t>(cand.ch - 1U))) > 0U) {
        keep = true;
      }
      if (!keep && cand.ch + 1U < 128U &&
          seed_chan_keys.count(PackKey(
              cand.adm, cand.chip, static_cast<std::uint8_t>(cand.ch + 1U))) > 0U) {
        keep = true;
      }
    }
    if (keep) {
      out.selected_hits.push_back(cand);
      ++impl_->calibrated_hits_selected;
    }
  }

  ++impl_->frames_calibrated;
  return true;
}

std::uint64_t HitCalibrator::frames_calibrated() const noexcept {
  return impl_->frames_calibrated;
}

std::uint64_t HitCalibrator::raw_hits_seen() const noexcept { return impl_->raw_hits_seen; }

std::uint64_t HitCalibrator::frames_without_pedestal_iov() const noexcept {
  return impl_->frames_without_pedestal_iov;
}

std::uint64_t HitCalibrator::calibrated_hits_selected() const noexcept {
  return impl_->calibrated_hits_selected;
}

CalibratingFrameSink::CalibratingFrameSink(HitCalibrator& calibrator,
                                           std::int64_t run_start_utc_ns,
                                           Callback on_calibrated,
                                           IDecodedFrameSink* passthrough_raw_sink)
    : calibrator_(calibrator),
      run_start_utc_ns_(run_start_utc_ns),
      on_calibrated_(std::move(on_calibrated)),
      passthrough_raw_sink_(passthrough_raw_sink) {}

void CalibratingFrameSink::OnDecodedFrame(const DecodedBoardFrame& frame) {
  if (passthrough_raw_sink_ != nullptr) {
    passthrough_raw_sink_->OnDecodedFrame(frame);
  }
  if (frame.crc_ok && !has_tick_anchor_) {
    first_unwrapped_ticks_ = frame.unwrapped_device_ticks;
    has_tick_anchor_ = true;
  }
  const std::uint64_t rel_ticks =
      (has_tick_anchor_ && frame.unwrapped_device_ticks >= first_unwrapped_ticks_)
          ? (frame.unwrapped_device_ticks - first_unwrapped_ticks_)
          : frame.unwrapped_device_ticks;
  const std::int64_t event_utc_ns =
      run_start_utc_ns_ + static_cast<std::int64_t>(rel_ticks * kFx3TickPeriodNs);
  CalibratedBoardFrame cal{};
  std::string err;
  if (!calibrator_.CalibrateFrame(frame, event_utc_ns, cal, err)) {
    ++error_count_;
    last_error_ = std::move(err);
    return;
  }
  if (on_calibrated_) {
    on_calibrated_(cal);
  }
}

}  // namespace muon::preprocess
