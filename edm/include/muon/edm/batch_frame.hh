#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "muon/edm/column_schema.hh"
#include "muon/edm/flat_table.hh"

namespace muon::edm {

class FrameDepot;
class FrameLease;

// Pre-allocated batch container holding startup-fixed ColumnSlots (core:ADR-001).
// Writers mutate ONLY their assigned SlotId via MutableColumn<T>; downstream readers
// and taps read immutable ConstColumn<T> race-free.
class BatchFrame {
 public:
  explicit BatchFrame(const BatchSchema& schema,
                      const ColumnSchemaRegistry& registry = ColumnSchemaRegistry::Instance());

  [[nodiscard]] std::uint64_t batch_id() const noexcept { return batch_id_; }
  void set_batch_id(std::uint64_t id) {
    if (header_frozen()) {
      throw std::logic_error("BatchFrame::set_batch_id header is immutable once emitted");
    }
    batch_id_ = id;
  }

  [[nodiscard]] std::uint64_t seq_no() const noexcept { return seq_no_; }
  void set_seq_no(std::uint64_t seq) {
    if (header_frozen()) {
      throw std::logic_error("BatchFrame::set_seq_no header is immutable once emitted");
    }
    seq_no_ = seq;
  }

  [[nodiscard]] std::uint64_t event_key() const noexcept { return event_key_; }
  void set_event_key(std::uint64_t key) {
    if (header_frozen()) {
      throw std::logic_error("BatchFrame::set_event_key header is immutable once emitted");
    }
    event_key_ = key;
  }

  [[nodiscard]] std::uint64_t timestamp_ns() const noexcept { return timestamp_ns_; }
  void set_timestamp_ns(std::uint64_t ts) {
    if (header_frozen()) {
      throw std::logic_error("BatchFrame::set_timestamp_ns header is immutable once emitted");
    }
    timestamp_ns_ = ts;
  }

  [[nodiscard]] std::uint32_t source_stream_id() const noexcept { return source_stream_id_; }
  void set_source_stream_id(std::uint32_t id) {
    if (header_frozen()) {
      throw std::logic_error("BatchFrame::set_source_stream_id header is immutable once emitted");
    }
    source_stream_id_ = id;
  }

  [[nodiscard]] const std::string& run_id() const noexcept { return run_id_; }
  void set_run_id(std::string run_id) {
    if (header_frozen()) {
      throw std::logic_error("BatchFrame::set_run_id header is immutable once emitted");
    }
    run_id_ = std::move(run_id);
  }

  [[nodiscard]] const std::shared_ptr<const void>& conditions_slice_opaque() const noexcept {
    return conditions_slice_opaque_;
  }
  void SetConditionsSliceOpaque(std::shared_ptr<const void> slice) noexcept {
    conditions_slice_opaque_ = std::move(slice);
  }

  [[nodiscard]] std::uint32_t exposure_epoch_idx() const noexcept {
    return exposure_epoch_idx_;
  }
  void set_exposure_epoch_idx(std::uint32_t idx) noexcept { exposure_epoch_idx_ = idx; }

  void FreezeHeader() noexcept { header_frozen_.store(true, std::memory_order_release); }
  [[nodiscard]] bool header_frozen() const noexcept {
    return header_frozen_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::size_t slot_count() const noexcept { return slots_.size(); }

  [[nodiscard]] bool HasSlot(SlotId id) const noexcept {
    return id < slots_.size() && slots_[id] != nullptr;
  }

  [[nodiscard]] bool SlotWritten(SlotId id) const noexcept {
    return id < written_size_ && written_[id].load(std::memory_order_acquire) != 0U;
  }

  [[nodiscard]] bool SlotStaged(SlotId id) const noexcept {
    return id < written_size_ && staged_[id].load(std::memory_order_acquire) != 0U;
  }

  void CommitSlotWritten(SlotId id) noexcept {
    if (id < written_size_) {
      staged_[id].store(0U, std::memory_order_relaxed);
      written_[id].store(1U, std::memory_order_release);
    }
  }

  void MarkSlotWritten(SlotId id) noexcept { CommitSlotWritten(id); }

  [[nodiscard]] ITableColumn* RawMutableSlot(SlotId id) noexcept {
    if (id < slots_.size() && slots_[id] != nullptr) {
      if (id < written_size_) {
        staged_[id].store(1U, std::memory_order_release);
      }
      return slots_[id].get();
    }
    return nullptr;
  }

  [[nodiscard]] const ITableColumn* RawConstSlot(SlotId id) const noexcept {
    return (id < slots_.size()) ? slots_[id].get() : nullptr;
  }

  template <typename T>
  [[nodiscard]] FlatTable<T>& MutableColumn(SlotId id) {
    if (id >= slots_.size() || slots_[id] == nullptr) {
      throw std::out_of_range("BatchFrame::MutableColumn invalid slot id");
    }
    auto* typed = dynamic_cast<FlatTable<T>*>(slots_[id].get());
    if (typed == nullptr) {
      throw std::runtime_error("BatchFrame::MutableColumn type mismatch on slot");
    }
    if (id < written_size_) {
      staged_[id].store(1U, std::memory_order_release);
    }
    return *typed;
  }

  template <typename T>
  [[nodiscard]] const FlatTable<T>& ConstColumn(SlotId id) const {
    if (id >= slots_.size() || slots_[id] == nullptr) {
      throw std::out_of_range("BatchFrame::ConstColumn invalid slot id");
    }
    const auto* typed = dynamic_cast<const FlatTable<T>*>(slots_[id].get());
    if (typed == nullptr) {
      throw std::runtime_error("BatchFrame::ConstColumn type mismatch on slot");
    }
    return *typed;
  }

  // Resets metadata and clears all column buffers while keeping allocated capacity.
  void ResetForReuse() noexcept;

 private:
  friend class FrameLease;
  friend class FrameDepot;

  struct DepotControl;

  std::vector<std::unique_ptr<ITableColumn>> slots_{};
  std::unique_ptr<std::atomic<std::uint8_t>[]> written_{};
  std::unique_ptr<std::atomic<std::uint8_t>[]> staged_{};
  std::size_t written_size_{0};

  std::uint64_t batch_id_{0};
  std::uint64_t seq_no_{0};
  std::uint64_t event_key_{0};
  std::uint64_t timestamp_ns_{0};
  std::uint32_t source_stream_id_{0};
  std::string run_id_{};
  std::atomic<bool> header_frozen_{false};

  std::atomic<std::uint32_t> refcount_{0};
  std::weak_ptr<DepotControl> depot_ctrl_{};
  std::shared_ptr<const void> conditions_slice_opaque_{};
  std::uint32_t exposure_epoch_idx_{0};
};

// Atomic intrusive refcounted handle keeping both BatchFrame* and its owning DepotControl alive.
// Copying increments the atomic refcount; last drop recycles back into its FrameDepot
// with zero heap free and optionally pulses tbb::flow::limiter_node::decrementer().
// Holding shared_ptr<DepotControl> guarantees FrameLease safely outlives FrameDepot destruction.
class FrameLease {
 public:
  FrameLease() noexcept = default;
  ~FrameLease();

  FrameLease(const FrameLease& other) noexcept;
  FrameLease& operator=(const FrameLease& other) noexcept;
  FrameLease(FrameLease&& other) noexcept;
  FrameLease& operator=(FrameLease&& other) noexcept;

  [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }
  [[nodiscard]] bool valid() const noexcept { return ptr_ != nullptr; }
  [[nodiscard]] BatchFrame* get() noexcept { return ptr_; }
  [[nodiscard]] const BatchFrame* get() const noexcept { return ptr_; }
  [[nodiscard]] BatchFrame& operator*() noexcept { return *ptr_; }
  [[nodiscard]] const BatchFrame& operator*() const noexcept { return *ptr_; }
  [[nodiscard]] BatchFrame* operator->() noexcept { return ptr_; }
  [[nodiscard]] const BatchFrame* operator->() const noexcept { return ptr_; }

  [[nodiscard]] std::uint64_t batch_id() const noexcept {
    return ptr_ ? ptr_->batch_id() : 0U;
  }
  [[nodiscard]] std::uint64_t seq_no() const noexcept {
    return ptr_ ? ptr_->seq_no() : 0U;
  }
  [[nodiscard]] std::uint64_t event_key() const noexcept {
    return ptr_ ? ptr_->event_key() : 0U;
  }
  [[nodiscard]] std::uint32_t ref_count() const noexcept {
    return ptr_ ? ptr_->refcount_.load(std::memory_order_acquire) : 0U;
  }

  void reset() noexcept;

 private:
  friend class FrameDepot;
  FrameLease(BatchFrame* ptr, std::shared_ptr<BatchFrame::DepotControl> ctrl) noexcept;

  BatchFrame* ptr_{nullptr};
  std::shared_ptr<BatchFrame::DepotControl> ctrl_{};
};

enum class DepotKind : std::uint8_t {
  kReadout = 0,
  kEvent = 1,
};

// Bounded recycling pool vending atomic intrusive FrameLeases.
class FrameDepot {
 public:
  using RecycleCallback = std::function<void()>;

  FrameDepot(std::size_t capacity,
             const BatchSchema& schema,
             DepotKind kind = DepotKind::kReadout,
             const ColumnSchemaRegistry& registry = ColumnSchemaRegistry::Instance());
  ~FrameDepot();

  FrameDepot(const FrameDepot&) = delete;
  FrameDepot& operator=(const FrameDepot&) = delete;

  [[nodiscard]] FrameLease TryAcquire() noexcept;
  [[nodiscard]] FrameLease AcquireBlocking(const std::atomic<bool>* stop_flag = nullptr) noexcept;
  // Non-blocking acquisition for mid-graph EventDepots: returns a pooled frame when available,
  // or dynamically grows the pool rather than blocking an active oneTBB worker thread.
  [[nodiscard]] FrameLease AcquireOrGrow();

  void SetOnRecycle(RecycleCallback cb);
  void NotifyWaiters() noexcept;

  [[nodiscard]] std::size_t capacity() const noexcept;
  [[nodiscard]] std::size_t overflow_allocated() const noexcept;
  [[nodiscard]] std::size_t available() const noexcept;
  [[nodiscard]] std::size_t active_leases() const noexcept;
  [[nodiscard]] std::uint64_t total_acquired() const noexcept;
  [[nodiscard]] std::uint64_t total_recycled() const noexcept;
  [[nodiscard]] DepotKind kind() const noexcept { return kind_; }

 private:
  friend class BatchFrame;
  friend class FrameLease;

  DepotKind kind_{DepotKind::kReadout};
  std::shared_ptr<BatchFrame::DepotControl> ctrl_;
};

using ReadoutDepot = FrameDepot;
using EventDepot = FrameDepot;

}  // namespace muon::edm
