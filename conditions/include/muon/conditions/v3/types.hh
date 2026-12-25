#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muon::conditions::v3 {

using CondSlotId = std::uint16_t;
inline constexpr CondSlotId kInvalidCondSlotId = std::numeric_limits<CondSlotId>::max();

inline constexpr std::uint32_t kConditionsDbMagicAppId = 0x4D434E33U;  // 'MCN3'
inline constexpr std::size_t kMaxPayloadBytes = 16U * 1024U * 1024U;   // 16 MiB
inline constexpr std::int64_t kOpenEndedValidToNs = std::numeric_limits<std::int64_t>::max();

inline constexpr const char* kConditionFormatV1 = "muon.condition.v1";
inline constexpr const char* kProvenanceSchemaV1 = "muon.provenance.v1";
inline constexpr const char* kTimelineOnline = "online";
inline constexpr const char* kTimelineReconciled = "reconciled";
inline constexpr const char* kTimelineStaged = "staged";
inline constexpr const char* kConditionSetLiveOnline = "LIVE_ONLINE";
inline constexpr const char* kConditionSetLatestReconciled = "LATEST_RECONCILED";

enum class ConditionsEvalMode : std::uint8_t {
  kStepHold = 0,
  kBracketedInterp = 1,
};

[[nodiscard]] inline const char* ToString(ConditionsEvalMode mode) noexcept {
  switch (mode) {
    case ConditionsEvalMode::kBracketedInterp:
      return "bracketed_interp";
    case ConditionsEvalMode::kStepHold:
    default:
      return "step_hold";
  }
}

[[nodiscard]] inline bool ParseConditionsEvalMode(std::string_view text,
                                                  ConditionsEvalMode& out) noexcept {
  if (text == "step_hold") {
    out = ConditionsEvalMode::kStepHold;
    return true;
  }
  if (text == "bracketed_interp") {
    out = ConditionsEvalMode::kBracketedInterp;
    return true;
  }
  return false;
}

enum class ConditionLifecycleClass : std::uint8_t {
  kStaticBaseline = 0,
  kCalibratedEpoch = 1,
  kContinuousStream = 2,
};

[[nodiscard]] inline const char* ToString(ConditionLifecycleClass cls) noexcept {
  switch (cls) {
    case ConditionLifecycleClass::kCalibratedEpoch:
      return "calibrated_epoch";
    case ConditionLifecycleClass::kContinuousStream:
      return "continuous_stream";
    case ConditionLifecycleClass::kStaticBaseline:
    default:
      return "static_baseline";
  }
}

[[nodiscard]] inline bool ParseConditionLifecycleClass(std::string_view text,
                                                       ConditionLifecycleClass& out) noexcept {
  if (text == "static_baseline") {
    out = ConditionLifecycleClass::kStaticBaseline;
    return true;
  }
  if (text == "calibrated_epoch") {
    out = ConditionLifecycleClass::kCalibratedEpoch;
    return true;
  }
  if (text == "continuous_stream") {
    out = ConditionLifecycleClass::kContinuousStream;
    return true;
  }
  return false;
}

enum class ConditionUpgradeClass : std::uint8_t {
  kHotOverlay = 0,       // Class U1: hot-apply while acquiring + probation
  kIdleInterlocked = 1,  // Class U2: controlled quiesce / Idle + run seal + dep check
};

[[nodiscard]] inline const char* ToString(ConditionUpgradeClass cls) noexcept {
  switch (cls) {
    case ConditionUpgradeClass::kIdleInterlocked:
      return "idle_interlocked";
    case ConditionUpgradeClass::kHotOverlay:
    default:
      return "hot_overlay";
  }
}

[[nodiscard]] inline bool ParseConditionUpgradeClass(std::string_view text,
                                                     ConditionUpgradeClass& out) noexcept {
  if (text == "hot_overlay") {
    out = ConditionUpgradeClass::kHotOverlay;
    return true;
  }
  if (text == "idle_interlocked") {
    out = ConditionUpgradeClass::kIdleInterlocked;
    return true;
  }
  return false;
}

enum class ConditionReprKind : std::uint8_t {
  kJsonTree = 0,
  kArrowTable = 1,
};

[[nodiscard]] inline const char* ToString(ConditionReprKind kind) noexcept {
  switch (kind) {
    case ConditionReprKind::kArrowTable:
      return "arrow_table";
    case ConditionReprKind::kJsonTree:
    default:
      return "json_tree";
  }
}

[[nodiscard]] inline bool ParseConditionReprKind(std::string_view text,
                                                 ConditionReprKind& out) noexcept {
  if (text == "json_tree") {
    out = ConditionReprKind::kJsonTree;
    return true;
  }
  if (text == "arrow_table") {
    out = ConditionReprKind::kArrowTable;
    return true;
  }
  return false;
}

enum class PayloadFormat : std::uint8_t {
  kJson = 0,
  kJsonZst = 1,
  kArrowZst = 2,
};

[[nodiscard]] inline const char* ToString(PayloadFormat fmt) noexcept {
  switch (fmt) {
    case PayloadFormat::kJson:
      return "json";
    case PayloadFormat::kJsonZst:
      return "json.zst";
    case PayloadFormat::kArrowZst:
      return "arrow.zst";
  }
  return "json.zst";
}

[[nodiscard]] inline bool ParsePayloadFormat(std::string_view text, PayloadFormat& out) noexcept {
  if (text == "json") {
    out = PayloadFormat::kJson;
    return true;
  }
  if (text == "json.zst") {
    out = PayloadFormat::kJsonZst;
    return true;
  }
  if (text == "arrow.zst") {
    out = PayloadFormat::kArrowZst;
    return true;
  }
  return false;
}

enum class InterpSemantics : std::uint8_t {
  kDiscreteStep = 0,
  kPiecewiseLinear = 1,
  kCustom = 2,
};

[[nodiscard]] inline const char* ToString(InterpSemantics sem) noexcept {
  switch (sem) {
    case InterpSemantics::kPiecewiseLinear:
      return "piecewise_linear";
    case InterpSemantics::kCustom:
      return "custom";
    case InterpSemantics::kDiscreteStep:
    default:
      return "discrete_step";
  }
}

[[nodiscard]] inline bool ParseInterpSemantics(std::string_view text,
                                               InterpSemantics& out) noexcept {
  if (text == "discrete_step") {
    out = InterpSemantics::kDiscreteStep;
    return true;
  }
  if (text == "piecewise_linear") {
    out = InterpSemantics::kPiecewiseLinear;
    return true;
  }
  if (text == "custom") {
    out = InterpSemantics::kCustom;
    return true;
  }
  return false;
}

enum class MissingPolicy : std::uint8_t {
  kFailFastProduction = 0,
  kAllowSyntheticDefaults = 1,
};

[[nodiscard]] inline const char* ToString(MissingPolicy policy) noexcept {
  switch (policy) {
    case MissingPolicy::kAllowSyntheticDefaults:
      return "allow_synthetic_defaults";
    case MissingPolicy::kFailFastProduction:
    default:
      return "fail_fast";
  }
}

[[nodiscard]] inline bool ParseMissingPolicy(std::string_view text,
                                             MissingPolicy& out) noexcept {
  if (text == "fail_fast" || text == "fail_fast_production") {
    out = MissingPolicy::kFailFastProduction;
    return true;
  }
  if (text == "allow_synthetic_defaults") {
    out = MissingPolicy::kAllowSyntheticDefaults;
    return true;
  }
  return false;
}

enum class AuthorityStatus : std::uint8_t {
  kAuthoritativeStore = 0,
  kCandidateOverlay = 1,
  kEphemeralOverride = 2,
  kSyntheticUninitialized = 3,
};

[[nodiscard]] inline const char* ToString(AuthorityStatus status) noexcept {
  switch (status) {
    case AuthorityStatus::kCandidateOverlay:
      return "CANDIDATE_OVERLAY";
    case AuthorityStatus::kEphemeralOverride:
      return "EPHEMERAL_OVERRIDE";
    case AuthorityStatus::kSyntheticUninitialized:
      return "SYNTHETIC_UNINITIALIZED";
    case AuthorityStatus::kAuthoritativeStore:
    default:
      return "AUTHORITATIVE_STORE";
  }
}

enum class PreIovClampStatus : std::uint8_t {
  kNone = 0,
  kClampedForward = 1,
};

[[nodiscard]] inline const char* ToString(PreIovClampStatus status) noexcept {
  switch (status) {
    case PreIovClampStatus::kClampedForward:
      return "CLAMPED_FORWARD";
    case PreIovClampStatus::kNone:
    default:
      return "NONE";
  }
}

enum class ClockQuality : std::uint8_t {
  kSyncedGnss = 0,
  kSyncedNtp = 1,
  kRtcHoldover = 2,
  kUnsyncedHoldover = 3,
  kSyntheticReplay = 4,
  kOfflineAuthored = 5,
};

[[nodiscard]] inline const char* ToString(ClockQuality q) noexcept {
  switch (q) {
    case ClockQuality::kSyncedGnss:
      return "synced_gnss";
    case ClockQuality::kSyncedNtp:
      return "synced_ntp";
    case ClockQuality::kRtcHoldover:
      return "rtc_holdover";
    case ClockQuality::kUnsyncedHoldover:
      return "unsynced_holdover";
    case ClockQuality::kSyntheticReplay:
      return "synthetic_replay";
    case ClockQuality::kOfflineAuthored:
      return "offline_authored";
  }
  return "synced_ntp";
}

[[nodiscard]] inline bool ParseClockQuality(std::string_view text, ClockQuality& out) noexcept {
  if (text == "synced_gnss") {
    out = ClockQuality::kSyncedGnss;
    return true;
  }
  if (text == "synced_ntp") {
    out = ClockQuality::kSyncedNtp;
    return true;
  }
  if (text == "rtc_holdover") {
    out = ClockQuality::kRtcHoldover;
    return true;
  }
  if (text == "unsynced_holdover") {
    out = ClockQuality::kUnsyncedHoldover;
    return true;
  }
  if (text == "synthetic_replay") {
    out = ClockQuality::kSyntheticReplay;
    return true;
  }
  if (text == "offline_authored") {
    out = ClockQuality::kOfflineAuthored;
    return true;
  }
  return false;
}

enum class ConditionPedigree : std::uint8_t {
  kCommissioned = 0,
  kCalibrated = 1,
  kSurvey = 2,
  kLiveTelemetry = 3,
  kConvertedLegacy = 4,
  kSynthetic = 5,
};

[[nodiscard]] inline const char* ToString(ConditionPedigree ped) noexcept {
  switch (ped) {
    case ConditionPedigree::kCommissioned:
      return "COMMISSIONED";
    case ConditionPedigree::kCalibrated:
      return "CALIBRATED";
    case ConditionPedigree::kSurvey:
      return "SURVEY";
    case ConditionPedigree::kLiveTelemetry:
      return "LIVE_TELEMETRY";
    case ConditionPedigree::kConvertedLegacy:
      return "CONVERTED_LEGACY";
    case ConditionPedigree::kSynthetic:
      return "SYNTHETIC";
  }
  return "CALIBRATED";
}

[[nodiscard]] inline bool ParseConditionPedigree(std::string_view text,
                                                 ConditionPedigree& out) noexcept {
  if (text == "COMMISSIONED") {
    out = ConditionPedigree::kCommissioned;
    return true;
  }
  if (text == "CALIBRATED") {
    out = ConditionPedigree::kCalibrated;
    return true;
  }
  if (text == "SURVEY") {
    out = ConditionPedigree::kSurvey;
    return true;
  }
  if (text == "LIVE_TELEMETRY") {
    out = ConditionPedigree::kLiveTelemetry;
    return true;
  }
  if (text == "CONVERTED_LEGACY") {
    out = ConditionPedigree::kConvertedLegacy;
    return true;
  }
  if (text == "SYNTHETIC") {
    out = ConditionPedigree::kSynthetic;
    return true;
  }
  return false;
}

struct EffectiveWindow {
  std::string condition_type{};
  std::string timeline{};
  std::string payload_sha256{};
  std::string schema_id{};
  std::string origin_db_uuid{};
  std::uint64_t origin_seq{0U};
  std::uint64_t logical_seq{0U};
  std::uint64_t epoch_id{1U};
  std::int64_t from_ns{0};
  std::int64_t to_ns{kOpenEndedValidToNs};
  std::int64_t raw_valid_from_ns{0};
  std::optional<std::int64_t> raw_valid_to_ns{};
  bool is_epoch_promotion{false};
  std::optional<std::uint64_t> boot_session_seq{};
  std::string clock_quality{"synced_ntp"};
  std::string pedigree{"CALIBRATED"};
  std::string source_run_id{};
  std::string campaign_id{};
  std::string author{};
  std::int64_t committed_utc_ns{0};
  std::string calibration_json{"{}"};

  [[nodiscard]] bool is_point_sample() const noexcept {
    return !is_epoch_promotion && !raw_valid_to_ns.has_value() && from_ns == raw_valid_from_ns;
  }
};

struct BracketedWindows {
  EffectiveWindow before{};
  std::optional<EffectiveWindow> after{};
  bool can_interpolate{false};
  std::string clamp_reason{};
};

struct ConditionResolutionEntry {
  std::string condition_type{};
  CondSlotId slot_id{kInvalidCondSlotId};
  AuthorityStatus authority_status{AuthorityStatus::kAuthoritativeStore};
  std::string source_alias{};
  std::string source_kind{};
  std::string source_target{};
  std::string condition_set_or_timeline{};
  bool resolved_explicitly{false};
  ConditionsEvalMode eval_mode{ConditionsEvalMode::kStepHold};
  std::int64_t max_interp_gap_ns{0};
  std::size_t window_count{0U};
  std::vector<std::string> payload_sha256s{};
  std::optional<EffectiveWindow> active_window{};
  std::optional<EffectiveWindow> overridden_store_window{};
};

struct ConditionsReceipt {
  std::string station_id{};
  std::string run_id{};
  std::int64_t query_utc_ns{0};
  PreIovClampStatus pre_iov_clamp_status{PreIovClampStatus::kNone};
  bool reproducible_grade{true};
  std::vector<ConditionResolutionEntry> entries{};
  std::vector<std::string> warnings{};
};

struct ConditionsBindingSource {
  std::string alias{};
  std::string kind{};  // "db" | "package" | "file"
  std::string path{};
  bool allow_synthetic_defaults{false};
};

struct ConditionsBindingRule {
  std::string condition_type{};
  std::string source_alias{};
  std::string file{};
  std::string condition_set{};
  std::string timeline{};
  std::optional<ConditionsEvalMode> eval_mode{};
  std::optional<double> max_interp_gap_s{};
  bool is_explicit{true};
};

struct ConditionsBindingDefaults {
  std::string source{};
  std::string condition_set{};
  std::string timeline{};
  ConditionsEvalMode eval_mode{ConditionsEvalMode::kStepHold};
  MissingPolicy missing_policy{MissingPolicy::kFailFastProduction};
  double max_interp_gap_s{0.0};
};

struct ConditionsBindingSpec {
  std::map<std::string, ConditionsBindingSource> sources{};
  ConditionsBindingDefaults defaults{};
  std::map<std::string, ConditionsBindingRule> bindings{};
  std::map<std::string, std::string> overrides{};
};

}  // namespace muon::conditions::v3
