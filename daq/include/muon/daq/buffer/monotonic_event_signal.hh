#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace muon::daq {

// Wait-free-on-hot-path Linux monotonic wakeup signal built on eventfd(EFD_NONBLOCK | EFD_CLOEXEC)
// + poll(timeout_ms).
//
// Designed to pair with unpatched non-blocking moodycamel::ReaderWriterQueue (daq:ADR-010):
// - Linux poll() uses kernel CLOCK_MONOTONIC timers, avoiding glibc-2.30-only sem_clockwait and
//   remaining immune to NTP/PTP backward wall-clock jumps across glibc and musl (ARM64 Buildroot
//   GCC 9.3/10.3 compatible).
// - Tracks a 3-state atomic (kAwake / kWaiting / kNotified) with C++17 seq_cst fences so
//   Notify() performs ZERO syscalls when the consumer is busy (kAwake) or already notified
//   (kNotified, coalescing bursts), while guaranteeing zero lost wakeups.
// - Safe for multiple concurrent callers to Notify() (e.g. USB RX callback + HTTP stop/drain
//   thread) with a single consumer calling WaitFor().
class MonotonicEventSignal {
 public:
  MonotonicEventSignal() noexcept;
  ~MonotonicEventSignal() noexcept;

  MonotonicEventSignal(const MonotonicEventSignal&) = delete;
  MonotonicEventSignal& operator=(const MonotonicEventSignal&) = delete;

  // Wakes a sleeping consumer. Strictly wait-free (single atomic load) when consumer is awake
  // or already notified; writes once to eventfd only on the kWaiting -> kNotified transition.
  void Notify() noexcept;

  // Waits up to `timeout` (using monotonic clock) until `has_work()` returns true or a
  // notification arrives. Returns true if `has_work()` became true, false if timed out.
  template <typename Pred>
  bool WaitFor(std::chrono::milliseconds timeout, Pred&& has_work) noexcept {
    if (has_work()) {
      return true;
    }

    const auto start = std::chrono::steady_clock::now();
    const auto deadline =
        (timeout.count() > 0) ? (start + timeout) : start;

    for (;;) {
      state_.store(kWaiting, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_seq_cst);

      if (has_work()) {
        const std::uint8_t prev = state_.exchange(kAwake, std::memory_order_acq_rel);
        if (prev == kNotified) {
          DrainEventFd();
        }
        return true;
      }

      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        const std::uint8_t prev = state_.exchange(kAwake, std::memory_order_acq_rel);
        if (prev == kNotified) {
          DrainEventFd();
        }
        return has_work();
      }

      const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      // Round sub-millisecond remainder up to 1 ms so poll() does not busy-spin on the last ms.
      const int poll_ms = (rem_ms.count() > 0) ? static_cast<int>(rem_ms.count()) : 1;

      const bool readable = PollEventFd(poll_ms);
      const std::uint8_t prev = state_.exchange(kAwake, std::memory_order_acq_rel);
      if (readable || prev == kNotified) {
        DrainEventFd();
      }

      if (has_work()) {
        return true;
      }
      if (!readable && std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
    }
  }

  [[nodiscard]] bool valid() const noexcept { return efd_ >= 0; }
  [[nodiscard]] std::uint64_t syscall_notify_count() const noexcept {
    return syscall_notify_count_.load(std::memory_order_relaxed);
  }

 private:
  static constexpr std::uint8_t kAwake = 0;
  static constexpr std::uint8_t kWaiting = 1;
  static constexpr std::uint8_t kNotified = 2;

  void WriteEventFd() noexcept;
  void DrainEventFd() noexcept;
  bool PollEventFd(int timeout_ms) noexcept;

  int efd_{-1};
  std::atomic<std::uint8_t> state_{kAwake};
  std::atomic<std::uint64_t> syscall_notify_count_{0};
};

}  // namespace muon::daq
