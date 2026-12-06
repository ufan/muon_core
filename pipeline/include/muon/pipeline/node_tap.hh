#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "muon/edm/batch_frame.hh"

namespace muon::pipeline {

using TapCallback =
    std::function<void(std::string_view stage_id, const muon::edm::FrameLease& lease)>;

struct TapStatsSnapshot {
  std::string stage_id{};
  bool enabled{false};
  double max_hz{0.0};
  std::uint64_t received{0};
  std::uint64_t delivered{0};
  std::uint64_t dropped{0};
};

// Bounded single-slot latest-wins mailbox holding an atomic FrameLease.
// Old unconsumed leases are dropped immediately (decrementing refcount -> back to FrameDepot)
// so a slow 30 Hz UI/tap consumer never stalls upstream processing or leaks depot capacity.
class LatestSlotMailbox {
 public:
  LatestSlotMailbox() = default;
  ~LatestSlotMailbox();

  LatestSlotMailbox(const LatestSlotMailbox&) = delete;
  LatestSlotMailbox& operator=(const LatestSlotMailbox&) = delete;

  void PushOverwrite(muon::edm::FrameLease lease) noexcept;
  [[nodiscard]] bool TryPop(muon::edm::FrameLease& out) noexcept;
  [[nodiscard]] bool WaitPop(muon::edm::FrameLease& out,
                             std::chrono::milliseconds timeout) noexcept;
  void Reopen() noexcept;
  void Close() noexcept;

  [[nodiscard]] std::uint64_t received() const noexcept {
    return received_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t dropped() const noexcept {
    return dropped_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t delivered() const noexcept {
    return delivered_.load(std::memory_order_relaxed);
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  muon::edm::FrameLease slot_{};
  bool has_item_{false};
  bool closed_{false};
  std::atomic<std::uint64_t> received_{0};
  std::atomic<std::uint64_t> dropped_{0};
  std::atomic<std::uint64_t> delivered_{0};
};

// Per-stage tap dispatcher attached to each stage output (`std::atomic<TapDispatcher*>` = nullptr
// when dormant for 0 steady-state overhead). Fed by a `tbb::flow::broadcast_node ->
// tbb::flow::function_node(..., tbb::flow::lightweight) -> LatestSlotMailbox`.
class TapDispatcher {
 public:
  explicit TapDispatcher(std::string stage_id);
  ~TapDispatcher();

  TapDispatcher(const TapDispatcher&) = delete;
  TapDispatcher& operator=(const TapDispatcher&) = delete;

  void Enable(double max_hz, TapCallback cb);
  void Disable();

  [[nodiscard]] bool enabled() const noexcept {
    return enabled_.load(std::memory_order_acquire);
  }

  // Enqueues into the bounded LatestSlotMailbox (called inside lightweight TBB node).
  void EnqueueLightweight(muon::edm::FrameLease lease) noexcept;

  [[nodiscard]] TapStatsSnapshot Stats() const noexcept;

 private:
  void DisableLocked();
  void ConsumerLoop();

  std::string stage_id_;
  LatestSlotMailbox mailbox_;

  // Lock ordering: always acquire lifecycle_mu_ before cfg_mu_. ConsumerLoop only touches cfg_mu_.
  std::mutex lifecycle_mu_;
  mutable std::mutex cfg_mu_;
  TapCallback callback_{};
  double max_hz_{30.0};
  std::atomic<bool> enabled_{false};
  std::atomic<bool> stop_requested_{false};
  std::thread consumer_thread_{};
};

}  // namespace muon::pipeline
