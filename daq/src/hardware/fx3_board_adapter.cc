#include "muon/daq/hardware/fx3_board_adapter.hh"

#if __has_include(<libusb.h>)
#include <libusb.h>
#else
#include <libusb-1.0/libusb.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/time.h>
#include <thread>
#include <utility>
#include <vector>

#include "muon/daq/hardware/fx3_stream_demuxer.hh"

namespace muon::daq {

namespace {

constexpr std::size_t kSyncReadBufferBytes = 16384U;
constexpr std::size_t kUsb3PacketAlignBytes = 1024U;
constexpr std::size_t kFastScannerHeaderBytes = 28U;
constexpr std::size_t kMaxAdmLengthWords = 8192U;
constexpr std::size_t kMaxFlushReads = 64U;

[[nodiscard]] std::uint64_t ToMonotonicNs(TimePoint tp) noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count());
}

[[nodiscard]] std::uint8_t ByteAt(const std::byte* p, std::size_t idx) noexcept {
  return static_cast<std::uint8_t>(p[idx]);
}

[[nodiscard]] std::uint16_t ReadBe16(const std::byte* p) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(ByteAt(p, 0)) << 8U) |
                                    static_cast<std::uint16_t>(ByteAt(p, 1)));
}

[[nodiscard]] std::uint32_t ReadBe32(const std::byte* p) noexcept {
  return (static_cast<std::uint32_t>(ByteAt(p, 0)) << 24U) |
         (static_cast<std::uint32_t>(ByteAt(p, 1)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(p, 2)) << 8U) |
         static_cast<std::uint32_t>(ByteAt(p, 3));
}

[[nodiscard]] std::string HexByte(std::uint8_t v) {
  std::ostringstream oss;
  oss << "0x" << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(v);
  return oss.str();
}

[[nodiscard]] std::string HexWord16(std::uint16_t v) {
  std::ostringstream oss;
  oss << std::hex << std::setw(4) << std::setfill('0') << static_cast<unsigned>(v);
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

// Zero-allocation, O(1)-frame-skipping status scanner for the async bulk IN callback.
// Keeps frame synchronization across arbitrary USB bulk chunks without computing CRC on the
// USB event thread, so 4-byte 0xFA..0xFE StatusFrames are never confused with inner ChipFrame
// headers or ADC words.
class FastStatusScanner {
 public:
  void Reset() noexcept {
    skip_remaining_ = 0;
    stash_len_ = 0;
  }

  template <typename Callback>
  void Ingest(ByteSpan chunk, TimePoint observed_at, Callback&& on_status) {
    if (chunk.data == nullptr || chunk.size == 0) {
      return;
    }

    std::size_t offset = 0;
    while (offset < chunk.size) {
      if (skip_remaining_ > 0) {
        const std::size_t step = std::min(skip_remaining_, chunk.size - offset);
        skip_remaining_ -= step;
        offset += step;
        continue;
      }

      if (stash_len_ > 0) {
        if (!ProcessStash(chunk, offset, observed_at, on_status)) {
          return;
        }
        continue;
      }

      const std::byte* cur = chunk.data + offset;
      const std::size_t rem = chunk.size - offset;
      const std::uint8_t b0 = ByteAt(cur, 0);

      if (b0 == kFx3StatusHeaderByte) {
        if (rem < kFx3StatusFrameBytes) {
          AppendToStash(cur, rem);
          return;
        }
        if (ByteAt(cur, 3) == kFx3StatusTailByte) {
          on_status(ByteSpan{cur, kFx3StatusFrameBytes}, observed_at);
          offset += kFx3StatusFrameBytes;
          continue;
        }
        ++offset;
        continue;
      }

      if (b0 == kFx3UsbHeaderByte0) {
        if (rem >= 2U && ByteAt(cur, 1) != kFx3UsbHeaderByte1) {
          ++offset;
          continue;
        }
        if (rem >= 3U && ByteAt(cur, 2) != kFx3UsbHeaderByte2) {
          ++offset;
          continue;
        }
        if (rem < kFastScannerHeaderBytes) {
          AppendToStash(cur, rem);
          return;
        }
        std::size_t total_bytes = 0;
        if (TryParseUsbFrameLength(cur, total_bytes)) {
          if (rem >= total_bytes) {
            offset += total_bytes;
          } else {
            skip_remaining_ = total_bytes - rem;
            return;
          }
          continue;
        }
        ++offset;
        continue;
      }

      ++offset;
    }
  }

 private:
  [[nodiscard]] static bool TryParseUsbFrameLength(const std::byte* hdr,
                                                   std::size_t& out_total_bytes) noexcept {
    const std::uint8_t mode = ByteAt(hdr, 3);
    if (mode != kFx3UsbModeCosmic && mode != kFx3UsbModeBaseline) {
      return false;
    }
    if (ByteAt(hdr, 6) != kFx3UsbDw1Marker || ByteAt(hdr, 7) >= kFx3MaxAdms) {
      return false;
    }
    const std::uint16_t adm_prefix = ReadBe16(hdr + 12);
    const std::uint16_t adm_len_words = ReadBe16(hdr + 14);
    const std::uint32_t adm_byte_len = ReadBe32(hdr + 24);
    if (adm_prefix != kFx3AdmHeaderPrefixBe ||
        adm_len_words < 5U ||
        adm_len_words > kMaxAdmLengthWords ||
        (adm_byte_len % 4U) != 0U ||
        static_cast<std::uint32_t>(adm_len_words) != (adm_byte_len / 4U) + 5U) {
      return false;
    }
    out_total_bytes = (6U + static_cast<std::size_t>(adm_len_words)) * 4U;
    return true;
  }

  void AppendToStash(const std::byte* data, std::size_t n) noexcept {
    const std::size_t copy_n = std::min(n, stash_.size() - stash_len_);
    std::memcpy(stash_.data() + stash_len_, data, copy_n);
    stash_len_ += copy_n;
  }

  void ShiftStash(std::size_t n) noexcept {
    if (n >= stash_len_) {
      stash_len_ = 0;
      return;
    }
    std::memmove(stash_.data(), stash_.data() + n, stash_len_ - n);
    stash_len_ -= n;
  }

  template <typename Callback>
  bool ProcessStash(ByteSpan chunk,
                    std::size_t& offset,
                    TimePoint observed_at,
                    Callback&& on_status) {
    while (stash_len_ > 0) {
      const std::uint8_t b0 = ByteAt(stash_.data(), 0);
      if (b0 == kFx3StatusHeaderByte) {
        if (stash_len_ < kFx3StatusFrameBytes) {
          const std::size_t need = kFx3StatusFrameBytes - stash_len_;
          const std::size_t avail = chunk.size - offset;
          const std::size_t take = std::min(need, avail);
          AppendToStash(chunk.data + offset, take);
          offset += take;
          if (stash_len_ < kFx3StatusFrameBytes) {
            return false;
          }
        }
        if (ByteAt(stash_.data(), 3) == kFx3StatusTailByte) {
          on_status(ByteSpan{stash_.data(), kFx3StatusFrameBytes}, observed_at);
          ShiftStash(kFx3StatusFrameBytes);
          continue;
        }
        ShiftStash(1);
        continue;
      }

      if (b0 == kFx3UsbHeaderByte0) {
        if (stash_len_ >= 2U && ByteAt(stash_.data(), 1) != kFx3UsbHeaderByte1) {
          ShiftStash(1);
          continue;
        }
        if (stash_len_ >= 3U && ByteAt(stash_.data(), 2) != kFx3UsbHeaderByte2) {
          ShiftStash(1);
          continue;
        }
        if (stash_len_ < kFastScannerHeaderBytes) {
          const std::size_t need = kFastScannerHeaderBytes - stash_len_;
          const std::size_t avail = chunk.size - offset;
          const std::size_t take = std::min(need, avail);
          AppendToStash(chunk.data + offset, take);
          offset += take;
          if (stash_len_ < kFastScannerHeaderBytes) {
            return false;
          }
        }
        std::size_t total_bytes = 0;
        if (TryParseUsbFrameLength(stash_.data(), total_bytes)) {
          const std::size_t already_consumed = stash_len_;
          stash_len_ = 0;
          if (total_bytes > already_consumed) {
            skip_remaining_ = total_bytes - already_consumed;
          }
          return true;
        }
        ShiftStash(1);
        continue;
      }

      ShiftStash(1);
    }
    return true;
  }

  std::size_t skip_remaining_{0};
  std::array<std::byte, kFastScannerHeaderBytes> stash_{};
  std::size_t stash_len_{0};
};

enum class CommandOutcome {
  kOk,
  kTimeout,
  kFailed,
  kTransportLost,
  kCancelled,
};

struct CommandResult {
  CommandOutcome outcome{CommandOutcome::kFailed};
  StatusFrame status{};
  std::string error{};
};

}  // namespace

struct Fx3BoardAdapter::Impl {
  struct TransferSlot {
    Impl* owner{nullptr};
    libusb_transfer* transfer{nullptr};
    SlabLease lease{};
    bool in_flight{false};
  };

  Impl(Fx3BoardConfig cfg, SlabStore& store)
      : config_(std::move(cfg)), slab_store_(store) {}

  ~Impl() {
    Disconnect();
    if (ctx_ != nullptr) {
      libusb_exit(ctx_);
      ctx_ = nullptr;
    }
  }

  Fx3BoardConfig CopyConfig() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return config_;
  }

  void UpdateConfig(const Fx3BoardConfig& cfg) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    config_ = cfg;
  }

  void NotifyTransportLost(std::string_view reason) {
    bool expected = false;
    if (!transport_lost_notified_.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
      return;
    }
    transport_lost_.store(true, std::memory_order_release);
    ring_running_.store(false, std::memory_order_release);
    cancel_requested_.store(true, std::memory_order_release);
    status_cv_.notify_all();

    TransportLostCallback cb;
    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      cb = config_.on_transport_lost;
    }
    if (cb) {
      cb(reason);
    }
  }

  bool OpenUsbDevice(std::string& out_error) {
    StopAsyncRing();
    std::lock_guard<std::mutex> lock(device_mutex_);

    const Fx3BoardConfig cfg = CopyConfig();
    if (handle_ != nullptr && connected_.load(std::memory_order_acquire) &&
        !transport_lost_.load(std::memory_order_acquire)) {
      return true;
    }

    if (handle_ != nullptr) {
      if (interface_claimed_) {
        (void)libusb_release_interface(handle_, claimed_interface_);
        interface_claimed_ = false;
      }
      libusb_close(handle_);
      handle_ = nullptr;
    }
    connected_.store(false, std::memory_order_release);
    transport_lost_.store(false, std::memory_order_release);
    transport_lost_notified_.store(false, std::memory_order_release);

    if (ctx_ == nullptr) {
      const int init_rc = libusb_init(&ctx_);
      if (init_rc != 0 || ctx_ == nullptr) {
        out_error = std::string("libusb_init failed: ") + libusb_error_name(init_rc);
        return false;
      }
    }

    // Enumerate devices so we can distinguish "absent" vs "open/permission error".
    libusb_device** dev_list = nullptr;
    const ssize_t dev_count = libusb_get_device_list(ctx_, &dev_list);
    if (dev_count < 0) {
      out_error = std::string("libusb_get_device_list failed: ") +
                  libusb_error_name(static_cast<int>(dev_count));
      return false;
    }

    libusb_device* matched = nullptr;
    for (ssize_t i = 0; i < dev_count; ++i) {
      libusb_device_descriptor desc{};
      if (libusb_get_device_descriptor(dev_list[i], &desc) == 0 &&
          desc.idVendor == cfg.vid && desc.idProduct == cfg.pid) {
        matched = dev_list[i];
        break;
      }
    }

    if (matched == nullptr) {
      libusb_free_device_list(dev_list, 1);
      out_error = "FX3 USB device " + HexWord16(cfg.vid) + ":" + HexWord16(cfg.pid) +
                  " not found";
      return false;
    }

    const int open_rc = libusb_open(matched, &handle_);
    libusb_free_device_list(dev_list, 1);
    if (open_rc != 0 || handle_ == nullptr) {
      handle_ = nullptr;
      out_error = "failed to open FX3 USB device " + HexWord16(cfg.vid) + ":" +
                  HexWord16(cfg.pid) + ": " + libusb_error_name(open_rc);
      return false;
    }

    int active_cfg = 0;
    const int get_cfg_rc = libusb_get_configuration(handle_, &active_cfg);
    if (get_cfg_rc != 0 || active_cfg != kFx3DefaultConfiguration) {
      const int set_cfg_rc = libusb_set_configuration(handle_, kFx3DefaultConfiguration);
      if (set_cfg_rc != 0 && set_cfg_rc != LIBUSB_ERROR_BUSY) {
        libusb_close(handle_);
        handle_ = nullptr;
        out_error = std::string("libusb_set_configuration(1) failed: ") +
                    libusb_error_name(set_cfg_rc);
        return false;
      }
    }

    const int drv_active = libusb_kernel_driver_active(handle_, cfg.interface_number);
    if (drv_active == 1) {
      (void)libusb_detach_kernel_driver(handle_, cfg.interface_number);
    }

    const int claim_rc = libusb_claim_interface(handle_, cfg.interface_number);
    if (claim_rc != 0) {
      libusb_close(handle_);
      handle_ = nullptr;
      out_error = std::string("libusb_claim_interface(") +
                  std::to_string(cfg.interface_number) + ") failed: " +
                  libusb_error_name(claim_rc);
      return false;
    }

    claimed_interface_ = cfg.interface_number;
    interface_claimed_ = true;
    connected_.store(true, std::memory_order_release);
    return true;
  }

  void Disconnect() noexcept {
    StopAsyncRing();
    std::lock_guard<std::mutex> lock(device_mutex_);
    if (handle_ != nullptr) {
      if (interface_claimed_) {
        (void)libusb_release_interface(handle_, claimed_interface_);
        interface_claimed_ = false;
      }
      libusb_close(handle_);
      handle_ = nullptr;
    }
    connected_.store(false, std::memory_order_release);
    online_boards_mask_.store(0U, std::memory_order_release);
    active_boards_mask_.store(0U, std::memory_order_release);
  }

  std::size_t FlushStaleBulkInSync(std::uint32_t quiet_ms, const std::atomic<bool>& cancelled) {
    const Fx3BoardConfig cfg = CopyConfig();
    if (handle_ == nullptr) {
      return 0U;
    }
    std::vector<unsigned char> scratch(kSyncReadBufferBytes);
    const unsigned int timeout_ms = std::max<unsigned int>(10U, quiet_ms);
    std::size_t total_drained = 0U;
    for (std::size_t i = 0; i < kMaxFlushReads; ++i) {
      if (cancelled.load(std::memory_order_acquire) ||
          transport_lost_.load(std::memory_order_acquire)) {
        return total_drained;
      }
      int transferred = 0;
      const int rc = libusb_bulk_transfer(
          handle_, cfg.ep_in, scratch.data(), static_cast<int>(scratch.size()),
          &transferred, timeout_ms);
      if (transferred > 0) {
        total_drained += static_cast<std::size_t>(transferred);
      }
      if (rc == LIBUSB_ERROR_TIMEOUT && transferred == 0) {
        return total_drained;
      }
      if (rc == LIBUSB_ERROR_NO_DEVICE) {
        NotifyTransportLost("FX3 USB device disconnected during bulk IN flush");
        return total_drained;
      }
      if (rc != 0 && rc != LIBUSB_ERROR_TIMEOUT) {
        return total_drained;
      }
    }
    return total_drained;
  }

  void WaitForPostStopSettle(TimePoint stop_sent_at,
                             std::uint32_t settle_ms,
                             const std::atomic<bool>& cancelled) const {
    if (settle_ms == 0U) {
      return;
    }
    const TimePoint deadline = stop_sent_at + std::chrono::milliseconds(settle_ms);
    while (!cancelled.load(std::memory_order_acquire) &&
           !transport_lost_.load(std::memory_order_acquire)) {
      const TimePoint now = Clock::now();
      if (now >= deadline) {
        return;
      }
      const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      std::this_thread::sleep_for(
          std::min<std::chrono::milliseconds>(rem, std::chrono::milliseconds(10)));
    }
  }

  bool SendRawBulkOut(const std::vector<std::byte>& cmd,
                      std::uint8_t expected_op,
                      std::uint32_t timeout_ms,
                      std::string& out_error,
                      bool& out_transport_lost) {
    out_transport_lost = false;
    if (!IsSupportedFx3CommandOp(expected_op)) {
      out_error = "unsupported FX3 command opcode " + HexByte(expected_op);
      return false;
    }
    if (!IsValidFx3CommandLength(cmd.size())) {
      out_error = "invalid FX3 command length " + std::to_string(cmd.size()) +
                  " (must be >= 4 and not multiple of 512)";
      return false;
    }
    if (handle_ == nullptr || !connected_.load(std::memory_order_acquire)) {
      out_error = "FX3 USB transport is not connected";
      return false;
    }

    const Fx3BoardConfig cfg = CopyConfig();
    int transferred = 0;
    const int rc = libusb_bulk_transfer(
        handle_,
        cfg.ep_out,
        const_cast<unsigned char*>(reinterpret_cast<const unsigned char*>(cmd.data())),
        static_cast<int>(cmd.size()),
        &transferred,
        timeout_ms);
    if (rc == LIBUSB_ERROR_NO_DEVICE || rc == LIBUSB_ERROR_IO) {
      out_transport_lost = true;
      out_error = std::string("libusb bulk OUT transport lost: ") + libusb_error_name(rc);
      NotifyTransportLost(out_error);
      return false;
    }
    if (rc != 0) {
      out_error = std::string("libusb bulk OUT failed: ") + libusb_error_name(rc);
      return false;
    }
    if (transferred != static_cast<int>(cmd.size())) {
      out_error = "short libusb bulk OUT transfer (" + std::to_string(transferred) +
                  "/" + std::to_string(cmd.size()) + " bytes)";
      return false;
    }
    commands_sent_.fetch_add(1U, std::memory_order_relaxed);
    return true;
  }

  // Synchronous command-response transaction used when the async IN ring is NOT running.
  CommandResult ExecuteSyncCommand(const std::vector<std::byte>& cmd,
                                   std::uint8_t expected_op,
                                   std::uint8_t selected_boards,
                                   bool skip_non_matching_status,
                                   const std::atomic<bool>& cancelled) {
    const Fx3BoardConfig cfg = CopyConfig();
    std::vector<unsigned char> rx_buf(kSyncReadBufferBytes);
    FastStatusScanner scanner;

    for (std::size_t attempt = 0; attempt <= cfg.max_decode_error_retries; ++attempt) {
      if (cancelled.load(std::memory_order_acquire)) {
        return {CommandOutcome::kCancelled, {}, "workflow cancelled"};
      }
      if (transport_lost_.load(std::memory_order_acquire)) {
        return {CommandOutcome::kTransportLost, {}, "USB transport lost"};
      }

      std::string send_err;
      bool send_lost = false;
      if (!SendRawBulkOut(cmd, expected_op, cfg.status_timeout_ms, send_err, send_lost)) {
        return {send_lost ? CommandOutcome::kTransportLost : CommandOutcome::kFailed, {},
                std::move(send_err)};
      }

      scanner.Reset();
      const TimePoint deadline =
          Clock::now() + std::chrono::milliseconds(cfg.status_timeout_ms);
      bool got_decode_error = false;

      while (true) {
        if (cancelled.load(std::memory_order_acquire)) {
          return {CommandOutcome::kCancelled, {}, "workflow cancelled"};
        }
        const TimePoint now = Clock::now();
        if (now >= deadline) {
          status_timeouts_.fetch_add(1U, std::memory_order_relaxed);
          return {CommandOutcome::kTimeout, {},
                  "status timeout waiting for op " + HexByte(expected_op)};
        }

        const auto rem_ms = static_cast<unsigned int>(std::max<std::int64_t>(
            1, std::min<std::int64_t>(
                   200,
                   std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                       .count())));

        int transferred = 0;
        const int rc = libusb_bulk_transfer(
            handle_, cfg.ep_in, rx_buf.data(), static_cast<int>(rx_buf.size()),
            &transferred, rem_ms);
        if (rc == LIBUSB_ERROR_NO_DEVICE || rc == LIBUSB_ERROR_IO) {
          const std::string err =
              std::string("libusb bulk IN transport lost: ") + libusb_error_name(rc);
          NotifyTransportLost(err);
          return {CommandOutcome::kTransportLost, {}, err};
        }
        if (rc == LIBUSB_ERROR_TIMEOUT && transferred == 0) {
          continue;
        }
        if (rc != 0 && !(rc == LIBUSB_ERROR_TIMEOUT && transferred > 0)) {
          return {CommandOutcome::kFailed, {},
                  std::string("libusb bulk IN failed: ") + libusb_error_name(rc)};
        }
        if (transferred <= 0) {
          continue;
        }

        std::vector<StatusFrame> observed;
        const TimePoint obs_at = Clock::now();
        scanner.Ingest(
            ByteSpan{reinterpret_cast<const std::byte*>(rx_buf.data()),
                     static_cast<std::size_t>(transferred)},
            obs_at,
            [&](ByteSpan raw_status, TimePoint ts) {
              status_frames_received_.fetch_add(1U, std::memory_order_relaxed);
              if (cfg.on_status_frame) {
                cfg.on_status_frame(raw_status, ts);
              }
              const StatusFrame st = DecodeFx3StatusFrame(raw_status);
              if (st.decode_ok) {
                observed.push_back(st);
              }
            });

        for (const StatusFrame& st : observed) {
          if (st.return_op_type == kFx3DecodeErrorOp) {
            got_decode_error = true;
            break;
          }
          if (st.return_op_type == expected_op) {
            if (ValidateFx3StatusFrame(st, expected_op, selected_boards)) {
              return {CommandOutcome::kOk, st, {}};
            }
            return {CommandOutcome::kFailed, st,
                    "invalid FX3 status value " + HexByte(st.value) + " for op " +
                        HexByte(expected_op) + " (selected=" + HexByte(selected_boards) + ")"};
          }
          if (!skip_non_matching_status) {
            return {CommandOutcome::kFailed, st,
                    "unexpected FX3 status op " + HexByte(st.return_op_type) +
                        " (expected " + HexByte(expected_op) + ")"};
          }
        }

        if (got_decode_error) {
          if (attempt < cfg.max_decode_error_retries) {
            decode_error_retries_.fetch_add(1U, std::memory_order_relaxed);
            break;  // Resend in outer loop.
          }
          return {CommandOutcome::kFailed, {},
                  "FX3 decode error (0x00) retries exhausted for op " +
                      HexByte(expected_op)};
        }
      }
    }

    return {CommandOutcome::kFailed, {},
            "FX3 decode error (0x00) retries exhausted for op " + HexByte(expected_op)};
  }

  // Asynchronous bulk IN transfer ring feeding directly into SlabStore leases.
  static void LIBUSB_CALL OnTransferCompleteTrampoline(libusb_transfer* xfer) {
    if (xfer == nullptr || xfer->user_data == nullptr) {
      return;
    }
    auto* slot = static_cast<TransferSlot*>(xfer->user_data);
    slot->owner->HandleTransferComplete(*slot, xfer);
  }

  void HandleTransferComplete(TransferSlot& slot, libusb_transfer* xfer) {
    // Capture host monotonic RX timestamp immediately upon libusb bulk-IN completion
    // so downstream /daq/clock_corr and MCAP logTime have zero queue-dwell bias.
    const TimePoint rx_now = Clock::now();
    const std::uint64_t rx_mono_ns = ToMonotonicNs(rx_now);

    slot.in_flight = false;
    in_flight_transfers_.fetch_sub(1U, std::memory_order_acq_rel);

    const bool has_data = (xfer->actual_length > 0) &&
                          (xfer->status == LIBUSB_TRANSFER_COMPLETED ||
                           xfer->status == LIBUSB_TRANSFER_TIMED_OUT ||
                           xfer->status == LIBUSB_TRANSFER_CANCELLED);

    if (xfer->status == LIBUSB_TRANSFER_NO_DEVICE ||
        xfer->status == LIBUSB_TRANSFER_ERROR ||
        xfer->status == LIBUSB_TRANSFER_STALL) {
      slot.lease.Reset();
      NotifyTransportLost(std::string("libusb async bulk IN error status=") +
                          std::to_string(static_cast<int>(xfer->status)));
      return;
    }

    if (has_data && slot.lease.valid()) {
      const auto n = static_cast<std::size_t>(xfer->actual_length);
      last_chunk_mono_ns_.store(rx_mono_ns, std::memory_order_release);
      bytes_received_.fetch_add(n, std::memory_order_relaxed);

      // Keep frame synchronization across the run and surface status frames to waiters.
      async_scanner_.Ingest(
          ByteSpan{slot.lease.data(), n},
          rx_now,
          [this](ByteSpan raw_status, TimePoint ts) {
            status_frames_received_.fetch_add(1U, std::memory_order_relaxed);
            if (active_status_cb_) {
              active_status_cb_(raw_status, ts);
            }
            const StatusFrame st = DecodeFx3StatusFrame(raw_status);
            if (st.decode_ok && status_wait_active_.load(std::memory_order_acquire)) {
              {
                std::lock_guard<std::mutex> lock(status_mutex_);
                status_queue_.push_back(st);
              }
              status_cv_.notify_all();
            }
          });

      if (ring_running_.load(std::memory_order_acquire)) {
        SlabLease replacement = slab_store_.TryAcquire();
        if (replacement) {
          SlabLease ready = std::move(slot.lease);
          slot.lease = std::move(replacement);
          ready.meta().valid_bytes = static_cast<std::uint32_t>(n);
          ready.meta().sequence_no = next_slab_seq_.fetch_add(1U, std::memory_order_relaxed);
          ready.meta().host_mono_ns = rx_mono_ns;
          slabs_emitted_.fetch_add(1U, std::memory_order_relaxed);
          if (active_raw_slab_cb_) {
            active_raw_slab_cb_(std::move(ready));
          }
        } else {
          // SlabStore backpressure: drop this payload and reuse the existing slab so
          // the USB 3.0 ring never shrinks or allocates heap memory.
          slab_acquire_drops_.fetch_add(1U, std::memory_order_relaxed);
        }
      } else {
        // Draining during Stop: emit tail chunk and do not resubmit.
        SlabLease ready = std::move(slot.lease);
        ready.meta().valid_bytes = static_cast<std::uint32_t>(n);
        ready.meta().sequence_no = next_slab_seq_.fetch_add(1U, std::memory_order_relaxed);
        ready.meta().host_mono_ns = rx_mono_ns;
        slabs_emitted_.fetch_add(1U, std::memory_order_relaxed);
        if (active_raw_slab_cb_) {
          active_raw_slab_cb_(std::move(ready));
        }
      }
    }

    if (ring_running_.load(std::memory_order_acquire) && slot.lease.valid()) {
      xfer->buffer = reinterpret_cast<unsigned char*>(slot.lease.mutable_data());
      xfer->length = static_cast<int>(active_transfer_bytes_);
      slot.in_flight = true;
      in_flight_transfers_.fetch_add(1U, std::memory_order_acq_rel);
      const int submit_rc = libusb_submit_transfer(xfer);
      if (submit_rc != 0) {
        slot.in_flight = false;
        in_flight_transfers_.fetch_sub(1U, std::memory_order_acq_rel);
        slot.lease.Reset();
        if (submit_rc == LIBUSB_ERROR_NO_DEVICE || submit_rc == LIBUSB_ERROR_IO) {
          NotifyTransportLost(std::string("libusb_submit_transfer failed: ") +
                              libusb_error_name(submit_rc));
        }
      }
    } else {
      slot.lease.Reset();
    }
  }

  void EventLoop() {
    while (ring_running_.load(std::memory_order_acquire) ||
           in_flight_transfers_.load(std::memory_order_acquire) > 0) {
      if (cancel_requested_.exchange(false, std::memory_order_acq_rel)) {
        for (auto& slot : transfer_slots_) {
          if (slot.in_flight && slot.transfer != nullptr) {
            (void)libusb_cancel_transfer(slot.transfer);
          }
        }
      }
      timeval tv{};
      tv.tv_sec = 0;
      tv.tv_usec = 20000;  // 20 ms wakeup granularity
      const int rc = libusb_handle_events_timeout_completed(ctx_, &tv, nullptr);
      if (rc != 0 && rc != LIBUSB_ERROR_INTERRUPTED) {
        if (rc == LIBUSB_ERROR_NO_DEVICE) {
          NotifyTransportLost("libusb event loop lost USB device");
        }
        break;
      }
    }
  }

  bool StartAsyncRing(std::string& out_error) {
    if (ring_active_.load(std::memory_order_acquire)) {
      return true;
    }
    if (handle_ == nullptr || ctx_ == nullptr) {
      out_error = "cannot start async USB ring without an open device handle";
      return false;
    }

    const Fx3BoardConfig cfg = CopyConfig();
    active_raw_slab_cb_ = cfg.on_raw_slab;
    active_status_cb_ = cfg.on_status_frame;

    const std::size_t max_ring_slots =
        std::max<std::size_t>(1U, slab_store_.slot_count() / 2U);
    const std::size_t ring_size =
        std::max<std::size_t>(1U, std::min(cfg.async_in_transfers, max_ring_slots));
    std::size_t xfer_bytes = std::min(cfg.async_in_transfer_bytes, slab_store_.slot_bytes());
    if (xfer_bytes >= kUsb3PacketAlignBytes) {
      xfer_bytes = (xfer_bytes / kUsb3PacketAlignBytes) * kUsb3PacketAlignBytes;
    }
    if (xfer_bytes == 0U) {
      out_error = "async_in_transfer_bytes / SlabStore slot_bytes cannot be 0";
      return false;
    }
    active_transfer_bytes_ = xfer_bytes;

    async_scanner_.Reset();
    transfer_slots_.clear();
    transfer_slots_.resize(ring_size);
    ring_running_.store(true, std::memory_order_release);
    cancel_requested_.store(false, std::memory_order_release);
    in_flight_transfers_.store(0U, std::memory_order_release);
    last_chunk_mono_ns_.store(0U, std::memory_order_release);

    std::size_t submitted = 0;
    for (std::size_t i = 0; i < ring_size; ++i) {
      auto& slot = transfer_slots_[i];
      slot.owner = this;
      slot.lease = slab_store_.TryAcquire();
      if (!slot.lease) {
        break;
      }
      slot.transfer = libusb_alloc_transfer(0);
      if (slot.transfer == nullptr) {
        slot.lease.Reset();
        break;
      }
      libusb_fill_bulk_transfer(
          slot.transfer,
          handle_,
          cfg.ep_in,
          reinterpret_cast<unsigned char*>(slot.lease.mutable_data()),
          static_cast<int>(active_transfer_bytes_),
          &Impl::OnTransferCompleteTrampoline,
          &slot,
          0U);  // 0 = no per-URB timeout; cancelled explicitly on Stop.
      slot.in_flight = true;
      in_flight_transfers_.fetch_add(1U, std::memory_order_acq_rel);
      const int rc = libusb_submit_transfer(slot.transfer);
      if (rc != 0) {
        slot.in_flight = false;
        in_flight_transfers_.fetch_sub(1U, std::memory_order_acq_rel);
        libusb_free_transfer(slot.transfer);
        slot.transfer = nullptr;
        slot.lease.Reset();
        if (submitted == 0) {
          out_error = std::string("failed to submit initial async bulk IN transfer: ") +
                      libusb_error_name(rc);
          ring_running_.store(false, std::memory_order_release);
          transfer_slots_.clear();
          return false;
        }
        break;
      }
      ++submitted;
    }

    if (submitted == 0) {
      ring_running_.store(false, std::memory_order_release);
      transfer_slots_.clear();
      out_error = "unable to acquire SlabStore lease for async bulk IN transfer ring";
      return false;
    }

    ring_active_.store(true, std::memory_order_release);
    event_thread_ = std::thread([this]() { EventLoop(); });
    return true;
  }

  void StopAsyncRing() noexcept {
    if (!ring_active_.load(std::memory_order_acquire)) {
      return;
    }
    ring_running_.store(false, std::memory_order_release);
    cancel_requested_.store(true, std::memory_order_release);
    if (event_thread_.joinable()) {
      event_thread_.join();
    }
    for (auto& slot : transfer_slots_) {
      if (slot.transfer != nullptr) {
        libusb_free_transfer(slot.transfer);
        slot.transfer = nullptr;
      }
      slot.lease.Reset();
      slot.in_flight = false;
    }
    transfer_slots_.clear();
    in_flight_transfers_.store(0U, std::memory_order_release);
    ring_active_.store(false, std::memory_order_release);
  }

  // Command-response transaction while the async bulk IN ring is actively receiving EP 0x81.
  CommandResult ExecuteAsyncWaitCommand(const std::vector<std::byte>& cmd,
                                        std::uint8_t expected_op,
                                        std::uint8_t selected_boards,
                                        bool skip_non_matching_status,
                                        const std::atomic<bool>& cancelled) {
    const Fx3BoardConfig cfg = CopyConfig();

    struct WaiterGuard {
      Impl& self;
      WaiterGuard(Impl& s) : self(s) {
        {
          std::lock_guard<std::mutex> lock(self.status_mutex_);
          self.status_queue_.clear();
        }
        self.status_wait_active_.store(true, std::memory_order_release);
      }
      ~WaiterGuard() {
        self.status_wait_active_.store(false, std::memory_order_release);
      }
    } guard(*this);

    for (std::size_t attempt = 0; attempt <= cfg.max_decode_error_retries; ++attempt) {
      if (cancelled.load(std::memory_order_acquire)) {
        return {CommandOutcome::kCancelled, {}, "workflow cancelled"};
      }
      if (transport_lost_.load(std::memory_order_acquire)) {
        return {CommandOutcome::kTransportLost, {}, "USB transport lost"};
      }

      {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_queue_.clear();
      }

      std::string send_err;
      bool send_lost = false;
      if (!SendRawBulkOut(cmd, expected_op, cfg.status_timeout_ms, send_err, send_lost)) {
        return {send_lost ? CommandOutcome::kTransportLost : CommandOutcome::kFailed, {},
                std::move(send_err)};
      }

      const TimePoint deadline =
          Clock::now() + std::chrono::milliseconds(cfg.status_timeout_ms);
      bool got_decode_error = false;

      std::unique_lock<std::mutex> lock(status_mutex_);
      while (true) {
        while (!status_queue_.empty()) {
          const StatusFrame st = status_queue_.front();
          status_queue_.pop_front();
          if (st.return_op_type == kFx3DecodeErrorOp) {
            got_decode_error = true;
            break;
          }
          if (st.return_op_type == expected_op) {
            if (ValidateFx3StatusFrame(st, expected_op, selected_boards)) {
              return {CommandOutcome::kOk, st, {}};
            }
            return {CommandOutcome::kFailed, st,
                    "invalid FX3 status value " + HexByte(st.value) + " for op " +
                        HexByte(expected_op) + " (selected=" + HexByte(selected_boards) + ")"};
          }
          if (!skip_non_matching_status) {
            return {CommandOutcome::kFailed, st,
                    "unexpected FX3 status op " + HexByte(st.return_op_type) +
                        " (expected " + HexByte(expected_op) + ")"};
          }
        }

        if (got_decode_error) {
          lock.unlock();
          if (attempt < cfg.max_decode_error_retries) {
            decode_error_retries_.fetch_add(1U, std::memory_order_relaxed);
            break;  // Resend in outer loop.
          }
          return {CommandOutcome::kFailed, {},
                  "FX3 decode error (0x00) retries exhausted for op " +
                      HexByte(expected_op)};
        }

        if (cancelled.load(std::memory_order_acquire)) {
          return {CommandOutcome::kCancelled, {}, "workflow cancelled"};
        }
        if (transport_lost_.load(std::memory_order_acquire)) {
          return {CommandOutcome::kTransportLost, {}, "USB transport lost"};
        }

        const TimePoint now = Clock::now();
        if (now >= deadline) {
          status_timeouts_.fetch_add(1U, std::memory_order_relaxed);
          return {CommandOutcome::kTimeout, {},
                  "status timeout waiting for op " + HexByte(expected_op)};
        }

        const TimePoint wake =
            std::min(deadline, now + std::chrono::milliseconds(50));
        status_cv_.wait_until(lock, wake);
      }
    }

    return {CommandOutcome::kFailed, {},
            "FX3 decode error (0x00) retries exhausted for op " + HexByte(expected_op)};
  }

  void WaitForDrainQuietWindow(std::uint32_t quiet_ms, const std::atomic<bool>& cancelled) {
    const std::uint64_t quiet_ns = static_cast<std::uint64_t>(quiet_ms) * 1000000ULL;
    const TimePoint start = Clock::now();
    const std::uint64_t start_ns = ToMonotonicNs(start);
    const TimePoint max_deadline =
        start + std::chrono::milliseconds(std::max<std::uint32_t>(500U, quiet_ms * 10U));
    while (!cancelled.load(std::memory_order_acquire) &&
           !transport_lost_.load(std::memory_order_acquire)) {
      const TimePoint now = Clock::now();
      if (now >= max_deadline) {
        return;
      }
      const std::uint64_t now_ns = ToMonotonicNs(now);
      const std::uint64_t last_ns = last_chunk_mono_ns_.load(std::memory_order_acquire);
      const std::uint64_t ref_ns = std::max(start_ns, last_ns);
      if (now_ns >= ref_ns && (now_ns - ref_ns) >= quiet_ns) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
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
        callbacks.OnWorkflowFailed("failed to encode Reg1 (0x02) command (check chips_per_adm/512B rule)");
        return false;
      }
      const auto res = ExecuteSyncCommand(cmd, 0x02U, board_bit, false, cancelled);
      if (res.outcome == CommandOutcome::kTimeout) {
        callbacks.OnWorkflowTimeout("write_reg1_0x02");
        return false;
      }
      if (res.outcome != CommandOutcome::kOk) {
        callbacks.OnWorkflowFailed(res.error);
        return false;
      }
    }

    callbacks.OnStepProgress({"write_reg0_0x03", step_offset + 2U, step_total});
    for (std::uint8_t board_bit : boards) {
      if (!EncodeReg0UniformCommand(board_bit, cfg.chips_per_adm, cfg.reg0_default, cmd)) {
        callbacks.OnWorkflowFailed("failed to encode Reg0 (0x03) command (check chips_per_adm/512B rule)");
        return false;
      }
      const auto res = ExecuteSyncCommand(cmd, 0x03U, board_bit, false, cancelled);
      if (res.outcome == CommandOutcome::kTimeout) {
        callbacks.OnWorkflowTimeout("write_reg0_0x03");
        return false;
      }
      if (res.outcome != CommandOutcome::kOk) {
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
      const auto res = ExecuteSyncCommand(cmd, 0x05U, board_bit, false, cancelled);
      if (res.outcome == CommandOutcome::kTimeout) {
        callbacks.OnWorkflowTimeout("write_threshold_count_0x05");
        return false;
      }
      if (res.outcome != CommandOutcome::kOk) {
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
      const auto res = ExecuteSyncCommand(cmd, 0x06U, board_bit, false, cancelled);
      if (res.outcome == CommandOutcome::kTimeout) {
        callbacks.OnWorkflowTimeout("set_acquisition_mode_0x06");
        return false;
      }
      if (res.outcome != CommandOutcome::kOk) {
        callbacks.OnWorkflowFailed(res.error);
        return false;
      }
    }
    return true;
  }

  void RunInitialize(const std::atomic<bool>& cancelled, IWorkflowCallbacks& callbacks) {
    const Fx3BoardConfig cfg = CopyConfig();
    callbacks.OnStepProgress({"open_usb_transport", 1U, 3U});
    std::string err;
    if (!OpenUsbDevice(err)) {
      callbacks.OnWorkflowFailed(err);
      return;
    }

    callbacks.OnStepProgress({"flush_stale_bulk_in", 2U, 3U});
    // Hardware-verified on shentie-device-3 (2026-12-04): Check (0x01) succeeds even when ADMs
    // remain silently armed from a prior SIGKILLed low-rate/0-Hz cosmic run (0 stale bytes during
    // a 50 ms flush), causing the subsequent WriteReg1 (0x02) during configure to return FA 02 00 FE.
    // Therefore always flush EP 0x81, issue broadcast Stop (FA FF 07 00), drain any residual tail,
    // and wait post_stop_settle_ms before Check (0x01) to guarantee a true quiescent standby state.
    (void)FlushStaleBulkInSync(cfg.drain_quiet_window_ms, cancelled);
    if (!cancelled.load(std::memory_order_acquire) &&
        !transport_lost_.load(std::memory_order_acquire)) {
      std::vector<std::byte> stop_cmd;
      if (EncodeStopCommand(stop_cmd, kFx3StopBroadcastAdmSelect)) {
        std::string stop_err;
        bool stop_lost = false;
        if (!SendRawBulkOut(stop_cmd, 0x07U, cfg.status_timeout_ms, stop_err, stop_lost)) {
          Disconnect();
          callbacks.OnWorkflowFailed(stop_err);
          return;
        }
        const TimePoint stop_sent_at = Clock::now();
        (void)FlushStaleBulkInSync(cfg.drain_quiet_window_ms, cancelled);
        WaitForPostStopSettle(stop_sent_at, cfg.post_stop_settle_ms, cancelled);
      }
    }
    if (transport_lost_.load(std::memory_order_acquire)) {
      Disconnect();
      callbacks.OnWorkflowFailed("FX3 USB transport lost during bulk IN flush");
      return;
    }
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
    const auto res = ExecuteSyncCommand(cmd, 0x01U, kFx3CheckAdmSelect, false, cancelled);
    if (res.outcome == CommandOutcome::kTimeout) {
      Disconnect();
      callbacks.OnWorkflowTimeout("check_online_boards_0x01");
      return;
    }
    if (res.outcome != CommandOutcome::kOk) {
      Disconnect();
      callbacks.OnWorkflowFailed(res.error);
      return;
    }

    const std::uint8_t online = res.status.value;
    const std::uint8_t active = ResolveActiveBoardsMask(online, cfg.adm_select_override);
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
    const Fx3BoardConfig cfg = CopyConfig();
    if (!connected_.load(std::memory_order_acquire)) {
      callbacks.OnWorkflowFailed("FX3 USB transport is not connected");
      return;
    }
    const std::uint8_t active_mask =
        ResolveActiveBoardsMask(online_boards_mask_.load(std::memory_order_acquire),
                                cfg.adm_select_override);
    active_boards_mask_.store(active_mask, std::memory_order_release);
    const auto boards = ExtractBoardBits(active_mask);
    if (boards.empty()) {
      callbacks.OnWorkflowFailed("no online ADM boards available to configure");
      return;
    }

    if (!RunWriteReg1AndReg0(cfg, boards, 0U, 6U, cancelled, callbacks)) {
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
      for (std::size_t chip = 0; chip < cfg.chips_per_adm; ++chip) {
        const std::size_t flat_chip = adm_index * cfg.chips_per_adm + chip;
        const auto abs_ths = SelectChipThresholds(cfg, flat_chip);
        if (!EncodeThresholdDataCommand(board_bit, static_cast<std::uint8_t>(chip),
                                        abs_ths, cfg.threshold_convention, cmd)) {
          callbacks.OnWorkflowFailed(
              "failed to encode Th_data (0x04) command (check threshold_convention / range)");
          return;
        }
        const auto res = ExecuteSyncCommand(cmd, 0x04U, board_bit, false, cancelled);
        if (res.outcome == CommandOutcome::kTimeout) {
          callbacks.OnWorkflowTimeout("load_thresholds_0x04");
          return;
        }
        if (res.outcome != CommandOutcome::kOk) {
          callbacks.OnWorkflowFailed(res.error);
          return;
        }
      }
    }

    if (!RunWriteThNumAndMode(cfg, boards, 3U, 6U, cancelled, callbacks)) {
      return;
    }

    callbacks.OnStepProgress({"set_trigger_layers_0x81", 6U, 6U});
    if (!EncodeTriggerLayersCommand(cfg.trigger_layers, cmd)) {
      callbacks.OnWorkflowFailed("failed to encode TriggerLayers (0x81) command");
      return;
    }
    const auto trig_res =
        ExecuteSyncCommand(cmd, 0x81U, kFx3TriggerLayersAdmSelect, false, cancelled);
    if (trig_res.outcome == CommandOutcome::kTimeout) {
      callbacks.OnWorkflowTimeout("set_trigger_layers_0x81");
      return;
    }
    if (trig_res.outcome != CommandOutcome::kOk) {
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

    // Arm async bulk IN transfer ring BEFORE sending Start so zero initial frames are lost.
    std::string ring_err;
    if (!StartAsyncRing(ring_err)) {
      callbacks.OnWorkflowFailed(ring_err);
      return;
    }

    const auto res = ExecuteAsyncWaitCommand(cmd, 0x07U, active_mask, false, cancelled);
    if (res.outcome == CommandOutcome::kTimeout) {
      StopAsyncRing();
      callbacks.OnWorkflowTimeout("arm_acquisition_0x07_start");
      return;
    }
    if (res.outcome != CommandOutcome::kOk) {
      StopAsyncRing();
      callbacks.OnWorkflowFailed(res.error);
      return;
    }

    callbacks.OnWorkflowSucceeded();
  }

  void RunStartFresh(const std::atomic<bool>& cancelled, IWorkflowCallbacks& callbacks) {
    if (!connected_.load(std::memory_order_acquire)) {
      callbacks.OnWorkflowFailed("FX3 USB transport is not connected");
      return;
    }
    RunArmAcquisition(1U, 1U, cancelled, callbacks);
  }

  void RunStartRearmVolatile(const std::atomic<bool>& cancelled,
                             IWorkflowCallbacks& callbacks) {
    const Fx3BoardConfig cfg = CopyConfig();
    if (!connected_.load(std::memory_order_acquire)) {
      callbacks.OnWorkflowFailed("FX3 USB transport is not connected");
      return;
    }
    const std::uint8_t active_mask =
        ResolveActiveBoardsMask(online_boards_mask_.load(std::memory_order_acquire),
                                cfg.adm_select_override);
    active_boards_mask_.store(active_mask, std::memory_order_release);
    const auto boards = ExtractBoardBits(active_mask);
    if (boards.empty()) {
      callbacks.OnWorkflowFailed("no online ADM boards available for volatile re-arm");
      return;
    }

    if (!RunWriteReg1AndReg0(cfg, boards, 0U, 5U, cancelled, callbacks)) {
      return;
    }
    if (!RunWriteThNumAndMode(cfg, boards, 2U, 5U, cancelled, callbacks)) {
      return;
    }
    RunArmAcquisition(5U, 5U, cancelled, callbacks);
  }

  void RunStop(const std::atomic<bool>& cancelled, IWorkflowCallbacks& callbacks) {
    const Fx3BoardConfig cfg = CopyConfig();
    if (!connected_.load(std::memory_order_acquire)) {
      StopAsyncRing();
      callbacks.OnWorkflowFailed("FX3 USB transport is not connected");
      return;
    }

    callbacks.OnStepProgress({"broadcast_stop_0x07_stop", 1U, 2U});
    if (cancelled.load(std::memory_order_acquire)) {
      StopAsyncRing();
      callbacks.OnWorkflowFailed("stop workflow cancelled");
      return;
    }

    std::vector<std::byte> cmd;
    if (!EncodeStopCommand(cmd, kFx3StopBroadcastAdmSelect)) {
      StopAsyncRing();
      callbacks.OnWorkflowFailed("failed to encode broadcast Stop (0x07) command");
      return;
    }

    // Hardware-verified FX3 Gen1 behavior (shentie-device-3 & legacy/usb_app2/main.py:704-707):
    // broadcast Stop (FA FF 07 00) resets the front-end immediately and emits NO 4-byte status
    // ACK frame (finishing any in-flight USBFrame cleanly before going silent). Send via bulk OUT
    // and drain bulk IN until quiet rather than waiting on a non-existent 0x07 Stop ACK.
    std::string send_err;
    bool send_lost = false;
    const bool sent_ok =
        SendRawBulkOut(cmd, 0x07U, cfg.status_timeout_ms, send_err, send_lost);
    const TimePoint stop_sent_at = Clock::now();

    callbacks.OnStepProgress({"drain_bulk_in_until_quiet", 2U, 2U});
    const bool was_streaming = ring_active_.load(std::memory_order_acquire);
    if (was_streaming) {
      if (sent_ok && !cancelled.load(std::memory_order_acquire)) {
        WaitForDrainQuietWindow(cfg.drain_quiet_window_ms, cancelled);
      }
      StopAsyncRing();
    }
    if (!send_lost && !transport_lost_.load(std::memory_order_acquire)) {
      (void)FlushStaleBulkInSync(cfg.drain_quiet_window_ms, cancelled);
    }

    if (!sent_ok) {
      callbacks.OnWorkflowFailed(send_err);
      return;
    }
    // Wait for ADM/FPGA global reset triggered by Stop to settle so immediate volatile re-arm
    // (stop -> start) or Check (0x01) does not race the FPGA reset window (~0.5-1.0 s).
    WaitForPostStopSettle(stop_sent_at, cfg.post_stop_settle_ms, cancelled);
    if (cancelled.load(std::memory_order_acquire)) {
      callbacks.OnWorkflowFailed("stop workflow cancelled");
      return;
    }
    if (transport_lost_.load(std::memory_order_acquire)) {
      callbacks.OnWorkflowFailed("USB transport lost during stop drain");
      return;
    }
    callbacks.OnWorkflowSucceeded();
  }

  void RunRecover(const std::atomic<bool>& cancelled, IWorkflowCallbacks& callbacks) {
    const Fx3BoardConfig cfg = CopyConfig();
    if (!connected_.load(std::memory_order_acquire)) {
      StopAsyncRing();
      callbacks.OnWorkflowFailed("FX3 USB transport is not connected for recovery");
      return;
    }

    callbacks.OnStepProgress({"broadcast_stop_0x07_stop", 1U, 3U});
    if (cancelled.load(std::memory_order_acquire)) {
      StopAsyncRing();
      callbacks.OnWorkflowFailed("recover workflow cancelled");
      return;
    }

    std::vector<std::byte> stop_cmd;
    if (!EncodeStopCommand(stop_cmd, kFx3StopBroadcastAdmSelect)) {
      StopAsyncRing();
      callbacks.OnWorkflowFailed("failed to encode broadcast Stop (0x07) for recovery");
      return;
    }

    // Hardware-verified FX3 Gen1 behavior: Stop (FA FF 07 00) emits no 4-byte status ACK;
    // send broadcast Stop, drain bulk IN until quiet, wait post_stop_settle_ms for FPGA reset
    // completion, then verify link via Check (0x01).
    std::string send_err;
    bool send_lost = false;
    const bool sent_ok =
        SendRawBulkOut(stop_cmd, 0x07U, cfg.status_timeout_ms, send_err, send_lost);
    const TimePoint stop_sent_at = Clock::now();

    callbacks.OnStepProgress({"drain_bulk_in_until_quiet", 2U, 3U});
    if (ring_active_.load(std::memory_order_acquire)) {
      if (sent_ok && !cancelled.load(std::memory_order_acquire)) {
        WaitForDrainQuietWindow(cfg.drain_quiet_window_ms, cancelled);
      }
      StopAsyncRing();
    }
    if (!send_lost && !transport_lost_.load(std::memory_order_acquire)) {
      (void)FlushStaleBulkInSync(cfg.drain_quiet_window_ms, cancelled);
    }

    if (!sent_ok) {
      callbacks.OnWorkflowFailed(send_err);
      return;
    }
    WaitForPostStopSettle(stop_sent_at, cfg.post_stop_settle_ms, cancelled);
    if (cancelled.load(std::memory_order_acquire)) {
      callbacks.OnWorkflowFailed("recover workflow cancelled");
      return;
    }
    if (transport_lost_.load(std::memory_order_acquire)) {
      callbacks.OnWorkflowFailed("USB transport lost during recovery drain");
      return;
    }

    callbacks.OnStepProgress({"check_online_boards_0x01", 3U, 3U});
    std::vector<std::byte> check_cmd;
    if (!EncodeCheckCommand(check_cmd)) {
      callbacks.OnWorkflowFailed("failed to encode Check (0x01) for recovery");
      return;
    }
    const auto check_res =
        ExecuteSyncCommand(check_cmd, 0x01U, kFx3CheckAdmSelect, false, cancelled);
    if (check_res.outcome == CommandOutcome::kTimeout) {
      callbacks.OnWorkflowTimeout("check_online_boards_0x01");
      return;
    }
    if (check_res.outcome != CommandOutcome::kOk) {
      callbacks.OnWorkflowFailed(check_res.error);
      return;
    }

    const std::uint8_t online = check_res.status.value;
    const std::uint8_t active = ResolveActiveBoardsMask(online, cfg.adm_select_override);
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
      impl_.status_cv_.notify_all();
    }

   private:
    WorkflowKind kind_;
    Impl& impl_;
    std::atomic<bool> cancelled_{false};
  };

  mutable std::mutex config_mutex_;
  Fx3BoardConfig config_;
  SlabStore& slab_store_;

  std::mutex device_mutex_;
  libusb_context* ctx_{nullptr};
  libusb_device_handle* handle_{nullptr};
  int claimed_interface_{0};
  bool interface_claimed_{false};

  std::atomic<bool> connected_{false};
  std::atomic<bool> transport_lost_{false};
  std::atomic<bool> transport_lost_notified_{false};
  std::atomic<std::uint8_t> online_boards_mask_{0};
  std::atomic<std::uint8_t> active_boards_mask_{0};

  // Async bulk IN ring state (transfers owned exclusively by event_thread_ while active).
  std::atomic<bool> ring_active_{false};
  std::atomic<bool> ring_running_{false};
  std::atomic<bool> cancel_requested_{false};
  std::atomic<std::size_t> in_flight_transfers_{0};
  std::atomic<std::uint64_t> last_chunk_mono_ns_{0};
  std::atomic<std::uint64_t> next_slab_seq_{0};
  std::size_t active_transfer_bytes_{0};
  RawSlabCallback active_raw_slab_cb_{};
  StatusFrameCallback active_status_cb_{};
  FastStatusScanner async_scanner_{};
  std::vector<TransferSlot> transfer_slots_{};
  std::thread event_thread_{};

  // Status waiter for async Start/Stop commands.
  std::atomic<bool> status_wait_active_{false};
  std::mutex status_mutex_;
  std::condition_variable status_cv_;
  std::deque<StatusFrame> status_queue_;

  // Telemetry counters.
  std::atomic<std::uint64_t> commands_sent_{0};
  std::atomic<std::uint64_t> decode_error_retries_{0};
  std::atomic<std::uint64_t> status_timeouts_{0};
  std::atomic<std::uint64_t> status_frames_received_{0};
  std::atomic<std::uint64_t> slabs_emitted_{0};
  std::atomic<std::uint64_t> bytes_received_{0};
  std::atomic<std::uint64_t> slab_acquire_drops_{0};
};

Fx3BoardAdapter::Fx3BoardAdapter(Fx3BoardConfig config, SlabStore& slab_store)
    : impl_(std::make_unique<Impl>(std::move(config), slab_store)) {}

Fx3BoardAdapter::~Fx3BoardAdapter() = default;

std::string_view Fx3BoardAdapter::target_id() const noexcept {
  return "fx3/gen1";
}

BoardCapabilities Fx3BoardAdapter::capabilities() const noexcept {
  return Fx3Gen1Capabilities();
}

std::unique_ptr<IStreamDemuxer> Fx3BoardAdapter::CreateDemuxer() {
  return std::make_unique<Fx3StreamDemuxer>();
}

std::unique_ptr<IBoardWorkflow> Fx3BoardAdapter::CreateWorkflow(WorkflowKind kind) {
  return std::make_unique<Impl::Workflow>(kind, *impl_);
}

void Fx3BoardAdapter::UpdateConfig(const Fx3BoardConfig& config) {
  impl_->UpdateConfig(config);
}

Fx3BoardConfig Fx3BoardAdapter::config() const {
  return impl_->CopyConfig();
}

void Fx3BoardAdapter::Disconnect() noexcept {
  impl_->Disconnect();
}

bool Fx3BoardAdapter::is_connected() const noexcept {
  return impl_->connected_.load(std::memory_order_acquire);
}

bool Fx3BoardAdapter::is_streaming() const noexcept {
  return impl_->ring_active_.load(std::memory_order_acquire);
}

std::uint8_t Fx3BoardAdapter::online_boards_mask() const noexcept {
  return impl_->online_boards_mask_.load(std::memory_order_acquire);
}

std::uint8_t Fx3BoardAdapter::active_boards_mask() const noexcept {
  return impl_->active_boards_mask_.load(std::memory_order_acquire);
}

Fx3AdapterStats Fx3BoardAdapter::stats() const noexcept {
  return impl_->SnapshotStats();
}

}  // namespace muon::daq
