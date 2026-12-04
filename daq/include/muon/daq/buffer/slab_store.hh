#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "muon/daq/types/common.hh"

namespace muon::daq {

// Cache-line-isolated intrusive slot metadata (prevents false sharing across USB producer,
// MCAP disk writer, and libzmq background I/O thread; daq:ADR-010).
struct alignas(64) SlabSlotMeta {
  std::atomic<std::uint32_t> refcnt{0};
  std::uint32_t valid_bytes{0};
  std::uint64_t sequence_no{0};
  std::uint64_t host_mono_ns{0};
  std::uint16_t first_frame_index{0};
  std::uint16_t frame_count{0};
  std::uint16_t flags{0};
  std::uint16_t slot_index{0};
};

struct SlabStoreConfig {
  std::size_t slot_count{256};           // Rounded up to next power of 2 (min 4).
  std::size_t slot_bytes{64U * 1024U};   // Aligned to 4 KiB page boundary.
  std::uint32_t soft_watermark_pct{75};  // Shed live tap above this utilization.
  std::uint32_t hard_watermark_pct{95};  // Critical storage/backpressure alarm.
};

struct SlabStoreStats {
  std::size_t slot_count{0};
  std::size_t slot_bytes{0};
  std::size_t active_slots{0};
  std::size_t peak_active_slots{0};
  std::uint64_t total_acquires{0};
  std::uint64_t total_releases{0};
  std::uint64_t acquire_failures{0};
  bool soft_watermark_reached{false};
  bool hard_watermark_reached{false};
};

class SlabStore;

// Move-only intrusive-refcounted lease onto a pre-allocated SlabStore slot.
// Supports zero-copy fan-out via Share() and thread-agnostic release via DetachForExternalCallback().
class SlabLease {
 public:
  SlabLease() noexcept = default;
  SlabLease(SlabStore* owner, std::uint32_t slot_index) noexcept
      : owner_(owner), slot_index_(slot_index) {}

  SlabLease(const SlabLease&) = delete;
  SlabLease& operator=(const SlabLease&) = delete;

  SlabLease(SlabLease&& other) noexcept
      : owner_(other.owner_), slot_index_(other.slot_index_) {
    other.owner_ = nullptr;
    other.slot_index_ = 0;
  }

  SlabLease& operator=(SlabLease&& other) noexcept {
    if (this != &other) {
      Reset();
      owner_ = other.owner_;
      slot_index_ = other.slot_index_;
      other.owner_ = nullptr;
      other.slot_index_ = 0;
    }
    return *this;
  }

  ~SlabLease() { Reset(); }

  [[nodiscard]] bool valid() const noexcept { return owner_ != nullptr; }
  explicit operator bool() const noexcept { return valid(); }

  [[nodiscard]] std::uint32_t slot_index() const noexcept { return slot_index_; }
  [[nodiscard]] std::byte* mutable_data() const noexcept;
  [[nodiscard]] const std::byte* data() const noexcept;
  [[nodiscard]] std::size_t capacity() const noexcept;
  [[nodiscard]] SlabSlotMeta& meta() const noexcept;
  [[nodiscard]] ByteSpan valid_span() const noexcept;

  // Atomically increments intrusive refcnt and returns an additional owning lease.
  [[nodiscard]] SlabLease Share() const noexcept;

  // Transfers one reference ownership into an opaque token for C callbacks (e.g. zmq_msg_init_data).
  // Caller MUST ensure SlabStore::ExternalFreeCallback(data, token) is eventually invoked once.
  struct ExternalReleaseToken {
    SlabStore* owner{nullptr};
    std::uint32_t slot_index{0};
  };
  [[nodiscard]] ExternalReleaseToken* DetachForExternalCallback() noexcept;

  void Reset() noexcept;

 private:
  SlabStore* owner_{nullptr};
  std::uint32_t slot_index_{0};
};

// Fixed pre-allocated intrusive-refcount SlabStore (P1 Buffer Store baseline, daq:ADR-010).
// - Zero heap allocation on the hot path (4 KiB-aligned contiguous arena).
// - Lock-free bounded MPMC Vyukov index free-list safe from arbitrary unregistered threads
//   (including libzmq background I/O threads invoking ExternalFreeCallback).
class SlabStore {
 public:
  explicit SlabStore(SlabStoreConfig config = {});
  ~SlabStore();

  SlabStore(const SlabStore&) = delete;
  SlabStore& operator=(const SlabStore&) = delete;

  [[nodiscard]] SlabLease TryAcquire() noexcept;

  // Matches zmq_free_fn signature: void(void* data, void* hint).
  static void ExternalFreeCallback(void* data, void* hint) noexcept;

  [[nodiscard]] std::size_t slot_count() const noexcept { return slot_count_; }
  [[nodiscard]] std::size_t slot_bytes() const noexcept { return slot_bytes_; }
  [[nodiscard]] std::size_t active_slots() const noexcept {
    return active_slots_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool is_soft_watermark_reached() const noexcept {
    return active_slots() >= soft_watermark_slots_;
  }
  [[nodiscard]] bool is_hard_watermark_reached() const noexcept {
    return active_slots() >= hard_watermark_slots_;
  }
  [[nodiscard]] SlabStoreStats stats() const noexcept;

 private:
  friend class SlabLease;

  struct alignas(64) FreeRingCell {
    std::atomic<std::size_t> sequence{0};
    std::uint32_t slot_index{0};
  };

  bool TryPopFree(std::uint32_t& slot_index) noexcept;
  void PushFree(std::uint32_t slot_index) noexcept;
  void AddRef(std::uint32_t slot_index) noexcept;
  void ReleaseSlot(std::uint32_t slot_index) noexcept;

  [[nodiscard]] std::byte* SlotData(std::uint32_t slot_index) const noexcept {
    return arena_ + static_cast<std::size_t>(slot_index) * slot_bytes_;
  }
  [[nodiscard]] SlabSlotMeta& SlotMeta(std::uint32_t slot_index) noexcept {
    return metas_[slot_index];
  }
  [[nodiscard]] SlabLease::ExternalReleaseToken* SlotToken(std::uint32_t slot_index) noexcept {
    return &external_tokens_[slot_index];
  }

  std::size_t slot_count_{0};
  std::size_t ring_mask_{0};
  std::size_t slot_bytes_{0};
  std::size_t soft_watermark_slots_{0};
  std::size_t hard_watermark_slots_{0};

  std::byte* arena_{nullptr};
  std::vector<SlabSlotMeta> metas_;
  std::vector<SlabLease::ExternalReleaseToken> external_tokens_;
  std::vector<FreeRingCell> free_ring_;

  alignas(64) std::atomic<std::size_t> free_head_{0};
  alignas(64) std::atomic<std::size_t> free_tail_{0};

  alignas(64) std::atomic<std::size_t> active_slots_{0};
  std::atomic<std::size_t> peak_active_slots_{0};
  std::atomic<std::uint64_t> total_acquires_{0};
  std::atomic<std::uint64_t> total_releases_{0};
  std::atomic<std::uint64_t> acquire_failures_{0};
};

}  // namespace muon::daq
