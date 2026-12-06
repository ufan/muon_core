#include "muon/daq/stream/raw_stream_source.hh"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/daq/stream/raw_stream_tap.hh"

namespace muon::daq {

namespace {

namespace fs = std::filesystem;
using SteadyClock = std::chrono::steady_clock;

[[nodiscard]] std::uint64_t NowMonoNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          SteadyClock::now().time_since_epoch())
          .count());
}

[[nodiscard]] std::string ExtractKeyFromHeaderMetadata(std::string_view metadata,
                                                       std::string_view key) {
  std::size_t pos = 0;
  while (pos < metadata.size()) {
    const std::size_t nl = metadata.find('\n', pos);
    const std::string_view line =
        (nl == std::string_view::npos) ? metadata.substr(pos) : metadata.substr(pos, nl - pos);
    const std::size_t eq = line.find('=');
    if (eq != std::string_view::npos && line.substr(0, eq) == key) {
      return std::string(line.substr(eq + 1U));
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
  return {};
}

[[nodiscard]] bool HasExtension(const fs::path& p, std::string_view ext) {
  return p.has_extension() && p.extension().string() == ext;
}

struct ResolvedSegment {
  std::uint32_t segment_index{0};
  std::string path;
};

}  // namespace

// ============================================================================
// LiveZmqRawSource
// ============================================================================

struct LiveZmqRawSource::Impl {
  mutable std::mutex mu;
  std::unique_ptr<ZmqStreamSubscriber> sub;
  std::atomic<bool> open{false};
  std::uint64_t stream_offset_bytes{0};
  bool has_last_seq{false};
  std::uint64_t last_seq{0};
  std::string last_error;
};

LiveZmqRawSource::LiveZmqRawSource(LiveZmqSourceConfig config)
    : config_(std::move(config)), impl_(std::make_unique<Impl>()) {}

LiveZmqRawSource::~LiveZmqRawSource() { Close(); }

bool LiveZmqRawSource::Open() {
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (impl_->open.load(std::memory_order_acquire)) {
    return true;
  }
  impl_->last_error.clear();
  impl_->stream_offset_bytes = 0;
  impl_->has_last_seq = false;
  impl_->last_seq = 0;

  auto sub = std::make_unique<ZmqStreamSubscriber>(
      config_.endpoint, config_.topic, config_.rcvhwm);
  if (!sub->Connect()) {
    impl_->last_error = "failed to connect ZeroMQ subscriber to " + config_.endpoint;
    return false;
  }
  impl_->sub = std::move(sub);
  impl_->open.store(true, std::memory_order_release);
  return true;
}

RawReadStatus LiveZmqRawSource::Read(RawStreamChunk& out, int timeout_ms) {
  if (!impl_->open.load(std::memory_order_acquire) || !impl_->sub) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->last_error.empty()) {
      impl_->last_error = "LiveZmqRawSource is not open";
    }
    return RawReadStatus::kError;
  }

  RawTapFrameHeader hdr{};
  std::vector<std::byte> payload;
  if (!impl_->sub->Receive(hdr, payload, timeout_ms)) {
    if (!impl_->open.load(std::memory_order_acquire)) {
      return RawReadStatus::kError;
    }
    return RawReadStatus::kTimeout;
  }

  const std::uint64_t seq_gap =
      (impl_->has_last_seq && hdr.sequence_no > impl_->last_seq + 1U)
          ? (hdr.sequence_no - impl_->last_seq - 1U)
          : 0U;
  impl_->last_seq = hdr.sequence_no;
  impl_->has_last_seq = true;

  out.schema_version = 1U;
  out.run_id = config_.run_id.empty() ? std::string("live") : config_.run_id;
  out.source_id = config_.source_id.empty() ? std::string("zmq-live") : config_.source_id;
  out.sequence_no = hdr.sequence_no;
  out.stream_offset_bytes = impl_->stream_offset_bytes;
  impl_->stream_offset_bytes += payload.size();
  out.clock_policy = RawClockPolicy::kLiveEdge;
  out.observed_mono_ns = hdr.host_mono_ns;
  out.recorded_mono_ns = 0;
  out.first_frame_index = hdr.first_frame_index;
  out.frame_count = hdr.frame_count;
  out.flags = hdr.flags;
  out.dropped_chunks_before = std::max(hdr.dropped_before, seq_gap);
  out.segment_index = 0;
  out.bytes = std::move(payload);
  return RawReadStatus::kChunk;
}

void LiveZmqRawSource::Close() noexcept {
  impl_->open.store(false, std::memory_order_release);
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (impl_->sub) {
    impl_->sub->Close();
    impl_->sub.reset();
  }
}

RawSourceMetadata LiveZmqRawSource::metadata() const {
  RawSourceMetadata meta{};
  meta.mode = "live";
  meta.run_id = config_.run_id.empty() ? std::string("live") : config_.run_id;
  meta.source_id = config_.source_id.empty() ? std::string("zmq-live") : config_.source_id;
  meta.clock_policy = RawClockPolicy::kLiveEdge;
  meta.pacing_mode = ReplayPacingMode::kMaxThroughput;
  meta.pacing_scale = 1.0;
  return meta;
}

std::string LiveZmqRawSource::last_error() const {
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->last_error;
}

// ============================================================================
// McapReplaySource
// ============================================================================

struct McapReplaySource::Impl {
  mutable std::mutex mu;
  std::condition_variable cv_not_empty;
  std::condition_variable cv_not_full;

  std::vector<ResolvedSegment> segments;
  std::string resolved_run_id;
  bool run_id_locked{false};
  std::string resolved_source_id;
  std::size_t queue_capacity{64};

  std::deque<RawStreamChunk> queue;
  std::thread reader_thread;

  bool open{false};
  bool eof{false};
  bool reader_error{false};
  std::atomic<bool> stop_requested{false};
  std::string last_error;

  McapReplayStats stats{};

  // Reader-side sequence & offset tracking (used only by reader_thread).
  std::uint64_t next_sequence_no{1};
  std::uint64_t stream_offset_bytes{0};

  // Consumer-side pacing state (protected by mu, used only by Read()).
  bool has_prev_recorded{false};
  std::uint64_t prev_recorded_ns{0};
  std::uint64_t accum_recorded_ns{0};
  SteadyClock::time_point pacing_anchor_wall{};
  bool has_pending_target{false};
  SteadyClock::time_point pending_target{};

  void RunReaderLoop();
};

void McapReplaySource::Impl::RunReaderLoop() {
  struct QueueSink final : IRawSegmentSink {
    Impl& self;
    std::uint32_t current_segment_index{0};

    explicit QueueSink(Impl& impl) noexcept : self(impl) {}

    [[nodiscard]] bool ShouldStop() const noexcept override {
      return self.stop_requested.load(std::memory_order_acquire);
    }

    void OnSegmentHeader(std::string_view metadata) override {
      if (ShouldStop()) {
        return;
      }
      const std::string header_run_id = ExtractKeyFromHeaderMetadata(metadata, "run_id");
      if (!header_run_id.empty()) {
        std::lock_guard<std::mutex> lk(self.mu);
        if (!self.run_id_locked) {
          self.resolved_run_id = header_run_id;
          self.run_id_locked = true;
        }
      }
    }

    void OnRawDataChunk(ByteSpan bytes,
                        std::uint64_t host_mono_ns,
                        std::uint16_t first_frame_index,
                        std::uint16_t frame_count,
                        std::uint16_t flags) override {
      if (ShouldStop()) {
        return;
      }
      RawStreamChunk chunk{};
      chunk.schema_version = 1U;
      chunk.source_id = self.resolved_source_id;
      chunk.sequence_no = self.next_sequence_no++;
      chunk.stream_offset_bytes = self.stream_offset_bytes;
      self.stream_offset_bytes += bytes.size;
      chunk.recorded_mono_ns = host_mono_ns;
      chunk.observed_mono_ns = host_mono_ns;
      chunk.first_frame_index = first_frame_index;
      chunk.frame_count = frame_count;
      chunk.flags = flags;
      chunk.dropped_chunks_before = 0;
      chunk.segment_index = current_segment_index;
      if (bytes.data != nullptr && bytes.size > 0) {
        chunk.bytes.assign(bytes.data, bytes.data + bytes.size);
      }

      std::unique_lock<std::mutex> lk(self.mu);
      self.cv_not_full.wait(lk, [&] {
        return self.queue.size() < self.queue_capacity ||
               self.stop_requested.load(std::memory_order_acquire);
      });
      if (self.stop_requested.load(std::memory_order_acquire)) {
        return;
      }
      chunk.run_id = self.resolved_run_id;
      self.queue.push_back(std::move(chunk));
      self.cv_not_empty.notify_one();
    }

    void OnStatusRecord(ByteSpan, std::uint64_t) override {
      std::lock_guard<std::mutex> lk(self.mu);
      ++self.stats.status_records;
    }

    void OnClockCorrelation(const ClockCorrelationRecord&) override {
      std::lock_guard<std::mutex> lk(self.mu);
      ++self.stats.clock_records;
    }

    void OnParseDiagnostics(const ParseDiagnosticsRecord&) override {
      std::lock_guard<std::mutex> lk(self.mu);
      ++self.stats.parse_diag_records;
    }
  };

  QueueSink sink(*this);
  for (const auto& seg : segments) {
    if (stop_requested.load(std::memory_order_acquire)) {
      break;
    }
    if (::access(seg.path.c_str(), R_OK) != 0) {
      std::lock_guard<std::mutex> lk(mu);
      last_error = "cannot read replay segment: " + seg.path;
      reader_error = true;
      cv_not_empty.notify_all();
      return;
    }

    sink.current_segment_index = seg.segment_index;
    const RawSegmentSummary sum = McapRawSegmentReader::ReplayFile(seg.path, sink);

    if (stop_requested.load(std::memory_order_acquire)) {
      break;
    }

    std::lock_guard<std::mutex> lk(mu);
    ++stats.files_read;
    stats.container_crc_errors += sum.crc_errors;
    if (sum.truncated_tail) {
      stats.truncated_tail_seen = true;
    }
  }

  std::lock_guard<std::mutex> lk(mu);
  eof = true;
  cv_not_empty.notify_all();
}

McapReplaySource::McapReplaySource(McapReplaySourceConfig config)
    : config_(std::move(config)), impl_(std::make_unique<Impl>()) {}

McapReplaySource::~McapReplaySource() { Close(); }

bool McapReplaySource::Open() {
  {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->open) {
      return true;
    }
    impl_->last_error.clear();
  }

  auto fail = [&](std::string msg) -> bool {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->last_error = std::move(msg);
    return false;
  };

  if (config_.input_path.empty()) {
    return fail("McapReplaySourceConfig::input_path is empty");
  }
  if (config_.pacing_mode == ReplayPacingMode::kScaledTime &&
      (!(config_.pacing_scale > 0.0) || !std::isfinite(config_.pacing_scale))) {
    return fail("McapReplaySourceConfig::pacing_scale must be finite and > 0");
  }

  std::error_code ec;
  const fs::path input_path(config_.input_path);
  if (!fs::exists(input_path, ec) || ec) {
    return fail("replay input path does not exist: " + config_.input_path);
  }

  std::vector<ResolvedSegment> resolved_segments;
  std::string manifest_run_id;

  if (fs::is_directory(input_path, ec) && !ec) {
    const fs::path manifest_path = input_path / "run_manifest.json";
    if (fs::is_regular_file(manifest_path, ec) && !ec) {
      std::ifstream in(manifest_path);
      if (!in) {
        return fail("failed to open run_manifest.json: " + manifest_path.string());
      }
      nlohmann::json manifest;
      try {
        in >> manifest;
      } catch (const std::exception& ex) {
        return fail(std::string("failed to parse run_manifest.json: ") + ex.what());
      }

      if (manifest.contains("run_id") && manifest["run_id"].is_string()) {
        manifest_run_id = manifest["run_id"].get<std::string>();
      }

      if (manifest.contains("segments") && manifest["segments"].is_array()) {
        std::uint32_t fallback_idx = 0;
        for (const auto& entry : manifest["segments"]) {
          if (!entry.is_object()) {
            continue;
          }
          std::string raw_rel;
          if (entry.contains("path") && entry["path"].is_string()) {
            raw_rel = entry["path"].get<std::string>();
          } else if (entry.contains("filename") && entry["filename"].is_string()) {
            raw_rel = entry["filename"].get<std::string>();
          }
          if (raw_rel.empty()) {
            continue;
          }
          fs::path seg_path(raw_rel);
          if (!seg_path.is_absolute()) {
            seg_path = input_path / seg_path;
          }
          if (!fs::is_regular_file(seg_path, ec) || ec) {
            return fail("segment listed in run_manifest.json not found: " + seg_path.string());
          }
          if (::access(seg_path.c_str(), R_OK) != 0) {
            return fail("segment listed in run_manifest.json is not readable: " +
                        seg_path.string());
          }
          const std::uint32_t seg_idx =
              entry.contains("segment_index") && entry["segment_index"].is_number_unsigned()
                  ? entry["segment_index"].get<std::uint32_t>()
                  : fallback_idx;
          ++fallback_idx;
          resolved_segments.push_back(ResolvedSegment{seg_idx, seg_path.string()});
        }

        std::stable_sort(resolved_segments.begin(),
                         resolved_segments.end(),
                         [](const ResolvedSegment& a, const ResolvedSegment& b) {
                           if (a.segment_index != b.segment_index) {
                             return a.segment_index < b.segment_index;
                           }
                           return a.path < b.path;
                         });
      }
    }

    if (resolved_segments.empty()) {
      std::vector<std::string> mcap_files;
      std::vector<std::string> dat_files;
      for (const auto& entry : fs::directory_iterator(input_path, ec)) {
        if (ec) {
          return fail("failed to enumerate replay directory: " + config_.input_path);
        }
        std::error_code file_ec;
        if (!entry.is_regular_file(file_ec) || file_ec) {
          continue;
        }
        const fs::path p = entry.path();
        if (HasExtension(p, ".mcap")) {
          mcap_files.push_back(p.string());
        } else if (HasExtension(p, ".dat")) {
          dat_files.push_back(p.string());
        }
      }
      auto& chosen = !mcap_files.empty() ? mcap_files : dat_files;
      std::sort(chosen.begin(), chosen.end());
      for (std::size_t i = 0; i < chosen.size(); ++i) {
        if (::access(chosen[i].c_str(), R_OK) != 0) {
          return fail("replay file is not readable: " + chosen[i]);
        }
        resolved_segments.push_back(
            ResolvedSegment{static_cast<std::uint32_t>(i), std::move(chosen[i])});
      }
    }

    if (resolved_segments.empty()) {
      return fail("no .mcap or .dat replay files found in directory: " + config_.input_path);
    }
  } else if (fs::is_regular_file(input_path, ec) && !ec) {
    if (::access(input_path.c_str(), R_OK) != 0) {
      return fail("replay input file is not readable: " + config_.input_path);
    }
    resolved_segments.push_back(ResolvedSegment{0U, input_path.string()});
  } else {
    return fail("replay input path is neither a regular file nor a directory: " +
                config_.input_path);
  }

  std::string initial_run_id;
  bool lock_run_id = false;
  if (!config_.run_id_override.empty()) {
    initial_run_id = config_.run_id_override;
    lock_run_id = true;
  } else if (!manifest_run_id.empty()) {
    initial_run_id = manifest_run_id;
    lock_run_id = true;
  } else {
    initial_run_id = input_path.stem().string();
    if (initial_run_id.empty()) {
      initial_run_id = "replay";
    }
    lock_run_id = false;
  }

  {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->segments = std::move(resolved_segments);
    impl_->resolved_run_id = std::move(initial_run_id);
    impl_->run_id_locked = lock_run_id;
    impl_->resolved_source_id =
        config_.source_id.empty() ? std::string("mcap-replay") : config_.source_id;
    impl_->queue_capacity = std::max<std::size_t>(config_.queue_capacity, 1U);
    impl_->queue.clear();
    impl_->stats = McapReplayStats{};
    impl_->next_sequence_no = 1;
    impl_->stream_offset_bytes = 0;
    impl_->has_prev_recorded = false;
    impl_->prev_recorded_ns = 0;
    impl_->accum_recorded_ns = 0;
    impl_->has_pending_target = false;
    impl_->eof = false;
    impl_->reader_error = false;
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->open = true;
  }

  impl_->reader_thread = std::thread([this]() { impl_->RunReaderLoop(); });
  return true;
}

RawReadStatus McapReplaySource::Read(RawStreamChunk& out, int timeout_ms) {
  const bool has_timeout = (timeout_ms >= 0);
  const auto read_deadline =
      has_timeout ? (SteadyClock::now() + std::chrono::milliseconds(timeout_ms))
                  : SteadyClock::time_point::max();

  {
    std::unique_lock<std::mutex> lk(impl_->mu);
    if (!impl_->open) {
      if (impl_->last_error.empty()) {
        impl_->last_error = "McapReplaySource is not open";
      }
      return RawReadStatus::kError;
    }

    auto ready_pred = [&] {
      return !impl_->queue.empty() || impl_->eof || impl_->reader_error ||
             impl_->stop_requested.load(std::memory_order_acquire) || !impl_->open;
    };

    if (has_timeout) {
      impl_->cv_not_empty.wait_until(lk, read_deadline, ready_pred);
    } else {
      impl_->cv_not_empty.wait(lk, ready_pred);
    }

    if (impl_->stop_requested.load(std::memory_order_acquire) || !impl_->open) {
      return RawReadStatus::kError;
    }

    if (impl_->queue.empty()) {
      if (impl_->reader_error) {
        return RawReadStatus::kError;
      }
      if (impl_->eof) {
        return RawReadStatus::kEndOfStream;
      }
      return RawReadStatus::kTimeout;
    }

    // Apply replay pacing before popping the head chunk so kTimeout resumes cleanly.
    if (config_.pacing_mode != ReplayPacingMode::kMaxThroughput) {
      if (!impl_->has_pending_target) {
        const std::uint64_t rec_ns = impl_->queue.front().recorded_mono_ns;
        if (rec_ns > 0) {
          if (!impl_->has_prev_recorded) {
            impl_->has_prev_recorded = true;
            impl_->prev_recorded_ns = rec_ns;
            impl_->pacing_anchor_wall = SteadyClock::now();
            impl_->accum_recorded_ns = 0;
          } else {
            if (rec_ns > impl_->prev_recorded_ns) {
              impl_->accum_recorded_ns += (rec_ns - impl_->prev_recorded_ns);
            }
            impl_->prev_recorded_ns = rec_ns;
          }
          const double scale =
              (config_.pacing_mode == ReplayPacingMode::kScaledTime) ? config_.pacing_scale : 1.0;
          const auto scaled_ns =
              static_cast<std::uint64_t>(static_cast<double>(impl_->accum_recorded_ns) / scale);
          impl_->pending_target =
              impl_->pacing_anchor_wall + std::chrono::nanoseconds(scaled_ns);
        } else {
          impl_->pending_target = SteadyClock::now();
        }
        impl_->has_pending_target = true;
      }

      if (SteadyClock::now() < impl_->pending_target) {
        const auto wait_tp =
            (has_timeout && read_deadline < impl_->pending_target) ? read_deadline
                                                                   : impl_->pending_target;
        impl_->cv_not_empty.wait_until(lk, wait_tp, [&] {
          return impl_->stop_requested.load(std::memory_order_acquire) || !impl_->open;
        });
        if (impl_->stop_requested.load(std::memory_order_acquire) || !impl_->open) {
          return RawReadStatus::kError;
        }
        if (SteadyClock::now() < impl_->pending_target) {
          return RawReadStatus::kTimeout;
        }
      }
    }

    out = std::move(impl_->queue.front());
    impl_->queue.pop_front();
    impl_->has_pending_target = false;
    ++impl_->stats.chunks_emitted;
    impl_->stats.bytes_emitted += out.bytes.size();
    impl_->cv_not_full.notify_one();
  }

  // Apply configured clock policy unambiguously.
  out.clock_policy = config_.clock_policy;
  switch (config_.clock_policy) {
    case RawClockPolicy::kReplayRecordedTime:
      out.observed_mono_ns = out.recorded_mono_ns;
      break;
    case RawClockPolicy::kReplayHostNow:
      out.observed_mono_ns = NowMonoNs();
      break;
    case RawClockPolicy::kLiveEdge:
      out.observed_mono_ns = NowMonoNs();
      out.recorded_mono_ns = 0;
      break;
  }

  return RawReadStatus::kChunk;
}

void McapReplaySource::Close() noexcept {
  {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->stop_requested.store(true, std::memory_order_release);
    impl_->open = false;
    impl_->cv_not_full.notify_all();
    impl_->cv_not_empty.notify_all();
  }
  if (impl_->reader_thread.joinable()) {
    impl_->reader_thread.join();
  }
  std::lock_guard<std::mutex> lk(impl_->mu);
  impl_->queue.clear();
  impl_->has_pending_target = false;
}

RawSourceMetadata McapReplaySource::metadata() const {
  std::lock_guard<std::mutex> lk(impl_->mu);
  RawSourceMetadata meta{};
  meta.mode = "replay";
  meta.run_id = impl_->resolved_run_id;
  meta.source_id =
      impl_->resolved_source_id.empty()
          ? (config_.source_id.empty() ? std::string("mcap-replay") : config_.source_id)
          : impl_->resolved_source_id;
  meta.clock_policy = config_.clock_policy;
  meta.pacing_mode = config_.pacing_mode;
  meta.pacing_scale =
      (config_.pacing_mode == ReplayPacingMode::kScaledTime) ? config_.pacing_scale : 1.0;
  meta.resolved_files.reserve(impl_->segments.size());
  for (const auto& s : impl_->segments) {
    meta.resolved_files.push_back(s.path);
  }
  return meta;
}

std::string McapReplaySource::last_error() const {
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->last_error;
}

McapReplayStats McapReplaySource::stats() const {
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->stats;
}

}  // namespace muon::daq
