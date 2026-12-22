#include "muon/calibration/baseline_extractor.hh"

#include <zstd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <muon/wire/fx3/protocol.hh>
#include <nlohmann/json.hpp>

#include "calib_v3_helpers.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/sha256.hh"

namespace muon::calibration {
namespace {

using ChannelKey = std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>;

const std::vector<std::string>& CanonicalPedestalCsvHeaders() {
  static const std::vector<std::string> kHeaders = {
      "adm",      "chip",       "ch",        "n_samples",   "underflows",
      "fit_mean", "fit_sigma",  "fit_chi2_ndf", "median",   "mad_sigma",
      "quality",  "open_bond",  "unconn_noise"};
  return kHeaders;
}

std::string FormatDoubleC(double v, int prec = 6) {
  std::ostringstream oss;
  oss.imbue(std::locale::classic());
  oss << std::fixed << std::setprecision(prec) << v;
  return oss.str();
}

bool ParseInt64C(std::string_view sv, std::int64_t& out) noexcept {
  std::string s(sv);
  char* endp = nullptr;
  const long long v = std::strtoll(s.c_str(), &endp, 10);
  if (endp == s.c_str()) return false;
  while (*endp != '\0' && std::isspace(static_cast<unsigned char>(*endp))) ++endp;
  if (*endp != '\0') return false;
  out = static_cast<std::int64_t>(v);
  return true;
}

bool ParseDoubleC(std::string_view sv, double& out) noexcept {
  std::string s(sv);
  char* endp = nullptr;
  const double v = std::strtod(s.c_str(), &endp);
  if (endp == s.c_str()) return false;
  while (*endp != '\0' && std::isspace(static_cast<unsigned char>(*endp))) ++endp;
  if (*endp != '\0') return false;
  out = v;
  return std::isfinite(v);
}

bool CompressZstdStr(std::string_view src, std::string& dst, std::string& error_out) {
  const std::size_t bound = ZSTD_compressBound(src.size());
  dst.resize(bound);
  const std::size_t rc = ZSTD_compress(dst.data(), bound, src.data(), src.size(), 3);
  if (ZSTD_isError(rc)) {
    error_out = std::string("Zstd compress failed: ") + ZSTD_getErrorName(rc);
    return false;
  }
  dst.resize(rc);
  return true;
}

bool DecompressZstdStr(std::string_view src, std::string& dst, std::string& error_out) {
  const unsigned long long rsz = ZSTD_getFrameContentSize(src.data(), src.size());
  if (rsz == ZSTD_CONTENTSIZE_ERROR || rsz == ZSTD_CONTENTSIZE_UNKNOWN ||
      rsz > 64ULL * 1024ULL * 1024ULL) {
    error_out = "Zstd invalid frame content size";
    return false;
  }
  dst.resize(static_cast<std::size_t>(rsz));
  if (rsz == 0ULL) return true;
  const std::size_t rc = ZSTD_decompress(dst.data(), dst.size(), src.data(), src.size());
  if (ZSTD_isError(rc) || rc != dst.size()) {
    error_out = std::string("Zstd decompress failed: ") + ZSTD_getErrorName(rc);
    return false;
  }
  return true;
}

bool IsValidSha256Hex(std::string_view s) noexcept {
  if (s.size() != 64U) return false;
  for (char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

std::string ReadBootId() {
  std::ifstream in("/proc/sys/kernel/random/boot_id");
  std::string id;
  if (in && std::getline(in, id)) {
    while (!id.empty() && (id.back() == '\r' || id.back() == '\n' || id.back() == ' ')) {
      id.pop_back();
    }
    if (!id.empty()) return id;
  }
  return "local-boot";
}

std::string MakeDefaultSnapshotId(std::string_view prefix, std::uint64_t utc_ns) {
  const std::time_t sec = static_cast<std::time_t>(utc_ns / 1000000000ULL);
  std::tm utc_tm{};
  ::gmtime_r(&sec, &utc_tm);
  std::ostringstream oss;
  oss << prefix << "-" << std::put_time(&utc_tm, "%Y%m%dT%H%M%SZ");
  return oss.str();
}

nlohmann::json HostTimestampToJson(const muon::edm::HostTimestamp& ts) {
  return nlohmann::json{
      {"utc_ns", ts.utc_ns},
      {"mono_ns", ts.mono_ns},
      {"boot_id", ts.boot_id.empty() ? std::string("local-boot") : ts.boot_id},
      {"uncertainty_ns", ts.uncertainty_ns},
      {"sync_state", muon::edm::ToString(ts.sync_state)},
  };
}

bool ParseHostTimestampJson(const nlohmann::json& j,
                            muon::edm::HostTimestamp& out,
                            std::string& error_out) {
  try {
    out.utc_ns = j.at("utc_ns").get<std::uint64_t>();
    out.mono_ns = j.at("mono_ns").get<std::uint64_t>();
    out.boot_id = j.at("boot_id").get<std::string>();
    out.uncertainty_ns = j.at("uncertainty_ns").get<std::uint32_t>();
    const std::string ss = j.at("sync_state").get<std::string>();
    if (!muon::edm::ParseSyncState(ss, out.sync_state)) {
      error_out = "invalid sync_state in created_at: " + ss;
      return false;
    }
  } catch (const std::exception& ex) {
    error_out = std::string("failed to parse created_at timestamp: ") + ex.what();
    return false;
  }
  return true;
}

nlohmann::json PedestalMetaToJson(const PedestalCalibrationMeta& meta) {
  nlohmann::json j{
      {"schema_version", meta.schema_version},
      {"snapshot_id", meta.snapshot_id},
      {"device_id", meta.device_id},
      {"source_baseline_run_id", meta.source_baseline_run_id},
      {"created_at", HostTimestampToJson(meta.created_at)},
      {"hv_state", ToString(meta.hv_state)},
      {"regime", ToString(meta.regime)},
      {"estimator", ToString(meta.estimator)},
      {"frames_per_adm_min", meta.frames_per_adm_min},
      {"channel_count", meta.channel_count},
      {"good_count", meta.good_count},
      {"unconnected_count", meta.unconnected_count},
      {"masked_candidate_count", meta.masked_candidate_count},
      {"possible_open_bond_count", meta.possible_open_bond_count},
      {"unexpected_unconnected_noise_count", meta.unexpected_unconnected_noise_count},
      {"median_noise_sigma_adc", meta.median_noise_sigma_adc},
      {"payload_format", meta.payload_format},
      {"payload_sha256", meta.payload_sha256},
  };
  if (!meta.campaign_id.empty()) j["campaign_id"] = meta.campaign_id;
  if (IsValidSha256Hex(meta.channel_map_sha256)) j["channel_map_sha256"] = meta.channel_map_sha256;
  return j;
}

std::string SerializePedestalChannelsToCsv(const std::vector<ChannelPedestalResult>& channels) {
  std::ostringstream oss;
  const auto& hdrs = CanonicalPedestalCsvHeaders();
  for (std::size_t i = 0; i < hdrs.size(); ++i) {
    if (i > 0U) oss << ',';
    oss << hdrs[i];
  }
  oss << '\n';
  for (const auto& ch : channels) {
    oss << static_cast<unsigned>(ch.adm) << ',' << static_cast<unsigned>(ch.chip) << ','
        << static_cast<unsigned>(ch.ch) << ',' << ch.n_samples << ',' << ch.underflow_count
        << ',' << FormatDoubleC(ch.fit_mean, 6) << ',' << FormatDoubleC(ch.fit_sigma, 6) << ','
        << FormatDoubleC(ch.fit_chi2_ndf, 6) << ',' << FormatDoubleC(ch.median, 6) << ','
        << FormatDoubleC(ch.mad_sigma, 6) << ',' << ToString(ch.quality_flag) << ','
        << (ch.possible_open_bond ? '1' : '0') << ','
        << (ch.unexpected_unconnected_noise ? '1' : '0') << '\n';
  }
  return oss.str();
}

bool IsPhysicalInV3Map(const muon::conditions::v3::PlanarChannelMap& cmap,
                       std::uint8_t adm,
                       std::uint8_t chip,
                       std::uint8_t ch) noexcept {
  if (adm >= cmap.adm_count || ch >= cmap.channels_per_chip) return false;
  const std::uint32_t chips = cmap.ChipsOnAdm(adm);
  return chip < chips;
}

class BaselineSampleCollector final : public muon::preprocess::IDecodedFrameSink {
 public:
  explicit BaselineSampleCollector(bool require_baseline_mode)
      : require_baseline_mode_(require_baseline_mode) {}

  void OnDecodedFrame(const muon::preprocess::DecodedBoardFrame& frame) override {
    if (!frame.crc_ok) return;
    ++total_valid_frames_;
    if (frame.trigger_mode == muon::wire::fx3::kUsbModeBaseline) {
      ++baseline_mode_frames_;
    } else if (require_baseline_mode_) {
      ++rejected_non_baseline_frames_;
      return;
    }
    if (frame.source_index >= muon::preprocess::kMaxPreprocessAdms) return;

    ++adm_frame_counts_[frame.source_index];

    for (const auto& chip : frame.chips) {
      if (chip.chip_error_flags != muon::preprocess::kValidOk) continue;
      for (const auto& hit : chip.hits) {
        if (hit.channel_id < muon::preprocess::kFx3MinChannelId ||
            hit.channel_id > muon::preprocess::kFx3MaxChannelId) {
          continue;
        }
        const std::uint8_t ch0 = static_cast<std::uint8_t>(hit.channel_id - 1U);
        const ChannelKey key{frame.source_index, chip.chip_id, ch0};
        auto& vec = samples_[key];
        if (vec.size() < kMaxSamplesPerChannel) {
          vec.push_back(hit.adc_signed);
        }
      }
    }
  }

  [[nodiscard]] const std::map<ChannelKey, std::vector<std::int32_t>>& samples() const noexcept {
    return samples_;
  }
  [[nodiscard]] const std::array<std::uint32_t, muon::preprocess::kMaxPreprocessAdms>&
  adm_frame_counts() const noexcept {
    return adm_frame_counts_;
  }
  [[nodiscard]] std::uint64_t total_valid_frames() const noexcept { return total_valid_frames_; }
  [[nodiscard]] std::uint64_t baseline_mode_frames() const noexcept {
    return baseline_mode_frames_;
  }
  [[nodiscard]] std::uint64_t rejected_non_baseline_frames() const noexcept {
    return rejected_non_baseline_frames_;
  }

 private:
  static constexpr std::size_t kMaxSamplesPerChannel = 16384U;
  bool require_baseline_mode_{true};
  std::uint64_t total_valid_frames_{0};
  std::uint64_t baseline_mode_frames_{0};
  std::uint64_t rejected_non_baseline_frames_{0};
  std::map<ChannelKey, std::vector<std::int32_t>> samples_{};
  std::array<std::uint32_t, muon::preprocess::kMaxPreprocessAdms> adm_frame_counts_{};
};

std::string MapPedestalQualityToV3Status(const ChannelPedestalResult& r) {
  switch (r.quality_flag) {
    case ChannelQualityFlag::kGood:
      return r.possible_open_bond ? "open_bond" : "ok";
    case ChannelQualityFlag::kUnconnected:
      return "unconnected";
    case ChannelQualityFlag::kDeadStuck:
      return "dead";
    case ChannelQualityFlag::kNoisyEmi:
    case ChannelQualityFlag::kNonGaussian:
    case ChannelQualityFlag::kPedestalOutOfRange:
    case ChannelQualityFlag::kUnderflowExcess:
      return "noisy";
  }
  return "masked";
}

}  // namespace

const char* ToString(HvState state) noexcept {
  switch (state) {
    case HvState::kOnNominal:
      return "on_nominal";
    case HvState::kOnReduced:
      return "on_reduced";
    case HvState::kOff:
      return "off";
    case HvState::kUnknown:
      return "unknown";
  }
  return "unknown";
}

bool ParseHvState(std::string_view text, HvState& out) noexcept {
  if (text == "on_nominal") {
    out = HvState::kOnNominal;
    return true;
  }
  if (text == "on_reduced") {
    out = HvState::kOnReduced;
    return true;
  }
  if (text == "off") {
    out = HvState::kOff;
    return true;
  }
  if (text == "unknown") {
    out = HvState::kUnknown;
    return true;
  }
  return false;
}

const char* ToString(OperatingRegime regime) noexcept {
  switch (regime) {
    case OperatingRegime::kQuiet:
      return "QUIET";
    case OperatingRegime::kExcavating:
      return "EXCAVATING";
  }
  return "QUIET";
}

bool ParseOperatingRegime(std::string_view text, OperatingRegime& out) noexcept {
  if (text == "QUIET") {
    out = OperatingRegime::kQuiet;
    return true;
  }
  if (text == "EXCAVATING") {
    out = OperatingRegime::kExcavating;
    return true;
  }
  return false;
}

muon::edm::HostTimestamp CaptureHostTimestamp() {
  muon::edm::HostTimestamp ts{};
  ts.utc_ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  ts.mono_ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  ts.boot_id = ReadBootId();
  ts.uncertainty_ns = 5000000U;
  ts.sync_state = muon::edm::SyncState::kUnsynced;
  return ts;
}

BaselineExtractor::BaselineExtractor(BaselineExtractorConfig config)
    : config_(std::move(config)) {}

BaselineExtractionResult BaselineExtractor::Extract(
    muon::preprocess::IRawChunkSource& source,
    const muon::conditions::v3::PlanarChannelMap* channel_map,
    bool manage_source_lifecycle,
    std::string_view channel_map_sha256) const {
  BaselineExtractionResult result{};

  BaselineSampleCollector collector(config_.require_baseline_trigger_mode);
  muon::preprocess::PreprocessRunner runner(config_.preprocess_config);
  result.preprocess_summary = runner.Run(source, &collector, manage_source_lifecycle);

  if (result.preprocess_summary.had_source_error) {
    result.error = result.preprocess_summary.last_error.empty()
                       ? "source error while reading baseline stream"
                       : result.preprocess_summary.last_error;
    return result;
  }

  // Stage-2 Gate 1: Require 0x0F forced-trigger baseline mode frames when configured.
  if (config_.require_baseline_trigger_mode && collector.baseline_mode_frames() == 0U) {
    result.error = "Stage-2 gate failed: no 0x0F forced-trigger baseline frames observed (saw " +
                   std::to_string(collector.rejected_non_baseline_frames()) +
                   " non-baseline frames)";
    return result;
  }

  struct WorkItem {
    std::uint8_t adm{0};
    std::uint8_t chip{0};
    std::uint8_t ch{0};
    const std::vector<std::int32_t>* samples{nullptr};
  };

  std::map<ChannelKey, const std::vector<std::int32_t>*> key_to_samples;
  for (const auto& kv : collector.samples()) {
    key_to_samples.emplace(kv.first, &kv.second);
  }
  if (channel_map != nullptr) {
    for (const auto& entry : channel_map->entries) {
      if (!IsPhysicalInV3Map(*channel_map, entry.adm, entry.chip, entry.ch)) {
        continue;
      }
      key_to_samples.emplace(ChannelKey{entry.adm, entry.chip, entry.ch}, nullptr);
    }
  }

  if (key_to_samples.empty()) {
    result.error = "no baseline channel samples collected from stream";
    return result;
  }

  std::vector<WorkItem> items;
  items.reserve(key_to_samples.size());
  for (const auto& kv : key_to_samples) {
    items.push_back(WorkItem{std::get<0>(kv.first), std::get<1>(kv.first), std::get<2>(kv.first),
                             kv.second});
  }

  const PedestalFitter fitter(config_.fitter);
  std::vector<ChannelPedestalResult> fitted(items.size());

  const std::size_t n_threads =
      std::min(std::max<std::size_t>(1U, config_.num_threads), items.size());
  auto fit_range = [&](std::size_t begin, std::size_t end) {
    for (std::size_t i = begin; i < end; ++i) {
      const auto& w = items[i];
      if (w.samples != nullptr && !w.samples->empty()) {
        fitted[i] = fitter.FitChannel(w.adm, w.chip, w.ch, *w.samples);
      } else {
        fitted[i] = fitter.FitChannel(w.adm, w.chip, w.ch, nullptr, 0U);
      }
    }
  };

  if (n_threads <= 1U) {
    fit_range(0U, items.size());
  } else {
    std::vector<std::thread> workers;
    workers.reserve(n_threads);
    const std::size_t chunk = (items.size() + n_threads - 1U) / n_threads;
    for (std::size_t t = 0; t < n_threads; ++t) {
      const std::size_t begin = t * chunk;
      if (begin >= items.size()) break;
      const std::size_t end = std::min(items.size(), begin + chunk);
      workers.emplace_back(fit_range, begin, end);
    }
    for (auto& th : workers) {
      th.join();
    }
  }

  std::uint32_t good_count = 0;
  std::uint32_t unconnected_count = 0;
  std::uint32_t masked_candidate_count = 0;
  std::uint32_t open_bond_count = 0;
  std::uint32_t unconn_noise_count = 0;
  std::size_t guo_lm_count = 0;
  std::size_t clipped_count = 0;
  std::vector<double> connected_sigmas;
  connected_sigmas.reserve(fitted.size());

  for (auto& ch_res : fitted) {
    if (ch_res.estimator_used == PedestalEstimator::kGuoLm3x3) {
      ++guo_lm_count;
    } else if (ch_res.estimator_used == PedestalEstimator::kClipped3SigmaCorrected) {
      ++clipped_count;
    }

    if (channel_map != nullptr) {
      const auto* mapping = channel_map->Lookup(ch_res.adm, ch_res.chip, ch_res.ch);
      if (mapping == nullptr || !mapping->connected) {
        ch_res.quality_flag = ChannelQualityFlag::kUnconnected;
        if (ch_res.fit_sigma > config_.unexpected_unconnected_noise_sigma_adc) {
          ch_res.unexpected_unconnected_noise = true;
          ++unconn_noise_count;
        }
        ++unconnected_count;
      } else {
        if (ch_res.fit_sigma > 0.0 && std::isfinite(ch_res.fit_sigma)) {
          connected_sigmas.push_back(ch_res.fit_sigma);
        }
        if (ch_res.quality_flag != ChannelQualityFlag::kDeadStuck && ch_res.fit_sigma > 0.0 &&
            ch_res.fit_sigma < config_.possible_open_bond_sigma_adc) {
          ch_res.possible_open_bond = true;
          ++open_bond_count;
        }
        if (ch_res.quality_flag == ChannelQualityFlag::kGood) {
          ++good_count;
        } else {
          ++masked_candidate_count;
        }
      }
    } else {
      if (ch_res.quality_flag != ChannelQualityFlag::kUnconnected &&
          ch_res.fit_sigma > 0.0 && std::isfinite(ch_res.fit_sigma)) {
        connected_sigmas.push_back(ch_res.fit_sigma);
      }
      if (ch_res.quality_flag == ChannelQualityFlag::kGood) {
        ++good_count;
      } else if (ch_res.quality_flag == ChannelQualityFlag::kUnconnected) {
        ++unconnected_count;
      } else {
        ++masked_candidate_count;
      }
    }
  }

  double median_sigma = 0.0;
  if (!connected_sigmas.empty()) {
    const std::size_t mid = connected_sigmas.size() / 2U;
    std::nth_element(connected_sigmas.begin(),
                     connected_sigmas.begin() + static_cast<std::ptrdiff_t>(mid),
                     connected_sigmas.end());
    median_sigma = connected_sigmas[mid];
  }

  // Stage-2 Gate 2: Non-extreme noise gate.
  if (config_.max_median_noise_sigma_adc > 0.0 &&
      median_sigma > config_.max_median_noise_sigma_adc) {
    result.error = "Stage-2 gate failed: extreme pedestal noise sigma_median=" +
                   FormatDoubleC(median_sigma, 1) + " > " +
                   FormatDoubleC(config_.max_median_noise_sigma_adc, 1) + " ADC";
    return result;
  }

  std::uint32_t min_frames_adm = std::numeric_limits<std::uint32_t>::max();
  bool any_adm = false;
  if (channel_map != nullptr && channel_map->adm_count > 0U) {
    const std::size_t n_counts = collector.adm_frame_counts().size();
    std::vector<bool> connected_adm(n_counts, false);
    for (const auto& entry : channel_map->entries) {
      if (entry.connected && entry.adm < n_counts) {
        connected_adm[entry.adm] = true;
      }
    }
    for (std::uint32_t a = 0; a < static_cast<std::uint32_t>(n_counts); ++a) {
      if (connected_adm[a]) {
        min_frames_adm = std::min(min_frames_adm, collector.adm_frame_counts()[a]);
        any_adm = true;
      }
    }
  }
  if (!any_adm) {
    for (std::uint32_t cnt : collector.adm_frame_counts()) {
      if (cnt > 0U) {
        min_frames_adm = std::min(min_frames_adm, cnt);
        any_adm = true;
      }
    }
  }
  if (!any_adm) {
    min_frames_adm = 0U;
  }

  // Stage-2 Gate 3: Minimum baseline frame count per connected ADM.
  if (config_.min_frames_per_adm > 0U && min_frames_adm < config_.min_frames_per_adm) {
    result.error = "Stage-2 gate failed: insufficient 0x0F baseline frames per ADM (" +
                   std::to_string(min_frames_adm) + " < " +
                   std::to_string(config_.min_frames_per_adm) + ")";
    return result;
  }

  const muon::edm::HostTimestamp now_ts = CaptureHostTimestamp();
  PedestalCalibrationMeta meta{};
  meta.schema_version = 1;
  meta.snapshot_id = config_.snapshot_id.empty()
                         ? MakeDefaultSnapshotId("ped", now_ts.utc_ns)
                         : config_.snapshot_id;
  meta.device_id = config_.device_id.empty() ? std::string("muon-daq") : config_.device_id;
  meta.campaign_id = config_.campaign_id;
  meta.source_baseline_run_id =
      !config_.source_baseline_run_id_override.empty()
          ? config_.source_baseline_run_id_override
          : (!result.preprocess_summary.run_id.empty() ? result.preprocess_summary.run_id
                                                       : std::string("baseline-run"));
  meta.channel_map_sha256 = std::string(channel_map_sha256);
  meta.created_at = now_ts;
  meta.hv_state = config_.hv_state;
  meta.regime = config_.regime;
  if (guo_lm_count > 0U) {
    meta.estimator = PedestalEstimator::kGuoLm3x3;
  } else if (clipped_count > 0U) {
    meta.estimator = PedestalEstimator::kClipped3SigmaCorrected;
  } else {
    meta.estimator = PedestalEstimator::kMedianMad;
  }
  meta.frames_per_adm_min = min_frames_adm;
  meta.channel_count = static_cast<std::uint32_t>(fitted.size());
  meta.good_count = good_count;
  meta.unconnected_count = unconnected_count;
  meta.masked_candidate_count = masked_candidate_count;
  meta.possible_open_bond_count = open_bond_count;
  meta.unexpected_unconnected_noise_count = unconn_noise_count;
  meta.median_noise_sigma_adc = median_sigma;

  const std::string csv_payload = SerializePedestalChannelsToCsv(fitted);
  meta.payload_format = "csv.v1";
  meta.payload_sha256 = muon::edm::ComputeSha256Hex(csv_payload);

  result.snapshot.meta = std::move(meta);
  result.snapshot.channels = std::move(fitted);
  result.ok = true;
  return result;
}

bool ToPlanarPedestalConditionDocument(
    const PedestalCalibrationSnapshot& snapshot,
    const std::vector<std::string>& source_files,
    const std::map<std::string, std::string>& upstream_conditions,
    std::string_view detector_model,
    std::string_view polarity,
    muon::conditions::v3::ConditionDocument& doc_out,
    std::string& error_out) {
  namespace v3 = muon::conditions::v3;
  v3::RegisterBuiltinConditionTypes();
  const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec(v3::PlanarPedestal::kTypeId);
  if (!codec) {
    error_out = "missing v3 codec for planar.pedestal";
    return false;
  }

  v3::PlanarPedestal ped{};
  ped.polarity = polarity.empty() ? std::string("negative") : std::string(polarity);
  ped.entries.reserve(snapshot.channels.size());
  for (const auto& ch : snapshot.channels) {
    v3::PlanarPedestalEntry e{};
    e.adm = ch.adm;
    e.chip = ch.chip;
    e.ch = ch.ch;
    e.mean_adc = ch.fit_mean;
    e.sigma_adc = ch.fit_sigma;
    e.status = MapPedestalQualityToV3Status(ch);
    ped.entries.push_back(std::move(e));
  }

  v3::ConditionMeta meta{};
  meta.author = "muon-calibration";
  meta.created_utc =
      detail::FormatUtcRfc3339Z(static_cast<std::int64_t>(snapshot.meta.created_at.utc_ns));
  meta.detector_model =
      detector_model.empty() ? snapshot.meta.device_id : std::string(detector_model);
  meta.pedigree = "CALIBRATED";
  meta.label = snapshot.meta.snapshot_id.empty() ? std::string("pedestal-calib")
                                                 : snapshot.meta.snapshot_id;
  meta.description = "BaselineExtractor Stage-2 calibrated planar pedestal table";

  if (!codec->Decompile(&ped, meta, doc_out, error_out)) {
    return false;
  }

  std::map<std::string, std::string> up = upstream_conditions;
  if (up.find(v3::PlanarChannelMap::kTypeId) == up.end() &&
      IsValidSha256Hex(snapshot.meta.channel_map_sha256)) {
    up[v3::PlanarChannelMap::kTypeId] = snapshot.meta.channel_map_sha256;
  }
  const nlohmann::json solver_params{
      {"estimator", ToString(snapshot.meta.estimator)},
      {"hv_state", ToString(snapshot.meta.hv_state)},
      {"regime", ToString(snapshot.meta.regime)},
      {"require_baseline_mode", "0x0F"},
  };
  const nlohmann::json diag{
      {"frames_per_adm_min", snapshot.meta.frames_per_adm_min},
      {"channel_count", snapshot.meta.channel_count},
      {"good_count", snapshot.meta.good_count},
      {"unconnected_count", snapshot.meta.unconnected_count},
      {"masked_candidate_count", snapshot.meta.masked_candidate_count},
      {"possible_open_bond_count", snapshot.meta.possible_open_bond_count},
      {"median_noise_sigma_adc", snapshot.meta.median_noise_sigma_adc},
  };
  std::vector<std::string> warnings;
  if (snapshot.meta.unexpected_unconnected_noise_count > 0U) {
    warnings.push_back("unexpected_unconnected_noise=" +
                       std::to_string(snapshot.meta.unexpected_unconnected_noise_count));
  }
  if (snapshot.meta.possible_open_bond_count > 0U) {
    warnings.push_back("possible_open_bond=" +
                       std::to_string(snapshot.meta.possible_open_bond_count));
  }
  const std::string grade =
      (snapshot.meta.good_count == 0U)
          ? "FAIL"
          : (warnings.empty() ? "PASS" : "DEGRADED");

  auto cert = detail::BuildCalibrationCertificate(
      source_files, snapshot.meta.source_baseline_run_id, up, "BaselineExtractor", solver_params,
      grade, warnings, diag);
  doc_out.set_calibration(std::move(cert));
  return codec->Validate(doc_out, error_out);
}

bool WriteCandidatePedestalDocument(
    const muon::conditions::v3::ConditionDocument& doc,
    const std::string& out_file_or_dir,
    const std::string& out_candidate_overlay_db,
    std::int64_t valid_from_utc_ns,
    std::string& written_file_out,
    std::string& payload_sha256_out,
    std::string& error_out) {
  return detail::WriteCandidateDocumentAndOverlay(
      doc, out_file_or_dir, out_candidate_overlay_db, valid_from_utc_ns,
      doc.meta().detector_model, written_file_out, payload_sha256_out, error_out);
}

bool SerializePedestalCalibration(const PedestalCalibrationSnapshot& snapshot,
                                  bool compress_zstd,
                                  std::string& meta_json_out,
                                  std::string& payload_out,
                                  std::string& error_out) {
  error_out.clear();
  meta_json_out.clear();
  payload_out.clear();
  if (snapshot.channels.empty()) {
    error_out = "cannot serialize empty PedestalCalibrationSnapshot";
    return false;
  }

  const std::string csv_text = SerializePedestalChannelsToCsv(snapshot.channels);
  std::string format = "csv.v1";
  if (compress_zstd) {
    if (!CompressZstdStr(csv_text, payload_out, error_out)) return false;
    format = "csv.zst.v1";
  } else {
    payload_out = csv_text;
  }

  PedestalCalibrationMeta meta_copy = snapshot.meta;
  meta_copy.schema_version = 1;
  meta_copy.channel_count = static_cast<std::uint32_t>(snapshot.channels.size());
  meta_copy.payload_format = format;
  meta_copy.payload_sha256 = muon::edm::ComputeSha256Hex(payload_out);
  if (meta_copy.snapshot_id.empty()) {
    meta_copy.snapshot_id = MakeDefaultSnapshotId("ped", meta_copy.created_at.utc_ns);
  }
  if (meta_copy.device_id.empty()) meta_copy.device_id = "muon-daq";
  if (meta_copy.source_baseline_run_id.empty()) {
    meta_copy.source_baseline_run_id = "baseline-run";
  }
  if (meta_copy.created_at.boot_id.empty()) {
    meta_copy.created_at = CaptureHostTimestamp();
  }
  meta_json_out = PedestalMetaToJson(meta_copy).dump();
  return true;
}

bool LoadPedestalCalibrationFromCsv(std::string_view csv_text,
                                    std::vector<ChannelPedestalResult>& channels_out,
                                    std::string& error_out) {
  error_out.clear();
  channels_out.clear();

  std::istringstream iss{std::string(csv_text)};
  std::string line;
  bool checked_header = false;
  std::size_t row_idx = 0U;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line.front() == '#') continue;
    std::vector<std::string> row;
    std::stringstream ss(line);
    std::string cell;
    while (std::getline(ss, cell, ',')) row.push_back(cell);
    if (!checked_header) {
      checked_header = true;
      if (row == CanonicalPedestalCsvHeaders()) continue;
      error_out = "unexpected pedestal CSV header";
      return false;
    }
    if (row.size() != 13U) {
      error_out = "malformed pedestal CSV column count at row " + std::to_string(row_idx);
      return false;
    }
    std::int64_t adm = 0, chip = 0, ch = 0, n_samples = 0, underflows = 0, open_bond = 0,
                 unconn_noise = 0;
    double fit_mean = 0.0, fit_sigma = 0.0, fit_chi2_ndf = 0.0, median = 0.0, mad_sigma = 0.0;
    ChannelQualityFlag quality = ChannelQualityFlag::kGood;
    if (!ParseInt64C(row[0], adm) || !ParseInt64C(row[1], chip) || !ParseInt64C(row[2], ch) ||
        !ParseInt64C(row[3], n_samples) || !ParseInt64C(row[4], underflows) ||
        !ParseDoubleC(row[5], fit_mean) || !ParseDoubleC(row[6], fit_sigma) ||
        !ParseDoubleC(row[7], fit_chi2_ndf) || !ParseDoubleC(row[8], median) ||
        !ParseDoubleC(row[9], mad_sigma) || !ParseChannelQualityFlag(row[10], quality) ||
        !ParseInt64C(row[11], open_bond) || !ParseInt64C(row[12], unconn_noise)) {
      error_out = "malformed pedestal CSV row " + std::to_string(row_idx);
      return false;
    }
    if (adm < 0 || adm > 255 || chip < 0 || chip > 255 || ch < 0 || ch > 127 ||
        n_samples < 0 || underflows < 0 || (open_bond != 0 && open_bond != 1) ||
        (unconn_noise != 0 && unconn_noise != 1)) {
      error_out = "out-of-range pedestal CSV row " + std::to_string(row_idx);
      return false;
    }
    ChannelPedestalResult item{};
    item.adm = static_cast<std::uint8_t>(adm);
    item.chip = static_cast<std::uint8_t>(chip);
    item.ch = static_cast<std::uint8_t>(ch);
    item.n_samples = static_cast<std::uint32_t>(n_samples);
    item.underflow_count = static_cast<std::uint32_t>(underflows);
    item.fit_mean = fit_mean;
    item.fit_sigma = fit_sigma;
    item.fit_chi2_ndf = fit_chi2_ndf;
    item.median = median;
    item.mad_sigma = mad_sigma;
    item.quality_flag = quality;
    item.possible_open_bond = (open_bond == 1);
    item.unexpected_unconnected_noise = (unconn_noise == 1);
    channels_out.push_back(item);
    ++row_idx;
  }
  return checked_header;
}

bool LoadPedestalCalibrationFromCanonicalPayload(
    std::string_view meta_json,
    std::string_view payload,
    PedestalCalibrationSnapshot& out,
    std::string& error_out) {
  error_out.clear();
  PedestalCalibrationMeta meta{};
  try {
    const nlohmann::json j = nlohmann::json::parse(meta_json.begin(), meta_json.end());
    meta.schema_version = j.at("schema_version").get<int>();
    meta.snapshot_id = j.at("snapshot_id").get<std::string>();
    meta.device_id = j.at("device_id").get<std::string>();
    meta.campaign_id = j.value("campaign_id", std::string{});
    meta.source_baseline_run_id = j.at("source_baseline_run_id").get<std::string>();
    meta.channel_map_sha256 = j.value("channel_map_sha256", std::string{});
    if (!ParseHostTimestampJson(j.at("created_at"), meta.created_at, error_out)) return false;
    const std::string hv = j.at("hv_state").get<std::string>();
    const std::string reg = j.at("regime").get<std::string>();
    const std::string est = j.at("estimator").get<std::string>();
    if (!ParseHvState(hv, meta.hv_state) || !ParseOperatingRegime(reg, meta.regime) ||
        !ParsePedestalEstimator(est, meta.estimator)) {
      error_out = "invalid enum field in PedestalCalibrationMeta";
      return false;
    }
    meta.frames_per_adm_min = j.value("frames_per_adm_min", 0U);
    meta.channel_count = j.at("channel_count").get<std::uint32_t>();
    meta.good_count = j.at("good_count").get<std::uint32_t>();
    meta.unconnected_count = j.at("unconnected_count").get<std::uint32_t>();
    meta.masked_candidate_count = j.at("masked_candidate_count").get<std::uint32_t>();
    meta.possible_open_bond_count = j.value("possible_open_bond_count", 0U);
    meta.unexpected_unconnected_noise_count = j.value("unexpected_unconnected_noise_count", 0U);
    meta.median_noise_sigma_adc = j.value("median_noise_sigma_adc", 0.0);
    meta.payload_format = j.at("payload_format").get<std::string>();
    meta.payload_sha256 = j.at("payload_sha256").get<std::string>();
  } catch (const std::exception& ex) {
    error_out = std::string("failed to parse PedestalCalibrationMeta JSON: ") + ex.what();
    return false;
  }

  const std::string actual_sha256 = muon::edm::ComputeSha256Hex(payload);
  if (actual_sha256 != meta.payload_sha256) {
    error_out = "PedestalCalibration payload SHA-256 mismatch";
    return false;
  }

  std::string csv_text;
  if (meta.payload_format == "csv.zst.v1") {
    if (!DecompressZstdStr(payload, csv_text, error_out)) return false;
  } else if (meta.payload_format == "csv.v1") {
    csv_text.assign(payload.data(), payload.size());
  } else {
    error_out = "unsupported PedestalCalibration payload_format: " + meta.payload_format;
    return false;
  }

  std::vector<ChannelPedestalResult> channels;
  if (!LoadPedestalCalibrationFromCsv(csv_text, channels, error_out)) return false;
  if (channels.size() != meta.channel_count) {
    error_out = "PedestalCalibration channel_count metadata mismatch";
    return false;
  }
  out.meta = std::move(meta);
  out.channels = std::move(channels);
  return true;
}

}  // namespace muon::calibration
