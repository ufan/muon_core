#include "muon/daq/persistence/raw_segment.hh"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <ostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#define MCAP_IMPLEMENTATION
#include <mcap/mcap.hpp>

#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/persistence/sha256.hh"

namespace muon::daq {

namespace {

// POSIX file writer guardrail: Foxglove's built-in mcap::FileWriter::flush() only calls
// std::fflush(), NOT ::fdatasync(). PosixSyncFileWriter persists chunks durably to storage.
class PosixSyncFileWriter final : public mcap::IWritable {
 public:
  explicit PosixSyncFileWriter(bool enable_fdatasync) noexcept
      : enable_fdatasync_(enable_fdatasync) {}

  ~PosixSyncFileWriter() override { end(); }

  bool Open(const std::string& path) {
    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    written_ = 0;
    io_error_ = (fd_ < 0);
    hasher_.Reset();
    return fd_ >= 0;
  }

  void handleWrite(const std::byte* data, std::uint64_t size) override {
    if (fd_ < 0 || io_error_ || size == 0) {
      return;
    }
    const auto* ptr = reinterpret_cast<const std::uint8_t*>(data);
    std::uint64_t remaining = size;
    while (remaining > 0) {
      const ssize_t n = ::write(fd_, ptr, static_cast<std::size_t>(remaining));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        io_error_ = true;
        return;
      }
      hasher_.Update(ptr, static_cast<std::size_t>(n));
      ptr += n;
      remaining -= static_cast<std::uint64_t>(n);
      written_ += static_cast<std::uint64_t>(n);
    }
  }

  void flush() override {
    if (fd_ >= 0 && enable_fdatasync_) {
      if (::fdatasync(fd_) != 0) {
        io_error_ = true;
      }
    }
  }

  void end() override {
    if (fd_ >= 0) {
      flush();
      ::close(fd_);
      fd_ = -1;
    }
  }

  [[nodiscard]] std::uint64_t size() const override { return written_; }
  [[nodiscard]] bool ok() const noexcept { return !io_error_; }
  [[nodiscard]] const std::string& FinalizeSha256Hex() { return hasher_.FinalHex(); }

 private:
  int fd_{-1};
  std::uint64_t written_{0};
  bool enable_fdatasync_{true};
  bool io_error_{false};
  Sha256Hasher hasher_{};
};

class OstreamWritable final : public mcap::IWritable {
 public:
  explicit OstreamWritable(std::ostream& out) noexcept : out_(out) {}

  void handleWrite(const std::byte* data, std::uint64_t size) override {
    if (size == 0) {
      return;
    }
    out_.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    if (out_) {
      hasher_.Update(data, static_cast<std::size_t>(size));
      written_ += size;
    }
  }

  void flush() override { out_.flush(); }
  void end() override { out_.flush(); }
  [[nodiscard]] std::uint64_t size() const override { return written_; }
  [[nodiscard]] bool ok() const noexcept { return static_cast<bool>(out_); }
  [[nodiscard]] const std::string& FinalizeSha256Hex() { return hasher_.FinalHex(); }

 private:
  std::ostream& out_;
  std::uint64_t written_{0};
  Sha256Hasher hasher_{};
};

class SpanReadable final : public mcap::IReadable {
 public:
  explicit SpanReadable(ByteSpan span) noexcept : span_(span) {}

  [[nodiscard]] std::uint64_t size() const override { return span_.size; }

  std::uint64_t read(std::byte** output, std::uint64_t offset, std::uint64_t read_size) override {
    if (offset >= span_.size || read_size == 0) {
      *output = nullptr;
      return 0;
    }
    const std::uint64_t avail = span_.size - offset;
    const std::uint64_t n = (read_size < avail) ? read_size : avail;
    *output = const_cast<std::byte*>(span_.data + offset);
    return n;
  }

 private:
  ByteSpan span_;
};

class ScopedFd {
 public:
  explicit ScopedFd(int fd = -1) noexcept : fd_(fd) {}
  ~ScopedFd() { Reset(); }

  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;

  [[nodiscard]] int get() const noexcept { return fd_; }
  [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

  void Reset(int fd = -1) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

 private:
  int fd_{-1};
};

// Streaming POSIX pread IReadable wrapper: keeps peak RAM bounded to the largest single MCAP
// record/chunk instead of loading multi-hundred-MB segments into a contiguous vector.
class PosixPreadReadable final : public mcap::IReadable {
 public:
  PosixPreadReadable(int fd, std::uint64_t file_size) noexcept : fd_(fd), size_(file_size) {}

  [[nodiscard]] std::uint64_t size() const override { return size_; }

  std::uint64_t read(std::byte** output, std::uint64_t offset, std::uint64_t read_size) override {
    if (fd_ < 0 || offset >= size_ || read_size == 0) {
      *output = nullptr;
      return 0;
    }
    const std::uint64_t avail = size_ - offset;
    const std::uint64_t want = (read_size < avail) ? read_size : avail;
    if (want > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
      *output = nullptr;
      return 0;
    }
    const std::size_t target = static_cast<std::size_t>(want);
    if (buffer_.size() < target) {
      buffer_.resize(target);
    }

    std::size_t got = 0;
    while (got < target) {
      const ssize_t n = ::pread(
          fd_, buffer_.data() + got, target - got, static_cast<off_t>(offset + got));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (n == 0) {
        break;
      }
      got += static_cast<std::size_t>(n);
    }
    *output = (got > 0) ? buffer_.data() : nullptr;
    return static_cast<std::uint64_t>(got);
  }

 private:
  int fd_{-1};
  std::uint64_t size_{0};
  std::vector<std::byte> buffer_{};
};

struct LegacyDemuxAdapter final : IDemuxSink {
  IRawSegmentSink& target;
  RawSegmentSummary& sum;
  explicit LegacyDemuxAdapter(IRawSegmentSink& t, RawSegmentSummary& s) : target(t), sum(s) {}

  void OnControlStatusBytes(ByteSpan frame, TimePoint) override {
    if (target.ShouldStop()) {
      return;
    }
    ++sum.status_records;
    target.OnStatusRecord(frame, 0);
  }

  void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta& meta, TimePoint) override {
    if (target.ShouldStop()) {
      return;
    }
    ++sum.data_chunks;
    sum.total_raw_bytes += frame.size;
    target.OnRawDataChunk(frame,
                          0,
                          meta.frame_index,
                          1,
                          kRawSegFlagStartsOnFrameBoundary | kRawSegFlagEndsOnFrameBoundary);
  }
};

std::string EncodeProvenanceSummary(const mcap::KeyValueMap& kv) {
  std::ostringstream oss;
  const std::array<const char*, 15> ordered_keys = {
      "format_id",
      "run_id",
      "target_id",
      "device_id",
      "boot_id",
      "core_git_sha",
      "conditions_snapshot_id",
      "conditions_content_sha256",
      "campaign_id",
      "run_type",
      "trigger_threshold_config_sha256",
      "threshold_epoch_id",
      "started_utc_ns",
      "started_mono_ns",
      "started_sync_state",
  };
  for (const char* key : ordered_keys) {
    auto it = kv.find(key);
    if (it != kv.end()) {
      oss << key << "=" << it->second << "\n";
    }
  }
  return oss.str();
}

nlohmann::json EncodeParseDiagnosticsJson(const ParseDiagnosticsRecord& d) {
  return nlohmann::json{
      {"schema_version", 1},
      {"frame_index", d.frame_index},
      {"device_timestamp_ticks", d.device_timestamp_ticks},
      {"unwrapped_ticks", d.unwrapped_ticks},
      {"byte_length", d.byte_length},
      {"crc_ok", d.crc_ok},
      {"sync_ok", d.sync_ok},
      {"chip_frame_count", d.chip_frame_count},
      {"hit_count", d.hit_count},
      {"temp_raw", d.temp_raw},
      {"vt_raw", d.vt_raw},
      {"sr_raw", d.sr_raw},
      {"cr0_raw", d.cr0_raw},
      {"cr1_raw", d.cr1_raw},
      {"error_flags", d.error_flags},
      {"observed_at_mono_ns", d.observed_at_mono_ns},
  };
}

bool DecodeParseDiagnosticsJson(ByteSpan payload, ParseDiagnosticsRecord& out) {
  try {
    const auto j = nlohmann::json::parse(
        reinterpret_cast<const char*>(payload.data),
        reinterpret_cast<const char*>(payload.data + payload.size));
    out.frame_index = j.value("frame_index", std::uint16_t{0});
    out.device_timestamp_ticks = j.value("device_timestamp_ticks", std::uint32_t{0});
    out.unwrapped_ticks = j.value("unwrapped_ticks", std::uint64_t{0});
    out.byte_length = j.value("byte_length", std::uint32_t{0});
    out.crc_ok = j.value("crc_ok", false);
    out.sync_ok = j.value("sync_ok", false);
    out.chip_frame_count = j.value("chip_frame_count", std::uint32_t{0});
    out.hit_count = j.value("hit_count", std::uint32_t{0});
    out.temp_raw = j.value("temp_raw", std::uint16_t{0});
    out.vt_raw = j.value("vt_raw", std::uint16_t{0});
    out.sr_raw = j.value("sr_raw", std::uint16_t{0});
    out.cr0_raw = j.value("cr0_raw", std::uint16_t{0});
    out.cr1_raw = j.value("cr1_raw", std::uint16_t{0});
    out.error_flags = j.value("error_flags", std::uint32_t{0});
    out.observed_at_mono_ns = j.value("observed_at_mono_ns", std::uint64_t{0});
    return true;
  } catch (...) {
    return false;
  }
}

nlohmann::json EncodeClockCorrelationJson(const ClockCorrelationRecord& r) {
  return nlohmann::json{
      {"source_ticks", r.source_ticks},
      {"tick_period_ns", r.tick_period_ns},
      {"wrap_bits", r.wrap_bits},
      {"utc_ns", r.utc_ns},
      {"mono_ns", r.mono_ns},
      {"uncertainty_ns", r.uncertainty_ns},
      {"sync_state", static_cast<std::uint32_t>(r.sync_state)},
  };
}

bool DecodeClockCorrelationJson(ByteSpan payload, ClockCorrelationRecord& out) {
  try {
    const auto j = nlohmann::json::parse(
        reinterpret_cast<const char*>(payload.data),
        reinterpret_cast<const char*>(payload.data + payload.size));
    out.source_ticks = j.at("source_ticks").get<std::uint64_t>();
    out.tick_period_ns = j.at("tick_period_ns").get<std::uint32_t>();
    out.wrap_bits = j.at("wrap_bits").get<std::uint32_t>();
    out.utc_ns = j.at("utc_ns").get<std::uint64_t>();
    out.mono_ns = j.at("mono_ns").get<std::uint64_t>();
    out.uncertainty_ns = j.at("uncertainty_ns").get<std::uint32_t>();
    out.sync_state = static_cast<SyncState>(j.at("sync_state").get<std::uint32_t>());
    return true;
  } catch (...) {
    return false;
  }
}

RawSegmentSummary ReplayMcapReadable(mcap::IReadable& readable, IRawSegmentSink& sink) {
  RawSegmentSummary summary{};
  const std::uint64_t total_size = readable.size();
  if (total_size < sizeof(mcap::Magic)) {
    return summary;
  }

  summary.is_mcap_container = true;
  mcap::TypedRecordReader reader(readable, sizeof(mcap::Magic), total_size);
  reader.endOfInput = mcap::TypedRecordReader::EndOfInput::AnyRecordBoundary;

  std::unordered_map<mcap::ChannelId, std::string> channel_topics;
  bool current_chunk_corrupt = false;
  bool saw_footer = false;
  bool saw_header = false;
  bool stopped_early = false;

  reader.onHeader = [&](const mcap::Header&, mcap::ByteOffset) { saw_header = true; };

  reader.onChannel = [&](const mcap::ChannelPtr ch, mcap::ByteOffset, std::optional<mcap::ByteOffset>) {
    channel_topics[ch->id] = ch->topic;
  };

  reader.onMetadata = [&](const mcap::Metadata& meta, mcap::ByteOffset) {
    if (sink.ShouldStop()) {
      stopped_early = true;
      return;
    }
    if (meta.name == kMcapMetadataProvenance) {
      summary.header_metadata = EncodeProvenanceSummary(meta.metadata);
      sink.OnSegmentHeader(summary.header_metadata);
    }
  };

  reader.onAttachment = [&](const mcap::Attachment& att, mcap::ByteOffset) {
    if (sink.ShouldStop()) {
      stopped_early = true;
      return;
    }
    ++summary.attachment_records;
    sink.OnAttachment(att.name,
                      att.mediaType,
                      ByteSpan{att.data, static_cast<std::size_t>(att.dataSize)});
  };

  // Mandatory Stage-2 guardrail: verify uncompressedCrc inside onChunk because foxglove/mcap
  // parses uncompressedCrc without checking it during chunk iteration.
  reader.onChunk = [&](const mcap::Chunk& chunk, mcap::ByteOffset) {
    current_chunk_corrupt = false;
    if (sink.ShouldStop()) {
      stopped_early = true;
      return;
    }
    if (chunk.uncompressedCrc == 0) {
      return;
    }
    const std::byte* payload_ptr = chunk.records;
    std::uint64_t payload_size = chunk.compressedSize;
    mcap::ByteArray decompressed;

    if (chunk.compression == "zstd") {
      const mcap::Status st = mcap::ZStdReader::DecompressAll(
          chunk.records, chunk.compressedSize, chunk.uncompressedSize, &decompressed);
      if (!st.ok()) {
        ++summary.crc_errors;
        current_chunk_corrupt = true;
        return;
      }
      payload_ptr = decompressed.data();
      payload_size = decompressed.size();
    } else if (!chunk.compression.empty() && chunk.compression != "none") {
      ++summary.crc_errors;
      current_chunk_corrupt = true;
      return;
    }

    const std::uint32_t actual_crc = mcap::internal::crc32Final(
        mcap::internal::crc32Update(mcap::internal::CRC32_INIT, payload_ptr, payload_size));
    if (actual_crc != chunk.uncompressedCrc) {
      ++summary.crc_errors;
      current_chunk_corrupt = true;
    }
  };

  reader.onChunkEnd = [&](mcap::ByteOffset) { current_chunk_corrupt = false; };

  reader.onMessage = [&](const mcap::Message& msg, mcap::ByteOffset, std::optional<mcap::ByteOffset>) {
    if (current_chunk_corrupt || sink.ShouldStop()) {
      if (sink.ShouldStop()) {
        stopped_early = true;
      }
      return;
    }
    auto it = channel_topics.find(msg.channelId);
    if (it == channel_topics.end()) {
      return;
    }
    const std::string& topic = it->second;
    const ByteSpan span{msg.data, static_cast<std::size_t>(msg.dataSize)};

    if (topic == kMcapTopicRawFrames) {
      ++summary.data_chunks;
      summary.total_raw_bytes += span.size;
      sink.OnRawDataChunk(span, msg.logTime, 0, 0, kRawSegFlagNone);
    } else if (topic == kMcapTopicParseDiag) {
      ParseDiagnosticsRecord diag{};
      if (DecodeParseDiagnosticsJson(span, diag)) {
        ++summary.parse_diag_records;
        sink.OnParseDiagnostics(diag);
      } else {
        ++summary.crc_errors;
      }
    } else if (topic == kMcapTopicStatusFrames) {
      ++summary.status_records;
      sink.OnStatusRecord(span, msg.logTime);
    } else if (topic == kMcapTopicClockCorr) {
      ClockCorrelationRecord cc{};
      if (DecodeClockCorrelationJson(span, cc)) {
        ++summary.clock_records;
        sink.OnClockCorrelation(cc);
      } else {
        ++summary.crc_errors;
      }
    }
  };

  reader.onFooter = [&](const mcap::Footer&, mcap::ByteOffset) { saw_footer = true; };

  while (reader.next()) {
    if (saw_footer) {
      break;
    }
    if (sink.ShouldStop()) {
      stopped_early = true;
      break;
    }
  }

  if (stopped_early) {
    summary.cleanly_sealed = false;
    return summary;
  }

  bool trailing_magic_ok = false;
  if (saw_footer && total_size >= sizeof(mcap::Magic) * 2) {
    std::byte* tail_ptr = nullptr;
    const std::uint64_t tail_read =
        readable.read(&tail_ptr, total_size - sizeof(mcap::Magic), sizeof(mcap::Magic));
    trailing_magic_ok = (tail_read == sizeof(mcap::Magic) && tail_ptr != nullptr &&
                         std::memcmp(tail_ptr, mcap::Magic, sizeof(mcap::Magic)) == 0);
  }

  if (!reader.status().ok() && !saw_footer) {
    if (reader.status().code == mcap::StatusCode::DecompressionFailed ||
        reader.status().code == mcap::StatusCode::InvalidRecord) {
      // Distinguish bit-flip corruption inside a complete chunk from abrupt power-cut truncation.
      if (reader.offset() < total_size && summary.crc_errors > 0) {
        // Already counted in onChunk.
      } else {
        summary.truncated_tail = true;
      }
    } else {
      summary.truncated_tail = true;
    }
  } else if (!saw_footer || !trailing_magic_ok) {
    summary.truncated_tail = true;
  }

  summary.cleanly_sealed = saw_header && saw_footer && trailing_magic_ok &&
                           !summary.truncated_tail && (summary.crc_errors == 0);
  return summary;
}

}  // namespace

struct McapRawSegmentWriter::Impl {
  std::ostream* out_stream{nullptr};
  std::string file_path{};
  McapSegmentOptions options{};

  std::unique_ptr<PosixSyncFileWriter> posix_sink;
  std::unique_ptr<OstreamWritable> ostream_sink;
  mcap::McapWriter writer;

  bool started{false};
  bool sealed{false};
  std::uint64_t stored_bytes{0};
  std::string sealed_sha256{};

  mcap::ChannelId raw_channel_id{0};
  mcap::ChannelId diag_channel_id{0};
  mcap::ChannelId status_channel_id{0};
  mcap::ChannelId clock_channel_id{0};
  std::uint32_t raw_seq{0};
  std::uint32_t diag_seq{0};
  std::uint32_t status_seq{0};
  std::uint32_t clock_seq{0};

  [[nodiscard]] mcap::IWritable* ActiveSink() noexcept {
    if (posix_sink) {
      return posix_sink.get();
    }
    return ostream_sink.get();
  }

  [[nodiscard]] bool SinkOk() const noexcept {
    if (posix_sink) {
      return posix_sink->ok();
    }
    if (ostream_sink) {
      return ostream_sink->ok();
    }
    return false;
  }
};

McapRawSegmentWriter::McapRawSegmentWriter(std::ostream& out, McapSegmentOptions options)
    : impl_(std::make_unique<Impl>()) {
  impl_->out_stream = &out;
  impl_->options = options;
}

McapRawSegmentWriter::McapRawSegmentWriter(std::string file_path, McapSegmentOptions options)
    : impl_(std::make_unique<Impl>()) {
  impl_->file_path = std::move(file_path);
  impl_->options = options;
}

McapRawSegmentWriter::~McapRawSegmentWriter() {
  if (impl_ && impl_->started && !impl_->sealed) {
    impl_->writer.close();
  }
}

bool McapRawSegmentWriter::BeginSegment(const RunProvenance& provenance,
                                        std::uint64_t /*host_mono_ns*/) {
  if (impl_->started) {
    return false;
  }

  if (impl_->out_stream != nullptr) {
    impl_->ostream_sink = std::make_unique<OstreamWritable>(*impl_->out_stream);
  } else {
    impl_->posix_sink = std::make_unique<PosixSyncFileWriter>(impl_->options.enable_fdatasync);
    if (!impl_->posix_sink->Open(impl_->file_path)) {
      return false;
    }
  }

  mcap::McapWriterOptions wopts("muon.daq.v1");
  wopts.chunkSize = impl_->options.chunk_size_bytes;
  wopts.compression = (impl_->options.compression == McapCompressionMode::kZstd)
                          ? mcap::Compression::Zstd
                          : mcap::Compression::None;
  wopts.compressionLevel = mcap::CompressionLevel::Fastest;
  wopts.noChunkCRC = false;
  wopts.noSummaryCRC = false;
  wopts.noSummary = false;
  wopts.noMessageIndex = false;

  impl_->writer.open(*impl_->ActiveSink(), wopts);

  // Register schemas and channels matching mcap_segment_profile.yaml.
  mcap::Schema raw_schema("muon.daq.raw_bytes.v1", "", "");
  impl_->writer.addSchema(raw_schema);
  mcap::Channel raw_ch(std::string(kMcapTopicRawFrames), "raw", raw_schema.id);
  impl_->writer.addChannel(raw_ch);
  impl_->raw_channel_id = raw_ch.id;

  mcap::Schema diag_schema("muon.daq.ParseDiagnostics.v1", "jsonschema", "");
  impl_->writer.addSchema(diag_schema);
  mcap::Channel diag_ch(std::string(kMcapTopicParseDiag), "json", diag_schema.id);
  impl_->writer.addChannel(diag_ch);
  impl_->diag_channel_id = diag_ch.id;

  mcap::Schema status_schema("muon.daq.status_frame.v1", "", "");
  impl_->writer.addSchema(status_schema);
  mcap::Channel status_ch(std::string(kMcapTopicStatusFrames), "raw", status_schema.id);
  impl_->writer.addChannel(status_ch);
  impl_->status_channel_id = status_ch.id;

  mcap::Schema clock_schema("muon.system.ClockCorrelation.v1", "jsonschema", "");
  impl_->writer.addSchema(clock_schema);
  mcap::Channel clock_ch(std::string(kMcapTopicClockCorr), "json", clock_schema.id);
  impl_->writer.addChannel(clock_ch);
  impl_->clock_channel_id = clock_ch.id;

  // Write muon.run_provenance metadata record.
  mcap::Metadata meta{};
  meta.name = std::string(kMcapMetadataProvenance);
  meta.metadata = {
      {"format_id", std::string(kMcapFormatId)},
      {"run_id", provenance.run_id},
      {"target_id", provenance.target_id},
      {"device_id", provenance.device_id},
      {"boot_id", provenance.boot_id},
      {"core_git_sha", provenance.core_git_sha},
      {"conditions_snapshot_id", provenance.conditions_snapshot_id},
      {"conditions_content_sha256", provenance.conditions_content_sha256},
      {"started_utc_ns", std::to_string(provenance.started_at.utc_ns)},
      {"started_mono_ns", std::to_string(provenance.started_at.mono_ns)},
      {"started_sync_state", std::to_string(static_cast<std::uint32_t>(provenance.started_at.sync_state))},
  };
  if (!provenance.campaign_id.empty()) {
    meta.metadata["campaign_id"] = provenance.campaign_id;
  }
  if (!provenance.run_type.empty()) {
    meta.metadata["run_type"] = provenance.run_type;
  }
  if (!provenance.trigger_threshold_config_sha256.empty()) {
    meta.metadata["trigger_threshold_config_sha256"] = provenance.trigger_threshold_config_sha256;
  }
  if (provenance.threshold_epoch_id > 0U) {
    meta.metadata["threshold_epoch_id"] = std::to_string(provenance.threshold_epoch_id);
  }
  if (!impl_->writer.write(meta).ok() || !impl_->SinkOk()) {
    return false;
  }

  impl_->started = true;
  return true;
}

bool McapRawSegmentWriter::WriteDataChunk(ByteSpan bytes,
                                          std::uint64_t host_mono_ns,
                                          std::uint16_t /*first_frame_index*/,
                                          std::uint16_t /*frame_count*/,
                                          std::uint16_t /*flags*/) {
  if (!impl_->started || impl_->sealed) {
    return false;
  }
  mcap::Message msg{};
  msg.channelId = impl_->raw_channel_id;
  msg.sequence = ++impl_->raw_seq;
  msg.logTime = host_mono_ns;
  msg.publishTime = host_mono_ns;
  msg.data = bytes.data;
  msg.dataSize = bytes.size;
  if (!impl_->writer.write(msg).ok() || !impl_->SinkOk()) {
    return false;
  }
  ++data_chunks_;
  total_raw_bytes_ += bytes.size;
  return true;
}

bool McapRawSegmentWriter::WriteParseDiagnostics(const ParseDiagnosticsRecord& diag) {
  if (!impl_->started || impl_->sealed) {
    return false;
  }
  const std::string encoded = EncodeParseDiagnosticsJson(diag).dump();
  mcap::Message msg{};
  msg.channelId = impl_->diag_channel_id;
  msg.sequence = ++impl_->diag_seq;
  msg.logTime = diag.observed_at_mono_ns;
  msg.publishTime = diag.observed_at_mono_ns;
  msg.data = reinterpret_cast<const std::byte*>(encoded.data());
  msg.dataSize = encoded.size();
  if (!impl_->writer.write(msg).ok() || !impl_->SinkOk()) {
    return false;
  }
  ++parse_diag_records_;
  return true;
}

bool McapRawSegmentWriter::WriteStatusRecord(ByteSpan bytes, std::uint64_t host_mono_ns) {
  if (!impl_->started || impl_->sealed) {
    return false;
  }
  mcap::Message msg{};
  msg.channelId = impl_->status_channel_id;
  msg.sequence = ++impl_->status_seq;
  msg.logTime = host_mono_ns;
  msg.publishTime = host_mono_ns;
  msg.data = bytes.data;
  msg.dataSize = bytes.size;
  if (!impl_->writer.write(msg).ok() || !impl_->SinkOk()) {
    return false;
  }
  ++status_records_;
  return true;
}

bool McapRawSegmentWriter::WriteClockCorrelation(const ClockCorrelationRecord& record) {
  if (!impl_->started || impl_->sealed) {
    return false;
  }
  const std::string encoded = EncodeClockCorrelationJson(record).dump();
  mcap::Message msg{};
  msg.channelId = impl_->clock_channel_id;
  msg.sequence = ++impl_->clock_seq;
  msg.logTime = record.mono_ns;
  msg.publishTime = record.mono_ns;
  msg.data = reinterpret_cast<const std::byte*>(encoded.data());
  msg.dataSize = encoded.size();
  if (!impl_->writer.write(msg).ok() || !impl_->SinkOk()) {
    return false;
  }
  ++clock_records_;
  return true;
}

bool McapRawSegmentWriter::WriteAttachment(std::string_view name,
                                           std::string_view media_type,
                                           ByteSpan payload,
                                           std::uint64_t host_mono_ns) {
  if (!impl_->started || impl_->sealed || name.empty()) {
    return false;
  }
  mcap::Attachment att{};
  att.logTime = host_mono_ns;
  att.createTime = host_mono_ns;
  att.name = std::string(name);
  att.mediaType = std::string(media_type);
  att.dataSize = payload.size;
  att.data = payload.data;
  att.crc = 0;  // Computed automatically by mcap::McapWriter::write(Attachment&).
  if (!impl_->writer.write(att).ok() || !impl_->SinkOk()) {
    return false;
  }
  ++attachment_records_;
  return true;
}

bool McapRawSegmentWriter::FlushChunk() {
  if (!impl_->started || impl_->sealed) {
    return false;
  }
  impl_->writer.closeLastChunk();
  if (auto* sink = impl_->ActiveSink(); sink != nullptr) {
    sink->flush();
  }
  return impl_->SinkOk();
}

bool McapRawSegmentWriter::SealSegment(std::uint64_t /*host_mono_ns*/) {
  if (!impl_->started || impl_->sealed) {
    return false;
  }
  impl_->writer.close();
  impl_->sealed = impl_->SinkOk();
  if (impl_->posix_sink) {
    impl_->stored_bytes = impl_->posix_sink->size();
    if (impl_->sealed) {
      impl_->sealed_sha256 = impl_->posix_sink->FinalizeSha256Hex();
    }
  } else if (impl_->ostream_sink) {
    impl_->stored_bytes = impl_->ostream_sink->size();
    if (impl_->sealed) {
      impl_->sealed_sha256 = impl_->ostream_sink->FinalizeSha256Hex();
    }
  }
  return impl_->sealed;
}

std::uint64_t McapRawSegmentWriter::stored_bytes() const noexcept {
  if (!impl_) {
    return 0;
  }
  if (impl_->sealed) {
    return impl_->stored_bytes;
  }
  if (impl_->posix_sink) {
    return impl_->posix_sink->size();
  }
  if (impl_->ostream_sink) {
    return impl_->ostream_sink->size();
  }
  return 0;
}

const std::string& McapRawSegmentWriter::sealed_sha256() const noexcept {
  static const std::string kEmpty;
  return impl_ ? impl_->sealed_sha256 : kEmpty;
}

RawSegmentSummary McapRawSegmentReader::ReplayBytes(ByteSpan input, IRawSegmentSink& sink) {
  RawSegmentSummary summary{};
  if (input.data == nullptr || input.size == 0) {
    return summary;
  }

  // Auto-detect Foxglove MCAP magic (\x89MCAP0\r\n) vs legacy bare FX3 .dat stream.
  const bool is_mcap =
      (input.size >= sizeof(mcap::Magic)) &&
      (std::memcmp(input.data, mcap::Magic, sizeof(mcap::Magic)) == 0);

  if (!is_mcap) {
    LegacyDemuxAdapter adapter(sink, summary);
    Fx3StreamDemuxer demuxer;
    demuxer.IngestChunk(input, Clock::now(), adapter);
    demuxer.FinishStream();
    summary.crc_errors = demuxer.stats().crc_errors;
    summary.truncated_tail = (demuxer.stats().truncated_tail_errors > 0);
    summary.cleanly_sealed = !summary.truncated_tail && !sink.ShouldStop();
    return summary;
  }

  SpanReadable readable(input);
  return ReplayMcapReadable(readable, sink);
}

RawSegmentSummary McapRawSegmentReader::ReplayFile(const std::string& file_path,
                                                   IRawSegmentSink& sink) {
  RawSegmentSummary summary{};
  if (file_path.empty()) {
    return summary;
  }

  ScopedFd fd(::open(file_path.c_str(), O_RDONLY | O_CLOEXEC));
  if (!fd.valid()) {
    return summary;
  }

  struct stat st{};
  if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
    return summary;
  }
  const std::uint64_t file_size = static_cast<std::uint64_t>(st.st_size);

  // Auto-detect Foxglove MCAP magic (\x89MCAP0\r\n) from the first 8 bytes.
  std::array<std::byte, sizeof(mcap::Magic)> magic{};
  std::size_t magic_got = 0;
  const std::size_t magic_want =
      (file_size < sizeof(mcap::Magic)) ? static_cast<std::size_t>(file_size) : sizeof(mcap::Magic);
  while (magic_got < magic_want) {
    const ssize_t n = ::pread(
        fd.get(), magic.data() + magic_got, magic_want - magic_got, static_cast<off_t>(magic_got));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return summary;
    }
    if (n == 0) {
      break;
    }
    magic_got += static_cast<std::size_t>(n);
  }

  const bool is_mcap = (magic_got == sizeof(mcap::Magic)) &&
                       (std::memcmp(magic.data(), mcap::Magic, sizeof(mcap::Magic)) == 0);

  if (is_mcap) {
    PosixPreadReadable readable(fd.get(), file_size);
    return ReplayMcapReadable(readable, sink);
  }

  // Legacy bare FX3 .dat fallback: stream in 64 KiB chunks through Fx3StreamDemuxer.
  constexpr std::size_t kLegacyReadChunkBytes = 64U * 1024U;
  std::vector<std::byte> chunk_buf(kLegacyReadChunkBytes);
  LegacyDemuxAdapter adapter(sink, summary);
  Fx3StreamDemuxer demuxer;

  std::uint64_t offset = 0;
  bool io_error = false;
  while (offset < file_size && !sink.ShouldStop()) {
    const std::uint64_t remaining = file_size - offset;
    const std::size_t to_read = (remaining < kLegacyReadChunkBytes)
                                    ? static_cast<std::size_t>(remaining)
                                    : kLegacyReadChunkBytes;
    const ssize_t n = ::pread(fd.get(), chunk_buf.data(), to_read, static_cast<off_t>(offset));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      io_error = true;
      break;
    }
    if (n == 0) {
      break;
    }
    demuxer.IngestChunk(ByteSpan{chunk_buf.data(), static_cast<std::size_t>(n)}, Clock::now(),
                        adapter);
    offset += static_cast<std::uint64_t>(n);
  }

  if (sink.ShouldStop()) {
    summary.cleanly_sealed = false;
    return summary;
  }

  demuxer.FinishStream();
  summary.crc_errors = demuxer.stats().crc_errors;
  summary.truncated_tail = io_error || (demuxer.stats().truncated_tail_errors > 0);
  summary.cleanly_sealed = !summary.truncated_tail;
  return summary;
}

}  // namespace muon::daq
