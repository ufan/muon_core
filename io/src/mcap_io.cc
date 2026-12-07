#include "muon/io/mcap_io.hh"

#define MCAP_IMPLEMENTATION
#include <mcap/mcap.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/raw_stream_framer.hh"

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
  SlotId slot{kInvalidSlotId};
  std::deque<FramedRawChunk> batches{};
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

  auto framer = RawStreamFramerRegistry::Instance().Create("fx3_raw");
  if (!framer) {
    error_out = "McapFileSource: missing 'fx3_raw' stream framer";
    return false;
  }
  std::uint64_t base_utc = ParseRunStartUtcNsFromPath(mcap_path_);
  framer->Reset();
  framer->SetMaxFramesPerBatch(frames_per_batch_);
  framer->SetBaseTimestampUtcNs(base_utc);

  auto view = reader.readMessages([](const mcap::Status&) {});
  for (const auto& msg_view : view) {
    const auto& ch = *msg_view.channel;
    const std::string_view sch_name =
        msg_view.schema ? std::string_view(msg_view.schema->name) : std::string_view{};
    if (IsRawFramesTopic(ch.topic, sch_name)) {
      if (base_utc == 0U && msg_view.message.logTime > 1000000000000000000ULL) {
        base_utc = msg_view.message.logTime;
        framer->SetBaseTimestampUtcNs(base_utc);
      }
      std::vector<FramedRawChunk> chunks;
      framer->IngestBytes(msg_view.message.data, msg_view.message.dataSize,
                          msg_view.message.logTime, chunks);
      for (auto& ck : chunks) {
        if (!ck.is_control_status) {
          impl_->batches.push_back(std::move(ck));
        }
      }
    }
  }
  {
    std::vector<FramedRawChunk> tail;
    framer->Finish(tail);
    for (auto& ck : tail) {
      if (!ck.is_control_status) {
        impl_->batches.push_back(std::move(ck));
      }
    }
  }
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
  struct EdmColTopic {
    ColumnSpec spec{};
    mcap::ChannelId channel_id{0};
  };
  mcap::McapWriter writer{};
  const BatchSchema* schema{nullptr};
  std::unordered_set<std::string> filter_set{};
  bool emit_raw{true};
  mcap::ChannelId raw_channel_id{0};
  mcap::ChannelId summary_channel_id{0};
  std::vector<EdmColTopic> edm_channels{};
  std::uint32_t seq{0};
  bool open{false};
};

McapFileSink::McapFileSink(std::string mcap_path,
                           std::string run_id,
                           std::vector<std::string> columns_filter)
    : mcap_path_(std::move(mcap_path)),
      run_id_(std::move(run_id)),
      columns_filter_(std::move(columns_filter)),
      impl_(std::make_unique<Impl>()) {}

McapFileSink::~McapFileSink() {
  std::string err;
  (void)Close(err);
}

bool McapFileSink::Open(const BatchSchema& schema, std::string& error_out) {
  impl_->schema = &schema;
  impl_->filter_set.clear();
  for (const auto& c : columns_filter_) {
    impl_->filter_set.insert(c);
  }
  const bool has_filter = !impl_->filter_set.empty();
  impl_->emit_raw = !has_filter || impl_->filter_set.count("raw.bytes") > 0U;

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

  mcap::Schema col_schema("muon.edm.ReflectiveJson.v1", "jsonschema", "{}");
  impl_->writer.addSchema(col_schema);
  impl_->edm_channels.clear();
  for (const auto& sp : schema.specs()) {
    if (has_filter && impl_->filter_set.count(sp.tag) == 0U) {
      continue;
    }
    if (sp.tag == "raw.bytes") {
      continue;
    }
    mcap::Channel col_ch("/edm/" + sp.tag, "json", col_schema.id);
    impl_->writer.addChannel(col_ch);
    impl_->edm_channels.push_back(Impl::EdmColTopic{sp, col_ch.id});
  }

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

  // Write raw frame slices if present and selected.
  if (impl_->emit_raw) {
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
  }

  for (const auto& ec : impl_->edm_channels) {
    if (!frame.SlotWritten(ec.spec.slot)) {
      continue;
    }
    const std::string col_json = FormatBatchColumnJson(frame, ec.spec, 0U);
    mcap::Message cmsg;
    cmsg.channelId = ec.channel_id;
    cmsg.sequence = impl_->seq++;
    cmsg.logTime = now_ns;
    cmsg.publishTime = now_ns;
    cmsg.data = reinterpret_cast<const std::byte*>(col_json.data());
    cmsg.dataSize = col_json.size();
    const auto cst = impl_->writer.write(cmsg);
    if (!cst.ok()) {
      error_out = "McapFileSink edm column write failed on '" + ec.spec.tag + "': " + cst.message;
      return false;
    }
  }

  const std::string line =
      FormatBatchFrameSummaryJson(frame, *impl_->schema, false, columns_filter_);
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
                      std::string& error_out,
                      std::uint64_t start_utc_ns) {
  std::ifstream ifs(dat_path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "ConvertDatToMcap: failed to open '" + dat_path + "'";
    return false;
  }

  auto framer = RawStreamFramerRegistry::Instance().Create("fx3_raw");
  if (!framer) {
    error_out = "ConvertDatToMcap: missing 'fx3_raw' stream framer";
    return false;
  }
  const std::uint64_t base_utc_ns =
      (start_utc_ns > 0U) ? start_utc_ns : ParseRunStartUtcNsFromPath(dat_path);
  framer->Reset();
  framer->SetMaxFramesPerBatch(frames_per_message == 0U ? 32U : frames_per_message);
  framer->SetBaseTimestampUtcNs(base_utc_ns);
  framer->SetEmitControlStatus(true);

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
  prov.metadata["framer"] = "fx3_raw";
  if (base_utc_ns > 0U) {
    prov.metadata["start_utc_ns"] = std::to_string(base_utc_ns);
  }
  (void)writer.write(prov);

  std::uint32_t seq = 0U;
  auto write_chunks = [&](const std::vector<FramedRawChunk>& chunks) -> bool {
    for (const auto& ck : chunks) {
      if (ck.bytes.empty()) continue;
      mcap::Message msg;
      msg.channelId = ck.is_control_status ? ctl_ch.id : raw_ch.id;
      msg.sequence = seq++;
      msg.logTime = ck.timestamp_ns;
      msg.publishTime = ck.timestamp_ns;
      msg.data = ck.bytes.data();
      msg.dataSize = ck.bytes.size();
      const auto st = writer.write(msg);
      if (!st.ok()) {
        error_out = "ConvertDatToMcap write error: " + st.message;
        return false;
      }
    }
    return true;
  };

  std::vector<std::byte> io_buf(262144U);
  while (ifs.good()) {
    ifs.read(reinterpret_cast<char*>(io_buf.data()),
             static_cast<std::streamsize>(io_buf.size()));
    const auto got = static_cast<std::size_t>(ifs.gcount());
    if (got == 0U) break;
    std::vector<FramedRawChunk> chunks;
    framer->IngestBytes(io_buf.data(), got, 0U, chunks);
    if (!write_chunks(chunks)) {
      writer.close();
      return false;
    }
  }
  {
    std::vector<FramedRawChunk> tail;
    framer->Finish(tail);
    if (!write_chunks(tail)) {
      writer.close();
      return false;
    }
  }
  writer.close();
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
  auto framer = RawStreamFramerRegistry::Instance().Create("fx3_raw");
  if (framer) {
    framer->Reset();
    framer->SetMaxFramesPerBatch(1U);
  }

  auto view = reader.readMessages([](const mcap::Status&) {});
  for (const auto& mv : view) {
    ++out.total_messages;
    topic_set.insert(mv.channel->topic);
    const std::string_view sch_name =
        mv.schema ? std::string_view(mv.schema->name) : std::string_view{};
    if (IsRawFramesTopic(mv.channel->topic, sch_name)) {
      ++out.raw_frame_messages;
      out.raw_bytes_total += mv.message.dataSize;
      if (framer) {
        std::vector<FramedRawChunk> ignored;
        framer->IngestBytes(mv.message.data, mv.message.dataSize, 0U, ignored);
      }
    }
  }
  if (framer) {
    std::vector<FramedRawChunk> tail;
    framer->Finish(tail);
    out.fx3_frames = framer->total_frames_read();
  }
  reader.close();
  out.topics.assign(topic_set.begin(), topic_set.end());
  return true;
}

}  // namespace muon::io
