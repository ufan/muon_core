#include "muon/calibration/baseline_extractor.hh"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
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

#include <nlohmann/json.hpp>

#include "muon/conditions/tabular_csv.hh"
#include "muon/daq/hardware/fx3_protocol.hh"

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

const char* SyncStateToString(muon::daq::SyncState state) noexcept {
  switch (state) {
    case muon::daq::SyncState::kSyncedNtp:
      return "synced_ntp";
    case muon::daq::SyncState::kSyncedPtp:
      return "synced_ptp";
    case muon::daq::SyncState::kSyncedGnss:
      return "synced_gnss";
    case muon::daq::SyncState::kHoldover:
      return "holdover";
    case muon::daq::SyncState::kUnsynced:
      return "unsynced";
  }
  return "unsynced";
}

bool ParseSyncState(std::string_view text, muon::daq::SyncState& out) noexcept {
  if (text == "synced_ntp") {
    out = muon::daq::SyncState::kSyncedNtp;
    return true;
  }
  if (text == "synced_ptp") {
    out = muon::daq::SyncState::kSyncedPtp;
    return true;
  }
  if (text == "synced_gnss") {
    out = muon::daq::SyncState::kSyncedGnss;
    return true;
  }
  if (text == "holdover") {
    out = muon::daq::SyncState::kHoldover;
    return true;
  }
  if (text == "unsynced") {
    out = muon::daq::SyncState::kUnsynced;
    return true;
  }
  return false;
}

std::string ReadBootId() {
  std::ifstream in("/proc/sys/kernel/random/boot_id");
  std::string id;
  if (in && std::getline(in, id)) {
    while (!id.empty() && (id.back() == '\r' || id.back() == '\n' || id.back() == ' ')) {
      id.pop_back();
    }
    if (!id.empty()) {
      return id;
    }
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

bool IsValidSha256Hex(std::string_view s) noexcept {
  if (s.size() != 64U) {
    return false;
  }
  for (char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!ok) {
      return false;
    }
  }
  return true;
}

nlohmann::json HostTimestampToJson(const muon::daq::HostTimestamp& ts) {
  return nlohmann::json{
      {"utc_ns", ts.utc_ns},
      {"mono_ns", ts.mono_ns},
      {"boot_id", ts.boot_id.empty() ? std::string("local-boot") : ts.boot_id},
      {"uncertainty_ns", ts.uncertainty_ns},
      {"sync_state", SyncStateToString(ts.sync_state)},
  };
}

bool ParseHostTimestampJson(const nlohmann::json& j,
                            muon::daq::HostTimestamp& out,
                            std::string& error_out) {
  try {
    out.utc_ns = j.at("utc_ns").get<std::uint64_t>();
    out.mono_ns = j.at("mono_ns").get<std::uint64_t>();
    out.boot_id = j.at("boot_id").get<std::string>();
    out.uncertainty_ns = j.at("uncertainty_ns").get<std::uint32_t>();
    const std::string ss = j.at("sync_state").get<std::string>();
    if (!ParseSyncState(ss, out.sync_state)) {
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
      {"payload_format", meta.payload_format},
      {"payload_sha256", meta.payload_sha256},
  };
  if (!meta.campaign_id.empty()) {
    j["campaign_id"] = meta.campaign_id;
  }
  if (IsValidSha256Hex(meta.channel_map_sha256)) {
    j["channel_map_sha256"] = meta.channel_map_sha256;
  }
  return j;
}

void ChannelsToTabularDoc(const std::vector<ChannelPedestalResult>& channels,
                          muon::conditions::TabularCsvDocument& doc_out) {
  doc_out.headers = CanonicalPedestalCsvHeaders();
  doc_out.rows.clear();
  doc_out.rows.reserve(channels.size());
  for (const auto& ch : channels) {
    doc_out.rows.push_back({
        std::to_string(static_cast<unsigned>(ch.adm)),
        std::to_string(static_cast<unsigned>(ch.chip)),
        std::to_string(static_cast<unsigned>(ch.ch)),
        std::to_string(ch.n_samples),
        std::to_string(ch.underflow_count),
        muon::conditions::FormatDoubleClassic(ch.fit_mean, 6),
        muon::conditions::FormatDoubleClassic(ch.fit_sigma, 6),
        muon::conditions::FormatDoubleClassic(ch.fit_chi2_ndf, 6),
        muon::conditions::FormatDoubleClassic(ch.median, 6),
        muon::conditions::FormatDoubleClassic(ch.mad_sigma, 6),
        ToString(ch.quality_flag),
        ch.possible_open_bond ? "1" : "0",
        ch.unexpected_unconnected_noise ? "1" : "0",
    });
  }
}

// Collects signed 24-bit ADC samples per (adm, chip, ch) from decoded FX3 frames.
class BaselineSampleCollector final : public muon::preprocess::IDecodedFrameSink {
 public:
  explicit BaselineSampleCollector(bool require_baseline_mode)
      : require_baseline_mode_(require_baseline_mode) {}

  void OnDecodedFrame(const muon::preprocess::DecodedBoardFrame& frame) override {
    if (!frame.crc_ok) {
      return;
    }
    if (require_baseline_mode_ && frame.trigger_mode != muon::daq::kFx3UsbModeBaseline) {
      return;
    }
    if (frame.source_index >= muon::preprocess::kMaxPreprocessAdms) {
      return;
    }

    ++adm_frame_counts_[frame.source_index];

    for (const auto& chip : frame.chips) {
      if (chip.chip_error_flags != muon::preprocess::kValidOk) {
        continue;
      }
      for (const auto& hit : chip.hits) {
        if (hit.channel_id < muon::preprocess::kFx3MinChannelId ||
            hit.channel_id > muon::preprocess::kFx3MaxChannelId) {
          continue;
        }
        const std::uint8_t ch0 = static_cast<std::uint8_t>(hit.channel_id - 1U);
        const ChannelKey key{frame.source_index, chip.chip_id, ch0};
        samples_[key].push_back(hit.adc_signed);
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

 private:
  bool require_baseline_mode_{true};
  std::map<ChannelKey, std::vector<std::int32_t>> samples_{};
  std::array<std::uint32_t, muon::preprocess::kMaxPreprocessAdms> adm_frame_counts_{};
};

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

muon::daq::HostTimestamp CaptureHostTimestamp() {
  muon::daq::HostTimestamp ts{};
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
  ts.sync_state = muon::daq::SyncState::kUnsynced;
  return ts;
}

BaselineExtractor::BaselineExtractor(BaselineExtractorConfig config)
    : config_(std::move(config)) {}

BaselineExtractionResult BaselineExtractor::Extract(
    muon::daq::IRawStreamSource& source,
    const muon::conditions::ChannelMap* channel_map,
    bool manage_source_lifecycle) const {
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

  // Build deterministic ordered channel list uniting populated stream channels and optional map.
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
    for (const auto& entry : channel_map->entries()) {
      const ChannelKey key{entry.adm, entry.chip, entry.ch};
      key_to_samples.emplace(key, nullptr);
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

  const std::size_t n_threads = std::min(std::max<std::size_t>(1U, config_.num_threads),
                                         items.size());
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
      if (begin >= items.size()) {
        break;
      }
      const std::size_t end = std::min(items.size(), begin + chunk);
      workers.emplace_back(fit_range, begin, end);
    }
    for (auto& th : workers) {
      th.join();
    }
  }

  // Cross-check against optional authoritative ChannelMap without ever overriding the map.
  std::uint32_t good_count = 0;
  std::uint32_t unconnected_count = 0;
  std::uint32_t masked_candidate_count = 0;
  std::uint32_t open_bond_count = 0;
  std::uint32_t unconn_noise_count = 0;
  std::size_t guo_lm_count = 0;
  std::size_t clipped_count = 0;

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
      if (ch_res.quality_flag == ChannelQualityFlag::kGood) {
        ++good_count;
      } else if (ch_res.quality_flag == ChannelQualityFlag::kUnconnected) {
        ++unconnected_count;
      } else {
        ++masked_candidate_count;
      }
    }
  }

  // Compute frames_per_adm_min across observed active ADMs (or map ADMs).
  std::uint32_t min_frames_adm = std::numeric_limits<std::uint32_t>::max();
  bool any_adm = false;
  if (channel_map != nullptr && channel_map->adm_count() > 0U) {
    const std::uint32_t limit = std::min<std::uint32_t>(
        channel_map->adm_count(), static_cast<std::uint32_t>(collector.adm_frame_counts().size()));
    for (std::uint32_t a = 0; a < limit; ++a) {
      min_frames_adm = std::min(min_frames_adm, collector.adm_frame_counts()[a]);
      any_adm = true;
    }
  } else {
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

  const muon::daq::HostTimestamp now_ts = CaptureHostTimestamp();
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
  if (channel_map != nullptr) {
    meta.channel_map_sha256 = channel_map->meta().payload_sha256;
  }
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

  // Populate default uncompressed CSV payload hash.
  muon::conditions::TabularCsvDocument doc;
  ChannelsToTabularDoc(fitted, doc);
  std::string payload;
  std::string payload_format;
  std::string payload_sha256;
  std::string encode_err;
  if (!muon::conditions::EncodeCanonicalCsvPayload(
          doc, /*compress_zstd=*/false, payload, payload_format, payload_sha256, encode_err)) {
    result.error = "failed to encode canonical pedestal CSV: " + encode_err;
    return result;
  }
  meta.payload_format = std::move(payload_format);
  meta.payload_sha256 = std::move(payload_sha256);

  result.snapshot.meta = std::move(meta);
  result.snapshot.channels = std::move(fitted);
  result.ok = true;
  return result;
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

  muon::conditions::TabularCsvDocument doc;
  ChannelsToTabularDoc(snapshot.channels, doc);

  std::string format;
  std::string sha256;
  if (!muon::conditions::EncodeCanonicalCsvPayload(
          doc, compress_zstd, payload_out, format, sha256, error_out)) {
    return false;
  }

  PedestalCalibrationMeta meta_copy = snapshot.meta;
  meta_copy.schema_version = 1;
  meta_copy.channel_count = static_cast<std::uint32_t>(snapshot.channels.size());
  meta_copy.payload_format = std::move(format);
  meta_copy.payload_sha256 = std::move(sha256);
  if (meta_copy.snapshot_id.empty()) {
    meta_copy.snapshot_id = MakeDefaultSnapshotId("ped", meta_copy.created_at.utc_ns);
  }
  if (meta_copy.device_id.empty()) {
    meta_copy.device_id = "muon-daq";
  }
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

  muon::conditions::TabularCsvDocument doc;
  if (!muon::conditions::ParseTabularCsv(
          csv_text, CanonicalPedestalCsvHeaders(), doc, error_out, /*trim_cells=*/true)) {
    return false;
  }

  channels_out.reserve(doc.rows.size());
  for (std::size_t r = 0; r < doc.rows.size(); ++r) {
    const auto& row = doc.rows[r];
    std::int64_t adm = 0;
    std::int64_t chip = 0;
    std::int64_t ch = 0;
    std::int64_t n_samples = 0;
    std::int64_t underflows = 0;
    std::int64_t open_bond = 0;
    std::int64_t unconn_noise = 0;
    double fit_mean = 0.0;
    double fit_sigma = 0.0;
    double fit_chi2_ndf = 0.0;
    double median = 0.0;
    double mad_sigma = 0.0;
    ChannelQualityFlag quality = ChannelQualityFlag::kGood;

    if (!muon::conditions::ParseInt64Classic(row[0], adm) ||
        !muon::conditions::ParseInt64Classic(row[1], chip) ||
        !muon::conditions::ParseInt64Classic(row[2], ch) ||
        !muon::conditions::ParseInt64Classic(row[3], n_samples) ||
        !muon::conditions::ParseInt64Classic(row[4], underflows) ||
        !muon::conditions::ParseDoubleClassic(row[5], fit_mean) ||
        !muon::conditions::ParseDoubleClassic(row[6], fit_sigma) ||
        !muon::conditions::ParseDoubleClassic(row[7], fit_chi2_ndf) ||
        !muon::conditions::ParseDoubleClassic(row[8], median) ||
        !muon::conditions::ParseDoubleClassic(row[9], mad_sigma) ||
        !ParseChannelQualityFlag(row[10], quality) ||
        !muon::conditions::ParseInt64Classic(row[11], open_bond) ||
        !muon::conditions::ParseInt64Classic(row[12], unconn_noise)) {
      error_out = "malformed pedestal CSV row " + std::to_string(r);
      return false;
    }
    if (adm < 0 || adm > 255 || chip < 0 || chip > 255 || ch < 0 || ch > 127 || n_samples < 0 ||
        underflows < 0 || (open_bond != 0 && open_bond != 1) ||
        (unconn_noise != 0 && unconn_noise != 1)) {
      error_out = "out-of-range pedestal CSV row " + std::to_string(r);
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
  }

  return true;
}

bool LoadPedestalCalibrationFromCanonicalPayload(
    std::string_view meta_json,
    std::string_view payload,
    const muon::conditions::SchemaValidator* validator,
    PedestalCalibrationSnapshot& out,
    std::string& error_out) {
  error_out.clear();
  if (validator != nullptr) {
    if (!validator->ValidateJsonString(
            kPedestalCalibrationMetaSchemaRelPath, meta_json, error_out)) {
      return false;
    }
  }

  PedestalCalibrationMeta meta{};
  try {
    const nlohmann::json j = nlohmann::json::parse(meta_json.begin(), meta_json.end());
    meta.schema_version = j.at("schema_version").get<int>();
    meta.snapshot_id = j.at("snapshot_id").get<std::string>();
    meta.device_id = j.at("device_id").get<std::string>();
    meta.campaign_id = j.value("campaign_id", std::string{});
    meta.source_baseline_run_id = j.at("source_baseline_run_id").get<std::string>();
    meta.channel_map_sha256 = j.value("channel_map_sha256", std::string{});
    if (!ParseHostTimestampJson(j.at("created_at"), meta.created_at, error_out)) {
      return false;
    }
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
    meta.payload_format = j.at("payload_format").get<std::string>();
    meta.payload_sha256 = j.at("payload_sha256").get<std::string>();
  } catch (const std::exception& ex) {
    error_out = std::string("failed to parse PedestalCalibrationMeta JSON: ") + ex.what();
    return false;
  }

  const std::string actual_sha256 = muon::conditions::ComputeSha256Hex(payload);
  if (actual_sha256 != meta.payload_sha256) {
    error_out = "PedestalCalibration payload SHA-256 mismatch: expected " + meta.payload_sha256 +
                ", got " + actual_sha256;
    return false;
  }

  std::string csv_text;
  if (meta.payload_format == muon::conditions::kPayloadFormatCsvZstV1) {
    if (!muon::conditions::DecompressZstd(payload, csv_text, error_out)) {
      return false;
    }
  } else if (meta.payload_format == muon::conditions::kPayloadFormatCsvV1) {
    csv_text.assign(payload.data(), payload.size());
  } else {
    error_out = "unsupported PedestalCalibration payload_format: " + meta.payload_format;
    return false;
  }

  std::vector<ChannelPedestalResult> channels;
  if (!LoadPedestalCalibrationFromCsv(csv_text, channels, error_out)) {
    return false;
  }
  if (channels.size() != meta.channel_count) {
    error_out = "PedestalCalibration channel_count metadata mismatch";
    return false;
  }

  out.meta = std::move(meta);
  out.channels = std::move(channels);
  return true;
}

bool StorePedestalCalibration(const PedestalCalibrationSnapshot& snapshot,
                              muon::conditions::IConditionsStore& store,
                              const muon::conditions::SchemaValidator* validator,
                              bool compress_zstd,
                              std::string& blob_sha256_out,
                              std::string& error_out) {
  error_out.clear();
  blob_sha256_out.clear();

  std::string meta_json;
  std::string payload;
  if (!SerializePedestalCalibration(snapshot, compress_zstd, meta_json, payload, error_out)) {
    return false;
  }

  if (validator != nullptr) {
    if (!validator->ValidateJsonString(
            kPedestalCalibrationMetaSchemaRelPath, meta_json, error_out)) {
      return false;
    }
  }

  const std::string_view fmt = compress_zstd ? muon::conditions::kPayloadFormatCsvZstV1
                                             : muon::conditions::kPayloadFormatCsvV1;
  return store.PutBlob("pedestal_calibration", payload, meta_json, blob_sha256_out, error_out, fmt,
                       static_cast<std::int64_t>(snapshot.meta.created_at.utc_ns));
}

bool PublishPedestalCalibrationIov(const PedestalCalibrationSnapshot& snapshot,
                                   muon::conditions::IConditionsStore& store,
                                   std::string_view blob_sha256,
                                   std::int64_t valid_from_utc_ns,
                                   std::string_view tag,
                                   std::int64_t& iov_id_out,
                                   std::int64_t& effective_valid_from_out,
                                   std::string& error_out) {
  error_out.clear();
  iov_id_out = 0;
  effective_valid_from_out = 0;
  if (blob_sha256.size() != 64U) {
    error_out = "PublishPedestalCalibrationIov requires a 64-hex blob sha256";
    return false;
  }
  const std::int64_t vfrom = (valid_from_utc_ns > 0)
                                 ? valid_from_utc_ns
                                 : static_cast<std::int64_t>(snapshot.meta.created_at.utc_ns);
  if (vfrom <= 0) {
    error_out = "PublishPedestalCalibrationIov: no valid_from timestamp available";
    return false;
  }
  muon::conditions::IovRecord iov{};
  iov.subsystem = kPedestalIovSubsystem;
  iov.tag = tag.empty() ? std::string(kPedestalIovDefaultTag) : std::string(tag);
  iov.valid_from_ns = vfrom;
  iov.valid_to_ns = std::nullopt;  // append-only: superseded by the next IOV's valid_from
  iov.blob_sha256 = std::string(blob_sha256);
  iov.run_id = snapshot.meta.source_baseline_run_id;
  iov.campaign_id = snapshot.meta.campaign_id;
  iov.revision = 1;
  iov.origin_tier = "online_causal";
  if (!store.PublishIov(iov, iov_id_out, error_out)) {
    return false;
  }
  effective_valid_from_out = vfrom;
  return true;
}

}  // namespace muon::calibration
