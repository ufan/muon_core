#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/registry.hh"

namespace muon::conditions::v3 {

struct StreamGateDecision {
  bool should_emit{false};
  bool immediate_discrete_bypass{false};
  bool queued_trailing_recovery{false};
  bool heartbeat_dedup_reused{false};
  std::string reason{};
  std::optional<ConditionDocument> gated_doc{};
};

// Unified schema-parameterized ContinuousStream gate (EMA, deadband, min_emit_interval_s,
// large_step_bypass, heartbeat_s SHA-dedup, 1.0 s trailing discrete recovery, and auto_cycle
// gas flow duty-cycle averaging).
class ContinuousStreamGate {
 public:
  explicit ContinuousStreamGate(StreamGateSpec spec);
  ~ContinuousStreamGate();

  ContinuousStreamGate(const ContinuousStreamGate&) = delete;
  ContinuousStreamGate& operator=(const ContinuousStreamGate&) = delete;
  ContinuousStreamGate(ContinuousStreamGate&&) noexcept;
  ContinuousStreamGate& operator=(ContinuousStreamGate&&) noexcept;

  [[nodiscard]] static std::optional<ContinuousStreamGate> CreateForType(
      std::string_view condition_type);

  [[nodiscard]] const StreamGateSpec& spec() const noexcept;

  [[nodiscard]] bool Evaluate(const ConditionDocument& candidate_doc,
                              std::int64_t mono_ns,
                              std::int64_t utc_ns,
                              StreamGateDecision& out,
                              std::string& error_out);

  [[nodiscard]] bool PollTrailingRecovery(std::int64_t mono_ns,
                                          std::int64_t utc_ns,
                                          StreamGateDecision& out,
                                          std::string& error_out);

  void Reset() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::conditions::v3
