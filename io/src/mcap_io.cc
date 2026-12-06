#include "muon/io/mcap_io.hh"

#define MCAP_IMPLEMENTATION
#include <mcap/mcap.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <muon/wire/fx3/common.hh>
#include <muon/wire/fx3/stream_demuxer.hh>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>

#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/io/data_sinks.hh"

namespace muon::io {

namespace {

using namespace muon::edm;
using namespace muon::preprocess;

bool IsRawFramesTopic(std::string_view topic, std::string_view schema_name) noexcept {
  return topic == "/daq/raw_frames" || topic == "/raw_frames" || topic == "raw_frames" ||
         schema_name == "muon.daq.raw_bytes.v1" || schema_name == "muon.fx3.raw_frame";
}

bool IsControlStatusTopic(std::string_view topic) noexcept {
  return topic == "/daq/control_status" || topic == "/control_status";
}

}  // namespace

struct McapChunkSource::Impl {
  struct QueuedMsg {
    std::vector<std::byte> bytes;
    std::uint64_t log_time_ns{0};
    bool is_status{false};
  };
  std::deque<QueuedMsg> messages{};
  std::uint64_t seq{0};
  std::uint64_t offset{0};
  RawSourceMetadata meta{};
  std::string last_error{};
  bool open{false};
};

McapChunkSource::McapChunkSource(std::string mcap_path, std::string run_id_override)
    : mcap_path_(std::move(mcap_path)),
      run_id_override_(std::move(run_id_override)),
      impl_(std::make_unique<Impl>()) {}

McapChunkSource::~McapChunkSource() { Close(); }

bool McapChunkSource::Open() {
  Close();
  mcap::McapReader reader;
  const auto st = reader.open(mcap_path_);
  if (!st.ok()) {
    impl_->last_error = "Failed to open MCAP '" + mcap_path_ + "': " + st.message;
    return false;
  }
  (void)reader.readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);

  impl_->meta = RawSourceMetadata{};
  impl_->meta.mode = "mcap";
  impl_->meta.source_id = mcap_path_;
  impl_->meta.clock_policy = RawClockPolicy::kReplayRecordedTime;
  impl_->meta.run_id = run_id_override_;

  if (impl_->meta.run_id.empty()) {
    const auto md_range = reader.metadataIndexes().equal_range("muon.run_provenance");
    for (auto it = md_range.first; it != md_range.second; ++it) {
      mcap::Record rec;
      mcap::Metadata md;
      if (reader.dataSource() != nullptr &&
          mcap::McapReader::ReadRecord(*reader.dataSource(), it->second.offset, &rec).ok() &&
          mcap::McapReader::ParseMetadata(rec, &md).ok()) {
        auto r_it = md.metadata.find("run_id");
        if (r_it != md.metadata.end()) {
          impl_->meta.run_id = r_it->second;
          break;
        }
      }
    }
  }

  impl_->messages.clear();
  std::string prob_err;
  auto view = reader.readMessages([&](const mcap::Status& s) {
    if (!s.ok()) prob_err = s.message;
  });
  for (const auto& msg_view : view) {
    const auto& ch = *msg_view.channel;
    const std::string_view sch_name =
        msg_view.schema ? std::string_view(msg_view.schema->name) : std::string_view{};
    if (IsRawFramesTopic(ch.topic, sch_name) || IsControlStatusTopic(ch.topic)) {
      Impl::QueuedMsg qm;
      qm.bytes.assign(msg_view.message.data,
                      msg_view.message.data + msg_view.message.dataSize);
      qm.log_time_ns = msg_view.message.logTime;
      qm.is_status = IsControlStatusTopic(ch.topic);
      impl_->messages.push_back(std::move(qm));
    }
  }
  reader.close();
  impl_->seq = 0U;
  impl_->offset = 0U;
  impl_->open = true;
  return true;
}

void McapChunkSource::Close() noexcept {
  if (impl_) {
    impl_->messages.clear();
    impl_->open = false;
  }
}

RawReadStatus McapChunkSource::Read(RawStreamChunk& chunk_out, int /*timeout_ms*/) {
  if (!impl_->open) {
    impl_->last_error = "McapChunkSource not open";
    return RawReadStatus::kError;
  }
  while (!impl_->messages.empty() && impl_->messages.front().is_status) {
    impl_->messages.pop_front();
  }
  if (impl_->messages.empty()) {
    return RawReadStatus::kEndOfStream;
  }
  auto qm = std::move(impl_->messages.front());
  impl_->messages.pop_front();
  chunk_out = RawStreamChunk{};
  chunk_out.bytes = std::move(qm.bytes);
  chunk_out.sequence_no = impl_->seq++;
  chunk_out.stream_offset_bytes = impl_->offset;
  impl_->offset += chunk_out.bytes.size();
  chunk_out.observed_mono_ns = qm.log_time_ns;
  chunk_out.recorded_mono_ns = qm.log_time_ns;
  chunk_out.clock_policy = RawClockPolicy::kReplayRecordedTime;
  chunk_out.flags = (chunk_out.sequence_no == 0U) ? kRawChunkFlagRunStart : 0U;
  chunk_out.run_id = impl_->meta.run_id;
  chunk_out.source_id = mcap_path_;
  return RawReadStatus::kOk;
}

RawSourceMetadata McapChunkSource::metadata() const {
  return impl_ ? impl_->meta : RawSourceMetadata{};
}

std::string McapChunkSource::last_error() const {
  return impl_ ? impl_->last_error : std::string{};
}

struct McapFileSource::Impl {
  struct FramedBatch {
    std::vector<std::byte> bytes{};
    std::uint32_t frame_count{0};
    std::uint16_t first_frame_index{0};
    std::uint64_t stream_offset_bytes{0};
    std::uint64_t host_mono_ns{0};
  };
  SlotId slot{kInvalidSlotId};
  std::deque<FramedBatch> batches{};
  std::uint64_t batches_emitted{0};
  bool open{false};
};

McapFileSource::McapFileSource(std::string mcap_path,
                               std::size_t frames_per_batch,
                               std::string run_id_override,
                               std::string column_tag)
    : mcap_path_(std::move(mcap_path)),
      frames_per_batch_(frames_per_batch == 0U ? 64U : frames_per_batch),
      run_id_override_(std::move(run_id_override)),
      column_tag_(std::move(column_tag)),
      impl_(std::make_unique<Impl>()) {}

McapFileSource::~McapFileSource() { Close(); }

bool McapFileSource::DeclareOutputColumns(BatchSchema& schema,
                                          std::string_view owner_name,
                                          std::string& error_out) const {
  return schema.DeclareColumn(column_tag_, RawBytesSlice::kTypeName, owner_name, &error_out) !=
         kInvalidSlotId;
}

bool McapFileSource::Open(const BatchSchema& schema, std::string& error_out) {
  Close();
  impl_->slot = schema.FindSlot(column_tag_);
  if (impl_->slot == kInvalidSlotId) {
    error_out = "McapFileSource: schema missing '" + column_tag_ + "'";
    return false;
  }

  mcap::McapReader reader;
  const auto st = reader.open(mcap_path_);
  if (!st.ok()) {
    error_out = "McapFileSource: failed to open '" + mcap_path_ + "': " + st.message;
    return false;
  }
  (void)reader.readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);

  muon::wire::fx3::Fx3StreamDemuxer demuxer;
  Impl::FramedBatch current{};
  std::uint64_t byte_cursor = 0U;

  struct Sink final : muon::wire::fx3::IDemuxSink {
    Impl& im;
    Impl::FramedBatch& cur;
    std::uint64_t& cursor;
    std::size_t target;

    Sink(Impl& i, Impl::FramedBatch& c, std::uint64_t& cur_off, std::size_t t)
        : im(i), cur(c), cursor(cur_off), target(t) {}

    void FlushCur() {
      if (cur.frame_count > 0U && !cur.bytes.empty()) {
        im.batches.push_back(std::move(cur));
        cur = Impl::FramedBatch{};
      }
    }

    void OnControlStatusBytes(muon::wire::fx3::ByteSpan bytes, std::uint64_t) override {
      cursor += bytes.size;
    }

    void OnAcquisitionFrame(muon::wire::fx3::ByteSpan bytes,
                            const muon::wire::fx3::DemuxFrameMeta& meta,
                            std::uint64_t obs_ns) override {
      if (cur.frame_count == 0U) {
        cur.first_frame_index = meta.frame_index;
        cur.stream_offset_bytes = cursor;
        cur.host_mono_ns = obs_ns;
      }
      cur.bytes.insert(cur.bytes.end(), bytes.data, bytes.data + bytes.size);
      ++cur.frame_count;
      cursor += bytes.size;
      if (cur.frame_count >= target) {
        FlushCur();
      }
    }
  } sink(*impl_, current, byte_cursor, frames_per_batch_);

  auto view = reader.readMessages([](const mcap::Status&) {});
  for (const auto& msg_view : view) {
    const auto& ch = *msg_view.channel;
    const std::string_view sch_name =
        msg_view.schema ? std::string_view(msg_view.schema->name) : std::string_view{};
    if (IsRawFramesTopic(ch.topic, sch_name)) {
      demuxer.IngestChunk(
          muon::wire::fx3::ByteSpan{msg_view.message.data, msg_view.message.dataSize},
          msg_view.message.logTime, sink);
    }
  }
  demuxer.FinishStream();
  sink.FlushCur();
  reader.close();

  impl_->batches_emitted = 0U;
  impl_->open = true;
  return true;
}

bool McapFileSource::NextBatch(BatchFrame& frame_out,
                               std::uint64_t& batch_id_out,
                               std::uint64_t& seq_no_out,
                               std::uint64_t& event_key_out,
                               bool& eof_out,
                               std::string& error_out) {
  if (!impl_->open) {
    error_out = "McapFileSource::NextBatch called while closed";
    return false;
  }
  if (impl_->batches.empty()) {
    eof_out = true;
    return true;
  }

  auto batch = std::move(impl_->batches.front());
  impl_->batches.pop_front();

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

void McapFileSource::Close() noexcept {
  if (impl_) {
    impl_->batches.clear();
    impl_->open = false;
  }
}

std::uint64_t McapFileSource::TotalBatchesRead() const noexcept {
  return impl_ ? impl_->batches_emitted : 0U;
}

struct McapFileSink::Impl {
  mcap::McapWriter writer{};
  const BatchSchema* schema{nullptr};
  mcap::ChannelId raw_channel_id{0};
  mcap::ChannelId summary_channel_id{0};
  std::uint32_t seq{0};
  bool open{false};
};

McapFileSink::McapFileSink(std::string mcap_path, std::string run_id)
    : mcap_path_(std::move(mcap_path)),
      run_id_(std::move(run_id)),
      impl_(std::make_unique<Impl>()) {}

McapFileSink::~McapFileSink() {
  std::string err;
  (void)Close(err);
}

bool McapFileSink::Open(const BatchSchema& schema, std::string& error_out) {
  impl_->schema = &schema;
  mcap::McapWriterOptions opts("mcap.v1");
  opts.compression = mcap::Compression::Zstd;
  opts.chunkSize = 262144U;
  const auto st = impl_->writer.open(mcap_path_, opts);
  if (!st.ok()) {
    error_out = "McapFileSink: failed to open '" + mcap_path_ + "': " + st.message;
    return false;
  }

  mcap::Schema raw_schema("muon.daq.raw_bytes.v1", "", "");
  impl_->writer.addSchema(raw_schema);
  mcap::Channel raw_ch("/daq/raw_frames", "raw", raw_schema.id);
  impl_->writer.addChannel(raw_ch);
  impl_->raw_channel_id = raw_ch.id;

  mcap::Schema sum_schema("muon.core.BatchSummary.v1", "jsonschema", "{}");
  impl_->writer.addSchema(sum_schema);
  mcap::Channel sum_ch("/core/summary", "json", sum_schema.id);
  impl_->writer.addChannel(sum_ch);
  impl_->summary_channel_id = sum_ch.id;

  mcap::Metadata prov;
  prov.name = "muon.run_provenance";
  prov.metadata["format_id"] = "mcap.v1";
  prov.metadata["run_id"] = run_id_;
  prov.metadata["target_id"] = "fx3/gen1";
  (void)impl_->writer.write(prov);

  impl_->seq = 0U;
  impl_->open = true;
  return true;
}

bool McapFileSink::Consume(const BatchFrame& frame, std::string& error_out) {
  if (!impl_->open || impl_->schema == nullptr) {
    error_out = "McapFileSink not open";
    return false;
  }
  const auto now_ns = frame.timestamp_ns() > 0U
                            ? frame.timestamp_ns()
                            : static_cast<std::uint64_t>(
                                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count());

  // Write raw frame slices if present.
  const auto raw_slot = impl_->schema->FindSlot("raw.bytes");
  if (raw_slot != kInvalidSlotId && frame.SlotWritten(raw_slot)) {
    const auto& raw_col = frame.ConstColumn<RawBytesSlice>(raw_slot);
    for (const auto& sl : raw_col.rows()) {
      const std::byte* ptr = raw_col.bytes_at(sl.byte_offset, sl.byte_length);
      if (ptr != nullptr && sl.byte_length > 0U) {
        mcap::Message msg;
        msg.channelId = impl_->raw_channel_id;
        msg.sequence = impl_->seq++;
        msg.logTime = sl.host_mono_ns > 0U ? sl.host_mono_ns : now_ns;
        msg.publishTime = msg.logTime;
        msg.data = ptr;
        msg.dataSize = sl.byte_length;
        const auto wst = impl_->writer.write(msg);
        if (!wst.ok()) {
          error_out = "McapFileSink raw write failed: " + wst.message;
          return false;
        }
      }
    }
  }

  const std::string line = FormatBatchFrameSummaryJson(frame, *impl_->schema, false);
  mcap::Message smsg;
  smsg.channelId = impl_->summary_channel_id;
  smsg.sequence = impl_->seq++;
  smsg.logTime = now_ns;
  smsg.publishTime = now_ns;
  smsg.data = reinterpret_cast<const std::byte*>(line.data());
  smsg.dataSize = line.size();
  const auto sst = impl_->writer.write(smsg);
  if (!sst.ok()) {
    error_out = "McapFileSink summary write failed: " + sst.message;
    return false;
  }
  return true;
}

bool McapFileSink::Close(std::string& /*error_out*/) {
  if (impl_ && impl_->open) {
    impl_->writer.close();
    impl_->open = false;
  }
  return true;
}

bool ConvertDatToMcap(const std::string& dat_path,
                      const std::string& mcap_path,
                      const std::string& run_id,
                      std::size_t frames_per_message,
                      std::string& error_out) {
  std::ifstream ifs(dat_path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "ConvertDatToMcap: failed to open '" + dat_path + "'";
    return false;
  }

  mcap::McapWriterOptions opts("mcap.v1");
  opts.compression = mcap::Compression::Zstd;
  opts.chunkSize = 262144U;
  mcap::McapWriter writer;
  const auto ost = writer.open(mcap_path, opts);
  if (!ost.ok()) {
    error_out = "ConvertDatToMcap: failed to open '" + mcap_path + "': " + ost.message;
    return false;
  }

  mcap::Schema raw_schema("muon.daq.raw_bytes.v1", "", "");
  writer.addSchema(raw_schema);
  mcap::Channel raw_ch("/daq/raw_frames", "raw", raw_schema.id);
  writer.addChannel(raw_ch);

  mcap::Schema ctl_schema("muon.daq.control_status.v1", "", "");
  writer.addSchema(ctl_schema);
  mcap::Channel ctl_ch("/daq/control_status", "raw", ctl_schema.id);
  writer.addChannel(ctl_ch);

  mcap::Metadata prov;
  prov.name = "muon.run_provenance";
  prov.metadata["format_id"] = "mcap.v1";
  prov.metadata["run_id"] = run_id.empty() ? std::filesystem::path(dat_path).stem().string() : run_id;
  prov.metadata["target_id"] = "fx3/gen1";
  prov.metadata["source_file"] = dat_path;
  (void)writer.write(prov);

  const std::size_t batch_lim = (frames_per_message == 0U) ? 32U : frames_per_message;
  muon::wire::fx3::Fx3StreamDemuxer demuxer;
  struct Sink final : muon::wire::fx3::IDemuxSink {
    mcap::McapWriter& w;
    mcap::ChannelId raw_cid;
    mcap::ChannelId ctl_cid;
    std::size_t lim;
    std::vector<std::byte> buf{};
    std::size_t buffered_frames{0};
    std::uint32_t seq{0};
    std::uint64_t ts_ns{1700000000000000000ULL};
    std::string err{};

    Sink(mcap::McapWriter& wr, mcap::ChannelId rc, mcap::ChannelId cc, std::size_t l)
        : w(wr), raw_cid(rc), ctl_cid(cc), lim(l) {}

    void FlushRaw() {
      if (buf.empty()) return;
      mcap::Message msg;
      msg.channelId = raw_cid;
      msg.sequence = seq++;
      msg.logTime = ts_ns;
      msg.publishTime = ts_ns;
      ts_ns += 100000ULL;
      msg.data = buf.data();
      msg.dataSize = buf.size();
      const auto st = w.write(msg);
      if (!st.ok() && err.empty()) err = st.message;
      buf.clear();
      buffered_frames = 0U;
    }

    void OnControlStatusBytes(muon::wire::fx3::ByteSpan frame, std::uint64_t) override {
      mcap::Message msg;
      msg.channelId = ctl_cid;
      msg.sequence = seq++;
      msg.logTime = ts_ns;
      msg.publishTime = ts_ns;
      msg.data = frame.data;
      msg.dataSize = frame.size;
      const auto st = w.write(msg);
      if (!st.ok() && err.empty()) err = st.message;
    }

    void OnAcquisitionFrame(muon::wire::fx3::ByteSpan frame,
                            const muon::wire::fx3::DemuxFrameMeta&,
                            std::uint64_t) override {
      buf.insert(buf.end(), frame.data, frame.data + frame.size);
      if (++buffered_frames >= lim) {
        FlushRaw();
      }
    }
  } sink(writer, raw_ch.id, ctl_ch.id, batch_lim);

  std::vector<std::byte> io_buf(262144U);
  while (ifs.good()) {
    ifs.read(reinterpret_cast<char*>(io_buf.data()),
             static_cast<std::streamsize>(io_buf.size()));
    const auto got = static_cast<std::size_t>(ifs.gcount());
    if (got == 0U) break;
    demuxer.IngestChunk(muon::wire::fx3::ByteSpan{io_buf.data(), got}, 0U, sink);
  }
  demuxer.FinishStream();
  sink.FlushRaw();
  writer.close();

  if (!sink.err.empty()) {
    error_out = "ConvertDatToMcap write error: " + sink.err;
    return false;
  }
  return true;
}

bool InspectMcapFile(const std::string& mcap_path,
                     McapInspectSummary& out,
                     std::string& error_out) {
  std::error_code ec;
  out = McapInspectSummary{};
  out.file_path = mcap_path;
  out.byte_size = static_cast<std::uint64_t>(std::filesystem::file_size(mcap_path, ec));

  mcap::McapReader reader;
  const auto st = reader.open(mcap_path);
  if (!st.ok()) {
    error_out = "InspectMcapFile failed to open '" + mcap_path + "': " + st.message;
    return false;
  }
  (void)reader.readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);
  if (reader.header().has_value()) {
    out.format_id = reader.header()->profile;
  }
  const auto md_range = reader.metadataIndexes().equal_range("muon.run_provenance");
  for (auto it = md_range.first; it != md_range.second; ++it) {
    mcap::Record rec;
    mcap::Metadata md;
    if (reader.dataSource() != nullptr &&
        mcap::McapReader::ReadRecord(*reader.dataSource(), it->second.offset, &rec).ok() &&
        mcap::McapReader::ParseMetadata(rec, &md).ok()) {
      if (auto rit = md.metadata.find("run_id"); rit != md.metadata.end()) {
        out.run_id = rit->second;
      }
    }
  }

  std::set<std::string> topic_set;
  muon::wire::fx3::Fx3StreamDemuxer demuxer;
  struct CounterSink final : muon::wire::fx3::IDemuxSink {
    std::uint64_t& frames;
    explicit CounterSink(std::uint64_t& f) : frames(f) {}
    void OnControlStatusBytes(muon::wire::fx3::ByteSpan, std::uint64_t) override {}
    void OnAcquisitionFrame(muon::wire::fx3::ByteSpan,
                            const muon::wire::fx3::DemuxFrameMeta&,
                            std::uint64_t) override {
      ++frames;
    }
  } csink(out.fx3_frames);

  auto view = reader.readMessages([](const mcap::Status&) {});
  for (const auto& mv : view) {
    ++out.total_messages;
    topic_set.insert(mv.channel->topic);
    const std::string_view sch_name =
        mv.schema ? std::string_view(mv.schema->name) : std::string_view{};
    if (IsRawFramesTopic(mv.channel->topic, sch_name)) {
      ++out.raw_frame_messages;
      out.raw_bytes_total += mv.message.dataSize;
      demuxer.IngestChunk(
          muon::wire::fx3::ByteSpan{mv.message.data, mv.message.dataSize}, 0U, csink);
    }
  }
  demuxer.FinishStream();
  reader.close();
  out.topics.assign(topic_set.begin(), topic_set.end());
  return true;
}

}  // namespace muon::io
