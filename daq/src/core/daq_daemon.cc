#include "muon/daq/core/daq_daemon.hh"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>

#include "muon/daq/buffer/monotonic_event_signal.hh"
#include "muon/daq/hardware/fx3_threshold_loader.hh"
#include "muon/daq/hardware/fx3_wire_codec.hh"
#include "muon/daq/persistence/sha256.hh"
#include "readerwriterqueue.h"

namespace muon::daq {

namespace {

namespace fs = std::filesystem;

std::uint64_t NowUtcNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

std::uint64_t NowMonoNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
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

std::string ReadHostId() {
  char buf[256]{};
  if (::gethostname(buf, sizeof(buf) - 1) == 0 && buf[0] != '\0') {
    buf[sizeof(buf) - 1] = '\0';
    return std::string(buf);
  }
  return "localhost";
}

const char* SyncStateToString(SyncState state) noexcept {
  switch (state) {
    case SyncState::kSyncedNtp:
      return "synced_ntp";
    case SyncState::kSyncedPtp:
      return "synced_ptp";
    case SyncState::kSyncedGnss:
      return "synced_gnss";
    case SyncState::kHoldover:
      return "holdover";
    case SyncState::kUnsynced:
      return "unsynced";
  }
  return "unsynced";
}

HostTimestamp MakeHostTimestamp(const std::string& boot_id) {
  HostTimestamp ts{};
  ts.utc_ns = NowUtcNs();
  ts.mono_ns = NowMonoNs();
  ts.boot_id = boot_id;
  ts.uncertainty_ns = 5000000U;
  ts.sync_state = SyncState::kUnsynced;
  return ts;
}

nlohmann::json TimestampToJson(const HostTimestamp& ts) {
  return nlohmann::json{
      {"utc_ns", ts.utc_ns},
      {"mono_ns", ts.mono_ns},
      {"boot_id", ts.boot_id},
      {"uncertainty_ns", ts.uncertainty_ns},
      {"sync_state", SyncStateToString(ts.sync_state)},
  };
}

std::string FormatRunId(std::uint64_t seq) {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm utc_tm{};
  ::gmtime_r(&tt, &utc_tm);
  std::ostringstream oss;
  oss << "run-" << std::put_time(&utc_tm, "%Y%m%dT%H%M%SZ") << "-" << std::setw(4)
      << std::setfill('0') << seq;
  return oss.str();
}

std::string FormatSegmentFilename(std::uint32_t index) {
  std::ostringstream oss;
  oss << "seg_" << std::setw(4) << std::setfill('0') << index << ".mcap";
  return oss.str();
}

bool WriteTextFileAtomic(const std::string& target_path, const std::string& content) {
  const std::string tmp_path = target_path + ".tmp";
  {
    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (!out) {
      return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out) {
      return false;
    }
  }
  std::error_code ec;
  fs::rename(tmp_path, target_path, ec);
  if (ec) {
    std::remove(tmp_path.c_str());
    return false;
  }
  return true;
}

struct ManifestSegmentEntry {
  std::uint32_t segment_index{0};
  std::string filename;
  std::string full_path;
  std::uint64_t raw_data_bytes{0};
  std::uint64_t stored_bytes{0};
  std::string sha256;
  bool cleanly_sealed{false};
  bool backup_committed{false};
};

struct PendingSealJob {
  std::uint64_t run_generation{0};
  std::uint32_t segment_index{0};
  std::string filename;
  std::string full_path;
  std::uint64_t raw_data_bytes{0};
  std::uint64_t seal_mono_ns{0};
  std::unique_ptr<McapRawSegmentWriter> writer;
};

}  // namespace

struct DaqDaemon::Impl {
  DaqDaemonConfig config;
  std::string boot_id;
  std::string host_id;

  SlabStore slab_store;
  moodycamel::ReaderWriterQueue<SlabLease> ring_buffer;
  MonotonicEventSignal pipeline_signal;
  DeviceStateMachine fsm;
  Fx3StreamDemuxer demuxer;
  WrappingTickUnwrapper32 tick_unwrapper;

  std::unique_ptr<Fx3BoardAdapter> fx3_adapter_owned;
  std::unique_ptr<MockFx3BoardAdapter> mock_adapter_owned;
  IBoardAdapter* adapter{nullptr};

  ZmqStreamTap tap;
  std::unique_ptr<LibhvControlServer> control_server;

  std::atomic<bool> running{false};
  std::atomic<bool> stop_threads{false};
  std::atomic<std::uint64_t> run_seq{0};

  // Lock order: LibhvControlServer::state_mu -> control_mu -> recorder_mu -> (sealer_mu | drain_mu)
  //             -> LibhvControlServer::manifest_mu.
  // pipeline_thread NEVER acquires control_mu or calls control_server (except manifest_mu via WriteManifestLocked).
  // sealer_thread NEVER holds sealer_mu while calling SealSegment() or acquiring recorder_mu.
  mutable std::mutex control_mu;
  mutable std::mutex recorder_mu;
  std::mutex drain_mu;
  std::condition_variable drain_cv;
  std::atomic<bool> drain_pending{false};
  bool drain_requested{false};
  std::uint64_t drain_generation{0};
  std::uint64_t drained_generation{0};

  // Background MCAP segment sealer (offloads SealSegment() + fdatasync() + manifest update).
  std::mutex sealer_mu;
  std::condition_variable sealer_cv;
  std::condition_variable sealer_done_cv;
  std::deque<PendingSealJob> pending_seals;
  std::size_t inflight_seals{0};
  bool stop_sealer{false};

  std::mutex telemetry_mu;
  std::condition_variable telemetry_cv;

  std::thread sealer_thread;
  std::thread pipeline_thread;
  std::thread telemetry_thread;

  // Active recording session state (guarded by recorder_mu).
  bool run_active{false};
  bool recording_enabled{false};
  bool recording_disabled_override{false};
  std::uint64_t active_run_generation{0};
  std::string active_run_dir;
  std::string active_manifest_path;
  RunProvenance active_provenance{};
  nlohmann::json resolved_conditions_json{};
  std::string active_trigger_config_attachment_json{};
  std::uint32_t next_segment_index{0};
  std::string active_segment_filename;
  std::string active_segment_path;
  std::unique_ptr<McapRawSegmentWriter> active_writer;
  std::vector<ManifestSegmentEntry> active_segments;
  TimePoint last_flush_tp{Clock::now()};
  bool dirty_since_flush{false};

  // Snapshot of the most recent run's artifact paths (guarded by recorder_mu).
  std::string last_run_dir;
  std::string last_manifest_path;
  std::vector<std::string> last_segment_paths;

  // Lock-free telemetry counters updated by pipeline_thread / callbacks, read by telemetry_thread.
  std::atomic<std::uint64_t> valid_frames{0};
  std::atomic<std::uint64_t> dropped_frames{0};
  std::atomic<std::uint64_t> crc_errors{0};
  std::atomic<std::uint64_t> bytes_recorded{0};
  std::atomic<std::uint64_t> tap_seq{0};
  std::atomic<std::uint64_t> tap_shed_chunks{0};
  std::atomic<std::uint64_t> ring_drop_chunks{0};
  std::atomic<bool> next_tap_slab_is_run_start{true};

  // Pipeline per-run counters (touched only on pipeline_thread or while drained).
  std::uint64_t run_frames{0};
  std::uint64_t last_clock_corr_frame{0};
  std::uint64_t last_clock_corr_wrap{0};
  std::uint64_t last_parse_diag_frame{0};
  std::uint64_t last_parse_diag_mono_ns{0};
  bool tap_currently_shed{false};

  // Async flags raised by pipeline_thread / USB callback and applied to FSM by telemetry_thread.
  std::atomic<bool> metrics_dirty{false};
  std::atomic<bool> status_dirty{false};
  std::atomic<bool> pending_storage_full{false};
  std::atomic<bool> pending_consumer_degraded{false};
  std::atomic<bool> pending_consumer_restored{false};
  std::atomic<bool> pending_transport_lost{false};
  std::atomic<bool> pending_continuity_gap{false};

  explicit Impl(DaqDaemonConfig cfg)
      : config(std::move(cfg)),
        boot_id(ReadBootId()),
        host_id(ReadHostId()),
        slab_store(config.slab),
        ring_buffer(std::max<std::size_t>(config.ring_capacity, 8U)),
        tap(config.tap) {
    if (config.http.core_git_sha.size() < 7U) {
      config.http.core_git_sha = "dev0000";
    }
    if (config.device_id.empty()) {
      config.device_id = "shentie-device-3";
    }
    if (config.conditions_snapshot_id.empty()) {
      config.conditions_snapshot_id = "cond-fx3-gen1-v1";
    }
    if (config.storage_profile != "disabled" && config.storage_profile != "emmc_only" &&
        config.storage_profile != "external_ssd") {
      config.storage_profile = config.output_dir.empty() ? "disabled" : "emmc_only";
    }

    auto on_slab = [this](SlabLease lease) { OnRawSlabProduced(std::move(lease)); };
    auto on_lost = [this](std::string_view) {
      pending_transport_lost.store(true, std::memory_order_release);
      status_dirty.store(true, std::memory_order_release);
      telemetry_cv.notify_one();
    };
    auto on_status = [this](ByteSpan frame, TimePoint) { OnControlStatusObserved(frame); };

    if (config.mode == DaqBoardMode::kMock) {
      MockFx3BoardConfig mcfg = config.mock;
      mcfg.board.on_raw_slab = on_slab;
      mcfg.board.on_transport_lost = on_lost;
      mcfg.board.on_status_frame = on_status;
      mock_adapter_owned = std::make_unique<MockFx3BoardAdapter>(std::move(mcfg), slab_store);
      adapter = mock_adapter_owned.get();
    } else {
      Fx3BoardConfig fcfg = config.fx3;
      fcfg.on_raw_slab = on_slab;
      fcfg.on_transport_lost = on_lost;
      // Do NOT wire on_status_frame for live FX3: Fx3BoardAdapter's async bulk IN ring
      // delivers the same raw EP 0x81 bytes via on_raw_slab, so Fx3StreamDemuxer records
      // every in-band Start/Stop/status frame once in exact wire order without duplicates.
      fx3_adapter_owned = std::make_unique<Fx3BoardAdapter>(std::move(fcfg), slab_store);
      adapter = fx3_adapter_owned.get();
    }

    control_server = std::make_unique<LibhvControlServer>(
        config.http,
        fsm,
        [this](Event cmd, const std::string& req_id, const std::string& params_json) {
          return HandleCommandHook(cmd, req_id, params_json);
        });
  }

  const Fx3BoardConfig& ActiveBoardConfig() const noexcept {
    return (config.mode == DaqBoardMode::kMock) ? config.mock.board : config.fx3;
  }

  bool IsRecordingConfigured() const noexcept {
    return !config.output_dir.empty() && config.storage_profile != "disabled" &&
           !recording_disabled_override;
  }

  nlohmann::json BuildResolvedConditionsJson() const {
    const auto& bcfg = ActiveBoardConfig();
    nlohmann::json cond = {
        {"mode", config.mode == DaqBoardMode::kMock ? "mock" : "fx3"},
        {"threshold_convention",
         bcfg.threshold_convention == ThresholdConvention::kFieldRelative ? "field_relative"
                                                                          : "lab_absolute"},
        {"acquisition_mode",
         bcfg.acquisition_mode == Fx3AcquisitionMode::kCosmic ? "cosmic" : "baseline"},
        {"reg1_default", bcfg.reg1_default},
        {"reg0_default", bcfg.reg0_default},
        {"chips_per_adm", bcfg.chips_per_adm},
        {"fired_strips", bcfg.threshold_count},
        {"threshold_count", bcfg.threshold_count},
        {"trigger_layers", bcfg.trigger_layers},
        {"adm_select_override", bcfg.adm_select_override},
        {"default_absolute_threshold", bcfg.default_absolute_threshold},
        {"per_channel_thresholds_loaded", !bcfg.chip_thresholds.empty()},
        {"threshold_chip_slots", bcfg.chip_thresholds.size()},
        {"recording_enabled", IsRecordingConfigured()},
    };
    if (!config.threshold_file.empty()) {
      cond["threshold_file"] = config.threshold_file;
    }
    if (!config.threshold_content_sha256.empty()) {
      cond["threshold_content_sha256"] = config.threshold_content_sha256;
    }
    if (!config.campaign_id.empty()) {
      cond["campaign_id"] = config.campaign_id;
    }
    if (!config.run_type.empty()) {
      cond["run_type"] = config.run_type;
    }
    if (!config.trigger_threshold_config_sha256.empty()) {
      cond["trigger_threshold_config_sha256"] = config.trigger_threshold_config_sha256;
    }
    if (config.threshold_epoch_id > 0U) {
      cond["threshold_epoch_id"] = config.threshold_epoch_id;
    }
    return cond;
  }

  // Builds the self-describing muon.trigger_threshold_config MCAP attachment JSON and
  // computes a deterministic trigger_threshold_config_sha256 when not explicitly supplied.
  std::string BuildTriggerThresholdConfigAttachmentJson(RunProvenance& prov) const {
    const auto& bcfg = ActiveBoardConfig();
    std::uint32_t default_wire = 0;
    (void)ConvertFx3ThresholdToWire(
        bcfg.default_absolute_threshold, bcfg.threshold_convention, default_wire);

    nlohmann::json th_data = nlohmann::json::array();
    const std::size_t chips_per_adm = std::max<std::size_t>(bcfg.chips_per_adm, 1U);
    for (std::size_t idx = 0; idx < bcfg.chip_thresholds.size(); ++idx) {
      nlohmann::json wire_vals = nlohmann::json::array();
      for (std::size_t ch = 0; ch < kFx3ChannelsPerChip; ++ch) {
        std::uint32_t w = 0;
        (void)ConvertFx3ThresholdToWire(
            bcfg.chip_thresholds[idx][ch], bcfg.threshold_convention, w);
        wire_vals.push_back(w);
      }
      th_data.push_back({
          {"adm", idx / chips_per_adm},
          {"chip", idx % chips_per_adm},
          {"wire_values", std::move(wire_vals)},
      });
    }

    nlohmann::json doc = {
        {"schema_version", 1},
        {"fired_strips", bcfg.threshold_count},
        {"trigger_layers", bcfg.trigger_layers},
        {"firmware_convention",
         bcfg.threshold_convention == ThresholdConvention::kFieldRelative ? "field_relative"
                                                                          : "lab_absolute"},
        {"acquisition_mode",
         bcfg.acquisition_mode == Fx3AcquisitionMode::kCosmic ? "cosmic" : "baseline"},
        {"campaign_id", prov.campaign_id},
        {"run_type", prov.run_type},
        {"chips_per_adm", bcfg.chips_per_adm},
        {"default_absolute_threshold", bcfg.default_absolute_threshold},
        {"default_wire_threshold", default_wire},
        {"th_data", std::move(th_data)},
    };
    if (prov.trigger_threshold_config_sha256.empty()) {
      if (!config.threshold_content_sha256.empty()) {
        prov.trigger_threshold_config_sha256 = config.threshold_content_sha256;
      } else {
        prov.trigger_threshold_config_sha256 = ComputeSha256Hex(doc.dump());
      }
    }
    doc["trigger_threshold_config_sha256"] = prov.trigger_threshold_config_sha256;
    if (prov.threshold_epoch_id > 0U) {
      doc["threshold_epoch_id"] = prov.threshold_epoch_id;
    }
    return doc.dump();
  }

  void OnRawSlabProduced(SlabLease lease) noexcept {
    if (!lease || lease.meta().valid_bytes == 0) {
      return;
    }
    if (!ring_buffer.try_enqueue(std::move(lease))) {
      ring_drop_chunks.fetch_add(1U, std::memory_order_relaxed);
      dropped_frames.fetch_add(1U, std::memory_order_relaxed);
      metrics_dirty.store(true, std::memory_order_release);
      return;
    }
    // Wait-free when PipelineLoop is awake; writes once to eventfd only when sleeping.
    pipeline_signal.Notify();
  }

  void OnControlStatusObserved(ByteSpan frame) {
    if (frame.data == nullptr || frame.size == 0) {
      return;
    }
    std::lock_guard<std::mutex> lk(recorder_mu);
    if (active_writer) {
      if (!active_writer->WriteStatusRecord(frame, NowMonoNs())) {
        pending_storage_full.store(true, std::memory_order_release);
        status_dirty.store(true, std::memory_order_release);
        telemetry_cv.notify_one();
      } else {
        dirty_since_flush = true;
      }
    }
  }

  ControlMetricsSnapshot BuildMetricsSnapshot() const noexcept {
    const RawStreamTapStats tstats = tap.stats();
    ControlMetricsSnapshot m{};
    m.valid_frames = valid_frames.load(std::memory_order_relaxed);
    m.dropped_frames = dropped_frames.load(std::memory_order_relaxed);
    m.crc_errors = crc_errors.load(std::memory_order_relaxed);
    m.bytes_recorded = bytes_recorded.load(std::memory_order_relaxed);
    m.slab_active_slots = slab_store.active_slots();
    m.tap_published_chunks = tstats.published_chunks;
    m.tap_dropped_chunks =
        tstats.dropped_chunks + tap_shed_chunks.load(std::memory_order_relaxed);
    return m;
  }

  // Must be called with recorder_mu held.
  bool WriteManifestLocked(const HostTimestamp* ended_at) {
    nlohmann::json segs = nlohmann::json::array();
    for (const auto& s : active_segments) {
      segs.push_back({
          {"segment_index", s.segment_index},
          {"filename", s.filename},
          {"format_id", std::string(kMcapFormatId)},
          {"raw_data_bytes", s.raw_data_bytes},
          {"stored_bytes", s.stored_bytes},
          {"sha256", s.sha256},
          {"cleanly_sealed", s.cleanly_sealed},
          {"backup_committed", s.backup_committed},
      });
    }

    nlohmann::json provenance_json = {
        {"boot_id", active_provenance.boot_id},
        {"host_id", host_id},
        {"core_git_sha", active_provenance.core_git_sha},
        {"conditions_snapshot_id", active_provenance.conditions_snapshot_id},
        {"conditions_content_sha256", active_provenance.conditions_content_sha256},
        {"resolved_conditions", resolved_conditions_json},
    };
    if (!active_provenance.campaign_id.empty()) {
      provenance_json["campaign_id"] = active_provenance.campaign_id;
    }
    if (!active_provenance.run_type.empty()) {
      provenance_json["run_type"] = active_provenance.run_type;
    }
    if (!active_provenance.trigger_threshold_config_sha256.empty()) {
      provenance_json["trigger_threshold_config_sha256"] =
          active_provenance.trigger_threshold_config_sha256;
    }
    if (active_provenance.threshold_epoch_id > 0U) {
      provenance_json["threshold_epoch_id"] = active_provenance.threshold_epoch_id;
    }

    const std::string effective_profile =
        recording_enabled ? config.storage_profile : std::string("disabled");
    nlohmann::json manifest = {
        {"schema_version", 1},
        {"run_id", active_provenance.run_id},
        {"target", active_provenance.target_id},
        {"device_id", active_provenance.device_id},
        {"storage_profile", effective_profile},
        {"started_at", TimestampToJson(active_provenance.started_at)},
        {"provenance", std::move(provenance_json)},
        {"segments", std::move(segs)},
    };
    if (ended_at != nullptr) {
      manifest["ended_at"] = TimestampToJson(*ended_at);
    }

    const std::string compact_json = manifest.dump();
    if (control_server) {
      control_server->SetCurrentRunManifest(compact_json);
    }

    if (!recording_enabled || active_manifest_path.empty()) {
      return true;
    }
    return WriteTextFileAtomic(active_manifest_path, manifest.dump(2) + "\n");
  }

  // Must be called with recorder_mu held.
  bool OpenNextSegmentLocked() {
    if (!recording_enabled) {
      return true;
    }
    const std::uint32_t idx = next_segment_index;
    const std::string filename = FormatSegmentFilename(idx);
    const std::string full_path = (fs::path(active_run_dir) / filename).string();

    const std::uint64_t open_mono_ns = NowMonoNs();
    auto writer = std::make_unique<McapRawSegmentWriter>(full_path, config.mcap);
    if (!writer->BeginSegment(active_provenance, open_mono_ns)) {
      return false;
    }
    if (!active_trigger_config_attachment_json.empty()) {
      const ByteSpan att_span{
          reinterpret_cast<const std::byte*>(active_trigger_config_attachment_json.data()),
          active_trigger_config_attachment_json.size()};
      if (!writer->WriteAttachment(
              kMcapAttachmentTriggerThresholdConfig, "application/json", att_span, open_mono_ns)) {
        return false;
      }
    }
    active_writer = std::move(writer);
    active_segment_filename = filename;
    active_segment_path = full_path;
    last_flush_tp = Clock::now();
    dirty_since_flush = false;
    return true;
  }

  // Must be called with recorder_mu held. Records a sealed segment in strict segment_index order.
  void RecordSealedSegmentLocked(ManifestSegmentEntry entry) {
    auto it = std::lower_bound(
        active_segments.begin(),
        active_segments.end(),
        entry.segment_index,
        [](const ManifestSegmentEntry& a, std::uint32_t idx) { return a.segment_index < idx; });
    active_segments.insert(it, std::move(entry));

    last_segment_paths.clear();
    last_segment_paths.reserve(active_segments.size());
    for (const auto& s : active_segments) {
      last_segment_paths.push_back(s.full_path);
    }
  }

  // Must be called with recorder_mu held. Detaches active_writer and hands it to sealer_thread
  // (or seals synchronously if sealer_thread is not running).
  bool EnqueueActiveSegmentForSealLocked() {
    if (!active_writer) {
      return true;
    }
    PendingSealJob job{};
    job.run_generation = active_run_generation;
    job.segment_index = next_segment_index++;
    job.filename = std::move(active_segment_filename);
    job.full_path = std::move(active_segment_path);
    job.raw_data_bytes = active_writer->total_raw_bytes();
    job.seal_mono_ns = NowMonoNs();
    job.writer = std::move(active_writer);

    active_segment_filename.clear();
    active_segment_path.clear();
    dirty_since_flush = false;

    if (!sealer_thread.joinable()) {
      const bool sealed = job.writer->SealSegment(job.seal_mono_ns);
      const std::string sha256_hex =
          sealed ? job.writer->sealed_sha256() : std::string(64, '0');
      const std::uint64_t stored_bytes = job.writer->stored_bytes();
      job.writer.reset();

      ManifestSegmentEntry entry{};
      entry.segment_index = job.segment_index;
      entry.filename = std::move(job.filename);
      entry.full_path = std::move(job.full_path);
      entry.raw_data_bytes = job.raw_data_bytes;
      entry.stored_bytes = stored_bytes;
      entry.sha256 = sha256_hex;
      entry.cleanly_sealed = sealed && (sha256_hex.size() == 64U);
      entry.backup_committed = false;
      RecordSealedSegmentLocked(std::move(entry));
      return sealed;
    }

    {
      std::lock_guard<std::mutex> slk(sealer_mu);
      pending_seals.push_back(std::move(job));
      ++inflight_seals;
    }
    sealer_cv.notify_one();
    return true;
  }

  // Must be called with recorder_mu held. Rotates to a fresh MCAP segment in < 1 ms on the hot
  // pipeline thread while sealer_thread asynchronously runs SealSegment() + fdatasync() + manifest.
  bool RotateSegmentAsyncLocked() {
    if (!EnqueueActiveSegmentForSealLocked()) {
      return false;
    }
    return OpenNextSegmentLocked();
  }

  // Must NOT be called while holding recorder_mu (sealer_thread acquires recorder_mu to record
  // sealed entries before decrementing inflight_seals).
  void WaitForPendingSeals() {
    std::unique_lock<std::mutex> slk(sealer_mu);
    sealer_done_cv.wait(slk, [&]() {
      return pending_seals.empty() && inflight_seals == 0U;
    });
  }

  void SealerLoop() {
    for (;;) {
      PendingSealJob job{};
      {
        std::unique_lock<std::mutex> slk(sealer_mu);
        sealer_cv.wait(slk, [&]() { return !pending_seals.empty() || stop_sealer; });
        if (pending_seals.empty() && stop_sealer) {
          break;
        }
        job = std::move(pending_seals.front());
        pending_seals.pop_front();
      }

      // Blocking MCAP close + fdatasync + incremental SHA-256 finalization off the hot path
      // with ZERO mutexes held.
      const bool sealed = job.writer && job.writer->SealSegment(job.seal_mono_ns);
      const std::string sha256_hex =
          (sealed && job.writer) ? job.writer->sealed_sha256() : std::string(64, '0');
      const std::uint64_t stored_bytes = job.writer ? job.writer->stored_bytes() : 0U;
      job.writer.reset();

      bool manifest_ok = true;
      {
        std::lock_guard<std::mutex> rlk(recorder_mu);
        if (job.run_generation == active_run_generation) {
          ManifestSegmentEntry entry{};
          entry.segment_index = job.segment_index;
          entry.filename = std::move(job.filename);
          entry.full_path = std::move(job.full_path);
          entry.raw_data_bytes = job.raw_data_bytes;
          entry.stored_bytes = stored_bytes;
          entry.sha256 = sha256_hex;
          entry.cleanly_sealed = sealed && (sha256_hex.size() == 64U);
          entry.backup_committed = false;
          RecordSealedSegmentLocked(std::move(entry));
          manifest_ok = WriteManifestLocked(nullptr);
        }
      }

      if (!sealed || !manifest_ok) {
        pending_storage_full.store(true, std::memory_order_release);
        status_dirty.store(true, std::memory_order_release);
        telemetry_cv.notify_one();
      }

      {
        std::lock_guard<std::mutex> slk(sealer_mu);
        if (inflight_seals > 0U) {
          --inflight_seals;
        }
        if (pending_seals.empty() && inflight_seals == 0U) {
          sealer_done_cv.notify_all();
        }
      }
    }
  }

  bool OpenRunArtifacts() {
    WaitForPendingSeals();

    std::lock_guard<std::mutex> lk(recorder_mu);
    demuxer.Reset();
    tick_unwrapper.Reset();
    run_frames = 0;
    last_clock_corr_frame = 0;
    last_clock_corr_wrap = 0;
    last_parse_diag_frame = 0;
    last_parse_diag_mono_ns = 0;
    ++active_run_generation;
    active_segments.clear();
    next_segment_index = 0;
    active_writer.reset();
    active_run_dir.clear();
    active_manifest_path.clear();
    last_segment_paths.clear();

    recording_enabled = IsRecordingConfigured();

    const std::uint64_t seq = run_seq.fetch_add(1U, std::memory_order_relaxed) + 1U;
    const std::string run_id = FormatRunId(seq);

    resolved_conditions_json = BuildResolvedConditionsJson();
    if (!config.trigger_threshold_config_sha256.empty()) {
      resolved_conditions_json["trigger_threshold_config_sha256"] =
          config.trigger_threshold_config_sha256;
    }
    if (config.threshold_epoch_id > 0U) {
      resolved_conditions_json["threshold_epoch_id"] = config.threshold_epoch_id;
    }
    const std::string cond_str = resolved_conditions_json.dump();

    active_provenance = RunProvenance{};
    active_provenance.run_id = run_id;
    active_provenance.target_id = std::string(adapter->target_id());
    active_provenance.device_id = config.device_id;
    active_provenance.boot_id = boot_id;
    active_provenance.core_git_sha = config.http.core_git_sha;
    active_provenance.conditions_snapshot_id = config.conditions_snapshot_id;
    active_provenance.conditions_content_sha256 = ComputeSha256Hex(cond_str);
    active_provenance.campaign_id = config.campaign_id;
    active_provenance.run_type = config.run_type;
    active_provenance.trigger_threshold_config_sha256 = config.trigger_threshold_config_sha256;
    active_provenance.threshold_epoch_id = config.threshold_epoch_id;
    active_provenance.started_at = MakeHostTimestamp(boot_id);
    active_trigger_config_attachment_json =
        BuildTriggerThresholdConfigAttachmentJson(active_provenance);

    if (!recording_enabled) {
      (void)WriteManifestLocked(nullptr);
      next_tap_slab_is_run_start.store(true, std::memory_order_release);
      run_active = true;
      return true;
    }

    fs::path run_dir = fs::path(config.output_dir) / run_id;
    std::error_code ec;
    fs::create_directories(run_dir, ec);
    if (ec) {
      return false;
    }

    active_run_dir = run_dir.string();
    active_manifest_path = (run_dir / "run_manifest.json").string();
    last_run_dir = active_run_dir;
    last_manifest_path = active_manifest_path;

    if (!OpenNextSegmentLocked()) {
      return false;
    }
    if (!WriteManifestLocked(nullptr)) {
      active_writer.reset();
      return false;
    }

    next_tap_slab_is_run_start.store(true, std::memory_order_release);
    run_active = true;
    return true;
  }

  // Called by pipeline_thread after draining every SlabLease in ring_buffer.
  void FinalizeRunOnPipelineThread() {
    {
      std::lock_guard<std::mutex> lk(recorder_mu);
      if (!run_active) {
        return;
      }
      demuxer.FinishStream();
      if (recording_enabled) {
        (void)EnqueueActiveSegmentForSealLocked();
      }
    }

    // Wait for every background seal (including earlier mid-run rotations and the final segment)
    // to finish cleanly before stamping ended_at into run_manifest.json.
    WaitForPendingSeals();

    {
      std::lock_guard<std::mutex> lk(recorder_mu);
      if (!run_active) {
        return;
      }
      const HostTimestamp ended_at = MakeHostTimestamp(boot_id);
      (void)WriteManifestLocked(&ended_at);
      run_active = false;
    }
    metrics_dirty.store(true, std::memory_order_release);
    telemetry_cv.notify_one();
  }

  // Called from command thread (or Stop) after producer has stopped pushing new leases.
  void RequestPipelineDrainAndWait() {
    std::unique_lock<std::mutex> lk(drain_mu);
    if (!pipeline_thread.joinable()) {
      lk.unlock();
      FinalizeRunOnPipelineThread();
      return;
    }
    const std::uint64_t target_gen = ++drain_generation;
    drain_requested = true;
    drain_pending.store(true, std::memory_order_release);
    pipeline_signal.Notify();
    drain_cv.wait(lk, [&]() {
      return drained_generation >= target_gen || stop_threads.load(std::memory_order_acquire);
    });
  }

  void ProcessOneSlabLease(SlabLease lease) {
    if (!lease || lease.meta().valid_bytes == 0) {
      return;
    }

    const std::uint64_t rx_mono_ns =
        (lease.meta().host_mono_ns != 0U) ? lease.meta().host_mono_ns : NowMonoNs();
    lease.meta().host_mono_ns = rx_mono_ns;
    lease.meta().sequence_no = tap_seq.fetch_add(1U, std::memory_order_relaxed) + 1U;

    // 1. Live ZeroMQ zero-copy fan-out with soft-watermark shedding (daq:ADR-009, ADR-010).
    if (slab_store.is_soft_watermark_reached()) {
      tap_shed_chunks.fetch_add(1U, std::memory_order_relaxed);
      if (!tap_currently_shed) {
        tap_currently_shed = true;
        pending_consumer_degraded.store(true, std::memory_order_release);
        status_dirty.store(true, std::memory_order_release);
        telemetry_cv.notify_one();
      }
    } else {
      if (tap_currently_shed) {
        tap_currently_shed = false;
        pending_consumer_restored.store(true, std::memory_order_release);
        status_dirty.store(true, std::memory_order_release);
        telemetry_cv.notify_one();
      }
      if (next_tap_slab_is_run_start.exchange(false, std::memory_order_acq_rel)) {
        lease.meta().flags |= kRawTapFlagRunStart;
      }
      (void)tap.TryPublish(lease.Share());
    }

    // 2. Inline Level-1 demux + CommsChampion ParseDiagnosticsRecord (sampled + anomaly) +
    //    multi-channel MCAP write with RX-time host_mono_ns stamping.
    struct PipelineDemuxSink final : IDemuxSink {
      Impl& self;
      std::uint64_t rx_mono_ns;
      PipelineDemuxSink(Impl& s, std::uint64_t rx_ns) noexcept : self(s), rx_mono_ns(rx_ns) {}

      void OnControlStatusBytes(ByteSpan frame, TimePoint) override {
        const std::uint64_t mono_ns = (rx_mono_ns != 0U) ? rx_mono_ns : NowMonoNs();
        std::lock_guard<std::mutex> lk(self.recorder_mu);
        if (self.active_writer) {
          if (!self.active_writer->WriteStatusRecord(frame, mono_ns)) {
            self.pending_storage_full.store(true, std::memory_order_release);
            self.status_dirty.store(true, std::memory_order_release);
            self.telemetry_cv.notify_one();
          } else {
            self.dirty_since_flush = true;
          }
        }
      }

      void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta& meta, TimePoint) override {
        const std::uint64_t mono_ns = (rx_mono_ns != 0U) ? rx_mono_ns : NowMonoNs();
        const std::uint64_t unwrapped = self.tick_unwrapper.Unwrap(meta.device_timestamp_ticks);
        const std::uint64_t wraps = self.tick_unwrapper.wrap_count();
        ++self.run_frames;

        self.valid_frames.fetch_add(1U, std::memory_order_relaxed);
        if (!meta.crc_ok) {
          self.crc_errors.fetch_add(1U, std::memory_order_relaxed);
        }
        if (meta.index_gap) {
          self.dropped_frames.fetch_add(1U, std::memory_order_relaxed);
          self.pending_continuity_gap.store(true, std::memory_order_release);
        }

        // Run zero-allocation inline diagnostics on every frame so inner ChipFrame/sync/CRC
        // anomalies are always caught, while only serializing JSON to /daq/parse_diag on frame 1,
        // immediately on any anomaly, or at the sampled frame/time cadence.
        ParseDiagnosticsRecord diag{};
        const bool diag_ok = DecodeUsbFrameDiagnostics(frame, unwrapped, mono_ns, diag);
        const bool is_anomaly = (!meta.crc_ok) || meta.index_gap || !diag_ok ||
                                !diag.crc_ok || !diag.sync_ok ||
                                (diag.error_flags != kFx3ParseErrNone);
        const bool due_frame =
            (self.config.parse_diag_sample_interval_frames > 0U) &&
            (self.run_frames - self.last_parse_diag_frame >=
             self.config.parse_diag_sample_interval_frames);
        const bool due_time =
            (self.config.parse_diag_interval_ms > 0U) &&
            (mono_ns >= self.last_parse_diag_mono_ns) &&
            ((mono_ns - self.last_parse_diag_mono_ns) >=
             static_cast<std::uint64_t>(self.config.parse_diag_interval_ms) * 1000000ULL);
        const bool need_parse_diag =
            (self.run_frames == 1U) || is_anomaly || due_frame || due_time;

        std::lock_guard<std::mutex> lk(self.recorder_mu);
        if (!self.active_writer) {
          return;
        }

        bool ok = self.active_writer->WriteDataChunk(
            frame,
            mono_ns,
            meta.frame_index,
            1U,
            kRawSegFlagStartsOnFrameBoundary | kRawSegFlagEndsOnFrameBoundary);
        if (ok) {
          self.bytes_recorded.fetch_add(frame.size, std::memory_order_relaxed);
          if (need_parse_diag) {
            ok = self.active_writer->WriteParseDiagnostics(diag);
            if (ok) {
              self.last_parse_diag_frame = self.run_frames;
              self.last_parse_diag_mono_ns = mono_ns;
            }
          }
        }

        const bool need_clock_corr =
            (self.run_frames == 1U) || (wraps != self.last_clock_corr_wrap) ||
            (self.config.clock_corr_interval_frames > 0U &&
             (self.run_frames - self.last_clock_corr_frame) >=
                 self.config.clock_corr_interval_frames);
        if (ok && need_clock_corr) {
          const std::uint64_t now_mono = NowMonoNs();
          const std::uint64_t now_utc = NowUtcNs();
          const std::uint64_t dwell_ns = (now_mono > mono_ns) ? (now_mono - mono_ns) : 0U;
          ClockCorrelationRecord cc{};
          cc.source_ticks = unwrapped;
          cc.tick_period_ns = 8U;
          cc.wrap_bits = 32U;
          cc.utc_ns = (now_utc > dwell_ns) ? (now_utc - dwell_ns) : now_utc;
          cc.mono_ns = mono_ns;
          cc.uncertainty_ns = 5000000U;
          cc.sync_state = SyncState::kUnsynced;
          ok = self.active_writer->WriteClockCorrelation(cc);
          self.last_clock_corr_frame = self.run_frames;
          self.last_clock_corr_wrap = wraps;
        }

        if (ok) {
          self.dirty_since_flush = true;
          if (self.config.segment_max_raw_bytes > 0U &&
              self.active_writer->total_raw_bytes() >= self.config.segment_max_raw_bytes) {
            ok = self.RotateSegmentAsyncLocked();
          }
        }

        if (!ok) {
          self.pending_storage_full.store(true, std::memory_order_release);
          self.status_dirty.store(true, std::memory_order_release);
          self.telemetry_cv.notify_one();
        }
      }
    };

    const TimePoint rx_tp{
        std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(rx_mono_ns))};
    PipelineDemuxSink sink(*this, rx_mono_ns);
    demuxer.IngestChunk(lease.valid_span(), rx_tp, sink);
    metrics_dirty.store(true, std::memory_order_release);
  }

  void MaybeFlushPeriodicChunk() {
    if (config.flush_interval_ms == 0U) {
      return;
    }
    std::lock_guard<std::mutex> lk(recorder_mu);
    if (!active_writer || !dirty_since_flush) {
      return;
    }
    const auto now = Clock::now();
    if (now - last_flush_tp >= std::chrono::milliseconds(config.flush_interval_ms)) {
      if (!active_writer->FlushChunk()) {
        pending_storage_full.store(true, std::memory_order_release);
        status_dirty.store(true, std::memory_order_release);
        telemetry_cv.notify_one();
      } else {
        last_flush_tp = now;
        dirty_since_flush = false;
      }
    }
  }

  void PipelineLoop() {
    while (!stop_threads.load(std::memory_order_acquire)) {
      SlabLease lease;
      if (ring_buffer.try_dequeue(lease)) {
        ProcessOneSlabLease(std::move(lease));
      } else {
        (void)pipeline_signal.WaitFor(std::chrono::milliseconds(20), [&]() {
          return ring_buffer.peek() != nullptr ||
                 drain_pending.load(std::memory_order_acquire) ||
                 stop_threads.load(std::memory_order_acquire);
        });
        if (ring_buffer.try_dequeue(lease)) {
          ProcessOneSlabLease(std::move(lease));
        }
      }

      MaybeFlushPeriodicChunk();

      // Check if stop/abort requested a complete drain + MCAP seal.
      if (drain_pending.load(std::memory_order_acquire)) {
        bool do_drain = false;
        std::uint64_t target_gen = 0;
        {
          std::lock_guard<std::mutex> lk(drain_mu);
          if (drain_requested) {
            do_drain = true;
            target_gen = drain_generation;
          }
        }
        if (do_drain) {
          SlabLease tail;
          while (ring_buffer.try_dequeue(tail)) {
            ProcessOneSlabLease(std::move(tail));
          }
          FinalizeRunOnPipelineThread();
          {
            std::lock_guard<std::mutex> lk(drain_mu);
            drained_generation = target_gen;
            if (drain_generation == target_gen) {
              drain_requested = false;
              drain_pending.store(false, std::memory_order_release);
            }
          }
          drain_cv.notify_all();
        }
      }
    }

    // Final drain on shutdown so zero SlabStore leases are leaked.
    SlabLease tail;
    while (ring_buffer.try_dequeue(tail)) {
      ProcessOneSlabLease(std::move(tail));
    }
    FinalizeRunOnPipelineThread();
    {
      std::lock_guard<std::mutex> lk(drain_mu);
      drained_generation = drain_generation;
      drain_requested = false;
      drain_pending.store(false, std::memory_order_release);
    }
    drain_cv.notify_all();
  }

  void TelemetryLoop() {
    while (!stop_threads.load(std::memory_order_acquire)) {
      {
        std::unique_lock<std::mutex> lk(telemetry_mu);
        telemetry_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
          return stop_threads.load(std::memory_order_acquire) ||
                 metrics_dirty.load(std::memory_order_acquire) ||
                 status_dirty.load(std::memory_order_acquire);
        });
      }
      if (stop_threads.load(std::memory_order_acquire)) {
        break;
      }

      bool need_status_broadcast = status_dirty.exchange(false, std::memory_order_acq_rel);

      // Apply any asynchronous FSM events under control_mu (never holding control_mu across HTTP calls).
      {
        std::lock_guard<std::mutex> lk(control_mu);
        if (pending_continuity_gap.exchange(false, std::memory_order_acq_rel)) {
          fsm.SetContinuityState(ContinuityState::kGapsDetected);
          need_status_broadcast = true;
        }
        if (pending_consumer_degraded.exchange(false, std::memory_order_acq_rel)) {
          (void)fsm.Handle(Event::kConsumerDegraded);
          need_status_broadcast = true;
        }
        if (pending_consumer_restored.exchange(false, std::memory_order_acq_rel)) {
          (void)fsm.Handle(Event::kConsumerRestored);
          need_status_broadcast = true;
        }
        if (pending_storage_full.exchange(false, std::memory_order_acq_rel)) {
          const auto st = fsm.snapshot().lifecycle;
          if (st == LifecycleState::kRunning || st == LifecycleState::kStarting ||
              st == LifecycleState::kReady ||
              (st == LifecycleState::kFault &&
               fsm.snapshot().fault_substate == FaultSubstate::kRecovering)) {
            if (st == LifecycleState::kRunning || st == LifecycleState::kStarting) {
              if (auto stop_wf = adapter->CreateWorkflow(WorkflowKind::kStop)) {
                struct NoOpCb final : IWorkflowCallbacks {
                  void OnStepProgress(const WorkflowStepProgress&) override {}
                  void OnWorkflowSucceeded() override {}
                  void OnWorkflowFailed(std::string_view) override {}
                  void OnWorkflowTimeout(std::string_view) override {}
                } noop;
                stop_wf->Start(noop);
              }
              RequestPipelineDrainAndWait();
            }
            (void)fsm.Handle(Event::kStorageFull);
            need_status_broadcast = true;
          }
        }
        if (pending_transport_lost.exchange(false, std::memory_order_acq_rel)) {
          DisconnectAdapterLocked();
          RequestPipelineDrainAndWait();
          (void)fsm.Handle(Event::kTransportLost);
          need_status_broadcast = true;
        }
      }

      if (metrics_dirty.exchange(false, std::memory_order_acq_rel) || need_status_broadcast) {
        control_server->UpdateMetrics(BuildMetricsSnapshot());
      }
      if (need_status_broadcast) {
        control_server->PublishStatusUpdate();
      }
    }
  }

  void DisconnectAdapterLocked() noexcept {
    if (fx3_adapter_owned) {
      fx3_adapter_owned->Disconnect();
    }
    if (mock_adapter_owned) {
      mock_adapter_owned->Disconnect();
    }
  }

  struct WorkflowOutcome {
    enum class Kind { kNone, kSucceeded, kFailed, kTimeout };
    Kind kind{Kind::kNone};
    std::string detail;
  };

  WorkflowOutcome RunBoardWorkflowLocked(WorkflowKind kind) {
    WorkflowOutcome out{};
    auto wf = adapter->CreateWorkflow(kind);
    if (!wf) {
      out.kind = WorkflowOutcome::Kind::kFailed;
      out.detail = "adapter returned null workflow";
      return out;
    }

    struct Callbacks final : IWorkflowCallbacks {
      DeviceStateMachine& machine;
      WorkflowOutcome& outcome;

      Callbacks(DeviceStateMachine& m, WorkflowOutcome& o) : machine(m), outcome(o) {}

      void OnStepProgress(const WorkflowStepProgress& progress) override {
        machine.SetWorkflowProgress(progress.substate, progress.step_index, progress.step_total);
        (void)machine.Handle(Event::kWorkflowStep);
      }
      void OnWorkflowSucceeded() override { outcome.kind = WorkflowOutcome::Kind::kSucceeded; }
      void OnWorkflowFailed(std::string_view reason) override {
        outcome.kind = WorkflowOutcome::Kind::kFailed;
        outcome.detail = std::string(reason);
      }
      void OnWorkflowTimeout(std::string_view step_name) override {
        outcome.kind = WorkflowOutcome::Kind::kTimeout;
        outcome.detail = "timeout at " + std::string(step_name);
      }
    };

    Callbacks cb(fsm, out);
    wf->Start(cb);
    return out;
  }

  void RunBoundedRecoveryLoopLocked() {
    while (fsm.snapshot().lifecycle == LifecycleState::kFault &&
           fsm.snapshot().fault_substate == FaultSubstate::kRecovering) {
      const WorkflowOutcome rec = RunBoardWorkflowLocked(WorkflowKind::kRecover);
      if (rec.kind == WorkflowOutcome::Kind::kSucceeded) {
        (void)fsm.Handle(Event::kWorkflowSucceeded);
        break;
      }
      if (rec.kind == WorkflowOutcome::Kind::kTimeout) {
        (void)fsm.Handle(Event::kWorkflowTimeout);
      } else {
        (void)fsm.Handle(Event::kWorkflowFailed);
      }
    }
  }

  static bool ParseParamUint32(const nlohmann::json& v, std::uint32_t& out) {
    if (v.is_number_unsigned()) {
      const auto u = v.get<std::uint64_t>();
      if (u > 0xFFFFFFFFULL) {
        return false;
      }
      out = static_cast<std::uint32_t>(u);
      return true;
    }
    if (v.is_number_integer()) {
      const auto i = v.get<std::int64_t>();
      if (i < 0 || i > 0xFFFFFFFFLL) {
        return false;
      }
      out = static_cast<std::uint32_t>(i);
      return true;
    }
    if (v.is_string()) {
      const std::string s = v.get<std::string>();
      if (s.empty() || s[0] == '-' || s[0] == '+') {
        return false;
      }
      errno = 0;
      char* end = nullptr;
      const unsigned long long val = std::strtoull(s.c_str(), &end, 0);
      if (errno != 0 || end == nullptr || *end != '\0' || val > 0xFFFFFFFFULL) {
        return false;
      }
      out = static_cast<std::uint32_t>(val);
      return true;
    }
    return false;
  }

  static bool ParseWorkModeParam(const nlohmann::json& v, Fx3AcquisitionMode& out) {
    if (v.is_string()) {
      std::string s = v.get<std::string>();
      for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      if (s == "baseline" || s == "0x0f" || s == "0x00") {
        out = Fx3AcquisitionMode::kBaseline;
        return true;
      }
      if (s == "cosmic" || s == "0x0b" || s == "0x01") {
        out = Fx3AcquisitionMode::kCosmic;
        return true;
      }
      return false;
    }
    std::uint32_t num = 0;
    if (ParseParamUint32(v, num)) {
      if (num == 0x0FU || num == 0x00U) {
        out = Fx3AcquisitionMode::kBaseline;
        return true;
      }
      if (num == 0x0BU || num == 0x01U) {
        out = Fx3AcquisitionMode::kCosmic;
        return true;
      }
    }
    return false;
  }

  // Must be called with control_mu held. Validates and applies primitive per-run hardware
  // parameters from CommandRequest.parameters on `configure` atomically (no partial mutation).
  bool ApplyConfigureParametersLocked(const std::string& parameters_json, std::string& out_error) {
    nlohmann::json params;
    try {
      params = nlohmann::json::parse(parameters_json);
    } catch (const std::exception& e) {
      out_error = std::string("failed to parse configure parameters JSON: ") + e.what();
      return false;
    }
    if (!params.is_object()) {
      out_error = "configure parameters must be a JSON object";
      return false;
    }
    if (params.empty()) {
      return true;
    }

    static const std::set<std::string> kAllowedKeys = {
        "work_mode",
        "acquisition_mode",
        "threshold_mode",
        "threshold_convention",
        "fired_strips",
        "threshold_count",
        "trigger_layers",
        "chips_per_adm",
        "adm_select",
        "adm_select_override",
        "reg0",
        "reg0_default",
        "reg1",
        "reg1_default",
        "default_absolute_threshold",
        "clear_chip_thresholds",
        "threshold_file",
        "thresholds",
        "channels",
        "chips",
        "value_domain",
        "recording_enabled",
        "conditions_snapshot_id",
        "campaign_id",
        "run_type",
        "trigger_threshold_config_sha256",
        "threshold_epoch_id",
    };
    for (auto it = params.begin(); it != params.end(); ++it) {
      if (kAllowedKeys.count(it.key()) == 0U) {
        out_error = "unknown configure parameter '" + it.key() + "'";
        return false;
      }
    }

    Fx3BoardConfig next_board = ActiveBoardConfig();
    bool next_recording_disabled = recording_disabled_override;
    std::string next_snapshot_id = config.conditions_snapshot_id;
    std::string next_th_file = config.threshold_file;
    std::string next_th_sha = config.threshold_content_sha256;
    std::string next_campaign_id = config.campaign_id;
    std::string next_run_type = config.run_type;
    std::string next_trig_cfg_sha = config.trigger_threshold_config_sha256;
    std::uint64_t next_threshold_epoch_id = config.threshold_epoch_id;

    if (params.contains("work_mode") && params.contains("acquisition_mode")) {
      out_error = "specify only one of 'work_mode' or 'acquisition_mode'";
      return false;
    }
    if (params.contains("work_mode") || params.contains("acquisition_mode")) {
      const auto& wm =
          params.contains("work_mode") ? params["work_mode"] : params["acquisition_mode"];
      if (!ParseWorkModeParam(wm, next_board.acquisition_mode)) {
        out_error =
            "invalid work_mode/acquisition_mode (expected 'baseline'|'cosmic'|0x0F|0x0B|0x00|0x01)";
        return false;
      }
    }

    if (params.contains("threshold_mode") && params.contains("threshold_convention")) {
      out_error = "specify only one of 'threshold_mode' or 'threshold_convention'";
      return false;
    }
    if (params.contains("threshold_mode") || params.contains("threshold_convention")) {
      const auto& tm = params.contains("threshold_mode") ? params["threshold_mode"]
                                                         : params["threshold_convention"];
      if (!tm.is_string()) {
        out_error = "threshold_mode/threshold_convention must be a string";
        return false;
      }
      std::string s = tm.get<std::string>();
      for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      if (s == "field_relative") {
        next_board.threshold_convention = ThresholdConvention::kFieldRelative;
      } else if (s == "lab_absolute") {
        next_board.threshold_convention = ThresholdConvention::kLabAbsolute;
      } else {
        out_error = "invalid threshold_convention '" + s +
                    "' (expected 'field_relative' or 'lab_absolute')";
        return false;
      }
    }

    if (params.contains("chips_per_adm")) {
      std::uint32_t v = 0;
      if (!ParseParamUint32(params["chips_per_adm"], v) || v == 0U || v > kFx3MaxRegisterChips ||
          !IsValidFx3CommandLength(kFx3ShortCommandBytes + (static_cast<std::size_t>(v) * 4U))) {
        out_error = "invalid chips_per_adm (must be in [1, 255] and avoid 512-byte command length)";
        return false;
      }
      next_board.chips_per_adm = static_cast<std::size_t>(v);
    }

    if (params.contains("fired_strips") && params.contains("threshold_count")) {
      out_error = "specify only one of 'fired_strips' or 'threshold_count'";
      return false;
    }
    if (params.contains("fired_strips") || params.contains("threshold_count")) {
      const auto& fs_val =
          params.contains("fired_strips") ? params["fired_strips"] : params["threshold_count"];
      std::uint32_t v = 0;
      if (!ParseParamUint32(fs_val, v) || v > 255U) {
        out_error = "invalid fired_strips/threshold_count (must be uint8 in [0, 255])";
        return false;
      }
      next_board.threshold_count = static_cast<std::uint8_t>(v);
    }

    if (params.contains("trigger_layers")) {
      std::uint32_t v = 0;
      if (!ParseParamUint32(params["trigger_layers"], v) || v > 255U) {
        out_error = "invalid trigger_layers (must be uint8 in [0, 255])";
        return false;
      }
      next_board.trigger_layers = static_cast<std::uint8_t>(v);
    }

    if (params.contains("adm_select") && params.contains("adm_select_override")) {
      out_error = "specify only one of 'adm_select' or 'adm_select_override'";
      return false;
    }
    if (params.contains("adm_select") || params.contains("adm_select_override")) {
      const auto& am =
          params.contains("adm_select") ? params["adm_select"] : params["adm_select_override"];
      std::uint32_t v = 0;
      if (!ParseParamUint32(am, v) || v > 255U) {
        out_error = "invalid adm_select_override (must be uint8 in [0, 255])";
        return false;
      }
      next_board.adm_select_override = static_cast<std::uint8_t>(v);
    }

    if (params.contains("reg0") || params.contains("reg0_default")) {
      const auto& r0 = params.contains("reg0") ? params["reg0"] : params["reg0_default"];
      std::uint32_t v = 0;
      if (!ParseParamUint32(r0, v) || v > kFx3MaxUInt24) {
        out_error = "invalid reg0_default (must be 24-bit unsigned)";
        return false;
      }
      next_board.reg0_default = v;
    }

    if (params.contains("reg1") || params.contains("reg1_default")) {
      const auto& r1 = params.contains("reg1") ? params["reg1"] : params["reg1_default"];
      std::uint32_t v = 0;
      if (!ParseParamUint32(r1, v) || v > kFx3MaxUInt24) {
        out_error = "invalid reg1_default (must be 24-bit unsigned)";
        return false;
      }
      next_board.reg1_default = v;
    }

    const bool has_default_th = params.contains("default_absolute_threshold");
    if (has_default_th) {
      std::uint32_t v = 0;
      if (!ParseParamUint32(params["default_absolute_threshold"], v)) {
        out_error = "invalid default_absolute_threshold";
        return false;
      }
      next_board.default_absolute_threshold = v;
    }

    const bool has_th_file = params.contains("threshold_file");
    const bool has_inline_th =
        params.contains("thresholds") || params.contains("channels") || params.contains("chips");
    if (has_th_file && has_inline_th) {
      out_error = "specify either 'threshold_file' or inline 'thresholds'/'channels'/'chips', not both";
      return false;
    }

    bool explicit_clear = false;
    bool explicit_keep = false;
    if (params.contains("clear_chip_thresholds")) {
      if (!params["clear_chip_thresholds"].is_boolean()) {
        out_error = "clear_chip_thresholds must be a boolean";
        return false;
      }
      explicit_clear = params["clear_chip_thresholds"].get<bool>();
      explicit_keep = !explicit_clear;
    }

    if (explicit_clear || (has_default_th && !has_th_file && !has_inline_th && !explicit_keep)) {
      next_board.chip_thresholds.clear();
      next_th_file.clear();
      next_th_sha.clear();
      if (!params.contains("trigger_threshold_config_sha256")) {
        next_trig_cfg_sha.clear();
      }
      if (!params.contains("threshold_epoch_id")) {
        next_threshold_epoch_id = 0U;
      }
    }

    if (has_th_file) {
      if (!params["threshold_file"].is_string()) {
        out_error = "threshold_file must be a string path";
        return false;
      }
      const std::string path = params["threshold_file"].get<std::string>();
      if (path.empty()) {
        next_board.chip_thresholds.clear();
        next_th_file.clear();
        next_th_sha.clear();
      } else {
        const auto loaded = LoadFx3ThresholdsFromFile(
            path, next_board.chips_per_adm, next_board.threshold_convention,
            next_board.default_absolute_threshold);
        if (!loaded.ok) {
          out_error = loaded.error;
          return false;
        }
        next_board.chip_thresholds = loaded.chip_thresholds;
        next_th_file = path;
        next_th_sha = loaded.content_sha256;
      }
    } else if (has_inline_th) {
      nlohmann::json th_obj;
      if (params.contains("thresholds")) {
        if (!params["thresholds"].is_object()) {
          out_error = "'thresholds' parameter must be a JSON object";
          return false;
        }
        th_obj = params["thresholds"];
      } else {
        th_obj = nlohmann::json::object();
        if (params.contains("channels")) {
          th_obj["channels"] = params["channels"];
        }
        if (params.contains("chips")) {
          th_obj["chips"] = params["chips"];
        }
        if (params.contains("value_domain")) {
          th_obj["value_domain"] = params["value_domain"];
        }
      }
      const auto loaded = LoadFx3ThresholdsFromJson(
          th_obj.dump(), next_board.chips_per_adm, next_board.threshold_convention,
          next_board.default_absolute_threshold);
      if (!loaded.ok) {
        out_error = loaded.error;
        return false;
      }
      next_board.chip_thresholds = loaded.chip_thresholds;
      next_th_file = "<inline>";
      next_th_sha = loaded.content_sha256;
    }

    // Re-validate default and any retained chip_thresholds against the effective convention.
    std::uint32_t check_wire = 0;
    if (!ConvertFx3ThresholdToWire(
            next_board.default_absolute_threshold, next_board.threshold_convention, check_wire)) {
      out_error = "default_absolute_threshold out of valid range for active threshold_convention";
      return false;
    }
    for (std::size_t idx = 0; idx < next_board.chip_thresholds.size(); ++idx) {
      for (std::size_t ch = 0; ch < kFx3ChannelsPerChip; ++ch) {
        if (!ConvertFx3ThresholdToWire(
                next_board.chip_thresholds[idx][ch], next_board.threshold_convention, check_wire)) {
          out_error = "existing per-channel thresholds incompatible with new threshold_convention "
                      "(pass clear_chip_thresholds=true or reload thresholds)";
          return false;
        }
      }
    }

    if (params.contains("recording_enabled")) {
      if (!params["recording_enabled"].is_boolean()) {
        out_error = "recording_enabled must be a boolean";
        return false;
      }
      const bool want_rec = params["recording_enabled"].get<bool>();
      if (want_rec && (config.output_dir.empty() || config.storage_profile == "disabled")) {
        out_error =
            "cannot enable recording_enabled=true when daemon has no output_dir or storage_profile=disabled";
        return false;
      }
      next_recording_disabled = !want_rec;
    }

    if (params.contains("conditions_snapshot_id")) {
      if (!params["conditions_snapshot_id"].is_string() ||
          params["conditions_snapshot_id"].get<std::string>().empty()) {
        out_error = "conditions_snapshot_id must be a non-empty string";
        return false;
      }
      next_snapshot_id = params["conditions_snapshot_id"].get<std::string>();
    }

    if (params.contains("campaign_id")) {
      if (!params["campaign_id"].is_string()) {
        out_error = "campaign_id must be a string";
        return false;
      }
      next_campaign_id = params["campaign_id"].get<std::string>();
    }

    if (params.contains("run_type")) {
      if (!params["run_type"].is_string()) {
        out_error = "run_type must be a string";
        return false;
      }
      std::string rt = params["run_type"].get<std::string>();
      for (char& c : rt) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      if (!rt.empty() && rt != "cosmic" && rt != "baseline_calib" && rt != "canary") {
        out_error = "invalid run_type '" + rt +
                    "' (expected 'cosmic', 'baseline_calib', 'canary', or empty)";
        return false;
      }
      next_run_type = std::move(rt);
      if (next_run_type == "baseline_calib") {
        // Baseline calibration runs must not inherit stale physics threshold provenance.
        if (!params.contains("trigger_threshold_config_sha256")) {
          next_trig_cfg_sha.clear();
        }
        if (!params.contains("threshold_epoch_id")) {
          next_threshold_epoch_id = 0U;
        }
      }
    }

    if (params.contains("trigger_threshold_config_sha256")) {
      if (!params["trigger_threshold_config_sha256"].is_string()) {
        out_error = "trigger_threshold_config_sha256 must be a string";
        return false;
      }
      std::string sha = params["trigger_threshold_config_sha256"].get<std::string>();
      if (!sha.empty()) {
        if (sha.size() != 64U) {
          out_error = "trigger_threshold_config_sha256 must be a 64-character hex string";
          return false;
        }
        for (char& c : sha) {
          if (!std::isxdigit(static_cast<unsigned char>(c))) {
            out_error = "trigger_threshold_config_sha256 contains non-hex characters";
            return false;
          }
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
      }
      next_trig_cfg_sha = std::move(sha);
    }

    if (params.contains("threshold_epoch_id")) {
      if (!params["threshold_epoch_id"].is_number_integer()) {
        out_error = "threshold_epoch_id must be a non-negative integer";
        return false;
      }
      const auto ep = params["threshold_epoch_id"].get<std::int64_t>();
      if (ep < 0) {
        out_error = "threshold_epoch_id must be >= 0";
        return false;
      }
      next_threshold_epoch_id = static_cast<std::uint64_t>(ep);
    }

    // Commit validated configuration atomically while preserving adapter callbacks.
    if (config.mode == DaqBoardMode::kMock) {
      config.mock.board = next_board;
      if (mock_adapter_owned) {
        MockFx3BoardConfig mcfg = mock_adapter_owned->config();
        const auto saved_raw = mcfg.board.on_raw_slab;
        const auto saved_lost = mcfg.board.on_transport_lost;
        const auto saved_status = mcfg.board.on_status_frame;
        mcfg.board = next_board;
        mcfg.board.on_raw_slab = saved_raw;
        mcfg.board.on_transport_lost = saved_lost;
        mcfg.board.on_status_frame = saved_status;
        mock_adapter_owned->UpdateConfig(mcfg);
      }
    } else {
      config.fx3 = next_board;
      if (fx3_adapter_owned) {
        Fx3BoardConfig fcfg = fx3_adapter_owned->config();
        const auto saved_raw = fcfg.on_raw_slab;
        const auto saved_lost = fcfg.on_transport_lost;
        const auto saved_status = fcfg.on_status_frame;
        fcfg = next_board;
        fcfg.on_raw_slab = saved_raw;
        fcfg.on_transport_lost = saved_lost;
        fcfg.on_status_frame = saved_status;
        fx3_adapter_owned->UpdateConfig(fcfg);
      }
    }

    recording_disabled_override = next_recording_disabled;
    config.conditions_snapshot_id = std::move(next_snapshot_id);
    config.threshold_file = std::move(next_th_file);
    config.threshold_content_sha256 = std::move(next_th_sha);
    config.campaign_id = std::move(next_campaign_id);
    config.run_type = std::move(next_run_type);
    config.trigger_threshold_config_sha256 = std::move(next_trig_cfg_sha);
    config.threshold_epoch_id = next_threshold_epoch_id;
    fsm.SetStorageState(IsRecordingConfigured() ? StorageState::kReady : StorageState::kDisabled);
    return true;
  }

  // Invoked by LibhvControlServer while holding LibhvControlServer::Impl::state_mu.
  // MUST NEVER call control_server->UpdateMetrics() or PublishStatusUpdate() directly!
  CommandHookResult HandleCommandHook(Event cmd_event,
                                      const std::string& request_id,
                                      const std::string& parameters_json) {
    std::lock_guard<std::mutex> lk(control_mu);

    const LifecycleState before_state = fsm.snapshot().lifecycle;
    const FaultSubstate before_sub = fsm.snapshot().fault_substate;
    const bool was_rearm_only = fsm.snapshot().rearm_volatile_only;

    if (cmd_event == Event::kConfigRequested && !parameters_json.empty()) {
      if (before_state != LifecycleState::kStandby && before_state != LifecycleState::kReady) {
        CommandHookResult rej{};
        rej.transition = fsm.Handle(cmd_event);
        return rej;
      }
      std::string param_err;
      if (!ApplyConfigureParametersLocked(parameters_json, param_err)) {
        CommandHookResult bad{};
        bad.invalid_parameters = true;
        bad.error_code = "INVALID_PARAMETERS";
        bad.error_detail = std::move(param_err);
        return bad;
      }
    }

    TransitionResult res = fsm.Handle(cmd_event);
    if (!res.accepted) {
      CommandHookResult rej{};
      rej.transition = std::move(res);
      return rej;
    }

    CommandContext ctx{};
    ctx.name = std::string(DeviceStateMachine::ToString(cmd_event)) + ":" + request_id;
    ctx.issued_at = Clock::now();
    fsm.SetCurrentCommand(std::move(ctx));

    std::string final_summary = res.action_summary;

    switch (res.next) {
      case LifecycleState::kInitializing: {
        const WorkflowOutcome wf = RunBoardWorkflowLocked(WorkflowKind::kInitialize);
        if (wf.kind == WorkflowOutcome::Kind::kSucceeded) {
          final_summary = fsm.Handle(Event::kWorkflowSucceeded).action_summary;
        } else if (wf.kind == WorkflowOutcome::Kind::kTimeout) {
          final_summary = fsm.Handle(Event::kWorkflowTimeout).action_summary;
        } else {
          final_summary = fsm.Handle(Event::kWorkflowFailed).action_summary;
        }
        break;
      }

      case LifecycleState::kConfiguring: {
        const WorkflowOutcome wf = RunBoardWorkflowLocked(WorkflowKind::kConfigureFull);
        if (wf.kind == WorkflowOutcome::Kind::kSucceeded) {
          final_summary = fsm.Handle(Event::kWorkflowSucceeded).action_summary;
        } else {
          (void)fsm.Handle(wf.kind == WorkflowOutcome::Kind::kTimeout ? Event::kWorkflowTimeout
                                                                      : Event::kWorkflowFailed);
          RunBoundedRecoveryLoopLocked();
          final_summary = wf.detail.empty() ? "configure_failed" : wf.detail;
        }
        break;
      }

      case LifecycleState::kStarting: {
        if (!OpenRunArtifacts()) {
          final_summary = fsm.Handle(Event::kStorageFull).action_summary;
          break;
        }
        if (IsRecordingConfigured()) {
          fsm.SetStorageState(StorageState::kRecording);
        }
        const WorkflowKind start_kind =
            was_rearm_only ? WorkflowKind::kStartRearmVolatile : WorkflowKind::kStartFresh;
        const WorkflowOutcome wf = RunBoardWorkflowLocked(start_kind);
        if (wf.kind == WorkflowOutcome::Kind::kSucceeded) {
          final_summary = fsm.Handle(Event::kWorkflowSucceeded).action_summary;
        } else {
          RequestPipelineDrainAndWait();
          if (IsRecordingConfigured()) {
            fsm.SetStorageState(StorageState::kReady);
          }
          (void)fsm.Handle(wf.kind == WorkflowOutcome::Kind::kTimeout ? Event::kWorkflowTimeout
                                                                      : Event::kWorkflowFailed);
          RunBoundedRecoveryLoopLocked();
          final_summary = wf.detail.empty() ? "start_failed" : wf.detail;
        }
        break;
      }

      case LifecycleState::kStopping: {
        const WorkflowOutcome wf = RunBoardWorkflowLocked(WorkflowKind::kStop);
        RequestPipelineDrainAndWait();
        if (IsRecordingConfigured()) {
          fsm.SetStorageState(StorageState::kReady);
        }
        if (wf.kind == WorkflowOutcome::Kind::kSucceeded) {
          final_summary = fsm.Handle(Event::kWorkflowSucceeded).action_summary;
        } else {
          (void)fsm.Handle(wf.kind == WorkflowOutcome::Kind::kTimeout ? Event::kWorkflowTimeout
                                                                      : Event::kWorkflowFailed);
          RunBoundedRecoveryLoopLocked();
          final_summary = wf.detail.empty() ? "stop_failed" : wf.detail;
        }
        break;
      }

      case LifecycleState::kFault: {
        if (res.next_fault_substate == FaultSubstate::kRecovering) {
          if (before_state == LifecycleState::kRunning ||
              before_state == LifecycleState::kStarting) {
            if (auto stop_wf = adapter->CreateWorkflow(WorkflowKind::kStop)) {
              struct NoOpCb final : IWorkflowCallbacks {
                void OnStepProgress(const WorkflowStepProgress&) override {}
                void OnWorkflowSucceeded() override {}
                void OnWorkflowFailed(std::string_view) override {}
                void OnWorkflowTimeout(std::string_view) override {}
              } noop;
              stop_wf->Start(noop);
            }
            RequestPipelineDrainAndWait();
            if (IsRecordingConfigured()) {
              fsm.SetStorageState(StorageState::kReady);
            }
          }
          RunBoundedRecoveryLoopLocked();
          final_summary = "recovery_completed";
        }
        break;
      }

      case LifecycleState::kDisconnected: {
        DisconnectAdapterLocked();
        RequestPipelineDrainAndWait();
        if (IsRecordingConfigured()) {
          fsm.SetStorageState(StorageState::kReady);
        } else {
          fsm.SetStorageState(StorageState::kDisabled);
        }
        break;
      }

      default:
        break;
    }

    fsm.ClearCurrentCommand();
    metrics_dirty.store(true, std::memory_order_release);
    telemetry_cv.notify_one();

    CommandHookResult hook_out{};
    hook_out.transition.accepted = true;
    hook_out.transition.previous = before_state;
    hook_out.transition.previous_fault_substate = before_sub;
    hook_out.transition.next = fsm.snapshot().lifecycle;
    hook_out.transition.next_fault_substate = fsm.snapshot().fault_substate;
    hook_out.transition.health = fsm.snapshot().CompositeHealth();
    hook_out.transition.action_summary = std::move(final_summary);
    return hook_out;
  }
};

DaqDaemon::DaqDaemon(DaqDaemonConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

DaqDaemon::~DaqDaemon() { Stop(); }

bool DaqDaemon::Start() {
  if (impl_->running.load(std::memory_order_acquire)) {
    return true;
  }

  if (!impl_->config.output_dir.empty() && impl_->config.storage_profile != "disabled") {
    std::error_code ec;
    fs::create_directories(impl_->config.output_dir, ec);
    if (ec) {
      return false;
    }
    impl_->fsm.SetStorageState(StorageState::kReady);
  } else {
    impl_->fsm.SetStorageState(StorageState::kDisabled);
  }

  if (!impl_->tap.Start()) {
    return false;
  }

  impl_->stop_threads.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> slk(impl_->sealer_mu);
    impl_->stop_sealer = false;
  }
  impl_->sealer_thread = std::thread([this]() { impl_->SealerLoop(); });
  impl_->pipeline_thread = std::thread([this]() { impl_->PipelineLoop(); });
  impl_->telemetry_thread = std::thread([this]() { impl_->TelemetryLoop(); });

  impl_->control_server->UpdateMetrics(impl_->BuildMetricsSnapshot());
  if (!impl_->control_server->Start()) {
    Stop();
    return false;
  }

  impl_->running.store(true, std::memory_order_release);
  return true;
}

void DaqDaemon::Stop() noexcept {
  impl_->running.store(false, std::memory_order_release);

  // 1. Stop HTTP control server first so no new command_hook can hold state_mu.
  if (impl_->control_server) {
    impl_->control_server->Stop();
  }

  // 2. Stop telemetry thread before draining/tearing down pipeline & adapter.
  impl_->stop_threads.store(true, std::memory_order_release);
  impl_->telemetry_cv.notify_all();
  if (impl_->telemetry_thread.joinable()) {
    impl_->telemetry_thread.join();
  }

  // 3. If acquisition is active (e.g. SIGINT/SIGTERM during a live run), issue a best-effort
  //    broadcast Stop (FA FF 07 00) before disconnecting so the FX3 FPGA stops streaming cleanly.
  {
    std::lock_guard<std::mutex> lk(impl_->control_mu);
    const auto lc = impl_->fsm.snapshot().lifecycle;
    if ((lc == LifecycleState::kRunning || lc == LifecycleState::kStarting) &&
        impl_->adapter != nullptr) {
      if (auto stop_wf = impl_->adapter->CreateWorkflow(WorkflowKind::kStop)) {
        struct NoOpCb final : IWorkflowCallbacks {
          void OnStepProgress(const WorkflowStepProgress&) override {}
          void OnWorkflowSucceeded() override {}
          void OnWorkflowFailed(std::string_view) override {}
          void OnWorkflowTimeout(std::string_view) override {}
        } noop;
        stop_wf->Start(noop);
      }
    }
    impl_->DisconnectAdapterLocked();
  }

  // 4. Join pipeline thread (drains remaining ring_buffer leases and waits for sealer_thread
  //    to seal any open MCAP segments cleanly).
  impl_->pipeline_signal.Notify();
  impl_->drain_cv.notify_all();
  if (impl_->pipeline_thread.joinable()) {
    impl_->pipeline_thread.join();
  }

  // 5. Stop and join background MCAP sealer thread (all queued seals already drained).
  {
    std::lock_guard<std::mutex> slk(impl_->sealer_mu);
    impl_->stop_sealer = true;
  }
  impl_->sealer_cv.notify_all();
  if (impl_->sealer_thread.joinable()) {
    impl_->sealer_thread.join();
  }

  // 6. Stop ZeroMQ tap (joins libzmq I/O thread and returns all ExternalFreeCallback slab slots).
  impl_->tap.Stop();
}

bool DaqDaemon::is_running() const noexcept {
  return impl_->running.load(std::memory_order_acquire);
}

int DaqDaemon::http_bound_port() const noexcept {
  return impl_->control_server ? impl_->control_server->bound_port() : 0;
}

const std::string& DaqDaemon::zmq_endpoint() const noexcept { return impl_->tap.endpoint(); }

std::string DaqDaemon::last_run_dir() const {
  std::lock_guard<std::mutex> lk(impl_->recorder_mu);
  return impl_->last_run_dir;
}

std::string DaqDaemon::last_manifest_path() const {
  std::lock_guard<std::mutex> lk(impl_->recorder_mu);
  return impl_->last_manifest_path;
}

std::vector<std::string> DaqDaemon::last_segment_paths() const {
  std::lock_guard<std::mutex> lk(impl_->recorder_mu);
  return impl_->last_segment_paths;
}

StateSnapshot DaqDaemon::state_snapshot() const {
  std::lock_guard<std::mutex> lk(impl_->control_mu);
  return impl_->fsm.snapshot();
}

ControlMetricsSnapshot DaqDaemon::metrics_snapshot() const {
  return impl_->BuildMetricsSnapshot();
}

SlabStoreStats DaqDaemon::slab_stats() const noexcept { return impl_->slab_store.stats(); }

RawStreamTapStats DaqDaemon::tap_stats() const noexcept { return impl_->tap.stats(); }

Fx3BoardAdapter* DaqDaemon::fx3_adapter() noexcept { return impl_->fx3_adapter_owned.get(); }

MockFx3BoardAdapter* DaqDaemon::mock_adapter() noexcept { return impl_->mock_adapter_owned.get(); }

void DaqDaemon::SyncTelemetryNow() {
  if (impl_->control_server) {
    impl_->control_server->UpdateMetrics(impl_->BuildMetricsSnapshot());
  }
}

}  // namespace muon::daq
