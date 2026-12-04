#include "muon/daq/hardware/mock_fx3_board_adapter.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "muon/daq/hardware/fx3_protocol.hh"
#include "muon/daq/hardware/fx3_stream_demuxer.hh"
#include "muon/daq/hardware/fx3_wire_codec.hh"

namespace muon::daq {

namespace {

[[nodiscard]] std::uint64_t ToMonotonicNs(TimePoint tp) noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count());
}

[[nodiscard]] std::string HexByte(std::uint8_t v) {
  std::ostringstream oss;
  oss << "0x" << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(v);
  return oss.str();
}

[[nodiscard]] std::vector<std::uint8_t> ExtractBoardBits(std::uint8_t mask) {
  std::vector<std::uint8_t> out;
  for (unsigned bit = 0; bit < 8U; ++bit) {
    const auto b = static_cast<std::uint8_t>(1U << bit);
    if ((mask & b) != 0U) {
      out.push_back(b);
    }
  }
  return out;
}

[[nodiscard]] std::uint8_t ResolveActiveBoardsMask(std::uint8_t online_mask,
                                                   std::uint8_t override_mask) noexcept {
  if (override_mask == 0U) {
    return online_mask;
  }
  return static_cast<std::uint8_t>(online_mask & override_mask);
}

[[nodiscard]] std::array<std::uint32_t, kFx3ChannelsPerChip> SelectChipThresholds(
    const Fx3BoardConfig& cfg,
    std::size_t flat_chip_index) noexcept {
  if (flat_chip_index < cfg.chip_thresholds.size()) {
    return cfg.chip_thresholds[flat_chip_index];
  }
  std::array<std::uint32_t, kFx3ChannelsPerChip> values{};
  values.fill(cfg.default_absolute_threshold);
  return values;
}

[[nodiscard]] std::array<std::byte, kFx3StatusFrameBytes> MakeStatusBytes(
    std::uint8_t return_op,
    std::uint8_t value) noexcept {
  return {
      static_cast<std::byte>(kFx3StatusHeaderByte),
      static_cast<std::byte>(return_op),
      static_cast<std::byte>(value),
      static_cast<std::byte>(kFx3StatusTailByte),
  };
}

enum class MockCommandOutcome {
  kOk,
  kTimeout,
  kFailed,
  kCancelled,
};

struct MockCommandResult {
  MockCommandOutcome outcome{MockCommandOutcome::kFailed};
  StatusFrame status{};
  std::string error{};
};

}  // namespace

struct MockFx3BoardAdapter::Impl {
  Impl(MockFx3BoardConfig cfg, SlabStore& store)
      : config_(std::move(cfg)), slab_store_(store) {
    remaining_decode_errors_.store(config_.faults.decode_error_count,
                                   std::memory_order_release);
  }

  ~Impl() { Disconnect(); }

  MockFx3BoardConfig CopyConfig() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return config_;
  }

  void UpdateConfig(const MockFx3BoardConfig& cfg) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    config_ = cfg;
    remaining_decode_errors_.store(config_.faults.decode_error_count,
                                   std::memory_order_release);
  }

  void SetFaultInjection(const MockFx3FaultInjection& faults) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    config_.faults = faults;
    remaining_decode_errors_.store(faults.decode_error_count, std::memory_order_release);
  }

  void NotifyTransportLost(std::string_view reason) {
    bool expected = false;
    if (!transport_lost_notified_.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
      return;
    }
    TransportLostCallback cb;
    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      cb = config_.board.on_transport_lost;
    }
    if (cb) {
      cb(reason);
    }
  }

  void MaybeStepDelay(std::uint32_t delay_ms, const std::atomic<bool>& cancelled) const {
    if (delay_ms == 0U) {
      return;
    }
    const TimePoint deadline = Clock::now() + std::chrono::milliseconds(delay_ms);
    while (!cancelled.load(std::memory_order_acquire) && Clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  MockCommandResult ExecuteSimulatedCommand(const std::vector<std::byte>& cmd,
                                            std::uint8_t expected_op,
                                            std::uint8_t selected_boards,
                                            const std::atomic<bool>& cancelled) {
    const MockFx3BoardConfig cfg = CopyConfig();
    if (!IsSupportedFx3CommandOp(expected_op)) {
      return {MockCommandOutcome::kFailed, {},
              "unsupported FX3 command opcode " + HexByte(expected_op)};
    }
    if (!IsValidFx3CommandLength(cmd.size())) {
      return {MockCommandOutcome::kFailed, {},
              "invalid FX3 command length " + std::to_string(cmd.size())};
    }

    for (std::size_t attempt = 0; attempt <= cfg.board.max_decode_error_retries; ++attempt) {
      if (cancelled.load(std::memory_order_acquire)) {
        return {MockCommandOutcome::kCancelled, {}, "workflow cancelled"};
      }

      {
        std::lock_guard<std::mutex> lock(sent_mutex_);
        sent_commands_.push_back(cmd);
      }
      commands_sent_.fetch_add(1U, std::memory_order_relaxed);
      MaybeStepDelay(cfg.simulated_step_delay_ms, cancelled);

      // Fault injection: simulated status timeout.
      if (cfg.faults.timeout_on_op.has_value() &&
          *cfg.faults.timeout_on_op == expected_op) {
        const TimePoint deadline =
            Clock::now() + std::chrono::milliseconds(cfg.board.status_timeout_ms);
        while (Clock::now() < deadline) {
          if (cancelled.load(std::memory_order_acquire)) {
            return {MockCommandOutcome::kCancelled, {}, "workflow cancelled"};
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        status_timeouts_.fetch_add(1U, std::memory_order_relaxed);
        return {MockCommandOutcome::kTimeout, {},
                "simulated status timeout on op " + HexByte(expected_op)};
      }

      // Fault injection: simulated 0x00 command decode error (resend up to max retries).
      if (cfg.faults.decode_error_on_op.has_value() &&
          *cfg.faults.decode_error_on_op == expected_op) {
        std::size_t rem = remaining_decode_errors_.load(std::memory_order_acquire);
        while (rem > 0 &&
               !remaining_decode_errors_.compare_exchange_weak(
                   rem, rem - 1U, std::memory_order_acq_rel, std::memory_order_acquire)) {
        }
        if (rem > 0) {
          const auto raw = MakeStatusBytes(kFx3DecodeErrorOp, 0x00U);
          status_frames_received_.fetch_add(1U, std::memory_order_relaxed);
          if (cfg.board.on_status_frame) {
            cfg.board.on_status_frame(ByteSpan{raw.data(), raw.size()}, Clock::now());
          }
          if (attempt < cfg.board.max_decode_error_retries) {
            decode_error_retries_.fetch_add(1U, std::memory_order_relaxed);
            continue;
          }
          return {MockCommandOutcome::kFailed, {},
                  "FX3 decode error (0x00) retries exhausted for op " +
                      HexByte(expected_op)};
        }
      }

      // Construct realistic FX3 Gen1 4-byte StatusFrame response.
      std::uint8_t ack_val = 0x00U;
      if (expected_op == 0x01U) {
        ack_val = cfg.faults.zero_boards_on_check ? 0x00U : cfg.simulated_online_boards;
      } else if (expected_op == 0x81U) {
        ack_val = cfg.faults.reject_trigger_layers ? 0x00U : cfg.trigger_layers_ack_value;
      } else if (expected_op == 0x07U && selected_boards == kFx3StopBroadcastAdmSelect) {
        ack_val = cfg.simulated_online_boards;
      } else {
        ack_val = static_cast<std::uint8_t>(selected_boards & cfg.simulated_online_boards);
      }

      const auto raw = MakeStatusBytes(expected_op, ack_val);
      status_frames_received_.fetch_add(1U, std::memory_order_relaxed);
      if (cfg.board.on_status_frame) {
        cfg.board.on_status_frame(ByteSpan{raw.data(), raw.size()}, Clock::now());
      }
      const StatusFrame st = DecodeFx3StatusFrame(ByteSpan{raw.data(), raw.size()});
      if (!ValidateFx3StatusFrame(st, expected_op, selected_boards)) {
        return {MockCommandOutcome::kFailed, st,
                "invalid simulated FX3 status value " + HexByte(st.value) + " for op " +
                    HexByte(expected_op) + " (selected=" + HexByte(selected_boards) + ")"};
      }
      return {MockCommandOutcome::kOk, st, {}};
    }

    return {MockCommandOutcome::kFailed, {},
            "FX3 decode error (0x00) retries exhausted for op " + HexByte(expected_op)};
  }

  bool LoadFixtureBytes(const std::string& path,
                        std::vector<std::byte>& out_bytes,
                        std::string& out_error) {
    out_bytes.clear();
    if (path.empty()) {
      return true;
    }
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
      out_error = "failed to open mock fixture file: " + path;
      return false;
    }
    const std::streamsize size = ifs.tellg();
    if (size <= 0) {
      out_error = "mock fixture file is empty or unreadable: " + path;
      return false;
    }
    ifs.seekg(0, std::ios::beg);
    out_bytes.resize(static_cast<std::size_t>(size));
    if (!ifs.read(reinterpret_cast<char*>(out_bytes.data()), size)) {
      out_bytes.clear();
      out_error = "failed to read mock fixture file: " + path;
      return false;
    }
    return true;
  }

  bool StartReplayThread(std::string& out_error) {
    StopReplayThread();

    const MockFx3BoardConfig cfg = CopyConfig();
    std::vector<std::byte> fixture_data;
    if (!LoadFixtureBytes(cfg.fixture_path, fixture_data, out_error)) {
      return false;
    }

    const std::size_t chunk_bytes = std::max<std::size_t>(
        1U, std::min(cfg.chunk_bytes == 0U ? 16384U : cfg.chunk_bytes,
                     slab_store_.slot_bytes()));

    {
      std::lock_guard<std::mutex> lock(replay_mutex_);
      replay_stop_requested_ = false;
      replay_completed_ = false;
    }
    streaming_.store(true, std::memory_order_release);

    replay_thread_ = std::thread([this,
                                  cfg,
                                  data = std::move(fixture_data),
                                  chunk_bytes]() {
      std::size_t offset = 0;
      std::size_t emitted_this_run = 0;

      while (true) {
        {
          std::lock_guard<std::mutex> lock(replay_mutex_);
          if (replay_stop_requested_) {
            break;
          }
        }

        if (data.empty() || offset >= data.size()) {
          if (cfg.loop_fixture && !data.empty()) {
            offset = 0;
          } else {
            {
              std::lock_guard<std::mutex> lock(replay_mutex_);
              replay_completed_ = true;
            }
            replay_cv_.notify_all();
            std::unique_lock<std::mutex> lock(replay_mutex_);
            replay_cv_.wait(lock, [this]() { return replay_stop_requested_; });
            break;
          }
        }

        const std::size_t to_send = std::min(chunk_bytes, data.size() - offset);

        // Acquire a SlabLease without dropping bytes under backpressure, while staying
        // responsive to Stop/Disconnect.
        SlabLease lease;
        while (!lease) {
          {
            std::lock_guard<std::mutex> lock(replay_mutex_);
            if (replay_stop_requested_) {
              break;
            }
          }
          lease = slab_store_.TryAcquire();
          if (!lease) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        }
        if (!lease) {
          break;
        }

        std::memcpy(lease.mutable_data(), data.data() + offset, to_send);
        lease.meta().valid_bytes = static_cast<std::uint32_t>(to_send);
        lease.meta().sequence_no = next_slab_seq_.fetch_add(1U, std::memory_order_relaxed);
        if (cfg.synthetic_mono_start_ns != 0U) {
          lease.meta().host_mono_ns =
              cfg.synthetic_mono_start_ns +
              static_cast<std::uint64_t>(emitted_this_run) * cfg.synthetic_mono_step_ns;
        } else {
          lease.meta().host_mono_ns = ToMonotonicNs(Clock::now());
        }

        offset += to_send;
        ++emitted_this_run;
        slabs_emitted_.fetch_add(1U, std::memory_order_relaxed);
        bytes_received_.fetch_add(to_send, std::memory_order_relaxed);

        if (cfg.board.on_raw_slab) {
          cfg.board.on_raw_slab(std::move(lease));
        }

        if (cfg.faults.transport_loss_after_chunks > 0U &&
            emitted_this_run >= cfg.faults.transport_loss_after_chunks) {
          streaming_.store(false, std::memory_order_release);
          NotifyTransportLost("simulated FX3 USB transport lost during replay");
          {
            std::lock_guard<std::mutex> lock(replay_mutex_);
            replay_completed_ = true;
          }
          replay_cv_.notify_all();
          return;
        }

        if (cfg.chunk_interval_ms > 0U) {
          std::unique_lock<std::mutex> lock(replay_mutex_);
          replay_cv_.wait_for(lock,
                              std::chrono::milliseconds(cfg.chunk_interval_ms),
                              [this]() { return replay_stop_requested_; });
        }
      }

      streaming_.store(false, std::memory_order_release);
    });
    return true;
  }

  void StopReplayThread() noexcept {
    {
      std::lock_guard<std::mutex> lock(replay_mutex_);
      replay_stop_requested_ = true;
    }
    replay_cv_.notify_all();
    if (replay_thread_.joinable()) {
      replay_thread_.join();
    }
    streaming_.store(false, std::memory_order_release);
  }

  void Disconnect() noexcept {
    StopReplayThread();
    connected_.store(false, std::memory_order_release);
    online_boards_mask_.store(0U, std::memory_order_release);
    active_boards_mask_.store(0U, std::memory_order_release);
  }

  // ---- Workflow step runners ----

  bool RunWriteReg1AndReg0(const Fx3BoardConfig& cfg,
                           const std::vector<std::uint8_t>& boards,
                           std::size_t step_offset,
                           std::size_t step_total,
                           const std::atomic<bool>& cancelled,
                           IWorkflowCallbacks& callbacks) {
    callbacks.OnStepProgress({"write_reg1_0x02", step_offset + 1U, step_total});
    std::vector<std::byte> cmd;
    for (std::uint8_t board_bit : boards) {
      if (!EncodeReg1UniformCommand(board_bit, cfg.chips_per_adm, cfg.reg1_default, cmd)) {
        callbacks.OnWorkflowFailed("failed to encode Reg1 (0x02) command");
        return false;
      }
      const auto res = ExecuteSimulatedCommand(cmd, 0x02U, board_bit, cancelled);
      if (res.outcome == MockCommandOutcome::kTimeout) {
        callbacks.OnWorkflowTimeout("write_reg1_0x02");
        return false;
      }
      if (res.outcome != MockCommandOutcome::kOk) {
        callbacks.OnWorkflowFailed(res.error);
        return false;
      }
    }

    callbacks.OnStepProgress({"write_reg0_0x03", step_offset + 2U, step_total});
    for (std::uint8_t board_bit : boards) {
      if (!EncodeReg0UniformCommand(board_bit, cfg.chips_per_adm, cfg.reg0_default, cmd)) {
        callbacks.OnWorkflowFailed("failed to encode Reg0 (0x03) command");
        return false;
      }
      const auto res = ExecuteSimulatedCommand(cmd, 0x03U, board_bit, cancelled);
      if (res.outcome == MockCommandOutcome::kTimeout) {
        callbacks.OnWorkflowTimeout("write_reg0_0x03");
        return false;
      }
      if (res.outcome != MockCommandOutcome::kOk) {
        callbacks.OnWorkflowFailed(res.error);
        return false;
      }
    }
    return true;
  }

  bool RunWriteThNumAndMode(const Fx3BoardConfig& cfg,
                            const std::vector<std::uint8_t>& boards,
                            std::size_t step_offset,
                            std::size_t step_total,
                            const std::atomic<bool>& cancelled,
                            IWorkflowCallbacks& callbacks) {
    callbacks.OnStepProgress({"write_threshold_count_0x05", step_offset + 1U, step_total});
    std::vector<std::byte> cmd;
    for (std::uint8_t board_bit : boards) {
      if (!EncodeThresholdCountCommand(board_bit, cfg.threshold_count, cmd)) {
        callbacks.OnWorkflowFailed("failed to encode Th_num (0x05) command");
        return false;
      }
      const auto res = ExecuteSimulatedCommand(cmd, 0x05U, board_bit, cancelled);
      if (res.outcome == MockCommandOutcome::kTimeout) {
        callbacks.OnWorkflowTimeout("write_threshold_count_0x05");
        return false;
      }
      if (res.outcome != MockCommandOutcome::kOk) {
        callbacks.OnWorkflowFailed(res.error);
        return false;
      }
    }

    callbacks.OnStepProgress({"set_acquisition_mode_0x06", step_offset + 2U, step_total});
    for (std::uint8_t board_bit : boards) {
      if (!EncodeAcquisitionModeCommand(board_bit, cfg.acquisition_mode, cmd)) {
        callbacks.OnWorkflowFailed("failed to encode AcquisitionMode (0x06) command");
        return false;
      }
      const auto res = ExecuteSimulatedCommand(cmd, 0x06U, board_bit, cancelled);
      if (res.outcome == MockCommandOutcome::kTimeout) {
        callbacks.OnWorkflowTimeout("set_acquisition_mode_0x06");
        return false;
      }
      if (res.outcome != MockCommandOutcome::kOk) {
        callbacks.OnWorkflowFailed(res.error);
        return false;
      }
    }
    return true;
  }

  void RunInitialize(const std::atomic<bool>& cancelled, IWorkflowCallbacks& callbacks) {
    const MockFx3BoardConfig cfg = CopyConfig();
    StopReplayThread();
    transport_lost_notified_.store(false, std::memory_order_release);

    callbacks.OnStepProgress({"open_usb_transport", 1U, 3U});
    if (cfg.faults.fail_open) {
      connected_.store(false, std::memory_order_release);
      callbacks.OnWorkflowFailed(cfg.faults.fail_open_reason);
      return;
    }
    connected_.store(true, std::memory_order_release);

    callbacks.OnStepProgress({"flush_stale_bulk_in", 2U, 3U});
    MaybeStepDelay(cfg.simulated_step_delay_ms, cancelled);
    if (cancelled.load(std::memory_order_acquire)) {
      Disconnect();
      callbacks.OnWorkflowFailed("initialize workflow cancelled");
      return;
    }

    callbacks.OnStepProgress({"check_online_boards_0x01", 3U, 3U});
    std::vector<std::byte> cmd;
    if (!EncodeCheckCommand(cmd)) {
      Disconnect();
      callbacks.OnWorkflowFailed("failed to encode Check (0x01) command");
      return;
    }
    const auto res = ExecuteSimulatedCommand(cmd, 0x01U, kFx3CheckAdmSelect, cancelled);
    if (res.outcome == MockCommandOutcome::kTimeout) {
      Disconnect();
      callbacks.OnWorkflowTimeout("check_online_boards_0x01");
      return;
    }
    if (res.outcome != MockCommandOutcome::kOk) {
      Disconnect();
      callbacks.OnWorkflowFailed(res.error);
      return;
    }

    const std::uint8_t online = res.status.value;
    const std::uint8_t active =
        ResolveActiveBoardsMask(online, cfg.board.adm_select_override);
    if (active == 0U) {
      Disconnect();
      callbacks.OnWorkflowFailed("no active ADM boards after Check (0x01) mask resolution");
      return;
    }
    online_boards_mask_.store(online, std::memory_order_release);
    active_boards_mask_.store(active, std::memory_order_release);
    callbacks.OnWorkflowSucceeded();
  }

  void RunConfigureFull(const std::atomic<bool>& cancelled, IWorkflowCallbacks& callbacks) {
    const MockFx3BoardConfig cfg = CopyConfig();
    if (!connected_.load(std::memory_order_acquire)) {
      callbacks.OnWorkflowFailed("mock FX3 transport is not connected");
      return;
    }
    const std::uint8_t active_mask = ResolveActiveBoardsMask(
        online_boards_mask_.load(std::memory_order_acquire),
        cfg.board.adm_select_override);
    active_boards_mask_.store(active_mask, std::memory_order_release);
    const auto boards = ExtractBoardBits(active_mask);
    if (boards.empty()) {
      callbacks.OnWorkflowFailed("no online ADM boards available to configure");
      return;
    }

    if (!RunWriteReg1AndReg0(cfg.board, boards, 0U, 6U, cancelled, callbacks)) {
      return;
    }

    callbacks.OnStepProgress({"load_thresholds_0x04", 3U, 6U});
    std::vector<std::byte> cmd;
    for (std::uint8_t board_bit : boards) {
      std::size_t adm_index = 0;
      for (unsigned bit = 0; bit < 8U; ++bit) {
        if (board_bit == static_cast<std::uint8_t>(1U << bit)) {
          adm_index = bit;
          break;
        }
      }
      for (std::size_t chip = 0; chip < cfg.board.chips_per_adm; ++chip) {
        const std::size_t flat_chip = adm_index * cfg.board.chips_per_adm + chip;
        const auto abs_ths = SelectChipThresholds(cfg.board, flat_chip);
        if (!EncodeThresholdDataCommand(board_bit, static_cast<std::uint8_t>(chip),
                                        abs_ths, cfg.board.threshold_convention, cmd)) {
          callbacks.OnWorkflowFailed(
              "failed to encode Th_data (0x04) command (check threshold_convention / range)");
          return;
        }
        const auto res = ExecuteSimulatedCommand(cmd, 0x04U, board_bit, cancelled);
        if (res.outcome == MockCommandOutcome::kTimeout) {
          callbacks.OnWorkflowTimeout("load_thresholds_0x04");
          return;
        }
        if (res.outcome != MockCommandOutcome::kOk) {
          callbacks.OnWorkflowFailed(res.error);
          return;
        }
      }
    }

    if (!RunWriteThNumAndMode(cfg.board, boards, 3U, 6U, cancelled, callbacks)) {
      return;
    }

    callbacks.OnStepProgress({"set_trigger_layers_0x81", 6U, 6U});
    if (!EncodeTriggerLayersCommand(cfg.board.trigger_layers, cmd)) {
      callbacks.OnWorkflowFailed("failed to encode TriggerLayers (0x81) command");
      return;
    }
    const auto trig_res =
        ExecuteSimulatedCommand(cmd, 0x81U, kFx3TriggerLayersAdmSelect, cancelled);
    if (trig_res.outcome == MockCommandOutcome::kTimeout) {
      callbacks.OnWorkflowTimeout("set_trigger_layers_0x81");
      return;
    }
    if (trig_res.outcome != MockCommandOutcome::kOk) {
      callbacks.OnWorkflowFailed(trig_res.error);
      return;
    }

    callbacks.OnWorkflowSucceeded();
  }

  void RunArmAcquisition(std::size_t step_index,
                         std::size_t step_total,
                         const std::atomic<bool>& cancelled,
                         IWorkflowCallbacks& callbacks) {
    callbacks.OnStepProgress({"arm_acquisition_0x07_start", step_index, step_total});
    const std::uint8_t active_mask = active_boards_mask_.load(std::memory_order_acquire);
    if (active_mask == 0U) {
      callbacks.OnWorkflowFailed("no active ADM boards selected for Start (0x07)");
      return;
    }

    std::vector<std::byte> cmd;
    if (!EncodeStartCommand(active_mask, cmd)) {
      callbacks.OnWorkflowFailed("failed to encode Start (0x07) command");
      return;
    }
    const auto res = ExecuteSimulatedCommand(cmd, 0x07U, active_mask, cancelled);
    if (res.outcome == MockCommandOutcome::kTimeout) {
      callbacks.OnWorkflowTimeout("arm_acquisition_0x07_start");
      return;
    }
    if (res.outcome != MockCommandOutcome::kOk) {
      callbacks.OnWorkflowFailed(res.error);
      return;
    }

    std::string replay_err;
    if (!StartReplayThread(replay_err)) {
      callbacks.OnWorkflowFailed(replay_err);
      return;
    }
    callbacks.OnWorkflowSucceeded();
  }

  void RunStartFresh(const std::atomic<bool>& cancelled, IWorkflowCallbacks& callbacks) {
    if (!connected_.load(std::memory_order_acquire)) {
      callbacks.OnWorkflowFailed("mock FX3 transport is not connected");
      return;
    }
    RunArmAcquisition(1U, 1U, cancelled, callbacks);
  }

  void RunStartRearmVolatile(const std::atomic<bool>& cancelled,
                             IWorkflowCallbacks& callbacks) {
    const MockFx3BoardConfig cfg = CopyConfig();
    if (!connected_.load(std::memory_order_acquire)) {
      callbacks.OnWorkflowFailed("mock FX3 transport is not connected");
      return;
    }
    const std::uint8_t active_mask = ResolveActiveBoardsMask(
        online_boards_mask_.load(std::memory_order_acquire),
        cfg.board.adm_select_override);
    active_boards_mask_.store(active_mask, std::memory_order_release);
    const auto boards = ExtractBoardBits(active_mask);
    if (boards.empty()) {
      callbacks.OnWorkflowFailed("no online ADM boards available for volatile re-arm");
      return;
    }

    if (!RunWriteReg1AndReg0(cfg.board, boards, 0U, 5U, cancelled, callbacks)) {
      return;
    }
    if (!RunWriteThNumAndMode(cfg.board, boards, 2U, 5U, cancelled, callbacks)) {
      return;
    }
    RunArmAcquisition(5U, 5U, cancelled, callbacks);
  }

  MockCommandResult ExecuteSimulatedNoAckStop(const std::vector<std::byte>& cmd,
                                              const std::atomic<bool>& cancelled) {
    const MockFx3BoardConfig cfg = CopyConfig();
    if (!IsValidFx3CommandLength(cmd.size())) {
      return {MockCommandOutcome::kFailed, {},
              "invalid FX3 command length " + std::to_string(cmd.size())};
    }
    if (cancelled.load(std::memory_order_acquire)) {
      return {MockCommandOutcome::kCancelled, {}, "workflow cancelled"};
    }
    {
      std::lock_guard<std::mutex> lock(sent_mutex_);
      sent_commands_.push_back(cmd);
    }
    commands_sent_.fetch_add(1U, std::memory_order_relaxed);
    MaybeStepDelay(cfg.simulated_step_delay_ms, cancelled);
    // Hardware-verified FX3 Gen1 behavior: broadcast Stop (FA FF 07 00) emits NO 4-byte
    // status ACK frame and completes via FIFO quiet-window drain.
    return {MockCommandOutcome::kOk, {}, {}};
  }

  void RunStop(const std::atomic<bool>& cancelled, IWorkflowCallbacks& callbacks) {
    if (!connected_.load(std::memory_order_acquire)) {
      StopReplayThread();
      callbacks.OnWorkflowFailed("mock FX3 transport is not connected");
      return;
    }

    callbacks.OnStepProgress({"broadcast_stop_0x07_stop", 1U, 2U});
    std::vector<std::byte> cmd;
    if (!EncodeStopCommand(cmd, kFx3StopBroadcastAdmSelect)) {
      StopReplayThread();
      callbacks.OnWorkflowFailed("failed to encode broadcast Stop (0x07) command");
      return;
    }

    const auto res = ExecuteSimulatedNoAckStop(cmd, cancelled);

    callbacks.OnStepProgress({"drain_bulk_in_until_quiet", 2U, 2U});
    StopReplayThread();

    if (res.outcome != MockCommandOutcome::kOk) {
      callbacks.OnWorkflowFailed(res.error);
      return;
    }
    callbacks.OnWorkflowSucceeded();
  }

  void RunRecover(const std::atomic<bool>& cancelled, IWorkflowCallbacks& callbacks) {
    const MockFx3BoardConfig cfg = CopyConfig();
    if (!connected_.load(std::memory_order_acquire)) {
      StopReplayThread();
      callbacks.OnWorkflowFailed("mock FX3 transport is not connected for recovery");
      return;
    }

    callbacks.OnStepProgress({"broadcast_stop_0x07_stop", 1U, 3U});
    StopReplayThread();
    std::vector<std::byte> stop_cmd;
    if (!EncodeStopCommand(stop_cmd, kFx3StopBroadcastAdmSelect)) {
      callbacks.OnWorkflowFailed("failed to encode broadcast Stop (0x07) for recovery");
      return;
    }
    const auto stop_res = ExecuteSimulatedNoAckStop(stop_cmd, cancelled);

    callbacks.OnStepProgress({"drain_bulk_in_until_quiet", 2U, 3U});
    if (stop_res.outcome != MockCommandOutcome::kOk) {
      callbacks.OnWorkflowFailed(stop_res.error);
      return;
    }

    callbacks.OnStepProgress({"check_online_boards_0x01", 3U, 3U});
    std::vector<std::byte> check_cmd;
    if (!EncodeCheckCommand(check_cmd)) {
      callbacks.OnWorkflowFailed("failed to encode Check (0x01) for recovery");
      return;
    }
    const auto check_res =
        ExecuteSimulatedCommand(check_cmd, 0x01U, kFx3CheckAdmSelect, cancelled);
    if (check_res.outcome == MockCommandOutcome::kTimeout) {
      callbacks.OnWorkflowTimeout("check_online_boards_0x01");
      return;
    }
    if (check_res.outcome != MockCommandOutcome::kOk) {
      callbacks.OnWorkflowFailed(check_res.error);
      return;
    }

    const std::uint8_t online = check_res.status.value;
    const std::uint8_t active =
        ResolveActiveBoardsMask(online, cfg.board.adm_select_override);
    if (active == 0U) {
      callbacks.OnWorkflowFailed("no active ADM boards after recovery Check (0x01)");
      return;
    }
    online_boards_mask_.store(online, std::memory_order_release);
    active_boards_mask_.store(active, std::memory_order_release);
    callbacks.OnWorkflowSucceeded();
  }

  Fx3AdapterStats SnapshotStats() const noexcept {
    Fx3AdapterStats s{};
    s.commands_sent = commands_sent_.load(std::memory_order_relaxed);
    s.decode_error_retries = decode_error_retries_.load(std::memory_order_relaxed);
    s.status_timeouts = status_timeouts_.load(std::memory_order_relaxed);
    s.status_frames_received = status_frames_received_.load(std::memory_order_relaxed);
    s.slabs_emitted = slabs_emitted_.load(std::memory_order_relaxed);
    s.bytes_received = bytes_received_.load(std::memory_order_relaxed);
    s.slab_acquire_drops = slab_acquire_drops_.load(std::memory_order_relaxed);
    return s;
  }

  class Workflow final : public IBoardWorkflow {
   public:
    Workflow(WorkflowKind kind, Impl& impl) : kind_(kind), impl_(impl) {}

    [[nodiscard]] WorkflowKind kind() const noexcept override { return kind_; }

    void Start(IWorkflowCallbacks& callbacks) override {
      cancelled_.store(false, std::memory_order_release);
      switch (kind_) {
        case WorkflowKind::kInitialize:
          impl_.RunInitialize(cancelled_, callbacks);
          break;
        case WorkflowKind::kConfigureFull:
          impl_.RunConfigureFull(cancelled_, callbacks);
          break;
        case WorkflowKind::kStartFresh:
          impl_.RunStartFresh(cancelled_, callbacks);
          break;
        case WorkflowKind::kStartRearmVolatile:
          impl_.RunStartRearmVolatile(cancelled_, callbacks);
          break;
        case WorkflowKind::kStop:
          impl_.RunStop(cancelled_, callbacks);
          break;
        case WorkflowKind::kRecover:
          impl_.RunRecover(cancelled_, callbacks);
          break;
      }
    }

    void Cancel() noexcept override {
      cancelled_.store(true, std::memory_order_release);
    }

   private:
    WorkflowKind kind_;
    Impl& impl_;
    std::atomic<bool> cancelled_{false};
  };

  mutable std::mutex config_mutex_;
  MockFx3BoardConfig config_;
  SlabStore& slab_store_;

  std::atomic<bool> connected_{false};
  std::atomic<bool> streaming_{false};
  std::atomic<bool> transport_lost_notified_{false};
  std::atomic<std::uint8_t> online_boards_mask_{0};
  std::atomic<std::uint8_t> active_boards_mask_{0};
  std::atomic<std::size_t> remaining_decode_errors_{0};
  std::atomic<std::uint64_t> next_slab_seq_{0};

  mutable std::mutex replay_mutex_;
  mutable std::condition_variable replay_cv_;
  bool replay_stop_requested_{false};
  bool replay_completed_{false};
  std::thread replay_thread_{};

  mutable std::mutex sent_mutex_;
  std::vector<std::vector<std::byte>> sent_commands_;

  std::atomic<std::uint64_t> commands_sent_{0};
  std::atomic<std::uint64_t> decode_error_retries_{0};
  std::atomic<std::uint64_t> status_timeouts_{0};
  std::atomic<std::uint64_t> status_frames_received_{0};
  std::atomic<std::uint64_t> slabs_emitted_{0};
  std::atomic<std::uint64_t> bytes_received_{0};
  std::atomic<std::uint64_t> slab_acquire_drops_{0};
};

MockFx3BoardAdapter::MockFx3BoardAdapter(MockFx3BoardConfig config, SlabStore& slab_store)
    : impl_(std::make_unique<Impl>(std::move(config), slab_store)) {}

MockFx3BoardAdapter::~MockFx3BoardAdapter() = default;

std::string_view MockFx3BoardAdapter::target_id() const noexcept {
  return "fx3/gen1";
}

BoardCapabilities MockFx3BoardAdapter::capabilities() const noexcept {
  return Fx3Gen1Capabilities();
}

std::unique_ptr<IStreamDemuxer> MockFx3BoardAdapter::CreateDemuxer() {
  return std::make_unique<Fx3StreamDemuxer>();
}

std::unique_ptr<IBoardWorkflow> MockFx3BoardAdapter::CreateWorkflow(WorkflowKind kind) {
  return std::make_unique<Impl::Workflow>(kind, *impl_);
}

void MockFx3BoardAdapter::UpdateConfig(const MockFx3BoardConfig& config) {
  impl_->UpdateConfig(config);
}

MockFx3BoardConfig MockFx3BoardAdapter::config() const {
  return impl_->CopyConfig();
}

void MockFx3BoardAdapter::SetFaultInjection(const MockFx3FaultInjection& faults) {
  impl_->SetFaultInjection(faults);
}

void MockFx3BoardAdapter::Disconnect() noexcept {
  impl_->Disconnect();
}

bool MockFx3BoardAdapter::is_connected() const noexcept {
  return impl_->connected_.load(std::memory_order_acquire);
}

bool MockFx3BoardAdapter::is_streaming() const noexcept {
  return impl_->streaming_.load(std::memory_order_acquire);
}

bool MockFx3BoardAdapter::replay_completed() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->replay_mutex_);
  return impl_->replay_completed_;
}

bool MockFx3BoardAdapter::WaitForReplayComplete(std::chrono::milliseconds timeout) const {
  std::unique_lock<std::mutex> lock(impl_->replay_mutex_);
  return impl_->replay_cv_.wait_for(
      lock, timeout, [this]() { return impl_->replay_completed_; });
}

std::uint8_t MockFx3BoardAdapter::online_boards_mask() const noexcept {
  return impl_->online_boards_mask_.load(std::memory_order_acquire);
}

std::uint8_t MockFx3BoardAdapter::active_boards_mask() const noexcept {
  return impl_->active_boards_mask_.load(std::memory_order_acquire);
}

Fx3AdapterStats MockFx3BoardAdapter::stats() const noexcept {
  return impl_->SnapshotStats();
}

std::vector<std::vector<std::byte>> MockFx3BoardAdapter::sent_commands() const {
  std::lock_guard<std::mutex> lock(impl_->sent_mutex_);
  return impl_->sent_commands_;
}

void MockFx3BoardAdapter::ClearSentCommands() {
  std::lock_guard<std::mutex> lock(impl_->sent_mutex_);
  impl_->sent_commands_.clear();
}

}  // namespace muon::daq
