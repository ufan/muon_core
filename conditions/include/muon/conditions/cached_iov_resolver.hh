#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "muon/conditions/conditions_store.hh"

namespace muon::conditions {

// Minimum timestamp treated as a real UTC epoch nanosecond timestamp (2000-01-01T00:00:00Z).
// Offline `.dat` files or early hardware frames without wall-clock UTC anchors carry `ts == 0`
// or small relative 125 MHz board tick nanoseconds (< 1e15 ns) and fall back to the latest
// causal open-ended IOV when no `[0, ts]` IOV matches directly.
inline constexpr std::int64_t kMinUtcEpochNs = 946684800000000000LL;
inline constexpr std::int64_t kOpenEndedIovEndNs = std::numeric_limits<std::int64_t>::max();
inline constexpr std::int64_t kLatestCausalQueryNs = std::numeric_limits<std::int64_t>::max() / 2;

template <typename Payload>
class CachedIovResolver {
 public:
  using ParseFn =
      std::function<bool(const BlobRecord&, const IovRecord&, Payload&, std::string&)>;

  CachedIovResolver() = default;

  CachedIovResolver(std::shared_ptr<IConditionsStore> store,
                    std::string subsystem,
                    std::string tag,
                    ParseFn parser,
                    IovResolutionMode mode = IovResolutionMode::kReconciledHighestRevision,
                    bool allow_non_utc_latest_fallback = true,
                    std::int64_t negative_cache_ttl_ns = 1000000000LL)
      : store_(std::move(store)),
        subsystem_(std::move(subsystem)),
        tag_(std::move(tag)),
        parser_(std::move(parser)),
        mode_(mode),
        allow_non_utc_latest_fallback_(allow_non_utc_latest_fallback),
        negative_cache_ttl_ns_(negative_cache_ttl_ns) {}

  void Configure(std::shared_ptr<IConditionsStore> store,
                 std::string subsystem,
                 std::string tag,
                 ParseFn parser,
                 IovResolutionMode mode = IovResolutionMode::kReconciledHighestRevision,
                 bool allow_non_utc_latest_fallback = true,
                 std::int64_t negative_cache_ttl_ns = 1000000000LL) {
    std::unique_lock<std::shared_mutex> lock(mu_);
    store_ = std::move(store);
    subsystem_ = std::move(subsystem);
    tag_ = std::move(tag);
    parser_ = std::move(parser);
    mode_ = mode;
    allow_non_utc_latest_fallback_ = allow_non_utc_latest_fallback;
    negative_cache_ttl_ns_ = negative_cache_ttl_ns;
    has_cached_window_ = false;
    cached_from_ns_ = 0;
    cached_to_ns_ = 0;
    has_wall_expiry_ = false;
    cached_payload_.reset();
    cached_iov_.reset();
    blob_cache_.clear();
    store_queries_.store(0U, std::memory_order_relaxed);
    blob_parses_.store(0U, std::memory_order_relaxed);
  }

  [[nodiscard]] bool enabled() const noexcept {
    std::shared_lock<std::shared_mutex> lock(mu_);
    return store_ != nullptr && store_->IsOpen() && static_cast<bool>(parser_);
  }

  void Reset() noexcept {
    std::unique_lock<std::shared_mutex> lock(mu_);
    store_.reset();
    subsystem_.clear();
    tag_.clear();
    parser_ = {};
    mode_ = IovResolutionMode::kReconciledHighestRevision;
    allow_non_utc_latest_fallback_ = true;
    negative_cache_ttl_ns_ = 1000000000LL;
    has_cached_window_ = false;
    cached_from_ns_ = 0;
    cached_to_ns_ = 0;
    has_wall_expiry_ = false;
    cached_payload_.reset();
    cached_iov_.reset();
    blob_cache_.clear();
    store_queries_.store(0U, std::memory_order_relaxed);
    blob_parses_.store(0U, std::memory_order_relaxed);
  }

  void SetLiveRefreshTtl(std::chrono::nanoseconds ttl) noexcept {
    std::unique_lock<std::shared_mutex> lock(mu_);
    live_refresh_ttl_ = ttl;
  }

  void SetStore(std::shared_ptr<IConditionsStore> store) noexcept {
    std::unique_lock<std::shared_mutex> lock(mu_);
    store_ = std::move(store);
    has_cached_window_ = false;
    has_wall_expiry_ = false;
    cached_payload_.reset();
    cached_iov_.reset();
  }

  void Invalidate() noexcept {
    std::unique_lock<std::shared_mutex> lock(mu_);
    has_cached_window_ = false;
    has_wall_expiry_ = false;
    cached_payload_.reset();
    cached_iov_.reset();
  }

  [[nodiscard]] std::uint64_t store_queries() const noexcept {
    return store_queries_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] std::uint64_t blob_parses() const noexcept {
    return blob_parses_.load(std::memory_order_relaxed);
  }

  // Resolves the active payload at `ts_utc_ns`.
  // Returns true on success (including when no matching IOV exists, in which case `payload_out`
  // is nullptr), or false on SQLite / blob / schema parse errors.
  [[nodiscard]] bool Resolve(std::int64_t ts_utc_ns,
                             std::shared_ptr<const Payload>& payload_out,
                             std::string& error_out,
                             IovRecord* iov_out = nullptr) const {
    payload_out.reset();
    const std::int64_t query_ts = (ts_utc_ns < 0) ? 0 : ts_utc_ns;

    {
      std::shared_lock<std::shared_mutex> rlock(mu_);
      if (!store_ || !store_->IsOpen() || !parser_) {
        return true;
      }
      const bool wall_valid =
          !has_wall_expiry_ || live_refresh_ttl_.count() <= 0 ||
          std::chrono::steady_clock::now() < cache_expires_mono_;
      if (has_cached_window_ && wall_valid && query_ts >= cached_from_ns_ &&
          query_ts < cached_to_ns_) {
        payload_out = cached_payload_;
        if (iov_out != nullptr && cached_iov_.has_value()) {
          *iov_out = *cached_iov_;
        }
        return true;
      }
    }

    std::unique_lock<std::shared_mutex> wlock(mu_);
    if (!store_ || !store_->IsOpen() || !parser_) {
      return true;
    }
    const bool wall_valid_w =
        !has_wall_expiry_ || live_refresh_ttl_.count() <= 0 ||
        std::chrono::steady_clock::now() < cache_expires_mono_;
    if (has_cached_window_ && wall_valid_w && query_ts >= cached_from_ns_ &&
        query_ts < cached_to_ns_) {
      payload_out = cached_payload_;
      if (iov_out != nullptr && cached_iov_.has_value()) {
        *iov_out = *cached_iov_;
      }
      return true;
    }

    std::optional<IovRecord> before;
    std::optional<IovRecord> after;
    store_queries_.fetch_add(1U, std::memory_order_relaxed);
    if (!store_->ResolveBracketedIovsAt(subsystem_, tag_, query_ts, before, after, error_out,
                                        mode_)) {
      return false;
    }

    bool used_non_utc_fallback = false;
    if (!before.has_value() && allow_non_utc_latest_fallback_ && query_ts < kMinUtcEpochNs) {
      std::optional<IovRecord> latest;
      if (!store_->ResolveIovAt(subsystem_, tag_, kLatestCausalQueryNs, latest, error_out,
                                mode_)) {
        return false;
      }
      if (latest.has_value()) {
        before = std::move(latest);
        used_non_utc_fallback = true;
      }
    }

    if (!before.has_value()) {
      // Cache negative miss up to the next known IOV start (or bounded negative TTL).
      cached_from_ns_ = query_ts;
      std::int64_t next_bound =
          (query_ts < kMinUtcEpochNs && allow_non_utc_latest_fallback_)
              ? kMinUtcEpochNs
              : ((negative_cache_ttl_ns_ > 0 &&
                  query_ts <= kOpenEndedIovEndNs - negative_cache_ttl_ns_)
                     ? (query_ts + negative_cache_ttl_ns_)
                     : kOpenEndedIovEndNs);
      if (after.has_value() && after->valid_from_ns > query_ts) {
        next_bound = std::min(next_bound, after->valid_from_ns);
      }
      cached_to_ns_ = std::max(query_ts + 1, next_bound);
      cached_payload_.reset();
      cached_iov_.reset();
      has_cached_window_ = true;
      has_wall_expiry_ = (live_refresh_ttl_.count() > 0);
      if (has_wall_expiry_) {
        cache_expires_mono_ = std::chrono::steady_clock::now() + live_refresh_ttl_;
      }
      return true;
    }

    std::shared_ptr<const Payload> decoded;
    const auto bit = blob_cache_.find(before->blob_sha256);
    if (bit != blob_cache_.end()) {
      decoded = bit->second;
    } else {
      BlobRecord blob;
      if (!store_->GetBlob(before->blob_sha256, blob, error_out)) {
        return false;
      }
      auto fresh = std::make_shared<Payload>();
      if (!parser_(blob, *before, *fresh, error_out)) {
        return false;
      }
      blob_parses_.fetch_add(1U, std::memory_order_relaxed);
      if (blob_cache_.size() >= 16U) {
        blob_cache_.clear();
      }
      decoded = std::move(fresh);
      blob_cache_.emplace(before->blob_sha256, decoded);
    }

    if (used_non_utc_fallback) {
      cached_from_ns_ = 0;
      cached_to_ns_ = kMinUtcEpochNs;
      has_wall_expiry_ = (live_refresh_ttl_.count() > 0);
    } else {
      cached_from_ns_ = before->valid_from_ns;
      std::int64_t upper = before->valid_to_ns.value_or(kOpenEndedIovEndNs);
      // In reconciled/online modes a newer IOV with valid_from_ns > query_ts supersedes open-ended
      // predecessors once event timestamps cross `after->valid_from_ns`.
      if (after.has_value() && after->valid_from_ns > query_ts && after->valid_from_ns < upper) {
        upper = after->valid_from_ns;
      }
      cached_to_ns_ = std::max(cached_from_ns_ + 1, upper);
      // Open-ended online IOVs with no known successor refresh periodically on wall-clock TTL
      // so newly published pedestals/alignments/gain IOVs take effect without restarting.
      const bool open_ended = !before->valid_to_ns.has_value() && !after.has_value();
      has_wall_expiry_ = (open_ended && live_refresh_ttl_.count() > 0);
    }
    if (has_wall_expiry_) {
      cache_expires_mono_ = std::chrono::steady_clock::now() + live_refresh_ttl_;
    }

    cached_payload_ = std::move(decoded);
    cached_iov_ = *before;
    has_cached_window_ = true;

    payload_out = cached_payload_;
    if (iov_out != nullptr) {
      *iov_out = *before;
    }
    return true;
  }

 private:
  mutable std::shared_mutex mu_;
  std::shared_ptr<IConditionsStore> store_{};
  std::string subsystem_{};
  std::string tag_{};
  ParseFn parser_{};
  IovResolutionMode mode_{IovResolutionMode::kReconciledHighestRevision};
  bool allow_non_utc_latest_fallback_{true};
  std::int64_t negative_cache_ttl_ns_{1000000000LL};
  std::chrono::nanoseconds live_refresh_ttl_{std::chrono::seconds(5)};

  mutable bool has_cached_window_{false};
  mutable bool has_wall_expiry_{false};
  mutable std::chrono::steady_clock::time_point cache_expires_mono_{};
  mutable std::int64_t cached_from_ns_{0};
  mutable std::int64_t cached_to_ns_{0};
  mutable std::shared_ptr<const Payload> cached_payload_{};
  mutable std::optional<IovRecord> cached_iov_{};
  mutable std::unordered_map<std::string, std::shared_ptr<const Payload>> blob_cache_{};
  mutable std::atomic<std::uint64_t> store_queries_{0};
  mutable std::atomic<std::uint64_t> blob_parses_{0};
};

}  // namespace muon::conditions
