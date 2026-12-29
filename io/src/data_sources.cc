#include "muon/io/data_sources.hh"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <muon/wire/fx3/common.hh>
#include <muon/wire/fx3/stream_demuxer.hh>
#include <nlohmann/json.hpp>
#include <sstream>
#include <vector>

#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/io/edm_io.hh"
#include "muon/io/mcap_io.hh"
#include "muon/io/raw_stream_framer.hh"

namespace muon::io {

namespace {

using namespace muon::edm;

std::string TrimSv(std::string_view sv) {
  std::size_t b = 0U;
  while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
  std::size_t e = sv.size();
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1U]))) --e;
  return std::string(sv.substr(b, e - b));
}

bool ParseInt64Local(std::string_view sv, std::int64_t& out) noexcept {
  const std::string s = TrimSv(sv);
  if (s.empty()) return false;
  char* endp = nullptr;
  const long long v = std::strtoll(s.c_str(), &endp, 10);
  if (endp == s.c_str() || *endp != '\0') return false;
  out = static_cast<std::int64_t>(v);
  return true;
}

bool ParseDoubleLocal(std::string_view sv, double& out) noexcept {
  const std::string s = TrimSv(sv);
  if (s.empty()) return false;
  char* endp = nullptr;
  const double v = std::strtod(s.c_str(), &endp);
  if (endp == s.c_str() || *endp != '\0') return false;
  out = v;
  return true;
}

bool ParseRfc3339UtcNsLocal(std::string_view sv, std::uint64_t& utc_ns_out) noexcept {
  const std::string s = TrimSv(sv);
  if (s.size() < 20U || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != ' ') ||
      s[13] != ':' || s[16] != ':') {
    return false;
  }
  std::tm tm_v{};
  std::int64_t yr = 0, mo = 0, dy = 0, hh = 0, mm = 0, ss = 0;
  if (!ParseInt64Local(std::string_view(s).substr(0, 4), yr) ||
      !ParseInt64Local(std::string_view(s).substr(5, 2), mo) ||
      !ParseInt64Local(std::string_view(s).substr(8, 2), dy) ||
      !ParseInt64Local(std::string_view(s).substr(11, 2), hh) ||
      !ParseInt64Local(std::string_view(s).substr(14, 2), mm) ||
      !ParseInt64Local(std::string_view(s).substr(17, 2), ss)) {
    return false;
  }
  tm_v.tm_year = static_cast<int>(yr - 1900);
  tm_v.tm_mon = static_cast<int>(mo - 1);
  tm_v.tm_mday = static_cast<int>(dy);
  tm_v.tm_hour = static_cast<int>(hh);
  tm_v.tm_min = static_cast<int>(mm);
  tm_v.tm_sec = static_cast<int>(ss);
  const std::time_t epoch_s = ::timegm(&tm_v);
  if (epoch_s < 0) return false;
  utc_ns_out = static_cast<std::uint64_t>(epoch_s) * 1'000'000'000ULL;
  return true;
}

bool LookupTimeManifestUtcNs(const std::string& manifest_path,
                              const std::string& file_path,
                              const std::string& run_id,
                              std::uint64_t& utc_ns_out,
                              std::string& error_out) {
  std::ifstream ifs(manifest_path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "RawDatFileSource: failed to open --time-manifest '" + manifest_path + "'";
    return false;
  }
  std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  const std::string fname = std::filesystem::path(file_path).filename().string();
  const std::string trimmed = TrimSv(content);
  if (!trimmed.empty() && trimmed.front() == '{') {
    try {
      const auto j = nlohmann::json::parse(trimmed);
      auto extract_ts = [&](const nlohmann::json& obj) -> std::uint64_t {
        if (obj.contains("start_utc_ns")) return obj["start_utc_ns"].get<std::uint64_t>();
        if (obj.contains("base_utc_ns")) return obj["base_utc_ns"].get<std::uint64_t>();
        if (obj.contains("utc_ns")) return obj["utc_ns"].get<std::uint64_t>();
        if (obj.contains("start_utc") && obj["start_utc"].is_string()) {
          std::uint64_t ns = 0U;
          if (ParseRfc3339UtcNsLocal(obj["start_utc"].get<std::string>(), ns)) return ns;
        }
        return 0U;
      };
      if (j.contains("runs") && j["runs"].is_object()) {
        for (const auto& [k, v] : j["runs"].items()) {
          if (k == fname || (!run_id.empty() && k == run_id) || k == file_path) {
            const auto ns = extract_ts(v);
            if (ns > 0U) {
              utc_ns_out = ns;
              return true;
            }
          }
        }
      }
      const auto top_ns = extract_ts(j);
      if (top_ns > 0U) {
        utc_ns_out = top_ns;
        return true;
      }
    } catch (const std::exception& ex) {
      error_out = std::string("Invalid JSON in --time-manifest: ") + ex.what();
      return false;
    }
  }
  std::istringstream iss(content);
  std::string line;
  std::uint64_t first_fallback_ns = 0U;
  while (std::getline(iss, line)) {
    const std::size_t hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    const std::string t = TrimSv(line);
    if (t.empty()) continue;
    std::vector<std::string> cols;
    std::stringstream ss(t);
    std::string tok;
    while (std::getline(ss, tok, ',')) cols.push_back(TrimSv(tok));
    if (cols.size() >= 2U) {
      std::uint64_t ts = 0U;
      std::int64_t i_ts = 0;
      if (ParseInt64Local(cols[1], i_ts) && i_ts > 0) {
        ts = static_cast<std::uint64_t>(i_ts);
      } else {
        (void)ParseRfc3339UtcNsLocal(cols[1], ts);
      }
      if (ts > 0U) {
        if (cols[0] == fname || cols[0] == file_path || (!run_id.empty() && cols[0] == run_id)) {
          utc_ns_out = ts;
          return true;
        }
        if (first_fallback_ns == 0U && (cols[0] == "*" || cols[0] == "default")) {
          first_fallback_ns = ts;
        }
      }
    }
  }
  if (first_fallback_ns > 0U) {
    utc_ns_out = first_fallback_ns;
    return true;
  }
  error_out = "RawDatFileSource: --time-manifest '" + manifest_path +
              "' did not match run/file '" + fname + "'";
  return false;
}

}  // namespace

struct RawDatFileSource::Impl {
  std::ifstream ifs{};
  SlotId slot{kInvalidSlotId};
  std::unique_ptr<IRawStreamFramer> framer{};
  std::deque<FramedRawChunk> queue{};
  std::uint64_t batches_emitted{0};
  std::uint64_t fx3_frames_read{0};
  std::uint64_t status_skipped{0};
  bool file_eof{false};
  bool open{false};
};

RawDatFileSource::RawDatFileSource(std::string file_path,
                                   std::size_t frames_per_batch,
                                   std::string run_id,
                                   std::string column_tag)
    : file_path_(std::move(file_path)),
      frames_per_batch_(frames_per_batch == 0U ? 64U : frames_per_batch),
      run_id_(std::move(run_id)),
      column_tag_(std::move(column_tag)),
      impl_(std::make_unique<Impl>()) {}

RawDatFileSource::~RawDatFileSource() { Close(); }

void RawDatFileSource::SetTimeManifestPath(std::string manifest_path) {
  time_manifest_path_ = std::move(manifest_path);
}

void RawDatFileSource::SetTzOffsetHours(double tz_offset_hours) noexcept {
  tz_offset_hours_ = tz_offset_hours;
}

void RawDatFileSource::SetBaseTimestampUtcNsOverride(
    std::optional<std::uint64_t> base_utc_ns) noexcept {
  base_utc_override_ns_ = base_utc_ns;
}

bool RawDatFileSource::DeclareOutputColumns(BatchSchema& schema,
                                            std::string_view owner_name,
                                            std::string& error_out) const {
  return schema.DeclareColumn(column_tag_, RawBytesSlice::kTypeName, owner_name, &error_out) !=
         kInvalidSlotId;
}

bool RawDatFileSource::Open(const BatchSchema& schema, std::string& error_out) {
  Close();
  impl_->slot = schema.FindSlot(column_tag_);
  if (impl_->slot == kInvalidSlotId) {
    error_out = "RawDatFileSource: schema missing '" + column_tag_ + "'";
    return false;
  }
  impl_->ifs.open(file_path_, std::ios::binary);
  if (!impl_->ifs.is_open()) {
    error_out = "RawDatFileSource: failed to open '" + file_path_ + "'";
    return false;
  }
  impl_->framer = RawStreamFramerRegistry::Instance().Create("fx3_raw");
  if (!impl_->framer) {
    error_out = "RawDatFileSource: missing 'fx3_raw' stream framer";
    return false;
  }
  impl_->framer->Reset();
  impl_->framer->SetMaxFramesPerBatch(frames_per_batch_);
  std::uint64_t base_utc_ns = 0U;
  if (base_utc_override_ns_.has_value()) {
    base_utc_ns = *base_utc_override_ns_;
  } else if (!time_manifest_path_.empty()) {
    if (!LookupTimeManifestUtcNs(time_manifest_path_, file_path_, run_id_, base_utc_ns,
                                  error_out)) {
      return false;
    }
  } else {
    base_utc_ns = ParseRunStartUtcNsFromPath(file_path_);
    if (base_utc_ns > 0U && tz_offset_hours_ != 0.0) {
      const std::int64_t delta_ns =
          static_cast<std::int64_t>(std::llround(tz_offset_hours_ * 3600.0)) * 1'000'000'000LL;
      const std::int64_t adj = static_cast<std::int64_t>(base_utc_ns) - delta_ns;
      base_utc_ns = (adj > 0) ? static_cast<std::uint64_t>(adj) : 0U;
    }
  }
  impl_->framer->SetBaseTimestampUtcNs(base_utc_ns);
  impl_->queue.clear();
  impl_->batches_emitted = 0U;
  impl_->fx3_frames_read = 0U;
  impl_->status_skipped = 0U;
  impl_->file_eof = false;
  impl_->open = true;
  return true;
}

bool RawDatFileSource::NextBatch(BatchFrame& frame_out,
                                 std::uint64_t& batch_id_out,
                                 std::uint64_t& seq_no_out,
                                 std::uint64_t& event_key_out,
                                 bool& eof_out,
                                 std::string& error_out) {
  if (!impl_->open || !impl_->framer) {
    error_out = "RawDatFileSource::NextBatch called while closed";
    return false;
  }

  std::vector<std::byte> io_buf(262144U);
  while (impl_->queue.empty() && !impl_->file_eof) {
    impl_->ifs.read(reinterpret_cast<char*>(io_buf.data()),
                    static_cast<std::streamsize>(io_buf.size()));
    const auto got = static_cast<std::size_t>(impl_->ifs.gcount());
    std::vector<FramedRawChunk> produced;
    if (got > 0U) {
      // Pass deterministic obs_ns=0 for offline .dat unwrapping so 32-bit wrap unwrapping
      // and timestamps are 100% reproducible across replays (COND-011 / S2-W5).
      impl_->framer->IngestBytes(io_buf.data(), got, 0U, produced);
    }
    if (got < io_buf.size() || impl_->ifs.eof()) {
      impl_->framer->Finish(produced);
      impl_->file_eof = true;
    }
    for (auto& ch : produced) {
      if (!ch.is_control_status) {
        impl_->queue.push_back(std::move(ch));
      }
    }
    impl_->fx3_frames_read = impl_->framer->total_frames_read();
    impl_->status_skipped = impl_->framer->total_status_skipped();
  }

  if (impl_->queue.empty()) {
    eof_out = true;
    return true;
  }

  FramedRawChunk batch = std::move(impl_->queue.front());
  impl_->queue.pop_front();

  auto& raw_col = frame_out.MutableColumn<RawBytesSlice>(impl_->slot);
  raw_col.clear_keep_capacity();
  const auto [off, len] = raw_col.append_bytes(batch.bytes.data(), batch.bytes.size());

  RawBytesSlice slice;
  slice.byte_offset = off;
  slice.byte_length = len;
  slice.source_index = 0U;
  slice.flags = 0U;
  slice.stream_offset_bytes = batch.stream_offset_bytes;
  slice.host_mono_ns = batch.host_mono_ns;
  slice.recorded_mono_ns = batch.timestamp_ns > 0U ? batch.timestamp_ns : batch.host_mono_ns;
  slice.first_frame_index = batch.first_frame_index;
  slice.frame_count = batch.frame_count;
  raw_col.push_back(slice);
  if (batch.timestamp_ns > 0U) {
    frame_out.set_timestamp_ns(batch.timestamp_ns);
  }

  const std::uint64_t id = impl_->batches_emitted++;
  batch_id_out = id;
  seq_no_out = id;
  event_key_out = id;
  eof_out = false;
  return true;
}

void RawDatFileSource::Close() noexcept {
  if (impl_ && impl_->ifs.is_open()) {
    impl_->ifs.close();
  }
  if (impl_) {
    impl_->open = false;
  }
}

std::uint64_t RawDatFileSource::TotalBatchesRead() const noexcept {
  return impl_ ? impl_->batches_emitted : 0U;
}

std::optional<std::int64_t> RawDatFileSource::InitialTimestampUtcNs() const noexcept {
  constexpr std::uint64_t kMinValidUtcEpochNs = 946'684'800'000'000'000ULL;
  try {
    std::uint64_t base_utc_ns = 0U;
    if (base_utc_override_ns_.has_value()) {
      base_utc_ns = *base_utc_override_ns_;
    } else if (!time_manifest_path_.empty()) {
      std::string ignore_err;
      if (!LookupTimeManifestUtcNs(time_manifest_path_, file_path_, run_id_, base_utc_ns,
                                   ignore_err)) {
        base_utc_ns = 0U;
      }
    } else {
      base_utc_ns = ParseRunStartUtcNsFromPath(file_path_);
      if (base_utc_ns > 0U && tz_offset_hours_ != 0.0) {
        const std::int64_t delta_ns =
            static_cast<std::int64_t>(std::llround(tz_offset_hours_ * 3600.0)) * 1'000'000'000LL;
        const std::int64_t adj = static_cast<std::int64_t>(base_utc_ns) - delta_ns;
        base_utc_ns = (adj > 0) ? static_cast<std::uint64_t>(adj) : 0U;
      }
    }
    if (base_utc_ns >= kMinValidUtcEpochNs) {
      return static_cast<std::int64_t>(base_utc_ns);
    }
  } catch (...) {
  }
  return std::nullopt;
}

std::uint64_t RawDatFileSource::total_fx3_frames_read() const noexcept {
  return impl_ ? impl_->fx3_frames_read : 0U;
}

std::uint64_t RawDatFileSource::total_status_frames_skipped() const noexcept {
  return impl_ ? impl_->status_skipped : 0U;
}

struct AuxCsvSource::Impl {
  SlotId slot{kInvalidSlotId};
  std::vector<AuxSensorSample> rows{};
  std::uint64_t emitted{0};
  bool open{false};
};

AuxCsvSource::AuxCsvSource(std::string csv_path, bool loop, std::string column_tag)
    : csv_path_(std::move(csv_path)),
      loop_(loop),
      column_tag_(std::move(column_tag)),
      impl_(std::make_unique<Impl>()) {}

AuxCsvSource::~AuxCsvSource() { Close(); }

bool AuxCsvSource::DeclareOutputColumns(BatchSchema& schema,
                                        std::string_view owner_name,
                                        std::string& error_out) const {
  return schema.DeclareColumn(column_tag_, AuxSensorSample::kTypeName, owner_name, &error_out) !=
         kInvalidSlotId;
}

bool AuxCsvSource::Open(const BatchSchema& schema, std::string& error_out) {
  Close();
  impl_->slot = schema.FindSlot(column_tag_);
  if (impl_->slot == kInvalidSlotId) {
    error_out = "AuxCsvSource: schema missing '" + column_tag_ + "'";
    return false;
  }
  std::ifstream ifs(csv_path_);
  if (!ifs.is_open()) {
    error_out = "AuxCsvSource: failed to open '" + csv_path_ + "'";
    return false;
  }
  impl_->rows.clear();
  std::string line;
  bool header_skipped = false;
  while (std::getline(ifs, line)) {
    const std::size_t hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    const std::string t = TrimSv(line);
    if (t.empty()) continue;
    std::vector<std::string> r;
    std::stringstream ss(t);
    std::string cell;
    while (std::getline(ss, cell, ',')) r.push_back(TrimSv(cell));
    if (!header_skipped) {
      header_skipped = true;
      std::int64_t test_k = 0;
      if (!r.empty() && !ParseInt64Local(r[0], test_k)) {
        continue;
      }
    }
    if (r.size() < 11U) {
      continue;
    }
    AuxSensorSample s;
    std::int64_t k = 0, ts = 0, sid = 0;
    if (!ParseInt64Local(r[0], k) ||
        !ParseInt64Local(r[1], ts) ||
        !ParseInt64Local(r[2], sid)) {
      continue;
    }
    s.sync_key = static_cast<std::uint64_t>(k);
    s.timestamp_ns = static_cast<std::uint64_t>(ts);
    s.sensor_id = static_cast<std::uint32_t>(sid);
    (void)ParseDoubleLocal(r[3], s.pos_x_mm);
    (void)ParseDoubleLocal(r[4], s.pos_y_mm);
    (void)ParseDoubleLocal(r[5], s.pos_z_mm);
    (void)ParseDoubleLocal(r[6], s.pitch_deg);
    (void)ParseDoubleLocal(r[7], s.roll_deg);
    (void)ParseDoubleLocal(r[8], s.yaw_deg);
    (void)ParseDoubleLocal(r[9], s.temp_c);
    (void)ParseDoubleLocal(r[10], s.pressure_kpa);
    impl_->rows.push_back(s);
  }
  if (impl_->rows.empty()) {
    error_out = "AuxCsvSource: no valid AuxSensorSample rows in '" + csv_path_ + "'";
    return false;
  }
  impl_->emitted = 0U;
  impl_->open = true;
  return true;
}

bool AuxCsvSource::NextBatch(BatchFrame& frame_out,
                             std::uint64_t& batch_id_out,
                             std::uint64_t& seq_no_out,
                             std::uint64_t& event_key_out,
                             bool& eof_out,
                             std::string& error_out) {
  if (!impl_->open) {
    error_out = "AuxCsvSource::NextBatch called while closed";
    return false;
  }
  if (!loop_ && impl_->emitted >= impl_->rows.size()) {
    eof_out = true;
    return true;
  }

  const auto& row = impl_->rows[impl_->emitted % impl_->rows.size()];
  auto& col = frame_out.MutableColumn<AuxSensorSample>(impl_->slot);
  col.clear_keep_capacity();
  col.push_back(row);
  if (row.timestamp_ns > 0U) {
    frame_out.set_timestamp_ns(row.timestamp_ns);
  }

  const std::uint64_t id = impl_->emitted++;
  batch_id_out = id;
  seq_no_out = id;
  event_key_out = loop_ ? id : row.sync_key;
  eof_out = false;
  return true;
}

void AuxCsvSource::Close() noexcept {
  if (impl_) {
    impl_->open = false;
  }
}

std::uint64_t AuxCsvSource::TotalBatchesRead() const noexcept {
  return impl_ ? impl_->emitted : 0U;
}

bool InspectDatFile(const std::string& path, DatInspectSummary& out, std::string& error_out) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs.is_open()) {
    error_out = "Failed to open .dat file: " + path;
    return false;
  }
  const auto sz = static_cast<std::size_t>(ifs.tellg());
  ifs.seekg(0, std::ios::beg);
  std::vector<std::byte> bytes(sz);
  if (sz > 0U) {
    ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(sz));
  }
  const auto scan = muon::wire::fx3::ScanFx3RawStream(
      muon::wire::fx3::ByteSpan{bytes.data(), bytes.size()}, 65536U);
  out.file_path = path;
  out.byte_size = sz;
  out.fx3_frames = scan.demux.usb_frames;
  out.status_frames = scan.demux.status_frames;
  out.crc_errors = scan.demux.crc_errors;
  out.continuity_gaps = scan.demux.continuity_gaps;
  out.timestamp_wraps = scan.demux.timestamp_wraps;
  out.observed_mode = scan.demux.observed_mode;
  return true;
}

std::shared_ptr<muon::pipeline::IDataSource> CreateDataSourceFromSpec(
    const muon::pipeline::SourceSpec& spec,
    std::string& error_out) {
  const std::string tag = spec.column_tag;
  const std::string ext = std::filesystem::path(spec.path).extension().string();
  if (spec.kind == "aux_csv") {
    return std::make_shared<AuxCsvSource>(spec.path, spec.loop,
                                          tag.empty() ? "aux.samples" : tag);
  }
  if (spec.kind == "edm" || ext == ".edm") {
    return std::make_shared<EdmFileSource>(spec.path);
  }
  if (spec.kind == "mcap" || ext == ".mcap") {
    return std::make_shared<McapFileSource>(spec.path, spec.batch_frames, "",
                                            tag.empty() ? "raw.bytes" : tag);
  }
  if (spec.kind == "raw_dat" || ext == ".dat" || spec.kind.empty()) {
    return std::make_shared<RawDatFileSource>(spec.path, spec.batch_frames, "",
                                              tag.empty() ? "raw.bytes" : tag);
  }
  error_out = "Unsupported data source kind '" + spec.kind + "' for path '" + spec.path + "'";
  return nullptr;
}

}  // namespace muon::io
