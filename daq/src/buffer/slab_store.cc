#include "muon/daq/buffer/slab_store.hh"

#include <algorithm>
#include <cstdlib>
#include <new>

namespace muon::daq {

namespace {

constexpr std::size_t kPageAlignBytes = 4096U;

std::size_t NextPowerOfTwo(std::size_t n) noexcept {
  if (n < 4U) {
    return 4U;
  }
  --n;
  n |= n >> 1U;
  n |= n >> 2U;
  n |= n >> 4U;
  n |= n >> 8U;
  n |= n >> 16U;
  if constexpr (sizeof(std::size_t) >= 8U) {
    n |= n >> 32U;
  }
  return n + 1U;
}

std::size_t AlignUp(std::size_t n, std::size_t align) noexcept {
  return (n + align - 1U) & ~(align - 1U);
}

}  // namespace

std::byte* SlabLease::mutable_data() const noexcept {
  return owner_ != nullptr ? owner_->SlotData(slot_index_) : nullptr;
}

const std::byte* SlabLease::data() const noexcept {
  return owner_ != nullptr ? owner_->SlotData(slot_index_) : nullptr;
}

std::size_t SlabLease::capacity() const noexcept {
  return owner_ != nullptr ? owner_->slot_bytes() : 0U;
}

SlabSlotMeta& SlabLease::meta() const noexcept {
  return owner_->SlotMeta(slot_index_);
}

ByteSpan SlabLease::valid_span() const noexcept {
  if (owner_ == nullptr) {
    return {};
  }
  return ByteSpan{owner_->SlotData(slot_index_), owner_->SlotMeta(slot_index_).valid_bytes};
}

SlabLease SlabLease::Share() const noexcept {
  if (owner_ == nullptr) {
    return {};
  }
  owner_->AddRef(slot_index_);
  return SlabLease(owner_, slot_index_);
}

SlabLease::ExternalReleaseToken* SlabLease::DetachForExternalCallback() noexcept {
  if (owner_ == nullptr) {
    return nullptr;
  }
  auto* token = owner_->SlotToken(slot_index_);
  owner_ = nullptr;
  slot_index_ = 0;
  return token;
}

void SlabLease::Reset() noexcept {
  if (owner_ != nullptr) {
    SlabStore* owner = owner_;
    const std::uint32_t idx = slot_index_;
    owner_ = nullptr;
    slot_index_ = 0;
    owner->ReleaseSlot(idx);
  }
}

SlabStore::SlabStore(SlabStoreConfig config)
    : slot_count_(NextPowerOfTwo(config.slot_count)),
      ring_mask_(slot_count_ - 1U),
      slot_bytes_(AlignUp(std::max<std::size_t>(config.slot_bytes, kPageAlignBytes), kPageAlignBytes)),
      soft_watermark_slots_(std::max<std::size_t>(
          1U, (slot_count_ * std::min<std::uint32_t>(config.soft_watermark_pct, 100U)) / 100U)),
      hard_watermark_slots_(std::max<std::size_t>(
          soft_watermark_slots_,
          (slot_count_ * std::min<std::uint32_t>(config.hard_watermark_pct, 100U)) / 100U)),
      metas_(slot_count_),
      external_tokens_(slot_count_),
      free_ring_(slot_count_) {
  const std::size_t total_bytes = slot_count_ * slot_bytes_;
  void* raw = nullptr;
  if (::posix_memalign(&raw, kPageAlignBytes, total_bytes) != 0 || raw == nullptr) {
    throw std::bad_alloc();
  }
  arena_ = static_cast<std::byte*>(raw);

  for (std::size_t i = 0; i < slot_count_; ++i) {
    metas_[i].refcnt.store(0, std::memory_order_relaxed);
    metas_[i].slot_index = static_cast<std::uint16_t>(i);
    external_tokens_[i].owner = this;
    external_tokens_[i].slot_index = static_cast<std::uint32_t>(i);
    free_ring_[i].slot_index = static_cast<std::uint32_t>(i);
    free_ring_[i].sequence.store(i + 1U, std::memory_order_relaxed);
  }
  free_head_.store(0, std::memory_order_relaxed);
  free_tail_.store(slot_count_, std::memory_order_release);
}

SlabStore::~SlabStore() {
  std::free(arena_);
  arena_ = nullptr;
}

bool SlabStore::TryPopFree(std::uint32_t& slot_index) noexcept {
  FreeRingCell* cell = nullptr;
  std::size_t pos = free_head_.load(std::memory_order_relaxed);
  for (;;) {
    cell = &free_ring_[pos & ring_mask_];
    const std::size_t seq = cell->sequence.load(std::memory_order_acquire);
    const auto diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos + 1U);
    if (diff == 0) {
      if (free_head_.compare_exchange_weak(
              pos, pos + 1U, std::memory_order_relaxed, std::memory_order_relaxed)) {
        break;
      }
    } else if (diff < 0) {
      return false;
    } else {
      pos = free_head_.load(std::memory_order_relaxed);
    }
  }
  slot_index = cell->slot_index;
  cell->sequence.store(pos + ring_mask_ + 1U, std::memory_order_release);
  return true;
}

void SlabStore::PushFree(std::uint32_t slot_index) noexcept {
  FreeRingCell* cell = nullptr;
  std::size_t pos = free_tail_.load(std::memory_order_relaxed);
  for (;;) {
    cell = &free_ring_[pos & ring_mask_];
    const std::size_t seq = cell->sequence.load(std::memory_order_acquire);
    const auto diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos);
    if (diff == 0) {
      if (free_tail_.compare_exchange_weak(
              pos, pos + 1U, std::memory_order_relaxed, std::memory_order_relaxed)) {
        break;
      }
    } else {
      pos = free_tail_.load(std::memory_order_relaxed);
    }
  }
  cell->slot_index = slot_index;
  cell->sequence.store(pos + 1U, std::memory_order_release);
}

SlabLease SlabStore::TryAcquire() noexcept {
  std::uint32_t idx = 0;
  if (!TryPopFree(idx)) {
    acquire_failures_.fetch_add(1U, std::memory_order_relaxed);
    return {};
  }
  auto& meta = metas_[idx];
  meta.valid_bytes = 0;
  meta.sequence_no = 0;
  meta.host_mono_ns = 0;
  meta.first_frame_index = 0;
  meta.frame_count = 0;
  meta.flags = 0;
  meta.refcnt.store(1U, std::memory_order_release);

  const std::size_t active = active_slots_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
  std::size_t peak = peak_active_slots_.load(std::memory_order_relaxed);
  while (active > peak &&
         !peak_active_slots_.compare_exchange_weak(
             peak, active, std::memory_order_relaxed, std::memory_order_relaxed)) {
  }
  total_acquires_.fetch_add(1U, std::memory_order_relaxed);
  return SlabLease(this, idx);
}

void SlabStore::AddRef(std::uint32_t slot_index) noexcept {
  metas_[slot_index].refcnt.fetch_add(1U, std::memory_order_relaxed);
}

void SlabStore::ReleaseSlot(std::uint32_t slot_index) noexcept {
  const std::uint32_t prev = metas_[slot_index].refcnt.fetch_sub(1U, std::memory_order_acq_rel);
  if (prev == 1U) {
    active_slots_.fetch_sub(1U, std::memory_order_acq_rel);
    total_releases_.fetch_add(1U, std::memory_order_relaxed);
    PushFree(slot_index);
  }
}

void SlabStore::ExternalFreeCallback(void* /*data*/, void* hint) noexcept {
  if (hint == nullptr) {
    return;
  }
  const auto* token = static_cast<const SlabLease::ExternalReleaseToken*>(hint);
  if (token->owner != nullptr) {
    token->owner->ReleaseSlot(token->slot_index);
  }
}

SlabStoreStats SlabStore::stats() const noexcept {
  SlabStoreStats s{};
  s.slot_count = slot_count_;
  s.slot_bytes = slot_bytes_;
  s.active_slots = active_slots_.load(std::memory_order_acquire);
  s.peak_active_slots = peak_active_slots_.load(std::memory_order_relaxed);
  s.total_acquires = total_acquires_.load(std::memory_order_relaxed);
  s.total_releases = total_releases_.load(std::memory_order_relaxed);
  s.acquire_failures = acquire_failures_.load(std::memory_order_relaxed);
  s.soft_watermark_reached = (s.active_slots >= soft_watermark_slots_);
  s.hard_watermark_reached = (s.active_slots >= hard_watermark_slots_);
  return s;
}

}  // namespace muon::daq
