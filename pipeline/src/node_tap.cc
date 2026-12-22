#include "muon/pipeline/node_tap.hh"

#include <cmath>
#include <utility>

namespace muon::pipeline {

LatestSlotMailbox::~LatestSlotMailbox() {
  Close();
}

void LatestSlotMailbox::PushOverwrite(muon::edm::FrameLease lease) noexcept {
  received_.fetch_add(1U, std::memory_order_relaxed);
  muon::edm::FrameLease stale;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) {
      // Dropped outside lock at scope exit -> returns cleanly to FrameDepot.
      dropped_.fetch_add(1U, std::memory_order_relaxed);
      return;
    }
    if (has_item_) {
      stale = std::move(slot_);
      dropped_.fetch_add(1U, std::memory_order_relaxed);
    }
    slot_ = std::move(lease);
    has_item_ = static_cast<bool>(slot_);
  }
  cv_.notify_one();
}

bool LatestSlotMailbox::TryPop(muon::edm::FrameLease& out) noexcept {
  std::lock_guard<std::mutex> lock(mu_);
  if (!has_item_) {
    return false;
  }
  out = std::move(slot_);
  has_item_ = false;
  delivered_.fetch_add(1U, std::memory_order_relaxed);
  return static_cast<bool>(out);
}

bool LatestSlotMailbox::WaitPop(muon::edm::FrameLease& out,
                                std::chrono::milliseconds timeout) noexcept {
  std::unique_lock<std::mutex> lock(mu_);
  // Use system_clock wait_until (pthread_cond_timedwait) rather than steady_clock wait_for
  // (pthread_cond_clockwait), which older GCC libtsan does not intercept cleanly.
  cv_.wait_until(lock, std::chrono::system_clock::now() + timeout,
                 [&]() { return has_item_ || closed_; });
  if (!has_item_) {
    return false;
  }
  out = std::move(slot_);
  has_item_ = false;
  delivered_.fetch_add(1U, std::memory_order_relaxed);
  return static_cast<bool>(out);
}

void LatestSlotMailbox::Reopen() noexcept {
  muon::edm::FrameLease leftover;
  {
    std::lock_guard<std::mutex> lock(mu_);
    leftover = std::move(slot_);
    has_item_ = false;
    closed_ = false;
  }
}

void LatestSlotMailbox::Close() noexcept {
  muon::edm::FrameLease leftover;
  {
    std::lock_guard<std::mutex> lock(mu_);
    closed_ = true;
    if (has_item_) {
      leftover = std::move(slot_);
      has_item_ = false;
      dropped_.fetch_add(1U, std::memory_order_relaxed);
    }
  }
  cv_.notify_all();
}

TapDispatcher::TapDispatcher(std::string stage_id) : stage_id_(std::move(stage_id)) {}

TapDispatcher::~TapDispatcher() {
  Disable();
}

void TapDispatcher::Enable(double max_hz, TapCallback cb) {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mu_);
  DisableLocked();
  {
    std::lock_guard<std::mutex> cfg_lock(cfg_mu_);
    max_hz_ = (max_hz > 0.0) ? max_hz : 30.0;
    callback_ = std::move(cb);
    stop_requested_.store(false, std::memory_order_relaxed);
    mailbox_.Reopen();
    enabled_.store(true, std::memory_order_release);
  }
  consumer_thread_ = std::thread(&TapDispatcher::ConsumerLoop, this);
}

void TapDispatcher::Disable() {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mu_);
  DisableLocked();
}

void TapDispatcher::DisableLocked() {
  enabled_.store(false, std::memory_order_release);
  stop_requested_.store(true, std::memory_order_release);
  mailbox_.Close();
  if (consumer_thread_.joinable()) {
    consumer_thread_.join();
  }
  std::lock_guard<std::mutex> cfg_lock(cfg_mu_);
  callback_ = {};
}

void TapDispatcher::EnqueueLightweight(muon::edm::FrameLease lease) noexcept {
  if (!enabled_.load(std::memory_order_acquire) || !lease.valid()) {
    return;
  }
  mailbox_.PushOverwrite(std::move(lease));
}

TapStatsSnapshot TapDispatcher::Stats() const noexcept {
  TapStatsSnapshot s;
  s.stage_id = stage_id_;
  s.enabled = enabled_.load(std::memory_order_acquire);
  {
    std::lock_guard<std::mutex> lock(cfg_mu_);
    s.max_hz = max_hz_;
  }
  s.received = mailbox_.received();
  s.delivered = mailbox_.delivered();
  s.dropped = mailbox_.dropped();
  return s;
}

void TapDispatcher::ConsumerLoop() {
  using Clock = std::chrono::steady_clock;
  double hz = 30.0;
  TapCallback cb;
  {
    std::lock_guard<std::mutex> lock(cfg_mu_);
    hz = max_hz_;
    cb = callback_;
  }
  const auto min_interval = (hz > 0.0)
                                ? std::chrono::microseconds(static_cast<std::int64_t>(
                                      std::llround(1000000.0 / hz)))
                                : std::chrono::microseconds(0);

  auto last_emit = Clock::time_point::min();
  while (!stop_requested_.load(std::memory_order_acquire)) {
    muon::edm::FrameLease lease;
    if (!mailbox_.WaitPop(lease, std::chrono::milliseconds(10))) {
      continue;
    }
    const auto now = Clock::now();
    if (min_interval.count() > 0 && last_emit != Clock::time_point::min()) {
      const auto next_allowed = last_emit + min_interval;
      if (now < next_allowed) {
        const auto deadline = next_allowed;
        while (!stop_requested_.load(std::memory_order_acquire) && Clock::now() < deadline) {
          const auto rem =
              std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
          std::this_thread::sleep_for(rem.count() > 5 ? std::chrono::milliseconds(5)
                                                      : std::chrono::milliseconds(1));
        }
        if (stop_requested_.load(std::memory_order_acquire)) {
          break;
        }
      }
    }
    last_emit = Clock::now();
    if (cb && lease.valid()) {
      cb(stage_id_, lease);
    }
    lease.reset();  // Return to FrameDepot immediately after tap callback returns.
  }
}

}  // namespace muon::pipeline
