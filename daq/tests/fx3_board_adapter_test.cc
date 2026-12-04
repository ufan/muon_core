#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "muon/daq/buffer/slab_store.hh"
#include "muon/daq/hardware/board_adapter.hh"
#include "muon/daq/hardware/fx3_board_adapter.hh"
#include "muon/daq/hardware/fx3_protocol.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/hardware/fx3_wire_codec.hh"
#include "muon/daq/hardware/mock_fx3_board_adapter.hh"

namespace {

using muon::daq::ByteSpan;
using muon::daq::Fx3AcquisitionMode;
using muon::daq::Fx3BoardAdapter;
using muon::daq::Fx3BoardConfig;
using muon::daq::Fx3Gen1Capabilities;
using muon::daq::Fx3ScanSummary;
using muon::daq::IWorkflowCallbacks;
using muon::daq::MockFx3BoardAdapter;
using muon::daq::MockFx3BoardConfig;
using muon::daq::MockFx3FaultInjection;
using muon::daq::ScanFx3RawStream;
using muon::daq::SlabLease;
using muon::daq::SlabStore;
using muon::daq::SlabStoreConfig;
using muon::daq::ThresholdConvention;
using muon::daq::WorkflowKind;
using muon::daq::WorkflowStepProgress;

struct RecordingCallbacks final : public IWorkflowCallbacks {
  std::vector<WorkflowStepProgress> steps;
  bool succeeded{false};
  bool failed{false};
  bool timed_out{false};
  std::string failure_reason;
  std::string timeout_step;

  void Reset() {
    steps.clear();
    succeeded = false;
    failed = false;
    timed_out = false;
    failure_reason.clear();
    timeout_step.clear();
  }

  void OnStepProgress(const WorkflowStepProgress& progress) override {
    steps.push_back(progress);
  }

  void OnWorkflowSucceeded() override { succeeded = true; }

  void OnWorkflowFailed(std::string_view reason) override {
    failed = true;
    failure_reason = std::string(reason);
  }

  void OnWorkflowTimeout(std::string_view step_name) override {
    timed_out = true;
    timeout_step = std::string(step_name);
  }
};

std::string FindFixturePath(const char* filename) {
  namespace fs = std::filesystem;
  std::vector<fs::path> candidates;
#ifdef MUON_DAQ_TESTS_SOURCE_DIR
  candidates.push_back(fs::path(MUON_DAQ_TESTS_SOURCE_DIR) / "fixtures" / filename);
#endif
  candidates.push_back(fs::path("core/daq/tests/fixtures") / filename);
  candidates.push_back(fs::path("daq/tests/fixtures") / filename);
  candidates.push_back(fs::path("tests/fixtures") / filename);
  candidates.push_back(fs::path("../tests/fixtures") / filename);
  candidates.push_back(fs::path("../../core/daq/tests/fixtures") / filename);

  for (const auto& p : candidates) {
    std::error_code ec;
    if (fs::exists(p, ec) && fs::is_regular_file(p, ec)) {
      return p.string();
    }
  }
  return {};
}

bool CheckAllCommandsNormative(const std::vector<std::vector<std::byte>>& commands) {
  for (const auto& cmd : commands) {
    if (!muon::daq::IsValidFx3CommandLength(cmd.size())) {
      std::cerr << "invalid command length: " << cmd.size() << "\n";
      return false;
    }
    const auto hdr = static_cast<std::uint8_t>(cmd[0]);
    const auto op = static_cast<std::uint8_t>(cmd[2]);
    if (hdr != muon::daq::kFx3CommandHeaderByte) {
      std::cerr << "unexpected command header byte\n";
      return false;
    }
    if (!muon::daq::IsSupportedFx3CommandOp(op) || op == 0x08U || op == 0x82U) {
      std::cerr << "forbidden/unsupported opcode emitted: 0x" << std::hex
                << static_cast<unsigned>(op) << std::dec << "\n";
      return false;
    }
  }
  return true;
}

std::uint32_t ReadBe24(const std::byte* p) noexcept {
  return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[0])) << 16U) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[1])) << 8U) |
         static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[2]));
}

bool TestDefaults() {
  const Fx3BoardConfig cfg{};
  if (cfg.vid != 0x04B4U || cfg.pid != 0x00F1U ||
      cfg.ep_out != 0x01U || cfg.ep_in != 0x81U ||
      cfg.interface_number != 0 ||
      cfg.threshold_convention != ThresholdConvention::kFieldRelative ||
      cfg.reg1_default != 0x00AC0837U ||
      cfg.reg0_default != 0x0080010FU ||
      cfg.chips_per_adm != 6U ||
      cfg.threshold_count != 2U ||
      cfg.trigger_layers != 3U ||
      cfg.status_timeout_ms != 2000U ||
      cfg.post_stop_settle_ms != 1000U ||
      cfg.max_decode_error_retries != 2U ||
      cfg.async_in_transfers != 16U ||
      cfg.async_in_transfer_bytes != 65536U) {
    std::cerr << "Fx3BoardConfig defaults do not match FX3 Gen1 specification\n";
    return false;
  }
  return true;
}

bool TestMockFullLifecycleAndFixtureReplay(const std::string& cosmic_fixture,
                                           const std::string& baseline_fixture) {
  SlabStoreConfig store_cfg{};
  store_cfg.slot_count = 32;
  store_cfg.slot_bytes = 16384;
  SlabStore store(store_cfg);

  std::mutex rx_mu;
  std::vector<std::byte> captured;
  std::size_t slab_count = 0;

  MockFx3BoardConfig cfg{};
  cfg.fixture_path = cosmic_fixture;
  cfg.chunk_bytes = 8192;
  cfg.simulated_online_boards = 0x07U;  // ADMs 0, 1, 2
  cfg.board.acquisition_mode = Fx3AcquisitionMode::kCosmic;
  cfg.board.threshold_convention = ThresholdConvention::kFieldRelative;
  cfg.board.on_raw_slab = [&](SlabLease lease) {
    const auto span = lease.valid_span();
    std::lock_guard<std::mutex> lock(rx_mu);
    captured.insert(captured.end(), span.data, span.data + span.size);
    ++slab_count;
  };

  MockFx3BoardAdapter adapter(cfg, store);
  if (adapter.target_id() != "fx3/gen1" ||
      adapter.capabilities().command_align_avoid_bytes != 512U) {
    std::cerr << "MockFx3BoardAdapter metadata mismatch\n";
    return false;
  }

  RecordingCallbacks cb;

  // 1. kInitialize (Check 0x01)
  auto init_wf = adapter.CreateWorkflow(WorkflowKind::kInitialize);
  init_wf->Start(cb);
  if (!cb.succeeded || cb.steps.size() != 3U ||
      !adapter.is_connected() || adapter.online_boards_mask() != 0x07U) {
    std::cerr << "Mock kInitialize failed: " << cb.failure_reason << "\n";
    return false;
  }

  // 2. kConfigureFull (Reg1 -> Reg0 -> Th_data -> Th_num -> Mode -> TriggerLayers)
  cb.Reset();
  auto cfg_wf = adapter.CreateWorkflow(WorkflowKind::kConfigureFull);
  cfg_wf->Start(cb);
  if (!cb.succeeded || cb.steps.size() != 6U) {
    std::cerr << "Mock kConfigureFull failed: " << cb.failure_reason << "\n";
    return false;
  }

  // 3. kStartFresh -> stream f2_cosmic_t0.dat -> kStop
  cb.Reset();
  auto start_wf = adapter.CreateWorkflow(WorkflowKind::kStartFresh);
  start_wf->Start(cb);
  if (!cb.succeeded || cb.steps.size() != 1U) {
    std::cerr << "Mock kStartFresh failed: " << cb.failure_reason << "\n";
    return false;
  }

  if (!adapter.WaitForReplayComplete(std::chrono::milliseconds(5000))) {
    std::cerr << "Mock replay of f2_cosmic_t0.dat timed out\n";
    return false;
  }

  const std::uint64_t status_before_stop = adapter.stats().status_frames_received;
  cb.Reset();
  auto stop_wf = adapter.CreateWorkflow(WorkflowKind::kStop);
  stop_wf->Start(cb);
  if (!cb.succeeded || cb.steps.size() != 2U || adapter.is_streaming() ||
      adapter.stats().status_frames_received != status_before_stop) {
    std::cerr << "Mock kStop failed (must succeed without expecting a 0x07 Stop ACK): "
              << cb.failure_reason << "\n";
    return false;
  }

  if (store.active_slots() != 0U) {
    std::cerr << "SlabStore leaked slots after kStop: active=" << store.active_slots() << "\n";
    return false;
  }

  // Verify streamed cosmic bytes match f2_cosmic_t0.dat expectations exactly.
  const Fx3ScanSummary cosmic_scan =
      ScanFx3RawStream(ByteSpan{captured.data(), captured.size()}, 4096U);
  if (captured.size() != 129880U ||
      slab_count == 0U ||
      cosmic_scan.demux.usb_frames != 330U ||
      cosmic_scan.demux.status_frames != 3U ||
      cosmic_scan.demux.crc_errors != 0U ||
      cosmic_scan.demux.continuity_gaps != 0U ||
      cosmic_scan.chip_word_errors != 0U) {
    std::cerr << "Mock cosmic replay verification mismatch: bytes=" << captured.size()
              << " usb_frames=" << cosmic_scan.demux.usb_frames
              << " crc_errors=" << cosmic_scan.demux.crc_errors << "\n";
    return false;
  }

  const auto cmds = adapter.sent_commands();
  if (!CheckAllCommandsNormative(cmds)) {
    return false;
  }

  // 4. kStartRearmVolatile (re-arms Reg1/Reg0/Th_num/Mode/Start without re-sending 0x04 or 0x81)
  adapter.ClearSentCommands();
  {
    std::lock_guard<std::mutex> lock(rx_mu);
    captured.clear();
    slab_count = 0;
  }
  cfg.fixture_path = baseline_fixture;
  cfg.board.acquisition_mode = Fx3AcquisitionMode::kBaseline;
  adapter.UpdateConfig(cfg);

  cb.Reset();
  auto rearm_wf = adapter.CreateWorkflow(WorkflowKind::kStartRearmVolatile);
  rearm_wf->Start(cb);
  if (!cb.succeeded || cb.steps.size() != 5U) {
    std::cerr << "Mock kStartRearmVolatile failed: " << cb.failure_reason << "\n";
    return false;
  }

  // Confirm 0x04 and 0x81 were preserved (NOT resent) during volatile re-arm.
  for (const auto& cmd : adapter.sent_commands()) {
    const auto op = static_cast<std::uint8_t>(cmd[2]);
    if (op == 0x04U || op == 0x81U) {
      std::cerr << "kStartRearmVolatile unexpectedly re-sent preserved opcode 0x" << std::hex
                << static_cast<unsigned>(op) << std::dec << "\n";
      return false;
    }
  }

  if (!adapter.WaitForReplayComplete(std::chrono::milliseconds(5000))) {
    std::cerr << "Mock replay of f1_baseline_t0.dat timed out\n";
    return false;
  }

  // 5. kRecover (Stop -> drain -> Check 0x01)
  cb.Reset();
  auto recover_wf = adapter.CreateWorkflow(WorkflowKind::kRecover);
  recover_wf->Start(cb);
  if (!cb.succeeded || cb.steps.size() != 3U || adapter.is_streaming()) {
    std::cerr << "Mock kRecover failed: " << cb.failure_reason << "\n";
    return false;
  }

  const Fx3ScanSummary baseline_scan =
      ScanFx3RawStream(ByteSpan{captured.data(), captured.size()}, 8192U);
  if (captured.size() != 640740U ||
      baseline_scan.demux.usb_frames != 198U ||
      baseline_scan.demux.status_frames != 3U ||
      baseline_scan.demux.crc_errors != 0U ||
      baseline_scan.demux.continuity_gaps != 0U) {
    std::cerr << "Mock baseline replay verification mismatch: bytes=" << captured.size()
              << " usb_frames=" << baseline_scan.demux.usb_frames << "\n";
    return false;
  }

  adapter.Disconnect();
  if (adapter.is_connected() || store.active_slots() != 0U) {
    std::cerr << "Disconnect did not cleanly release state/slabs\n";
    return false;
  }
  return true;
}

bool TestThresholdConventionPropagation() {
  SlabStoreConfig store_cfg{};
  store_cfg.slot_count = 8;
  store_cfg.slot_bytes = 8192;
  SlabStore store(store_cfg);

  auto verify_convention = [&](ThresholdConvention conv, std::uint32_t expected_wire_th) -> bool {
    MockFx3BoardConfig cfg{};
    cfg.simulated_online_boards = 0x01U;  // 1 board
    cfg.board.chips_per_adm = 2U;
    cfg.board.threshold_convention = conv;
    cfg.board.default_absolute_threshold = 0x00004A00U;

    MockFx3BoardAdapter adapter(cfg, store);
    RecordingCallbacks cb;
    adapter.CreateWorkflow(WorkflowKind::kInitialize)->Start(cb);
    if (!cb.succeeded) {
      std::cerr << "convention test init failed\n";
      return false;
    }
    cb.Reset();
    adapter.CreateWorkflow(WorkflowKind::kConfigureFull)->Start(cb);
    if (!cb.succeeded) {
      std::cerr << "convention test configure failed: " << cb.failure_reason << "\n";
      return false;
    }

    std::size_t th_cmds = 0;
    for (const auto& cmd : adapter.sent_commands()) {
      if (static_cast<std::uint8_t>(cmd[2]) == 0x04U) {
        if (cmd.size() != muon::daq::kFx3ThresholdDataFrameBytes) {
          std::cerr << "Th_data length mismatch: " << cmd.size() << "\n";
          return false;
        }
        // Check first and last channel entries (0-based 0x00..0x7F).
        const auto ch0 = static_cast<std::uint8_t>(cmd[4]);
        const std::uint32_t th0 = ReadBe24(cmd.data() + 5);
        const auto ch127 = static_cast<std::uint8_t>(cmd[4 + 127 * 4]);
        const std::uint32_t th127 = ReadBe24(cmd.data() + 4 + 127 * 4 + 1);
        if (ch0 != 0x00U || ch127 != 0x7FU ||
            th0 != expected_wire_th || th127 != expected_wire_th) {
          std::cerr << "threshold wire propagation mismatch: ch0=" << static_cast<unsigned>(ch0)
                    << " th0=0x" << std::hex << th0 << " expected=0x" << expected_wire_th
                    << std::dec << "\n";
          return false;
        }
        ++th_cmds;
      }
    }
    if (th_cmds != 2U) {
      std::cerr << "expected 2 Th_data commands, got " << th_cmds << "\n";
      return false;
    }
    return true;
  };

  // kFieldRelative: 0x4A00 - 0x4000 = 0x0A00; kLabAbsolute: 0x4A00.
  return verify_convention(ThresholdConvention::kFieldRelative, 0x00000A00U) &&
         verify_convention(ThresholdConvention::kLabAbsolute, 0x00004A00U);
}

bool TestTimeoutDecodeRetryAndFaultInjection(const std::string& cosmic_fixture) {
  SlabStoreConfig store_cfg{};
  store_cfg.slot_count = 16;
  store_cfg.slot_bytes = 8192;
  SlabStore store(store_cfg);

  // 1. Decode-error (0x00) retry within budget -> succeeds.
  {
    MockFx3BoardConfig cfg{};
    cfg.simulated_online_boards = 0x01U;
    cfg.board.chips_per_adm = 1U;
    cfg.board.max_decode_error_retries = 2U;
    cfg.faults.decode_error_on_op = 0x02U;
    cfg.faults.decode_error_count = 2U;

    MockFx3BoardAdapter adapter(cfg, store);
    RecordingCallbacks cb;
    adapter.CreateWorkflow(WorkflowKind::kInitialize)->Start(cb);
    if (!cb.succeeded) {
      std::cerr << "decode-retry init failed\n";
      return false;
    }
    cb.Reset();
    adapter.CreateWorkflow(WorkflowKind::kConfigureFull)->Start(cb);
    if (!cb.succeeded || adapter.stats().decode_error_retries != 2U) {
      std::cerr << "expected 2 decode-error retries to succeed; succeeded=" << cb.succeeded
                << " retries=" << adapter.stats().decode_error_retries << "\n";
      return false;
    }
  }

  // 2. Decode-error (0x00) exceeding max_decode_error_retries -> fails cleanly.
  {
    MockFx3BoardConfig cfg{};
    cfg.simulated_online_boards = 0x01U;
    cfg.board.chips_per_adm = 1U;
    cfg.board.max_decode_error_retries = 2U;
    cfg.faults.decode_error_on_op = 0x05U;
    cfg.faults.decode_error_count = 3U;

    MockFx3BoardAdapter adapter(cfg, store);
    RecordingCallbacks cb;
    adapter.CreateWorkflow(WorkflowKind::kInitialize)->Start(cb);
    cb.Reset();
    adapter.CreateWorkflow(WorkflowKind::kConfigureFull)->Start(cb);
    if (cb.succeeded || !cb.failed || adapter.stats().decode_error_retries != 2U) {
      std::cerr << "expected decode-error exhaustion to fail after 2 retries\n";
      return false;
    }
  }

  // 3. Status timeout -> triggers OnWorkflowTimeout with exact step name.
  {
    MockFx3BoardConfig cfg{};
    cfg.simulated_online_boards = 0x01U;
    cfg.board.chips_per_adm = 1U;
    cfg.board.status_timeout_ms = 30U;
    cfg.faults.timeout_on_op = 0x06U;

    MockFx3BoardAdapter adapter(cfg, store);
    RecordingCallbacks cb;
    adapter.CreateWorkflow(WorkflowKind::kInitialize)->Start(cb);
    cb.Reset();
    adapter.CreateWorkflow(WorkflowKind::kConfigureFull)->Start(cb);
    if (!cb.timed_out || cb.timeout_step != "set_acquisition_mode_0x06" ||
        adapter.stats().status_timeouts != 1U) {
      std::cerr << "expected timeout on set_acquisition_mode_0x06, got timed_out="
                << cb.timed_out << " step=" << cb.timeout_step << "\n";
      return false;
    }
  }

  // 4. TriggerLayers (0x81) rejection (FA 81 00 FE) -> fails cleanly.
  {
    MockFx3BoardConfig cfg{};
    cfg.simulated_online_boards = 0x01U;
    cfg.board.chips_per_adm = 1U;
    cfg.faults.reject_trigger_layers = true;

    MockFx3BoardAdapter adapter(cfg, store);
    RecordingCallbacks cb;
    adapter.CreateWorkflow(WorkflowKind::kInitialize)->Start(cb);
    cb.Reset();
    adapter.CreateWorkflow(WorkflowKind::kConfigureFull)->Start(cb);
    if (cb.succeeded || !cb.failed) {
      std::cerr << "expected FA 81 00 FE to fail validation\n";
      return false;
    }
  }

  // 5. Simulated transport loss during streaming fires on_transport_lost cleanly.
  {
    std::atomic<bool> lost_seen{false};
    MockFx3BoardConfig cfg{};
    cfg.fixture_path = cosmic_fixture;
    cfg.chunk_bytes = 4096;
    cfg.simulated_online_boards = 0x07U;
    cfg.board.chips_per_adm = 1U;
    cfg.faults.transport_loss_after_chunks = 2U;
    cfg.board.on_raw_slab = [](SlabLease) {};
    cfg.board.on_transport_lost = [&](std::string_view) {
      lost_seen.store(true, std::memory_order_release);
    };

    MockFx3BoardAdapter adapter(cfg, store);
    RecordingCallbacks cb;
    adapter.CreateWorkflow(WorkflowKind::kInitialize)->Start(cb);
    cb.Reset();
    adapter.CreateWorkflow(WorkflowKind::kConfigureFull)->Start(cb);
    cb.Reset();
    adapter.CreateWorkflow(WorkflowKind::kStartFresh)->Start(cb);
    if (!cb.succeeded) {
      std::cerr << "transport loss test start failed\n";
      return false;
    }
    if (!adapter.WaitForReplayComplete(std::chrono::milliseconds(3000)) ||
        !lost_seen.load(std::memory_order_acquire)) {
      std::cerr << "expected simulated transport loss callback after 2 chunks\n";
      return false;
    }
    adapter.Disconnect();
    if (store.active_slots() != 0U) {
      std::cerr << "SlabStore leaked slots after transport loss\n";
      return false;
    }
  }

  return true;
}

bool TestRealFx3AdapterGracefulAbsentDevice() {
  SlabStoreConfig store_cfg{};
  store_cfg.slot_count = 8;
  store_cfg.slot_bytes = 8192;
  SlabStore store(store_cfg);

  // Use a guaranteed-absent USB product ID so this check is deterministic on both
  // dev hosts (no FX3) and hardware bench hosts (with real 04b4:00f1 attached).
  Fx3BoardConfig cfg{};
  cfg.vid = 0x04B4U;
  cfg.pid = 0xFFFEU;
  cfg.status_timeout_ms = 100U;

  Fx3BoardAdapter adapter(cfg, store);
  if (adapter.target_id() != "fx3/gen1" ||
      adapter.capabilities().preserves_volatile_on_stop != false ||
      adapter.CreateDemuxer() == nullptr) {
    std::cerr << "Fx3BoardAdapter interface/capabilities check failed\n";
    return false;
  }

  RecordingCallbacks cb;
  adapter.CreateWorkflow(WorkflowKind::kInitialize)->Start(cb);
  if (cb.succeeded || !cb.failed || adapter.is_connected() || adapter.is_streaming()) {
    std::cerr << "expected Fx3BoardAdapter kInitialize to fail cleanly when USB device is absent\n";
    return false;
  }

  // Subsequent workflows while disconnected must also fail cleanly without crashing.
  for (WorkflowKind kind : {WorkflowKind::kConfigureFull,
                            WorkflowKind::kStartFresh,
                            WorkflowKind::kStartRearmVolatile,
                            WorkflowKind::kStop,
                            WorkflowKind::kRecover}) {
    cb.Reset();
    adapter.CreateWorkflow(kind)->Start(cb);
    if (cb.succeeded || !cb.failed) {
      std::cerr << "expected disconnected Fx3BoardAdapter workflow to fail cleanly\n";
      return false;
    }
  }

  adapter.Disconnect();
  if (store.active_slots() != 0U) {
    std::cerr << "Fx3BoardAdapter leaked SlabStore slots on absent device\n";
    return false;
  }
  return true;
}

}  // namespace

int main() {
  const std::string cosmic_fixture = FindFixturePath("f2_cosmic_t0.dat");
  const std::string baseline_fixture = FindFixturePath("f1_baseline_t0.dat");
  if (cosmic_fixture.empty() || baseline_fixture.empty()) {
    std::cerr << "unable to locate f1_baseline_t0.dat / f2_cosmic_t0.dat fixtures\n";
    return EXIT_FAILURE;
  }

  if (!TestDefaults()) {
    return EXIT_FAILURE;
  }
  if (!TestMockFullLifecycleAndFixtureReplay(cosmic_fixture, baseline_fixture)) {
    return EXIT_FAILURE;
  }
  if (!TestThresholdConventionPropagation()) {
    return EXIT_FAILURE;
  }
  if (!TestTimeoutDecodeRetryAndFaultInjection(cosmic_fixture)) {
    return EXIT_FAILURE;
  }
  if (!TestRealFx3AdapterGracefulAbsentDevice()) {
    return EXIT_FAILURE;
  }

  std::cout << "fx3_board_adapter_test ok\n";
  return EXIT_SUCCESS;
}
