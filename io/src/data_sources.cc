#include "muon/io/data_sources.hh"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <muon/wire/fx3/common.hh>
#include <muon/wire/fx3/stream_demuxer.hh>
#include <sstream>
#include <vector>

#include "muon/conditions/tabular_csv.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/io/edm_io.hh"
#include "muon/io/mcap_io.hh"

namespace muon::io {

namespace {

using namespace muon::edm;

struct FramedBatch {
  std::vector<std::byte> bytes{};
  std::uint32_t frame_count{0};
  std::uint16_t first_frame_index{0};
  std::uint64_t stream_offset_bytes{0};
  std::uint64_t host_mono_ns{0};
};

}  // namespace

struct RawDatFileSource::Impl {
  std::ifstream ifs{};
  SlotId slot{kInvalidSlotId};
  muon::wire::fx3::Fx3StreamDemuxer demuxer{};
  std::deque<FramedBatch> queue{};
  FramedBatch current{};
  std::uint64_t byte_cursor{0};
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
  impl_->demuxer.Reset();
  impl_->queue.clear();
  impl_->current = FramedBatch{};
  impl_->byte_cursor = 0U;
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
  if (!impl_->open) {
    error_out = "RawDatFileSource::NextBatch called while closed";
    return false;
  }

  struct Sink final : muon::wire::fx3::IDemuxSink {
    Impl& im;
    std::size_t target_frames;
    Sink(Impl& i, std::size_t tf) : im(i), target_frames(tf) {}

    void FlushCurrent() {
      if (im.current.frame_count > 0U && !im.current.bytes.empty()) {
        im.queue.push_back(std::move(im.current));
        im.current = FramedBatch{};
      }
    }

    void OnControlStatusBytes(muon::wire::fx3::ByteSpan bytes, std::uint64_t) override {
      ++im.status_skipped;
      im.byte_cursor += bytes.size;
    }

    void OnAcquisitionFrame(muon::wire::fx3::ByteSpan bytes,
                            const muon::wire::fx3::DemuxFrameMeta& meta,
                            std::uint64_t obs_ns) override {
      if (im.current.frame_count == 0U) {
        im.current.first_frame_index = meta.frame_index;
        im.current.stream_offset_bytes = im.byte_cursor;
        im.current.host_mono_ns = obs_ns;
      }
      im.current.bytes.insert(im.current.bytes.end(), bytes.data, bytes.data + bytes.size);
      ++im.current.frame_count;
      ++im.fx3_frames_read;
      im.byte_cursor += bytes.size;
      if (im.current.frame_count >= target_frames) {
        FlushCurrent();
      }
    }
  } sink(*impl_, frames_per_batch_);

  std::vector<std::byte> io_buf(262144U);
  while (impl_->queue.empty() && !impl_->file_eof) {
    impl_->ifs.read(reinterpret_cast<char*>(io_buf.data()),
                    static_cast<std::streamsize>(io_buf.size()));
    const auto got = static_cast<std::size_t>(impl_->ifs.gcount());
    const auto now_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (got > 0U) {
      impl_->demuxer.IngestChunk(muon::wire::fx3::ByteSpan{io_buf.data(), got}, now_ns, sink);
    }
    if (got < io_buf.size() || impl_->ifs.eof()) {
      impl_->demuxer.FinishStream();
      sink.FlushCurrent();
      impl_->file_eof = true;
    }
  }

  if (impl_->queue.empty()) {
    eof_out = true;
    return true;
  }

  FramedBatch batch = std::move(impl_->queue.front());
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
  slice.recorded_mono_ns = batch.host_mono_ns;
  slice.first_frame_index = batch.first_frame_index;
  slice.frame_count = batch.frame_count;
  raw_col.push_back(slice);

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
  std::ostringstream oss;
  oss << ifs.rdbuf();
  muon::conditions::TabularCsvDocument doc;
  if (!muon::conditions::ParseTabularCsv(oss.str(), {}, doc, error_out, true)) {
    return false;
  }

  impl_->rows.clear();
  for (const auto& r : doc.rows) {
    if (r.size() < 11U) {
      continue;
    }
    AuxSensorSample s;
    std::int64_t k = 0, ts = 0, sid = 0;
    if (!muon::conditions::ParseInt64Classic(r[0], k) ||
        !muon::conditions::ParseInt64Classic(r[1], ts) ||
        !muon::conditions::ParseInt64Classic(r[2], sid)) {
      continue;
    }
    s.sync_key = static_cast<std::uint64_t>(k);
    s.timestamp_ns = static_cast<std::uint64_t>(ts);
    s.sensor_id = static_cast<std::uint32_t>(sid);
    (void)muon::conditions::ParseDoubleClassic(r[3], s.pos_x_mm);
    (void)muon::conditions::ParseDoubleClassic(r[4], s.pos_y_mm);
    (void)muon::conditions::ParseDoubleClassic(r[5], s.pos_z_mm);
    (void)muon::conditions::ParseDoubleClassic(r[6], s.pitch_deg);
    (void)muon::conditions::ParseDoubleClassic(r[7], s.roll_deg);
    (void)muon::conditions::ParseDoubleClassic(r[8], s.yaw_deg);
    (void)muon::conditions::ParseDoubleClassic(r[9], s.temp_c);
    (void)muon::conditions::ParseDoubleClassic(r[10], s.pressure_kpa);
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
