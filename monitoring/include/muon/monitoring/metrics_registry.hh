#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "muon/pipeline/node_metrics.hh"

namespace muon::monitoring {

// Portable cache-line alignment across x86_64 and ARM64 Cortex-A55 (GCC 9.3/10.3 C++17).
inline constexpr std::size_t kCacheLineBytes = 64U;

inline constexpr std::size_t kMaxLayers = 8U;
inline constexpr std::size_t kAxesPerLayer = 2U;  // 0 = 'X', 1 = 'Y'
inline constexpr std::size_t kMaxAdms = 8U;
inline constexpr std::size_t kMaxChipsPerAdm = 8U;

// Four uniform telemetry scopes (core:ADR-003).
enum class Scope : std::uint8_t {
  kDaq = 0,
  kEvent = 1,
  kLayer = 2,
  kChip = 3,
};

[[nodiscard]] inline const char* ToString(Scope scope) noexcept {
  switch (scope) {
    case Scope::kDaq:
      return "daq";
    case Scope::kEvent:
      return "event";
    case Scope::kLayer:
      return "layer";
    case Scope::kChip:
      return "chip";
  }
  return "daq";
}

// Lock-free monotonic counter (zero-allocation hot path, relaxed atomics).
class AtomicCounter {
 public:
  AtomicCounter() noexcept = default;
  explicit AtomicCounter(std::uint64_t initial) noexcept : value_(initial) {}

  void Add(std::uint64_t delta) noexcept {
    value_.fetch_add(delta, std::memory_order_relaxed);
  }
  void Inc() noexcept { Add(1U); }
  [[nodiscard]] std::uint64_t Load() const noexcept {
    return value_.load(std::memory_order_relaxed);
  }
  void Reset(std::uint64_t v = 0U) noexcept {
    value_.store(v, std::memory_order_relaxed);
  }

 private:
  std::atomic<std::uint64_t> value_{0U};
};

// Lock-free double gauge backed by IEEE-754 bit-cast uint64_t atomics so x86_64 and ARM64
// GCC 9/10 toolchains stay strictly lock-free without libatomic dependencies.
class AtomicGauge {
 public:
  AtomicGauge() noexcept : bits_(DoubleToBits(0.0)) {}
  explicit AtomicGauge(double initial) noexcept : bits_(DoubleToBits(initial)) {}

  void Set(double value) noexcept {
    bits_.store(DoubleToBits(value), std::memory_order_relaxed);
  }

  void Add(double delta) noexcept {
    std::uint64_t cur = bits_.load(std::memory_order_relaxed);
    for (;;) {
      const double next_val = BitsToDouble(cur) + delta;
      const std::uint64_t next_bits = DoubleToBits(next_val);
      if (bits_.compare_exchange_weak(cur, next_bits, std::memory_order_relaxed)) {
        return;
      }
    }
  }

  [[nodiscard]] double Load() const noexcept {
    return BitsToDouble(bits_.load(std::memory_order_relaxed));
  }

  void Reset(double v = 0.0) noexcept { Set(v); }

 private:
  static std::uint64_t DoubleToBits(double v) noexcept {
    std::uint64_t bits = 0U;
    static_assert(sizeof(double) == sizeof(std::uint64_t));
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
  }

  static double BitsToDouble(std::uint64_t bits) noexcept {
    double v = 0.0;
    static_assert(sizeof(double) == sizeof(std::uint64_t));
    std::memcpy(&v, &bits, sizeof(v));
    return v;
  }

  std::atomic<std::uint64_t> bits_{0U};
};

struct StatSnapshot {
  std::uint64_t count{0};
  double mean{0.0};
  double stddev{0.0};
  double min_val{0.0};
  double max_val{0.0};
};

// Lock-free, zero-allocation shifted streaming statistical accumulator (mean/std/min/max).
// Uses the first observed sample as a shift origin to prevent catastrophic cancellation on
// large-offset, small-spread telemetry signals (e.g. ADAS1128 TEMP/VT words).
class AtomicStatAccum {
 public:
  AtomicStatAccum() noexcept = default;

  void Add(double value) noexcept {
    if (!std::isfinite(value)) {
      return;
    }

    if (origin_state_.load(std::memory_order_acquire) != 2U) {
      std::uint8_t expected = 0U;
      if (origin_state_.compare_exchange_strong(expected, 1U, std::memory_order_acq_rel)) {
        origin_bits_.store(DoubleToBits(value), std::memory_order_relaxed);
        min_bits_.store(DoubleToBits(value), std::memory_order_relaxed);
        max_bits_.store(DoubleToBits(value), std::memory_order_relaxed);
        origin_state_.store(2U, std::memory_order_release);
      } else {
        while (origin_state_.load(std::memory_order_acquire) != 2U) {
          // One-time initialization spin only on simultaneous first sample.
        }
      }
    }

    const double origin = BitsToDouble(origin_bits_.load(std::memory_order_relaxed));
    const double dx = value - origin;
    AtomicAddDouble(sum_dx_bits_, dx);
    AtomicAddDouble(sum_dx2_bits_, dx * dx);
    AtomicMinDouble(min_bits_, value);
    AtomicMaxDouble(max_bits_, value);
    count_.fetch_add(1U, std::memory_order_release);
  }

  [[nodiscard]] StatSnapshot Snapshot() const noexcept {
    StatSnapshot out{};
    const std::uint64_t n = count_.load(std::memory_order_acquire);
    if (n == 0U || origin_state_.load(std::memory_order_acquire) != 2U) {
      return out;
    }
    const double origin = BitsToDouble(origin_bits_.load(std::memory_order_relaxed));
    const double sum_dx = BitsToDouble(sum_dx_bits_.load(std::memory_order_relaxed));
    const double sum_dx2 = BitsToDouble(sum_dx2_bits_.load(std::memory_order_relaxed));
    const double dn = static_cast<double>(n);

    out.count = n;
    out.mean = origin + (sum_dx / dn);
    if (n > 1U) {
      const double var = (sum_dx2 - (sum_dx * sum_dx) / dn) / static_cast<double>(n - 1U);
      out.stddev = (var > 0.0) ? std::sqrt(var) : 0.0;
    } else {
      out.stddev = 0.0;
    }
    out.min_val = BitsToDouble(min_bits_.load(std::memory_order_relaxed));
    out.max_val = BitsToDouble(max_bits_.load(std::memory_order_relaxed));
    return out;
  }

  void Reset() noexcept {
    count_.store(0U, std::memory_order_relaxed);
    sum_dx_bits_.store(DoubleToBits(0.0), std::memory_order_relaxed);
    sum_dx2_bits_.store(DoubleToBits(0.0), std::memory_order_relaxed);
    min_bits_.store(DoubleToBits(0.0), std::memory_order_relaxed);
    max_bits_.store(DoubleToBits(0.0), std::memory_order_relaxed);
    origin_bits_.store(DoubleToBits(0.0), std::memory_order_relaxed);
    origin_state_.store(0U, std::memory_order_release);
  }

 private:
  static std::uint64_t DoubleToBits(double v) noexcept {
    std::uint64_t bits = 0U;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
  }

  static double BitsToDouble(std::uint64_t bits) noexcept {
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
  }

  static void AtomicAddDouble(std::atomic<std::uint64_t>& target, double delta) noexcept {
    std::uint64_t cur = target.load(std::memory_order_relaxed);
    for (;;) {
      const std::uint64_t next = DoubleToBits(BitsToDouble(cur) + delta);
      if (target.compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
        return;
      }
    }
  }

  static void AtomicMinDouble(std::atomic<std::uint64_t>& target, double value) noexcept {
    std::uint64_t cur = target.load(std::memory_order_relaxed);
    while (value < BitsToDouble(cur)) {
      if (target.compare_exchange_weak(cur, DoubleToBits(value), std::memory_order_relaxed)) {
        return;
      }
    }
  }

  static void AtomicMaxDouble(std::atomic<std::uint64_t>& target, double value) noexcept {
    std::uint64_t cur = target.load(std::memory_order_relaxed);
    while (value > BitsToDouble(cur)) {
      if (target.compare_exchange_weak(cur, DoubleToBits(value), std::memory_order_relaxed)) {
        return;
      }
    }
  }

  std::atomic<std::uint64_t> count_{0U};
  std::atomic<std::uint8_t> origin_state_{0U};
  std::atomic<std::uint64_t> origin_bits_{0U};
  std::atomic<std::uint64_t> sum_dx_bits_{0U};
  std::atomic<std::uint64_t> sum_dx2_bits_{0U};
  std::atomic<std::uint64_t> min_bits_{0U};
  std::atomic<std::uint64_t> max_bits_{0U};
};

// Cache-line-aligned per-worker slot for contention-free oneTBB / multi-thread updates.
template <typename T>
struct alignas(kCacheLineBytes) PerWorkerSlot {
  T value{};
};

// pImpl-isolated Boost.Histogram 1D accumulator (ADR-021: <boost/histogram.hpp> stays in .cc).
class BoostHist1D {
 public:
  BoostHist1D(std::size_t n_bins, double min_edge, double max_edge);
  ~BoostHist1D();

  BoostHist1D(const BoostHist1D&) = delete;
  BoostHist1D& operator=(const BoostHist1D&) = delete;

  void Fill(double value) noexcept;
  [[nodiscard]] std::uint64_t BinCount(std::size_t idx) const noexcept;
  [[nodiscard]] std::uint64_t Underflow() const noexcept;
  [[nodiscard]] std::uint64_t Overflow() const noexcept;
  [[nodiscard]] std::uint64_t Total() const noexcept;
  [[nodiscard]] double min_edge() const noexcept;
  [[nodiscard]] double max_edge() const noexcept;
  [[nodiscard]] std::size_t num_bins() const noexcept;
  void Reset() noexcept;
  [[nodiscard]] muon::pipeline::ExportedHist1D Snapshot(std::string id,
                                                        std::string axis_name = {},
                                                        std::string unit = {}) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Scope 1: DAQ link, framing, continuity, and byte throughput metrics.
struct DaqScopeMetrics {
  AtomicCounter frames{};
  AtomicCounter valid_frames{};
  AtomicCounter invalid_frames{};
  AtomicCounter bytes{};
  AtomicCounter crc_errors{};
  AtomicCounter sync_mismatches{};
  AtomicCounter index_gaps{};
  AtomicCounter dropped_chunks{};
  AtomicGauge validated_live_time_seconds{};
};

// Scope 2: Trigger assembly, coincidence, rate, and burst metrics.
struct EventScopeMetrics {
  AtomicCounter triggers{};
  AtomicCounter coincidence_0p{};
  AtomicCounter coincidence_1p{};
  AtomicCounter coincidence_2p{};
  AtomicCounter coincidence_3p{};
  AtomicGauge trigger_rate_hz{};
  AtomicGauge rolling_10s_rate_hz{};
  AtomicCounter burst_count{};
  AtomicCounter coherent_burst_count{};
  AtomicGauge active_alerts{};
  AtomicCounter alerts_emitted{};
  BoostHist1D multiplicity_hist{64U, 0.0, 1024.0};
};

// Scope 3: Per-layer [layer][axis] occupancy, multiplicity, and coherent burst metrics.
struct LayerScopeMetrics {
  AtomicCounter hits{};
  AtomicCounter triggers_seen{};
  AtomicGauge occupancy{};
  AtomicStatAccum strip_multiplicity{};
  AtomicCounter coherent_burst_count{};
  AtomicGauge hot_strip_count{};
};

// Scope 4: Per-ADM/chip [adm][chip] front-end health, TEMP/VT stats, and CR0/CR1 SEU counts.
struct ChipScopeMetrics {
  AtomicCounter frames{};
  AtomicCounter hits{};
  AtomicCounter underflow_hits{};
  AtomicCounter error_frames{};
  AtomicStatAccum temp_raw{};
  AtomicStatAccum vt_raw{};
  AtomicCounter seu_cr0_mismatches{};
  AtomicCounter seu_cr1_mismatches{};
  AtomicGauge last_sr_raw{};
  AtomicGauge last_cr0_raw{};
  AtomicGauge last_cr1_raw{};
};

struct RegistryMeta {
  std::string instance_id{"muon-dqm-0"};
  std::string mode{"live"};
  std::string regime{"QUIET"};
  std::string health{"ok"};
};

// Uniform 4-scope telemetry registry with strict OpenMetrics 1.0 text exposition (core:ADR-003).
class MetricsRegistry {
 public:
  MetricsRegistry();

  // Direct zero-allocation accessors for the 4 fixed scopes.
  [[nodiscard]] DaqScopeMetrics& daq() noexcept { return daq_; }
  [[nodiscard]] const DaqScopeMetrics& daq() const noexcept { return daq_; }

  [[nodiscard]] EventScopeMetrics& event() noexcept { return event_; }
  [[nodiscard]] const EventScopeMetrics& event() const noexcept { return event_; }

  [[nodiscard]] LayerScopeMetrics& layer(std::size_t layer_idx, std::size_t axis_idx) noexcept {
    return layers_[layer_idx < kMaxLayers ? layer_idx : 0U]
                  [axis_idx < kAxesPerLayer ? axis_idx : 0U];
  }
  [[nodiscard]] const LayerScopeMetrics& layer(std::size_t layer_idx,
                                               std::size_t axis_idx) const noexcept {
    return layers_[layer_idx < kMaxLayers ? layer_idx : 0U]
                  [axis_idx < kAxesPerLayer ? axis_idx : 0U];
  }

  [[nodiscard]] ChipScopeMetrics& chip(std::size_t adm_idx, std::size_t chip_idx) noexcept {
    return chips_[adm_idx < kMaxAdms ? adm_idx : 0U]
                 [chip_idx < kMaxChipsPerAdm ? chip_idx : 0U];
  }
  [[nodiscard]] const ChipScopeMetrics& chip(std::size_t adm_idx,
                                             std::size_t chip_idx) const noexcept {
    return chips_[adm_idx < kMaxAdms ? adm_idx : 0U]
                 [chip_idx < kMaxChipsPerAdm ? chip_idx : 0U];
  }

  // Dynamic registration helpers (cold configuration path) for custom scalar metrics.
  [[nodiscard]] AtomicCounter& RegisterCounter(Scope scope,
                                               std::string name,
                                               std::string help);
  [[nodiscard]] AtomicGauge& RegisterGauge(Scope scope,
                                           std::string name,
                                           std::string help);

  // Cold metadata setters for OpenMetrics `info` metric.
  void SetMeta(RegistryMeta meta);
  void SetRegime(std::string regime);
  void SetHealth(std::string health);
  [[nodiscard]] RegistryMeta MetaSnapshot() const;

  void ResetAll();

  // Renders all 4 scopes and custom metrics in strict OpenMetrics 1.0 text format
  // (`# TYPE ... info`, `_total` suffix on counters, `# EOF\n` terminator).
  [[nodiscard]] std::string RenderOpenMetrics() const;

  static constexpr const char* kOpenMetricsContentType =
      "application/openmetrics-text; version=1.0.0; charset=utf-8";

 private:
  struct CustomCounterEntry {
    Scope scope{Scope::kDaq};
    std::string name{};
    std::string help{};
    std::unique_ptr<AtomicCounter> metric{};
  };

  struct CustomGaugeEntry {
    Scope scope{Scope::kDaq};
    std::string name{};
    std::string help{};
    std::unique_ptr<AtomicGauge> metric{};
  };

  DaqScopeMetrics daq_{};
  EventScopeMetrics event_{};
  std::array<std::array<LayerScopeMetrics, kAxesPerLayer>, kMaxLayers> layers_{};
  std::array<std::array<ChipScopeMetrics, kMaxChipsPerAdm>, kMaxAdms> chips_{};

  mutable std::mutex meta_mu_;
  RegistryMeta meta_{};

  mutable std::mutex custom_mu_;
  std::vector<CustomCounterEntry> custom_counters_{};
  std::vector<CustomGaugeEntry> custom_gauges_{};
};

}  // namespace muon::monitoring
