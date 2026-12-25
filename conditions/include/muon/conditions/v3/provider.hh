#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/conditions/v3/types.hh"

namespace muon::conditions::v3 {

enum class ConditionsRuntimeMode : std::uint8_t {
  kImmutableSnapshot = 0,
  kLiveWalWatch = 1,
};

struct ConditionsBindingConfig {
  ConditionsBindingSpec spec{};
  ConditionsRuntimeMode mode{ConditionsRuntimeMode::kImmutableSnapshot};
  std::vector<std::string> candidate_overlay_paths{};  // Tier P2
  std::vector<std::string> cli_overrides{};            // Tier P3 (<type>=<file_or_inline>)
  std::optional<std::string> db_path{};                // Tier P1a explicit --db
  std::optional<std::string> package_dir{};            // Tier P1a explicit --conditions-package
  std::optional<std::string> mcap_bundle_zstd_bytes{}; // Tier P1b embedded `.cond.db.zst`
  std::string station_id{};
  std::string run_id{};
  bool live_lock_to_online{false};
};

[[nodiscard]] bool ParseConditionsBindingToml(std::string_view toml_text,
                                              ConditionsBindingConfig& out,
                                              std::string& error_out);

[[nodiscard]] bool ParseConditionsBindingTomlFile(const std::string& file_path,
                                                  ConditionsBindingConfig& out,
                                                  std::string& error_out);

// Immutable per-bracket conditions snapshot attached to BatchFrames (zero stage I/O/locks).
class ConditionsSlice {
 public:
  ConditionsSlice() = default;
  ~ConditionsSlice() = default;

  std::int64_t slice_from_ns{0};
  std::int64_t slice_to_ns{kOpenEndedValidToNs};
  std::string slice_digest_sha256{};
  PreIovClampStatus pre_iov_clamp_status{PreIovClampStatus::kNone};
  ConditionsReceipt receipt{};

  [[nodiscard]] bool Covers(std::int64_t utc_ns) const noexcept {
    return utc_ns >= slice_from_ns && utc_ns < slice_to_ns;
  }

  [[nodiscard]] CompiledPayloadPtr GetRaw(CondSlotId slot) const noexcept {
    if (slot == kInvalidCondSlotId || slot >= slots_.size()) {
      return nullptr;
    }
    return slots_[slot];
  }

  template <typename T>
  [[nodiscard]] std::shared_ptr<const T> Get(CondSlotId slot) const noexcept {
    return std::static_pointer_cast<const T>(GetRaw(slot));
  }

  [[nodiscard]] CompiledPayloadPtr GetDerivedRaw(std::string_view derivation_id) const noexcept {
    for (const auto& entry : derivations_) {
      if (entry.first == derivation_id) {
        return entry.second;
      }
    }
    return nullptr;
  }

  template <typename D>
  [[nodiscard]] std::shared_ptr<const D> GetDerived(std::string_view derivation_id) const noexcept {
    return std::static_pointer_cast<const D>(GetDerivedRaw(derivation_id));
  }

  template <typename D>
  [[nodiscard]] std::shared_ptr<const D> GetDerived() const noexcept {
    return GetDerived<D>(D::kDerivationId);
  }

  void SetSlotPayload(CondSlotId slot, CompiledPayloadPtr payload) {
    if (slot == kInvalidCondSlotId) {
      return;
    }
    if (slot >= slots_.size()) {
      slots_.resize(static_cast<std::size_t>(slot) + 1U);
    }
    slots_[slot] = std::move(payload);
  }

  void SetDerivedPayload(std::string derivation_id, CompiledPayloadPtr payload) {
    for (auto& entry : derivations_) {
      if (entry.first == derivation_id) {
        entry.second = std::move(payload);
        return;
      }
    }
    derivations_.emplace_back(std::move(derivation_id), std::move(payload));
  }

 private:
  std::vector<CompiledPayloadPtr> slots_{};
  std::vector<std::pair<std::string, CompiledPayloadPtr>> derivations_{};
};

// Thread-safe three-tier (P3 > P2 > P1) runtime provider with 4-epoch R2 LRU, post-Compile R1
// release, and <= 4 Hz WAL PRAGMA data_version polling in `kLiveWalWatch` mode.
class ConditionsProvider {
 public:
  ConditionsProvider();
  ~ConditionsProvider();

  ConditionsProvider(const ConditionsProvider&) = delete;
  ConditionsProvider& operator=(const ConditionsProvider&) = delete;
  ConditionsProvider(ConditionsProvider&&) noexcept;
  ConditionsProvider& operator=(ConditionsProvider&&) noexcept;

  [[nodiscard]] static bool Open(const ConditionsBindingConfig& config,
                                 std::unique_ptr<ConditionsProvider>& out,
                                 std::string& error_out);

  // Opens directly against pre-constructed stores (e.g. `:memory:` Sync-3 cloud hydration).
  [[nodiscard]] static bool OpenFromStores(
      const ConditionsBindingConfig& config,
      std::shared_ptr<const IConditionsStore> base_store,
      std::shared_ptr<const IConditionsStore> overlay_store,
      std::unique_ptr<ConditionsProvider>& out,
      std::string& error_out);

  [[nodiscard]] CondSlotId ResolveSlot(std::string_view condition_type) const;

  [[nodiscard]] bool AcquireSlice(std::int64_t utc_ns,
                                  std::shared_ptr<const ConditionsSlice>& slice_out,
                                  std::string& error_out,
                                  double pre_iov_grace_s = 0.0);

  // Immediately clears the 250 ms data_version cooldown and checks for new WAL commits.
  [[nodiscard]] bool ProbeNow(std::string& error_out);

  [[nodiscard]] bool ExplainReceipt(std::int64_t utc_ns,
                                    ConditionsReceipt& receipt_out,
                                    std::string& error_out,
                                    double pre_iov_grace_s = 0.0);

  [[nodiscard]] std::uint64_t cache_hits() const noexcept;
  [[nodiscard]] std::uint64_t cache_misses() const noexcept;
  [[nodiscard]] std::size_t cached_epoch_count() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::conditions::v3
