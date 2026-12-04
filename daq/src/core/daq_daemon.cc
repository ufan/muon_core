#include "muon/daq/core/daq_daemon.hh"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>

#include "muon/daq/hardware/fx3_wire_codec.hh"
#include "readerwritercircularbuffer.h"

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

// Self-contained FIPS 180-4 SHA-256 (avoids OpenSSL dependency on ARM64 Buildroot).
class Sha256 {
 public:
  Sha256() noexcept { Reset(); }

  void Reset() noexcept {
    state_ = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
              0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
    total_bits_ = 0;
    buffer_len_ = 0;
  }

  void Update(const void* data, std::size_t len) noexcept {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    while (len > 0) {
      const std::size_t space = 64U - buffer_len_;
      const std::size_t take = (len < space) ? len : space;
      std::memcpy(buffer_.data() + buffer_len_, bytes, take);
      buffer_len_ += take;
      bytes += take;
      len -= take;
      total_bits_ += static_cast<std::uint64_t>(take) * 8ULL;
      if (buffer_len_ == 64U) {
        Transform(buffer_.data());
        buffer_len_ = 0;
      }
    }
  }

  std::string FinalHex() {
    buffer_[buffer_len_++] = 0x80U;
    if (buffer_len_ > 56U) {
      std::memset(buffer_.data() + buffer_len_, 0, 64U - buffer_len_);
      Transform(buffer_.data());
      buffer_len_ = 0;
    }
    std::memset(buffer_.data() + buffer_len_, 0, 56U - buffer_len_);
    for (int i = 0; i < 8; ++i) {
      buffer_[56 + i] = static_cast<std::uint8_t>((total_bits_ >> (56 - i * 8)) & 0xFFU);
    }
    Transform(buffer_.data());

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (std::uint32_t w : state_) {
      for (int shift = 28; shift >= 0; shift -= 4) {
        out.push_back(kHex[(w >> shift) & 0xFU]);
      }
    }
    return out;
  }

 private:
  static constexpr std::uint32_t Rotr(std::uint32_t x, unsigned n) noexcept {
    return (x >> n) | (x << (32U - n));
  }

  void Transform(const std::uint8_t block[64]) noexcept {
    static constexpr std::array<std::uint32_t, 64> kK = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
        0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
        0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
        0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
        0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
        0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
        0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
        0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U,
        0xc67178f2U};

    std::array<std::uint32_t, 64> w{};
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<std::uint32_t>(block[i * 4 + 0]) << 24U) |
             (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16U) |
             (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8U) |
             static_cast<std::uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      const std::uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3U);
      const std::uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10U);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];

    for (int i = 0; i < 64; ++i) {
      const std::uint32_t S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
      const std::uint32_t ch = (e & f) ^ ((~e) & g);
      const std::uint32_t temp1 = h + S1 + ch + kK[i] + w[i];
      const std::uint32_t S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = S0 + maj;

      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
  }

  std::array<std::uint32_t, 8> state_{};
  std::uint64_t total_bits_{0};
  std::array<std::uint8_t, 64> buffer_{};
  std::size_t buffer_len_{0};
};

std::string Sha256String(std::string_view text) {
  Sha256 hasher;
  hasher.Update(text.data(), text.size());
  return hasher.FinalHex();
}

bool Sha256File(const std::string& path, std::string& hex_out, std::uint64_t& size_out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  Sha256 hasher;
  std::array<char, 65536> buf{};
  std::uint64_t total = 0;
  while (in) {
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const std::streamsize got = in.gcount();
    if (got > 0) {
      hasher.Update(buf.data(), static_cast<std::size_t>(got));
      total += static_cast<std::uint64_t>(got);
    }
  }
  hex_out = hasher.FinalHex();
  size_out = total;
  return true;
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

}  // namespace

struct DaqDaemon::Impl {
  DaqDaemonConfig config;
  std::string boot_id;
  std::string host_id;

  SlabStore slab_store;
  moodycamel::BlockingReaderWriterCircularBuffer<SlabLease> ring_buffer;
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

  // Lock order: LibhvControlServer::state_mu -> control_mu -> recorder_mu -> drain_mu.
  // pipeline_thread NEVER acquires control_mu or calls control_server!
  mutable std::mutex control_mu;
  mutable std::mutex recorder_mu;
  std::mutex drain_mu;
  std::condition_variable drain_cv;
  bool drain_requested{false};
  std::uint64_t drain_generation{0};
  std::uint64_t drained_generation{0};

  std::mutex telemetry_mu;
  std::condition_variable telemetry_cv;

  std::thread pipeline_thread;
  std::thread telemetry_thread;

  // Active recording session state (guarded by recorder_mu).
  bool run_active{false};
  bool recording_enabled{false};
  std::string active_run_dir;
  std::string active_manifest_path;
  RunProvenance active_provenance{};
  nlohmann::json resolved_conditions_json{};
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

  // Pipeline per-run counters (touched only on pipeline_thread or while drained).
  std::uint64_t run_frames{0};
  std::uint64_t last_clock_corr_frame{0};
  std::uint64_t last_clock_corr_wrap{0};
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
        [this](Event cmd, const std::string& req_id) { return HandleCommandHook(cmd, req_id); });
  }

  const Fx3BoardConfig& ActiveBoardConfig() const noexcept {
    return (config.mode == DaqBoardMode::kMock) ? config.mock.board : config.fx3;
  }

  nlohmann::json BuildResolvedConditionsJson() const {
    const auto& bcfg = ActiveBoardConfig();
    return nlohmann::json{
        {"mode", config.mode == DaqBoardMode::kMock ? "mock" : "fx3"},
        {"threshold_convention",
         bcfg.threshold_convention == ThresholdConvention::kFieldRelative ? "field_relative"
                                                                          : "lab_absolute"},
        {"acquisition_mode",
         bcfg.acquisition_mode == Fx3AcquisitionMode::kCosmic ? "cosmic" : "baseline"},
        {"reg1_default", bcfg.reg1_default},
        {"reg0_default", bcfg.reg0_default},
        {"chips_per_adm", bcfg.chips_per_adm},
        {"threshold_count", bcfg.threshold_count},
        {"trigger_layers", bcfg.trigger_layers},
        {"adm_select_override", bcfg.adm_select_override},
    };
  }

  void OnRawSlabProduced(SlabLease lease) noexcept {
    if (!lease || lease.meta().valid_bytes == 0) {
      return;
    }
    if (!ring_buffer.try_enqueue(std::move(lease))) {
      ring_drop_chunks.fetch_add(1U, std::memory_order_relaxed);
      dropped_frames.fetch_add(1U, std::memory_order_relaxed);
      metrics_dirty.store(true, std::memory_order_release);
    }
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

    const std::string effective_profile =
        recording_enabled ? config.storage_profile : std::string("disabled");
    nlohmann::json manifest = {
        {"schema_version", 1},
        {"run_id", active_provenance.run_id},
        {"target", active_provenance.target_id},
        {"device_id", active_provenance.device_id},
        {"storage_profile", effective_profile},
        {"started_at", TimestampToJson(active_provenance.started_at)},
        {"provenance",
         {
             {"boot_id", active_provenance.boot_id},
             {"host_id", host_id},
             {"core_git_sha", active_provenance.core_git_sha},
             {"conditions_snapshot_id", active_provenance.conditions_snapshot_id},
             {"conditions_content_sha256", active_provenance.conditions_content_sha256},
             {"resolved_conditions", resolved_conditions_json},
         }},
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

    auto writer = std::make_unique<McapRawSegmentWriter>(full_path, config.mcap);
    if (!writer->BeginSegment(active_provenance, NowMonoNs())) {
      return false;
    }
    active_writer = std::move(writer);
    active_segment_filename = filename;
    active_segment_path = full_path;
    last_flush_tp = Clock::now();
    dirty_since_flush = false;
    return true;
  }

  // Must be called with recorder_mu held.
  bool SealActiveSegmentLocked() {
    if (!active_writer) {
      return true;
    }
    const std::uint64_t raw_bytes = active_writer->total_raw_bytes();
    const bool sealed = active_writer->SealSegment(NowMonoNs());
    active_writer.reset();

    std::string sha256_hex(64, '0');
    std::uint64_t stored_bytes = 0;
    const bool hashed = Sha256File(active_segment_path, sha256_hex, stored_bytes);

    ManifestSegmentEntry entry{};
    entry.segment_index = next_segment_index++;
    entry.filename = active_segment_filename;
    entry.full_path = active_segment_path;
    entry.raw_data_bytes = raw_bytes;
    entry.stored_bytes = stored_bytes;
    entry.sha256 = sha256_hex;
    entry.cleanly_sealed = sealed && hashed;
    entry.backup_committed = false;

    active_segments.push_back(std::move(entry));
    last_segment_paths.push_back(active_segment_path);
    active_segment_filename.clear();
    active_segment_path.clear();
    dirty_since_flush = false;
    return sealed && hashed;
  }

  bool OpenRunArtifacts() {
    std::lock_guard<std::mutex> lk(recorder_mu);
    demuxer.Reset();
    tick_unwrapper.Reset();
    run_frames = 0;
    last_clock_corr_frame = 0;
    last_clock_corr_wrap = 0;
    active_segments.clear();
    next_segment_index = 0;
    active_writer.reset();
    active_run_dir.clear();
    active_manifest_path.clear();
    last_segment_paths.clear();

    recording_enabled = !config.output_dir.empty() && config.storage_profile != "disabled";

    const std::uint64_t seq = run_seq.fetch_add(1U, std::memory_order_relaxed) + 1U;
    const std::string run_id = FormatRunId(seq);

    resolved_conditions_json = BuildResolvedConditionsJson();
    const std::string cond_str = resolved_conditions_json.dump();

    active_provenance = RunProvenance{};
    active_provenance.run_id = run_id;
    active_provenance.target_id = std::string(adapter->target_id());
    active_provenance.device_id = config.device_id;
    active_provenance.boot_id = boot_id;
    active_provenance.core_git_sha = config.http.core_git_sha;
    active_provenance.conditions_snapshot_id = config.conditions_snapshot_id;
    active_provenance.conditions_content_sha256 = Sha256String(cond_str);
    active_provenance.started_at = MakeHostTimestamp(boot_id);

    if (!recording_enabled) {
      (void)WriteManifestLocked(nullptr);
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

    run_active = true;
    return true;
  }

  // Called by pipeline_thread after draining every SlabLease in ring_buffer.
  void FinalizeRunOnPipelineThread() {
    std::lock_guard<std::mutex> lk(recorder_mu);
    if (!run_active) {
      return;
    }
    demuxer.FinishStream();
    if (recording_enabled) {
      (void)SealActiveSegmentLocked();
    }
    const HostTimestamp ended_at = MakeHostTimestamp(boot_id);
    (void)WriteManifestLocked(&ended_at);
    run_active = false;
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
    drain_cv.wait(lk, [&]() {
      return drained_generation >= target_gen || stop_threads.load(std::memory_order_acquire);
    });
  }

  void ProcessOneSlabLease(SlabLease lease) {
    if (!lease || lease.meta().valid_bytes == 0) {
      return;
    }

    const std::uint64_t now_mono = NowMonoNs();
    if (lease.meta().host_mono_ns == 0) {
      lease.meta().host_mono_ns = now_mono;
    }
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
      (void)tap.TryPublish(lease.Share());
    }

    // 2. Inline Level-1 demux + CommsChampion ParseDiagnosticsRecord + multi-channel MCAP write.
    struct PipelineDemuxSink final : IDemuxSink {
      Impl& self;
      explicit PipelineDemuxSink(Impl& s) : self(s) {}

      void OnControlStatusBytes(ByteSpan frame, TimePoint) override {
        std::lock_guard<std::mutex> lk(self.recorder_mu);
        if (self.active_writer) {
          if (!self.active_writer->WriteStatusRecord(frame, NowMonoNs())) {
            self.pending_storage_full.store(true, std::memory_order_release);
            self.status_dirty.store(true, std::memory_order_release);
            self.telemetry_cv.notify_one();
          } else {
            self.dirty_since_flush = true;
          }
        }
      }

      void OnAcquisitionFrame(ByteSpan frame, const DemuxFrameMeta& meta, TimePoint) override {
        const std::uint64_t mono_ns = NowMonoNs();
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

        ParseDiagnosticsRecord diag{};
        (void)DecodeUsbFrameDiagnostics(frame, unwrapped, mono_ns, diag);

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
          ok = self.active_writer->WriteParseDiagnostics(diag);
        }

        const bool need_clock_corr =
            (self.run_frames == 1U) || (wraps != self.last_clock_corr_wrap) ||
            (self.config.clock_corr_interval_frames > 0U &&
             (self.run_frames - self.last_clock_corr_frame) >=
                 self.config.clock_corr_interval_frames);
        if (ok && need_clock_corr) {
          ClockCorrelationRecord cc{};
          cc.source_ticks = unwrapped;
          cc.tick_period_ns = 8U;
          cc.wrap_bits = 32U;
          cc.utc_ns = NowUtcNs();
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
            ok = self.SealActiveSegmentLocked() && self.WriteManifestLocked(nullptr) &&
                 self.OpenNextSegmentLocked();
          }
        }

        if (!ok) {
          self.pending_storage_full.store(true, std::memory_order_release);
          self.status_dirty.store(true, std::memory_order_release);
          self.telemetry_cv.notify_one();
        }
      }
    };

    PipelineDemuxSink sink(*this);
    demuxer.IngestChunk(lease.valid_span(), Clock::now(), sink);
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
      if (ring_buffer.wait_dequeue_timed(lease, std::chrono::milliseconds(20))) {
        ProcessOneSlabLease(std::move(lease));
      }

      MaybeFlushPeriodicChunk();

      // Check if stop/abort requested a complete drain + MCAP seal.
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
          }
        }
        drain_cv.notify_all();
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

  // Invoked by LibhvControlServer while holding LibhvControlServer::Impl::state_mu.
  // MUST NEVER call control_server->UpdateMetrics() or PublishStatusUpdate() directly!
  TransitionResult HandleCommandHook(Event cmd_event, const std::string& request_id) {
    std::lock_guard<std::mutex> lk(control_mu);

    const LifecycleState before_state = fsm.snapshot().lifecycle;
    const FaultSubstate before_sub = fsm.snapshot().fault_substate;
    const bool was_rearm_only = fsm.snapshot().rearm_volatile_only;

    TransitionResult res = fsm.Handle(cmd_event);
    if (!res.accepted) {
      return res;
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
        if (!config.output_dir.empty() && config.storage_profile != "disabled") {
          fsm.SetStorageState(StorageState::kRecording);
        }
        const WorkflowKind start_kind =
            was_rearm_only ? WorkflowKind::kStartRearmVolatile : WorkflowKind::kStartFresh;
        const WorkflowOutcome wf = RunBoardWorkflowLocked(start_kind);
        if (wf.kind == WorkflowOutcome::Kind::kSucceeded) {
          final_summary = fsm.Handle(Event::kWorkflowSucceeded).action_summary;
        } else {
          RequestPipelineDrainAndWait();
          if (!config.output_dir.empty() && config.storage_profile != "disabled") {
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
        if (!config.output_dir.empty() && config.storage_profile != "disabled") {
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
            if (!config.output_dir.empty() && config.storage_profile != "disabled") {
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
        if (!config.output_dir.empty() && config.storage_profile != "disabled") {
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

    TransitionResult out{};
    out.accepted = true;
    out.previous = before_state;
    out.previous_fault_substate = before_sub;
    out.next = fsm.snapshot().lifecycle;
    out.next_fault_substate = fsm.snapshot().fault_substate;
    out.health = fsm.snapshot().CompositeHealth();
    out.action_summary = std::move(final_summary);
    return out;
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

  // 4. Join pipeline thread (drains remaining ring_buffer leases and seals any open MCAP).
  impl_->drain_cv.notify_all();
  if (impl_->pipeline_thread.joinable()) {
    impl_->pipeline_thread.join();
  }

  // 5. Stop ZeroMQ tap (joins libzmq I/O thread and returns all ExternalFreeCallback slab slots).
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
