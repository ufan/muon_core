#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/conditions/v3/types.hh"

namespace muon::conditions::v3 {

struct SwimlaneSpan {
  std::string condition_type{};
  std::string timeline{};
  std::int64_t valid_from_ns{0};
  std::int64_t valid_to_ns{kOpenEndedValidToNs};
  std::string payload_sha256{};
  std::uint64_t epoch_id{1U};
  std::string origin_label{};  // "online" | "reconciled" | "restored_parent" | "unsynced_holdover" | "bucket_summary"
  bool stale{false};
  std::size_t coalesced_count{1U};
};

struct SwimlaneSeries {
  std::string condition_type{};
  std::vector<SwimlaneSpan> spans{};
};

struct SetDiffSpanEntry {
  std::string condition_type{};
  std::int64_t valid_from_ns{0};
  std::int64_t valid_to_ns{kOpenEndedValidToNs};
  std::string lhs_sha256{};
  std::string rhs_sha256{};
  std::optional<ConditionDiffResult> semantic_diff{};
};

class ConditionsInspector {
 public:
  static constexpr std::size_t kMaxSwimlaneBuckets = 1000U;

  explicit ConditionsInspector(std::shared_ptr<const IConditionsStore> store);
  ~ConditionsInspector() = default;

  [[nodiscard]] bool QuerySwimlanes(
      const std::vector<std::string>& condition_types,
      std::string_view condition_set,
      std::int64_t from_ns,
      std::int64_t to_ns,
      std::size_t max_buckets_per_type,
      std::vector<SwimlaneSeries>& out,
      std::string& error_out,
      const std::shared_ptr<const IConditionsStore>& overlay_store = nullptr) const;

  [[nodiscard]] bool QuerySwimlanes(
      const std::vector<std::string>& condition_types,
      std::string_view condition_set,
      std::int64_t from_ns,
      std::int64_t to_ns,
      std::size_t max_buckets_per_type,
      std::vector<SwimlaneSeries>& out,
      std::string& error_out,
      const std::vector<std::shared_ptr<const IConditionsStore>>& overlay_stores) const;

  [[nodiscard]] bool QueryPromotions(std::size_t limit,
                                     std::vector<PromotionRecord>& out,
                                     std::string& error_out) const;

  [[nodiscard]] bool DiffPayloads(std::string_view lhs_sha256,
                                  std::string_view rhs_sha256,
                                  const DiffQueryOpts& opts,
                                  ConditionDiffResult& out,
                                  std::string& error_out,
                                  std::string_view lhs_calib_json = "{}",
                                  std::string_view rhs_calib_json = "{}") const;

  [[nodiscard]] bool DiffConditionSets(std::string_view lhs_set,
                                       std::string_view rhs_set,
                                       std::int64_t from_ns,
                                       std::int64_t to_ns,
                                       const DiffQueryOpts& opts,
                                       std::vector<SetDiffSpanEntry>& out,
                                       std::string& error_out) const;

  [[nodiscard]] bool ExplainAt(const ConditionsBindingConfig& config,
                               std::int64_t utc_ns,
                               ConditionsReceipt& receipt_out,
                               std::string& error_out,
                               double pre_iov_grace_s = 0.0) const;

 private:
  std::shared_ptr<const IConditionsStore> store_{};
};

class BaselineGenerator {
 public:
  [[nodiscard]] static bool ExpandPlanarPackage(const std::string& package_dir,
                                                std::vector<ConditionDocument>& docs_out,
                                                std::string& error_out);

  [[nodiscard]] static bool ExpandPlanarPackageToml(std::string_view package_toml,
                                                    const std::string& base_dir,
                                                    std::vector<ConditionDocument>& docs_out,
                                                    std::string& error_out);
};

struct PatchTimelineDecl {
  std::string name{};
  std::string condition_type{};
  std::string parent_timeline{kTimelineOnline};
  std::optional<std::string> copy_from{};
};

struct PatchEditOp {
  std::string op{};  // "put_window" | "revert_range"
  std::string condition_type{};
  std::string timeline{};
  std::string valid_from_utc{};
  std::string valid_to_utc{};  // RFC 3339 'Z' or "inf"
  std::string payload_path{};  // for put_window
  std::uint64_t epoch_id{1U};
  std::string reason{};
};

struct PatchConditionSetSpec {
  std::string name{};
  std::string base_set{kConditionSetLatestReconciled};
  bool lock_on_promote{false};
  std::string description{};
  std::map<std::string, std::string> members{};  // condition_type -> timeline
};

struct ConditionsPatchSpec {
  std::string station_id{};
  std::string author{};
  std::string reason{};
  std::vector<PatchTimelineDecl> timelines{};
  std::vector<PatchEditOp> edits{};
  std::optional<PatchConditionSetSpec> condition_set{};
};

[[nodiscard]] bool ParseConditionsPatchToml(std::string_view toml_text,
                                            ConditionsPatchSpec& out,
                                            std::string& error_out);

struct PatchPlanReport {
  bool valid{false};
  std::vector<std::string> errors{};
  std::vector<std::string> warnings{};
  std::vector<ConditionDiffResult> planned_diffs{};
};

class ConditionsEditor {
 public:
  // Registers all known built-in condition types/timelines and default LIVE_ONLINE/LATEST_RECONCILED sets.
  [[nodiscard]] static bool EnsureBuiltinTypesAndSets(SqliteConditionsStoreV3& store,
                                                      std::int64_t now_utc_ns,
                                                      std::string_view author,
                                                      std::string& error_out);

  // Appends missing day-0 nominal seed docs (station.* and gas.operating_state) derived from
  // existing planar.geometry / planar.chamber_response docs in `docs_io`.
  [[nodiscard]] static bool AppendMissingNominalSeedDocs(std::vector<ConditionDocument>& docs_io,
                                                         std::string_view station_id,
                                                         std::string_view author,
                                                         std::int64_t now_utc_ns,
                                                         std::string& error_out);

  // Day-0 genesis seeding (validates channel_map <= geometry and seeds t=0 nominal stream rows).
  [[nodiscard]] static bool InitStore(const std::string& db_path,
                                      const std::string& package_dir,
                                      const std::string& station_id,
                                      const std::string& author,
                                      std::string& error_out,
                                      std::string_view deployment_tier = "standalone");

  [[nodiscard]] static bool Checkout(const IConditionsStore& store,
                                     std::string_view condition_set,
                                     std::int64_t at_utc_ns,
                                     const std::string& out_dir,
                                     std::string& error_out);

  // 1-hop CoW timeline branching (<branch> -> online).
  [[nodiscard]] static bool BranchTimeline(SqliteConditionsStoreV3& store,
                                           std::string_view condition_type,
                                           std::string_view new_timeline,
                                           std::string_view copy_from_timeline,
                                           std::int64_t now_utc_ns,
                                           std::string& error_out);

  [[nodiscard]] static bool PutWindow(SqliteConditionsStoreV3& store,
                                      std::string_view condition_type,
                                      std::string_view timeline,
                                      std::int64_t valid_from_ns,
                                      std::optional<std::int64_t> valid_to_ns,
                                      const ConditionDocument& doc,
                                      std::uint64_t epoch_id,
                                      std::string_view author,
                                      std::string_view reason,
                                      std::string& error_out);

  [[nodiscard]] static bool RevertRange(SqliteConditionsStoreV3& store,
                                        std::string_view condition_type,
                                        std::string_view timeline,
                                        std::int64_t valid_from_ns,
                                        std::optional<std::int64_t> valid_to_ns,
                                        std::string_view author,
                                        std::string_view reason,
                                        std::string& error_out);

  [[nodiscard]] static bool PlanPatch(const IConditionsStore& base_store,
                                      const ConditionsPatchSpec& patch,
                                      const std::string& patch_base_dir,
                                      PatchPlanReport& report_out,
                                      std::string& error_out,
                                      bool confine_payload_paths_to_base_dir = false);

  [[nodiscard]] static bool ApplyOverlay(const IConditionsStore& base_store,
                                         const ConditionsPatchSpec& patch,
                                         const std::string& patch_base_dir,
                                         const std::string& overlay_db_path,
                                         std::string& error_out,
                                         bool confine_payload_paths_to_base_dir = false);

  // 5-gate offline promotion onto target_timeline != "online".
  [[nodiscard]] static bool Promote(SqliteConditionsStoreV3& target_store,
                                    const ConditionsPatchSpec& patch,
                                    const std::string& patch_base_dir,
                                    std::string_view qc_evidence_sha256,
                                    bool forced_manual,
                                    std::string& promotion_id_out,
                                    std::string& error_out);

  [[nodiscard]] static bool RevertPromotion(SqliteConditionsStoreV3& target_store,
                                            std::string_view promotion_id,
                                            std::string_view author,
                                            std::string_view reason,
                                            std::string& revert_promotion_id_out,
                                            std::string& error_out);
};

}  // namespace muon::conditions::v3
