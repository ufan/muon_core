#include "muon/preprocess/preprocess_runner.hh"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <fstream>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>

#include <nlohmann/json.hpp>

#include "muon/daq/hardware/board_adapter.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/persistence/sha256.hh"
#include "muon/daq/stream/raw_stream_tap.hh"
#include "muon/preprocess/fx3_board_frame_decoder.hh"

namespace muon::preprocess {

namespace {

using json = nlohmann::json;

[[nodiscard]] constexpr std::size_t PopCount8(std::uint8_t mask) noexcept {
  std::size_t count = 0;
  while (mask != 0U) {
    count += static_cast<std::size_t>(mask & 1U);
    mask >>= 1U;
  }
  return count;
}

struct ActiveTrigger {
  std::uint8_t adm_present_mask{0};
  std::uint8_t adm_hit_mask{0};
  std::uint64_t min_unwrapped_ticks{0};
};

// Bounded sliding-window trigger coincidence & 1-second device-clock rate tracker.
class TriggerTracker {
 public:
  TriggerTracker(std::size_t max_active,
                 std::size_t max_rate_bins,
                 std::uint64_t burst_threshold_hz,
                 std::size_t expected_adms_for_complete)
      : max_active_(max_active > 0U ? max_active : 1U),
        max_rate_bins_(max_rate_bins),
        burst_threshold_hz_(burst_threshold_hz),
        expected_adms_for_complete_(expected_adms_for_complete) {}

  void ObserveFrame(const DecodedBoardFrame& frame,
                    std::uint64_t frame_hits,
                    PreprocessSummary& summary) {
    auto it = active_.find(frame.event_key);
    if (it == active_.end()) {
      ActiveTrigger trig{};
      trig.min_unwrapped_ticks = frame.unwrapped_device_ticks;
      auto inserted = active_.emplace(frame.event_key, trig);
      it = inserted.first;
      order_.push_back(frame.event_key);
    }

    ActiveTrigger& trig = it->second;
    if (frame.source_index < 8U) {
      const auto bit = static_cast<std::uint8_t>(1U << frame.source_index);
      trig.adm_present_mask |= bit;
      if (frame_hits > 0U) {
        trig.adm_hit_mask |= bit;
      }
    }
    if (frame.unwrapped_device_ticks < trig.min_unwrapped_ticks) {
      trig.min_unwrapped_ticks = frame.unwrapped_device_ticks;
    }

    while (order_.size() > max_active_) {
      RetireOldest(summary);
    }
  }

  void Finalize(PreprocessSummary& summary) {
    while (!order_.empty()) {
      RetireOldest(summary);
    }
    FlushRateBins(summary, /*flush_all=*/true);
  }

  // Computes non-mutating live totals (retired + currently active) for periodic telemetry.
  void SnapshotCoincidence(const PreprocessSummary& summary,
                           std::uint64_t& triggers_out,
                           std::uint64_t& c0_out,
                           std::uint64_t& c1_out,
                           std::uint64_t& c2_out,
                           std::uint64_t& c3_out) const noexcept {
    triggers_out = summary.triggers;
    c0_out = summary.coincidence_0p;
    c1_out = summary.coincidence_1p;
    c2_out = summary.coincidence_2p;
    c3_out = summary.coincidence_3p;
    for (const auto& kv : active_) {
      ++triggers_out;
      const std::size_t hit_planes = PopCount8(kv.second.adm_hit_mask);
      if (hit_planes == 0U) {
        ++c0_out;
      } else if (hit_planes == 1U) {
        ++c1_out;
      } else if (hit_planes == 2U) {
        ++c2_out;
      } else {
        ++c3_out;
      }
    }
  }

 private:
  void RetireOldest(PreprocessSummary& summary) {
    const std::uint64_t key = order_.front();
    order_.pop_front();
    auto it = active_.find(key);
    if (it == active_.end()) {
      return;
    }
    const ActiveTrigger trig = it->second;
    active_.erase(it);

    ++summary.triggers;
    if (PopCount8(trig.adm_present_mask) >= expected_adms_for_complete_) {
      ++summary.complete_frame_triggers;
    }

    const std::size_t hit_planes = PopCount8(trig.adm_hit_mask);
    if (hit_planes == 0U) {
      ++summary.coincidence_0p;
    } else if (hit_planes == 1U) {
      ++summary.coincidence_1p;
    } else if (hit_planes == 2U) {
      ++summary.coincidence_2p;
    } else {
      ++summary.coincidence_3p;
    }

    const std::uint64_t dev_sec =
        (trig.min_unwrapped_ticks * static_cast<std::uint64_t>(kFx3TickPeriodNs)) /
        1000000000ULL;
    ++active_sec_bins_[dev_sec];
    if (active_sec_bins_.size() > 4U) {
      FlushRateBins(summary, /*flush_all=*/false);
    }
  }

  void FlushRateBins(PreprocessSummary& summary, bool flush_all) {
    const std::size_t keep = flush_all ? 0U : 2U;
    while (active_sec_bins_.size() > keep) {
      auto it = active_sec_bins_.begin();
      const TriggerRateBin bin{it->first, it->second};
      active_sec_bins_.erase(it);

      if (bin.triggers > summary.peak_trigger_rate_hz) {
        summary.peak_trigger_rate_hz = bin.triggers;
      }
      if (burst_threshold_hz_ > 0U && bin.triggers >= burst_threshold_hz_) {
        ++summary.burst_count;
      }
      if (max_rate_bins_ > 0U) {
        if (summary.trigger_rate_history_1s.size() >= max_rate_bins_) {
          summary.trigger_rate_history_1s.erase(summary.trigger_rate_history_1s.begin());
        }
        summary.trigger_rate_history_1s.push_back(bin);
      }
    }
  }

  std::size_t max_active_;
  std::size_t max_rate_bins_;
  std::uint64_t burst_threshold_hz_;
  std::size_t expected_adms_for_complete_;
  std::unordered_map<std::uint64_t, ActiveTrigger> active_;
  std::deque<std::uint64_t> order_;
  std::map<std::uint64_t, std::uint64_t> active_sec_bins_;
};

[[nodiscard]] json BuildChipTelemetryArray(const PreprocessSummary& summary) {
  json arr = json::array();
  for (std::size_t adm = 0; adm < kMaxPreprocessAdms; ++adm) {
    for (std::size_t chip = 0; chip < kMaxPreprocessChipsPerAdm; ++chip) {
      const auto& cs = summary.chip_stats[adm][chip];
      if (cs.frames == 0U) {
        continue;
      }
      arr.push_back(json{
          {"adm", adm},
          {"chip", chip},
          {"frames", cs.frames},
          {"hits", cs.hits},
          {"underflow_hits", cs.underflow_hits},
          {"error_frames", cs.error_frames},
          {"temp_count", cs.temp.count},
          {"temp_mean", cs.temp.mean},
          {"temp_std", cs.temp.stddev()},
          {"vt_count", cs.vt.count},
          {"vt_mean", cs.vt.mean},
          {"vt_std", cs.vt.stddev()},
      });
    }
  }
  return arr;
}

[[nodiscard]] std::string BuildTelemetryLine(const PreprocessSummary& summary,
                                             const TriggerTracker& tracker,
                                             double elapsed_s) {
  std::uint64_t triggers = 0;
  std::uint64_t c0 = 0;
  std::uint64_t c1 = 0;
  std::uint64_t c2 = 0;
  std::uint64_t c3 = 0;
  tracker.SnapshotCoincidence(summary, triggers, c0, c1, c2, c3);
  const double rate_khz =
      (elapsed_s > 0.0) ? (static_cast<double>(summary.decoded_frames) / (elapsed_s * 1000.0))
                        : 0.0;

  json j{
      {"mode", summary.mode},
      {"run_id", summary.run_id},
      {"elapsed_seconds", elapsed_s},
      {"decoded_frames", summary.decoded_frames},
      {"valid_frames", summary.valid_frames},
      {"invalid_frames", summary.invalid_frames},
      {"triggers", triggers},
      {"coincidence_0p", c0},
      {"coincidence_1p", c1},
      {"coincidence_2p", c2},
      {"coincidence_3p", c3},
      {"total_hits", summary.total_hits},
      {"underflow_hits", summary.underflow_hits},
      {"crc_errors", summary.crc_errors},
      {"sync_mismatches", summary.sync_mismatches},
      {"index_gaps", summary.index_gaps},
      {"chip_errors", summary.chip_errors},
      {"channel_errors", summary.channel_errors},
      {"dropped_chunks_reported", summary.dropped_chunks_reported},
      {"peak_trigger_rate_hz", summary.peak_trigger_rate_hz},
      {"burst_count", summary.burst_count},
      {"decode_rate_khz", rate_khz},
      {"chip_telemetry", BuildChipTelemetryArray(summary)},
  };
  return j.dump();
}

}  // namespace

PreprocessRunner::PreprocessRunner(PreprocessRunnerConfig config) : config_(std::move(config)) {}

PreprocessSummary PreprocessRunner::Run(muon::daq::IRawStreamSource& source,
                                        IDecodedFrameSink* sink,
                                        bool manage_source_lifecycle) {
  PreprocessSummary summary{};

  std::ofstream telemetry_out;
  if (!config_.telemetry_jsonl_path.empty()) {
    telemetry_out.open(config_.telemetry_jsonl_path, std::ios::out | std::ios::trunc);
    if (!telemetry_out.is_open()) {
      summary.had_source_error = true;
      summary.last_error =
          "failed to open telemetry_jsonl_path: " + config_.telemetry_jsonl_path;
      return summary;
    }
  }

  if (manage_source_lifecycle) {
    if (!source.Open()) {
      summary.had_source_error = true;
      summary.last_error = source.last_error().empty() ? "failed to open IRawStreamSource"
                                                       : source.last_error();
      return summary;
    }
  }

  const muon::daq::RawSourceMetadata meta = source.metadata();
  summary.mode = meta.mode;
  summary.run_id = meta.run_id;
  summary.source_id = meta.source_id;
  summary.clock_policy = muon::daq::RawClockPolicyName(meta.clock_policy);

  muon::daq::Fx3StreamDemuxer demuxer;
  Fx3BoardFrameDecoder decoder;
  muon::daq::Sha256Hasher parity_hasher;
  TriggerTracker trigger_tracker(config_.max_active_triggers, config_.max_rate_history_bins,
                                 config_.burst_rate_threshold_hz,
                                 config_.expected_adms_for_complete);

  struct PipelineDemuxSink final : muon::daq::IDemuxSink {
    Fx3BoardFrameDecoder& decoder;
    muon::daq::Sha256Hasher& hasher;
    TriggerTracker& triggers;
    PreprocessSummary& summary;
    IDecodedFrameSink* user_sink{nullptr};
    std::uint64_t max_frames{0};
    bool limit_reached{false};

    // Per-chunk context updated before each IngestChunk call.
    std::string run_id;
    std::string stream_id;
    std::uint64_t chunk_observed_mono_ns{0};
    std::uint64_t chunk_recorded_mono_ns{0};
    muon::daq::RawClockPolicy chunk_clock_policy{muon::daq::RawClockPolicy::kLiveEdge};
    std::uint64_t stream_byte_cursor{0};
    DecodedBoardFrame reusable_frame{};

    PipelineDemuxSink(Fx3BoardFrameDecoder& dec,
                      muon::daq::Sha256Hasher& h,
                      TriggerTracker& tr,
                      PreprocessSummary& sum,
                      IDecodedFrameSink* usink,
                      std::uint64_t max_f)
        : decoder(dec),
          hasher(h),
          triggers(tr),
          summary(sum),
          user_sink(usink),
          max_frames(max_f) {}

    void OnControlStatusBytes(muon::daq::ByteSpan frame, muon::daq::TimePoint) override {
      ++summary.status_frames_skipped;
      stream_byte_cursor += frame.size;
    }

    void OnAcquisitionFrame(muon::daq::ByteSpan frame,
                            const muon::daq::DemuxFrameMeta& demux_meta,
                            muon::daq::TimePoint) override {
      if (max_frames > 0U && summary.decoded_frames >= max_frames) {
        limit_reached = true;
        return;
      }

      Fx3DecodeContext ctx{};
      ctx.run_id = run_id;
      ctx.stream_id = stream_id;
      ctx.host_receive_mono_ns = chunk_observed_mono_ns;
      ctx.recorded_mono_ns = chunk_recorded_mono_ns;
      ctx.clock_policy = chunk_clock_policy;
      ctx.raw_stream_offset = stream_byte_cursor;
      ctx.index_gap = demux_meta.index_gap;
      stream_byte_cursor += frame.size;

      const bool ok = decoder.DecodeFrame(frame, ctx, reusable_frame);
      HashDecodedFrame(hasher, reusable_frame);

      ++summary.decoded_frames;
      if (ok) {
        ++summary.valid_frames;
      } else {
        ++summary.invalid_frames;
      }

      if (!reusable_frame.crc_ok) {
        ++summary.crc_errors;
      }
      if ((reusable_frame.validation_flags & kErrSyncMismatch) != 0U) {
        ++summary.sync_mismatches;
      }
      if (reusable_frame.index_gap) {
        ++summary.index_gaps;
      }
      if ((reusable_frame.validation_flags &
           (kErrBadChipHeader | kErrBadChipTrailer | kErrEmptyAdmChips)) != 0U) {
        ++summary.chip_errors;
      }
      if ((reusable_frame.validation_flags & kErrBadHitChannel) != 0U) {
        ++summary.channel_errors;
      }

      if (reusable_frame.source_index < kMaxPreprocessAdms) {
        ++summary.adm_frame_counts[reusable_frame.source_index];
      }

      std::uint64_t frame_hits = 0;
      summary.total_chips += reusable_frame.chips.size();

      for (const auto& chip : reusable_frame.chips) {
        frame_hits += chip.hits.size();
        summary.total_hits += chip.hits.size();

        const bool track_chip = (reusable_frame.source_index < kMaxPreprocessAdms) &&
                                (chip.chip_id < kMaxPreprocessChipsPerAdm);
        ChipTelemetryStats* cs =
            track_chip ? &summary.chip_stats[reusable_frame.source_index][chip.chip_id] : nullptr;
        if (cs != nullptr) {
          ++cs->frames;
          cs->hits += chip.hits.size();
          if (chip.chip_error_flags != kValidOk) {
            ++cs->error_frames;
          }
          if (chip.has_temp) {
            cs->temp.Add(static_cast<double>(chip.temp_raw));
          }
          if (chip.has_vt) {
            cs->vt.Add(static_cast<double>(chip.vt_raw));
          }
        }

        for (const auto& hit : chip.hits) {
          if (hit.underflow_wrapped) {
            ++summary.underflow_hits;
            if (cs != nullptr) {
              ++cs->underflow_hits;
            }
          }
          if (cs != nullptr && hit.channel_id >= kFx3MinChannelId &&
              hit.channel_id <= kFx3MaxChannelId) {
            ++cs->channel_hit_counts[static_cast<std::size_t>(hit.channel_id - 1U)];
          }
        }
      }

      triggers.ObserveFrame(reusable_frame, frame_hits, summary);

      if (user_sink != nullptr) {
        user_sink->OnDecodedFrame(reusable_frame);
      }

      if (max_frames > 0U && summary.decoded_frames >= max_frames) {
        limit_reached = true;
      }
    }
  };

  PipelineDemuxSink demux_sink(decoder, parity_hasher, trigger_tracker, summary, sink,
                               config_.max_frames);
  demux_sink.run_id = summary.run_id;
  demux_sink.stream_id = summary.source_id;

  const auto start_tp = std::chrono::steady_clock::now();
  auto last_telemetry_tp = start_tp;
  const int timeout_ms = (config_.read_timeout_ms > 0) ? config_.read_timeout_ms : 100;
  bool first_chunk_seen = false;
  std::uint64_t prev_dropped_chunks = 0;
  std::uint64_t prev_sequence_no = 0;
  muon::daq::RawStreamChunk chunk{};

  while (!stop_requested()) {
    const auto now_tp = std::chrono::steady_clock::now();
    const double elapsed_s = std::chrono::duration<double>(now_tp - start_tp).count();
    if (config_.max_seconds > 0.0 && elapsed_s >= config_.max_seconds) {
      summary.stopped_by_limit = true;
      break;
    }

    if (telemetry_out.is_open() && config_.telemetry_interval_s > 0.0) {
      const double since_last =
          std::chrono::duration<double>(now_tp - last_telemetry_tp).count();
      if (since_last >= config_.telemetry_interval_s) {
        telemetry_out << BuildTelemetryLine(summary, trigger_tracker, elapsed_s) << '\n';
        telemetry_out.flush();
        last_telemetry_tp = now_tp;
      }
    }

    const muon::daq::RawReadStatus status = source.Read(chunk, timeout_ms);
    if (status == muon::daq::RawReadStatus::kTimeout) {
      continue;
    }
    if (status == muon::daq::RawReadStatus::kEndOfStream) {
      break;
    }
    if (status == muon::daq::RawReadStatus::kError) {
      summary.had_source_error = true;
      summary.last_error = source.last_error().empty() ? "source read error" : source.last_error();
      break;
    }

    ++summary.chunks_read;
    summary.raw_bytes_read += chunk.bytes.size();
    const bool run_start_flag = (chunk.flags & muon::daq::kRawTapFlagRunStart) != 0U;
    const bool seq_gap_occurred =
        first_chunk_seen && (chunk.sequence_no > prev_sequence_no + 1U);
    const bool drop_occurred =
        seq_gap_occurred || (chunk.dropped_chunks_before > prev_dropped_chunks);
    if (seq_gap_occurred) {
      summary.dropped_chunks_reported += (chunk.sequence_no - prev_sequence_no - 1U);
    } else if (chunk.dropped_chunks_before > summary.dropped_chunks_reported) {
      summary.dropped_chunks_reported = chunk.dropped_chunks_before;
    }
    prev_dropped_chunks = chunk.dropped_chunks_before;
    prev_sequence_no = chunk.sequence_no;

    if (first_chunk_seen && (run_start_flag || drop_occurred)) {
      // Clear any partial FX3 frame bytes stashed across a run transition (e.g. 0x0F -> 0x0B)
      // or ZMQ HWM drop so downstream decoders never emit false CRC errors (P1-10).
      demuxer.ResetStreamBoundary();
    }

    if (!first_chunk_seen) {
      first_chunk_seen = true;
      demux_sink.stream_byte_cursor = chunk.stream_offset_bytes;
      if (summary.run_id.empty() && !chunk.run_id.empty()) {
        summary.run_id = chunk.run_id;
      }
      if (summary.source_id.empty() && !chunk.source_id.empty()) {
        summary.source_id = chunk.source_id;
      }
      summary.clock_policy = muon::daq::RawClockPolicyName(chunk.clock_policy);
    }

    demux_sink.run_id = !chunk.run_id.empty() ? chunk.run_id : summary.run_id;
    demux_sink.stream_id = !chunk.source_id.empty() ? chunk.source_id : summary.source_id;
    demux_sink.chunk_observed_mono_ns = chunk.observed_mono_ns;
    demux_sink.chunk_recorded_mono_ns = chunk.recorded_mono_ns;
    demux_sink.chunk_clock_policy = chunk.clock_policy;

    const auto observed_tp =
        muon::daq::TimePoint{std::chrono::nanoseconds(chunk.observed_mono_ns)};
    demuxer.IngestChunk(muon::daq::ByteSpan{chunk.bytes.data(), chunk.bytes.size()}, observed_tp,
                        demux_sink);

    if (demux_sink.limit_reached) {
      summary.stopped_by_limit = true;
      break;
    }
  }

  if (stop_requested() && !summary.stopped_by_limit) {
    summary.stopped_by_request = true;
  }

  // Only flag truncated tail if we reached natural EOS (not mid-stream stop/limit).
  if (!summary.stopped_by_request && !summary.stopped_by_limit && !summary.had_source_error) {
    demuxer.FinishStream();
  }

  trigger_tracker.Finalize(summary);

  const auto& dstats = demuxer.stats();
  summary.demux_framing_errors = dstats.framing_errors;
  summary.demux_truncated_tail_errors = dstats.truncated_tail_errors;
  summary.timestamp_wraps = decoder.timestamp_wraps();
  summary.canonical_sha256 = parity_hasher.FinalHex();

  const auto end_tp = std::chrono::steady_clock::now();
  summary.elapsed_seconds = std::chrono::duration<double>(end_tp - start_tp).count();
  if (summary.elapsed_seconds > 0.0) {
    summary.decode_rate_khz =
        static_cast<double>(summary.decoded_frames) / (summary.elapsed_seconds * 1000.0);
  }

  if (telemetry_out.is_open()) {
    telemetry_out << BuildTelemetryLine(summary, trigger_tracker, summary.elapsed_seconds) << '\n';
    telemetry_out.flush();
  }

  if (manage_source_lifecycle) {
    source.Close();
  }

  return summary;
}

std::string PreprocessSummaryToJson(const PreprocessSummary& summary, bool pretty) {
  json adm_counts = json::object();
  for (std::size_t adm = 0; adm < kMaxPreprocessAdms; ++adm) {
    if (summary.adm_frame_counts[adm] > 0U) {
      adm_counts[std::to_string(adm)] = summary.adm_frame_counts[adm];
    }
  }

  json rate_hist = json::array();
  for (const auto& bin : summary.trigger_rate_history_1s) {
    rate_hist.push_back(json{
        {"device_sec", bin.device_sec},
        {"triggers", bin.triggers},
    });
  }

  json j{
      {"mode", summary.mode},
      {"run_id", summary.run_id},
      {"source_id", summary.source_id},
      {"clock_policy", summary.clock_policy},
      {"canonical_sha256", summary.canonical_sha256},
      {"chunks_read", summary.chunks_read},
      {"raw_bytes_read", summary.raw_bytes_read},
      {"dropped_chunks_reported", summary.dropped_chunks_reported},
      {"status_frames_skipped", summary.status_frames_skipped},
      {"decoded_frames", summary.decoded_frames},
      {"valid_frames", summary.valid_frames},
      {"invalid_frames", summary.invalid_frames},
      {"total_chips", summary.total_chips},
      {"total_hits", summary.total_hits},
      {"underflow_hits", summary.underflow_hits},
      {"crc_errors", summary.crc_errors},
      {"sync_mismatches", summary.sync_mismatches},
      {"index_gaps", summary.index_gaps},
      {"chip_errors", summary.chip_errors},
      {"channel_errors", summary.channel_errors},
      {"demux_framing_errors", summary.demux_framing_errors},
      {"demux_truncated_tail_errors", summary.demux_truncated_tail_errors},
      {"timestamp_wraps", summary.timestamp_wraps},
      {"triggers", summary.triggers},
      {"coincidence_0p", summary.coincidence_0p},
      {"coincidence_1p", summary.coincidence_1p},
      {"coincidence_2p", summary.coincidence_2p},
      {"coincidence_3p", summary.coincidence_3p},
      {"complete_frame_triggers", summary.complete_frame_triggers},
      {"peak_trigger_rate_hz", summary.peak_trigger_rate_hz},
      {"burst_count", summary.burst_count},
      {"elapsed_seconds", summary.elapsed_seconds},
      {"decode_rate_khz", summary.decode_rate_khz},
      {"stopped_by_request", summary.stopped_by_request},
      {"stopped_by_limit", summary.stopped_by_limit},
      {"had_source_error", summary.had_source_error},
      {"last_error", summary.last_error},
      {"adm_frame_counts", adm_counts},
      {"chip_telemetry", BuildChipTelemetryArray(summary)},
      {"trigger_rate_history_1s", rate_hist},
  };
  return pretty ? j.dump(2) : j.dump();
}

}  // namespace muon::preprocess
