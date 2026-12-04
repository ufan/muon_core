#include "muon/daq/buffer/monotonic_event_signal.hh"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <thread>

namespace muon::daq {

MonotonicEventSignal::MonotonicEventSignal() noexcept {
  efd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}

MonotonicEventSignal::~MonotonicEventSignal() noexcept {
  if (efd_ >= 0) {
    ::close(efd_);
    efd_ = -1;
  }
}

void MonotonicEventSignal::Notify() noexcept {
  std::atomic_thread_fence(std::memory_order_seq_cst);
  std::uint8_t expected = kWaiting;
  if (state_.load(std::memory_order_relaxed) != kWaiting) {
    return;
  }
  if (state_.compare_exchange_strong(
          expected, kNotified, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    WriteEventFd();
  }
}

void MonotonicEventSignal::WriteEventFd() noexcept {
  if (efd_ < 0) {
    return;
  }
  const std::uint64_t one = 1ULL;
  for (;;) {
    const ssize_t rc = ::write(efd_, &one, sizeof(one));
    if (rc == static_cast<ssize_t>(sizeof(one))) {
      syscall_notify_count_.fetch_add(1U, std::memory_order_relaxed);
      return;
    }
    if (rc < 0 && errno == EINTR) {
      continue;
    }
    // EAGAIN means the 64-bit eventfd counter is already saturated (wakeup is pending).
    return;
  }
}

void MonotonicEventSignal::DrainEventFd() noexcept {
  if (efd_ < 0) {
    return;
  }
  std::uint64_t val = 0;
  for (;;) {
    const ssize_t rc = ::read(efd_, &val, sizeof(val));
    if (rc < 0 && errno == EINTR) {
      continue;
    }
    // Either drained cleanly or EAGAIN (already empty).
    return;
  }
}

bool MonotonicEventSignal::PollEventFd(int timeout_ms) noexcept {
  if (efd_ < 0) {
    std::this_thread::sleep_for(
        std::chrono::milliseconds(timeout_ms > 0 ? (timeout_ms < 5 ? timeout_ms : 5) : 1));
    return false;
  }
  struct pollfd pfd {};
  pfd.fd = efd_;
  pfd.events = POLLIN;
  pfd.revents = 0;
  const int rc = ::poll(&pfd, 1, timeout_ms);
  if (rc > 0 && (pfd.revents & POLLIN) != 0) {
    return true;
  }
  return false;
}

}  // namespace muon::daq
