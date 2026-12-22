#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace muon::monitoring {

// Simple monotonic condition-variable wake signal for background harvester polling.
class MonotonicEventSignal {
 public:
  MonotonicEventSignal() = default;
  MonotonicEventSignal(const MonotonicEventSignal&) = delete;
  MonotonicEventSignal& operator=(const MonotonicEventSignal&) = delete;

  void Notify() noexcept {
    {
      std::lock_guard<std::mutex> lock(mu_);
      notified_.store(true, std::memory_order_release);
    }
    cv_.notify_one();
  }

  template <typename Pred>
  bool WaitFor(std::chrono::milliseconds timeout, Pred&& extra_stop) {
    std::unique_lock<std::mutex> lock(mu_);
    const bool woken = cv_.wait_until(
        lock, std::chrono::system_clock::now() + timeout, [&]() {
          return notified_.exchange(false, std::memory_order_acq_rel) || extra_stop();
        });
    return woken;
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::atomic<bool> notified_{false};
};

}  // namespace muon::monitoring
