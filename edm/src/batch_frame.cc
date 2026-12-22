#include "muon/edm/batch_frame.hh"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace muon::edm {

struct BatchFrame::DepotControl {
  std::mutex mu;
  std::condition_variable cv;
  BatchSchema schema{};
  const ColumnSchemaRegistry* registry{nullptr};
  std::vector<std::unique_ptr<BatchFrame>> storage;
  std::deque<BatchFrame*> free_list;
  FrameDepot::RecycleCallback on_recycle;
  std::size_t capacity{0};
  std::size_t overflow_allocated{0};
  std::atomic<std::uint64_t> acquired{0};
  std::atomic<std::uint64_t> recycled{0};
  bool shutting_down{false};
};

BatchFrame::BatchFrame(const BatchSchema& schema, const ColumnSchemaRegistry& registry)
    : slots_(schema.size()),
      written_(std::make_unique<std::atomic<std::uint8_t>[]>(schema.size())),
      staged_(std::make_unique<std::atomic<std::uint8_t>[]>(schema.size())),
      written_size_(schema.size()) {
  for (std::size_t i = 0; i < written_size_; ++i) {
    written_[i].store(0U, std::memory_order_relaxed);
    staged_[i].store(0U, std::memory_order_relaxed);
  }
  for (const auto& spec : schema.specs()) {
    auto col = registry.CreateColumn(spec.type_name);
    if (!col) {
      throw std::runtime_error("BatchFrame: unknown column type '" + spec.type_name +
                               "' for slot '" + spec.tag + "'");
    }
    slots_[spec.slot] = std::move(col);
  }
}

void BatchFrame::ResetForReuse() noexcept {
  header_frozen_.store(false, std::memory_order_relaxed);
  batch_id_ = 0U;
  seq_no_ = 0U;
  event_key_ = 0U;
  timestamp_ns_ = 0U;
  source_stream_id_ = 0U;
  run_id_.clear();
  conditions_slice_opaque_.reset();
  exposure_epoch_idx_ = 0U;
  for (std::size_t i = 0; i < written_size_; ++i) {
    written_[i].store(0U, std::memory_order_relaxed);
    staged_[i].store(0U, std::memory_order_relaxed);
  }
  for (auto& col : slots_) {
    if (col) {
      col->ClearKeepCapacity();
    }
  }
}

FrameLease::FrameLease(BatchFrame* ptr,
                       std::shared_ptr<BatchFrame::DepotControl> ctrl) noexcept
    : ptr_(ptr), ctrl_(std::move(ctrl)) {
  if (ptr_ != nullptr) {
    ptr_->refcount_.fetch_add(1U, std::memory_order_relaxed);
  }
}

FrameLease::~FrameLease() {
  reset();
}

FrameLease::FrameLease(const FrameLease& other) noexcept
    : ptr_(other.ptr_), ctrl_(other.ctrl_) {
  if (ptr_ != nullptr) {
    ptr_->refcount_.fetch_add(1U, std::memory_order_relaxed);
  }
}

FrameLease& FrameLease::operator=(const FrameLease& other) noexcept {
  if (this == &other || ptr_ == other.ptr_) {
    return *this;
  }
  BatchFrame* next_ptr = other.ptr_;
  std::shared_ptr<BatchFrame::DepotControl> next_ctrl = other.ctrl_;
  if (next_ptr != nullptr) {
    next_ptr->refcount_.fetch_add(1U, std::memory_order_relaxed);
  }
  reset();
  ptr_ = next_ptr;
  ctrl_ = std::move(next_ctrl);
  return *this;
}

FrameLease::FrameLease(FrameLease&& other) noexcept
    : ptr_(other.ptr_), ctrl_(std::move(other.ctrl_)) {
  other.ptr_ = nullptr;
}

FrameLease& FrameLease::operator=(FrameLease&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  BatchFrame* next_ptr = other.ptr_;
  std::shared_ptr<BatchFrame::DepotControl> next_ctrl = std::move(other.ctrl_);
  other.ptr_ = nullptr;
  reset();
  ptr_ = next_ptr;
  ctrl_ = std::move(next_ctrl);
  return *this;
}

void FrameLease::reset() noexcept {
  BatchFrame* frame = ptr_;
  std::shared_ptr<BatchFrame::DepotControl> ctrl = std::move(ctrl_);
  ptr_ = nullptr;
  if (frame == nullptr) {
    return;
  }
  if (frame->refcount_.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
    if (!ctrl) {
      ctrl = frame->depot_ctrl_.lock();
    }
    if (!ctrl) {
      return;
    }
    frame->ResetForReuse();
    FrameDepot::RecycleCallback cb;
    {
      std::lock_guard<std::mutex> lock(ctrl->mu);
      if (!ctrl->shutting_down) {
        ctrl->free_list.push_back(frame);
        ctrl->recycled.fetch_add(1U, std::memory_order_relaxed);
        cb = ctrl->on_recycle;
      }
    }
    ctrl->cv.notify_one();
    if (cb) {
      cb();
    }
  }
}

FrameDepot::FrameDepot(std::size_t capacity,
                       const BatchSchema& schema,
                       DepotKind kind,
                       const ColumnSchemaRegistry& registry)
    : kind_(kind), ctrl_(std::make_shared<BatchFrame::DepotControl>()) {
  RegisterBuiltinEdmColumns();
  ctrl_->schema = schema;
  ctrl_->registry = &registry;
  ctrl_->capacity = (capacity == 0U) ? 1U : capacity;
  ctrl_->storage.reserve(ctrl_->capacity);
  for (std::size_t i = 0; i < ctrl_->capacity; ++i) {
    auto frame = std::make_unique<BatchFrame>(schema, registry);
    frame->depot_ctrl_ = ctrl_;
    ctrl_->free_list.push_back(frame.get());
    ctrl_->storage.push_back(std::move(frame));
  }
}

FrameDepot::~FrameDepot() {
  if (ctrl_) {
    {
      std::lock_guard<std::mutex> lock(ctrl_->mu);
      ctrl_->shutting_down = true;
      ctrl_->on_recycle = nullptr;
      ctrl_->free_list.clear();
    }
    ctrl_->cv.notify_all();
  }
}

FrameLease FrameDepot::TryAcquire() noexcept {
  if (!ctrl_) {
    return {};
  }
  std::lock_guard<std::mutex> lock(ctrl_->mu);
  if (ctrl_->shutting_down || ctrl_->free_list.empty()) {
    return {};
  }
  BatchFrame* frame = ctrl_->free_list.front();
  ctrl_->free_list.pop_front();
  ctrl_->acquired.fetch_add(1U, std::memory_order_relaxed);
  return FrameLease(frame, ctrl_);
}

FrameLease FrameDepot::AcquireBlocking(const std::atomic<bool>* stop_flag) noexcept {
  if (!ctrl_) {
    return {};
  }
  std::unique_lock<std::mutex> lock(ctrl_->mu);
  ctrl_->cv.wait(lock, [&]() {
    return ctrl_->shutting_down || !ctrl_->free_list.empty() ||
           (stop_flag != nullptr && stop_flag->load(std::memory_order_acquire));
  });
  if (ctrl_->shutting_down || ctrl_->free_list.empty()) {
    return {};
  }
  BatchFrame* frame = ctrl_->free_list.front();
  ctrl_->free_list.pop_front();
  ctrl_->acquired.fetch_add(1U, std::memory_order_relaxed);
  return FrameLease(frame, ctrl_);
}

FrameLease FrameDepot::AcquireOrGrow() {
  if (!ctrl_) {
    return {};
  }
  {
    std::lock_guard<std::mutex> lock(ctrl_->mu);
    if (ctrl_->shutting_down) {
      return {};
    }
    if (!ctrl_->free_list.empty()) {
      BatchFrame* frame = ctrl_->free_list.front();
      ctrl_->free_list.pop_front();
      ctrl_->acquired.fetch_add(1U, std::memory_order_relaxed);
      return FrameLease(frame, ctrl_);
    }
  }
  const ColumnSchemaRegistry& reg =
      (ctrl_->registry != nullptr) ? *ctrl_->registry : ColumnSchemaRegistry::Instance();
  auto overflow_frame = std::make_unique<BatchFrame>(ctrl_->schema, reg);
  overflow_frame->depot_ctrl_ = ctrl_;
  std::lock_guard<std::mutex> lock(ctrl_->mu);
  if (ctrl_->shutting_down) {
    return {};
  }
  BatchFrame* raw = overflow_frame.get();
  ctrl_->storage.push_back(std::move(overflow_frame));
  ++ctrl_->overflow_allocated;
  ctrl_->acquired.fetch_add(1U, std::memory_order_relaxed);
  return FrameLease(raw, ctrl_);
}

void FrameDepot::SetOnRecycle(RecycleCallback cb) {
  std::lock_guard<std::mutex> lock(ctrl_->mu);
  ctrl_->on_recycle = std::move(cb);
}

void FrameDepot::NotifyWaiters() noexcept {
  if (ctrl_) {
    std::lock_guard<std::mutex> lock(ctrl_->mu);
    ctrl_->cv.notify_all();
  }
}

std::size_t FrameDepot::capacity() const noexcept {
  if (!ctrl_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lock(ctrl_->mu);
  return ctrl_->storage.size();
}

std::size_t FrameDepot::overflow_allocated() const noexcept {
  if (!ctrl_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lock(ctrl_->mu);
  return ctrl_->overflow_allocated;
}

std::size_t FrameDepot::available() const noexcept {
  if (!ctrl_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lock(ctrl_->mu);
  return ctrl_->free_list.size();
}

std::size_t FrameDepot::active_leases() const noexcept {
  if (!ctrl_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lock(ctrl_->mu);
  return ctrl_->storage.size() - ctrl_->free_list.size();
}

std::uint64_t FrameDepot::total_acquired() const noexcept {
  return ctrl_ ? ctrl_->acquired.load(std::memory_order_relaxed) : 0U;
}

std::uint64_t FrameDepot::total_recycled() const noexcept {
  return ctrl_ ? ctrl_->recycled.load(std::memory_order_relaxed) : 0U;
}

}  // namespace muon::edm
