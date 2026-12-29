#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/types.hh"

namespace muon::conditions::v3 {

struct StationMetaRecord {
  std::string station_id{};
  std::string db_instance_uuid{};
  std::string detector_serial{};
  std::string deployment_tier{"standalone"};
  std::uint64_t last_applied_bundle_seq{0U};
  std::int64_t created_utc_ns{0};
  std::int32_t schema_version{3};
};

struct BundleMetaRecord {
  std::uint64_t bundle_seq{0U};
  std::string target_station_id{};
  std::string expected_channel_map_sha256{};
  std::string expected_geometry_sha256{};
  std::string activation_policy{"auto"};
  std::int64_t created_utc_ns{0};
  std::optional<std::int64_t> expires_utc_ns{};
  std::string key_id{};
  std::string signature_envelope{};
};

struct BootSessionRecord {
  std::string origin_db_uuid{};
  std::uint64_t boot_session_seq{0U};
  std::string kernel_boot_id{};
  std::string writer_role{};
  std::int64_t opened_utc_ns{0};
  std::int64_t opened_mono_ns{0};
  std::int64_t session_base_utc_ns{0};
  ClockQuality initial_clock_quality{ClockQuality::kSyncedNtp};

  [[nodiscard]] std::int64_t MapMonoToUtcNs(std::int64_t mono_ns) const noexcept {
    return session_base_utc_ns + (mono_ns - opened_mono_ns);
  }
};

struct ClockAnchorRecord {
  std::string origin_db_uuid{};
  std::uint64_t anchor_seq{0U};
  std::uint64_t boot_session_seq{0U};
  std::int64_t mono_ns{0};
  std::int64_t true_utc_ns{0};
  ClockQuality clock_quality{ClockQuality::kSyncedNtp};
  std::int64_t recorded_at_mono_ns{0};
};

struct TimelineRecord {
  std::string condition_type{};
  std::string timeline{};
  std::optional<std::string> parent_timeline{};
  std::string timeline_policy{"overlay_bounded"};
  std::string description{};
  std::int64_t created_utc_ns{0};
};

struct PromotionRecord {
  std::string promotion_id{};
  std::string origin_db_uuid{};
  std::string target_timeline{};
  std::string source_kind{"candidate_overlay"};
  std::string source_bundle_sha256{};
  std::string qc_evidence_sha256{};
  std::string quality_grade{"QUALIFIED_PASS"};
  std::string author{};
  std::string reason{};
  std::int64_t committed_utc_ns{0};
};

struct ConditionSetRecord {
  std::string condition_set{};
  bool locked{false};
  std::string description{};
  std::int64_t created_utc_ns{0};
  std::string author{};
  std::map<std::string, std::string> members{};         // condition_type -> timeline
  std::map<std::string, std::uint64_t> cuts{};          // origin_db_uuid -> max_origin_seq
};

struct StoredPayloadInfo {
  std::string sha256{};
  std::string condition_type{};
  PayloadFormat payload_format{PayloadFormat::kJsonZst};
  std::string schema_id{};
  std::string pedigree{"CALIBRATED"};
  std::size_t uncompressed_byte_size{0U};
  std::size_t stored_byte_size{0U};
  std::string meta_json{"{}"};
  std::int64_t created_utc_ns{0};
};

struct WindowInsertSpec {
  std::string condition_type{};
  std::string timeline{};
  std::int64_t valid_from_ns{0};
  std::optional<std::int64_t> valid_to_ns{};
  bool is_epoch_promotion{false};
  bool is_revert_to_parent{false};
  std::uint64_t epoch_id{1U};
  std::optional<std::string> payload_sha256{};
  std::optional<std::string> promotion_id{};
  std::optional<std::uint64_t> boot_session_seq{};
  std::int64_t observed_mono_ns{0};
  ClockQuality clock_quality{ClockQuality::kOfflineAuthored};
  std::int64_t committed_utc_ns{0};
  std::string source_run_id{};
  std::string campaign_id{};
  std::string author{};
  std::string calibration_json{"{}"};
};

// Abstract read/query seam shared by local SQLite stores, `.mcap` `:memory:` stores, and
// Sync-3 private-cloud snapshot hydration (ADR-026).
class IConditionsStore {
 public:
  virtual ~IConditionsStore() = default;

  [[nodiscard]] virtual bool IsOpen() const noexcept = 0;
  [[nodiscard]] virtual bool IsReadOnly() const noexcept = 0;
  [[nodiscard]] virtual std::int64_t DataVersion() const noexcept = 0;

  [[nodiscard]] virtual bool ReadStationMeta(StationMetaRecord& out,
                                             std::string& error_out) const = 0;
  [[nodiscard]] virtual bool ReadBundleMeta(std::optional<BundleMetaRecord>& out,
                                            std::string& error_out) const = 0;

  [[nodiscard]] virtual bool ListRegisteredTypes(std::vector<ConditionTypeTraits>& out,
                                                 std::string& error_out) const = 0;
  [[nodiscard]] virtual bool ListTimelines(std::string_view condition_type,
                                           std::vector<TimelineRecord>& out,
                                           std::string& error_out) const = 0;
  [[nodiscard]] virtual bool ListConditionSets(std::vector<ConditionSetRecord>& out,
                                               std::string& error_out) const = 0;
  [[nodiscard]] virtual bool GetConditionSet(std::string_view condition_set,
                                             ConditionSetRecord& out,
                                             std::string& error_out) const = 0;
  [[nodiscard]] virtual bool ListPromotions(std::size_t limit,
                                            std::vector<PromotionRecord>& out,
                                            std::string& error_out) const = 0;

  [[nodiscard]] virtual bool ListWindowsInRange(
      std::string_view condition_type,
      std::string_view timeline,
      std::int64_t from_ns,
      std::int64_t to_ns,
      const std::map<std::string, std::uint64_t>* vector_cut,
      std::vector<EffectiveWindow>& out,
      std::string& error_out) const = 0;

  [[nodiscard]] virtual bool Resolve(std::string_view condition_type,
                                     std::string_view timeline_or_set,
                                     bool is_condition_set,
                                     std::int64_t utc_ns,
                                     std::optional<EffectiveWindow>& out,
                                     std::string& error_out) const = 0;

  [[nodiscard]] virtual bool ResolveBracketed(std::string_view condition_type,
                                              std::string_view timeline_or_set,
                                              bool is_condition_set,
                                              std::int64_t utc_ns,
                                              std::int64_t max_interp_gap_ns,
                                              std::optional<BracketedWindows>& out,
                                              std::string& error_out) const = 0;

  [[nodiscard]] virtual bool LoadDocument(std::string_view payload_sha256,
                                          std::string_view calibration_json,
                                          ConditionDocument& doc_out,
                                          std::string& error_out) const = 0;

  [[nodiscard]] virtual bool GetPayloadInfo(std::string_view payload_sha256,
                                            StoredPayloadInfo& out,
                                            std::string& error_out) const = 0;

  [[nodiscard]] virtual bool ReadBootSessions(std::vector<BootSessionRecord>& out,
                                              std::string& error_out) const = 0;

  [[nodiscard]] virtual bool ReadClockAnchors(std::string_view origin_db_uuid,
                                              std::uint64_t boot_session_seq,
                                              std::vector<ClockAnchorRecord>& out,
                                              std::string& error_out) const = 0;

  [[nodiscard]] virtual bool VerifyIntegrity(std::string& detail_out) const = 0;
};

// Single-file SQLite v3 store (`application_id = 0x4D434E33`, inline payloads <= 16 MiB).
// Keeps sqlite3 / SQLiteCpp headers strictly behind pImpl.
class SqliteConditionsStoreV3 final : public IConditionsStore {
 public:
  SqliteConditionsStoreV3();
  ~SqliteConditionsStoreV3() override;

  SqliteConditionsStoreV3(const SqliteConditionsStoreV3&) = delete;
  SqliteConditionsStoreV3& operator=(const SqliteConditionsStoreV3&) = delete;
  SqliteConditionsStoreV3(SqliteConditionsStoreV3&&) noexcept;
  SqliteConditionsStoreV3& operator=(SqliteConditionsStoreV3&&) noexcept;

  [[nodiscard]] static bool OpenReadOnly(const std::string& db_path,
                                         std::unique_ptr<SqliteConditionsStoreV3>& out,
                                         std::string& error_out,
                                         bool immutable = false);

  [[nodiscard]] static bool OpenWriter(const std::string& db_path,
                                       std::unique_ptr<SqliteConditionsStoreV3>& out,
                                       std::string& error_out);

  [[nodiscard]] static bool CreateEmptyWriter(const std::string& db_path,
                                              const StationMetaRecord& station_meta,
                                              std::unique_ptr<SqliteConditionsStoreV3>& out,
                                              std::string& error_out);

  [[nodiscard]] static bool OpenInMemoryFromZstd(std::string_view zstd_bytes,
                                                   std::unique_ptr<SqliteConditionsStoreV3>& out,
                                                   std::string& error_out);

  [[nodiscard]] static bool CreateInMemoryWriter(const StationMetaRecord& station_meta,
                                                 std::unique_ptr<SqliteConditionsStoreV3>& out,
                                                 std::string& error_out);

  void Close();
  [[nodiscard]] const std::string& db_path() const noexcept;

  [[nodiscard]] bool IsOpen() const noexcept override;
  [[nodiscard]] bool IsReadOnly() const noexcept override;
  [[nodiscard]] std::int64_t DataVersion() const noexcept override;

  [[nodiscard]] bool ReadStationMeta(StationMetaRecord& out,
                                     std::string& error_out) const override;
  [[nodiscard]] bool ReadBundleMeta(std::optional<BundleMetaRecord>& out,
                                    std::string& error_out) const override;

  [[nodiscard]] bool ListRegisteredTypes(std::vector<ConditionTypeTraits>& out,
                                         std::string& error_out) const override;
  [[nodiscard]] bool ListTimelines(std::string_view condition_type,
                                   std::vector<TimelineRecord>& out,
                                   std::string& error_out) const override;
  [[nodiscard]] bool ListConditionSets(std::vector<ConditionSetRecord>& out,
                                       std::string& error_out) const override;
  [[nodiscard]] bool GetConditionSet(std::string_view condition_set,
                                     ConditionSetRecord& out,
                                     std::string& error_out) const override;
  [[nodiscard]] bool ListPromotions(std::size_t limit,
                                    std::vector<PromotionRecord>& out,
                                    std::string& error_out) const override;

  [[nodiscard]] bool ListWindowsInRange(
      std::string_view condition_type,
      std::string_view timeline,
      std::int64_t from_ns,
      std::int64_t to_ns,
      const std::map<std::string, std::uint64_t>* vector_cut,
      std::vector<EffectiveWindow>& out,
      std::string& error_out) const override;

  [[nodiscard]] bool Resolve(std::string_view condition_type,
                             std::string_view timeline_or_set,
                             bool is_condition_set,
                             std::int64_t utc_ns,
                             std::optional<EffectiveWindow>& out,
                             std::string& error_out) const override;

  [[nodiscard]] bool ResolveBracketed(std::string_view condition_type,
                                      std::string_view timeline_or_set,
                                      bool is_condition_set,
                                      std::int64_t utc_ns,
                                      std::int64_t max_interp_gap_ns,
                                      std::optional<BracketedWindows>& out,
                                      std::string& error_out) const override;

  [[nodiscard]] bool LoadDocument(std::string_view payload_sha256,
                                  std::string_view calibration_json,
                                  ConditionDocument& doc_out,
                                  std::string& error_out) const override;

  [[nodiscard]] bool GetPayloadInfo(std::string_view payload_sha256,
                                    StoredPayloadInfo& out,
                                    std::string& error_out) const override;

  [[nodiscard]] bool ReadBootSessions(std::vector<BootSessionRecord>& out,
                                      std::string& error_out) const override;

  [[nodiscard]] bool ReadClockAnchors(std::string_view origin_db_uuid,
                                      std::uint64_t boot_session_seq,
                                      std::vector<ClockAnchorRecord>& out,
                                      std::string& error_out) const override;

  [[nodiscard]] bool VerifyIntegrity(std::string& detail_out) const override;

  // WAL checkpointing, hot backup (`journal_mode=DELETE`), and `.cond.db.zst` bundle export/merge.
  [[nodiscard]] bool CheckpointWal(bool truncate, std::string& error_out);
  [[nodiscard]] bool BackupToFile(const std::string& dest_db_path, std::string& error_out) const;
  [[nodiscard]] bool ExportZstdBundle(
      std::vector<std::uint8_t>& zstd_bytes_out,
      std::string& error_out,
      const std::optional<BundleMetaRecord>& bundle_meta = std::nullopt) const;
  [[nodiscard]] bool ExportZstdBundleToFile(
      const std::string& dest_zst_path,
      std::string& error_out,
      const std::optional<BundleMetaRecord>& bundle_meta = std::nullopt) const;
  [[nodiscard]] bool AttachAndMergeBundle(const std::string& bundle_db_path,
                                          std::string& error_out,
                                          bool ignore_anti_rollback = false);
  [[nodiscard]] bool AttachAndMergeBundleZstd(std::string_view zstd_bytes,
                                              std::string& error_out,
                                              bool ignore_anti_rollback = false);

  // Writer mutations.
  [[nodiscard]] bool EnsureTypeRegistered(const ConditionTypeTraits& traits,
                                          std::string_view schema_json,
                                          std::int64_t now_utc_ns,
                                          std::string& error_out);
  [[nodiscard]] bool EnsureTimeline(const TimelineRecord& timeline, std::string& error_out);
  [[nodiscard]] bool UpsertConditionSet(const ConditionSetRecord& cs,
                                        bool lock_now,
                                        std::string& error_out);
  [[nodiscard]] bool PutPayload(const ConditionDocument& doc,
                                PayloadFormat format,
                                std::int64_t now_utc_ns,
                                std::string& sha256_out,
                                std::string& error_out);

  [[nodiscard]] bool OpenBootSession(const std::string& kernel_boot_id,
                                     const std::string& writer_role,
                                     std::int64_t opened_utc_ns,
                                     std::int64_t opened_mono_ns,
                                     ClockQuality initial_clock_quality,
                                     BootSessionRecord& session_out,
                                     std::string& error_out);

  [[nodiscard]] bool RecordClockAnchor(std::uint64_t boot_session_seq,
                                       std::int64_t mono_ns,
                                       std::int64_t true_utc_ns,
                                       ClockQuality clock_quality,
                                       std::int64_t recorded_at_mono_ns,
                                       ClockAnchorRecord& anchor_out,
                                       std::string& error_out);

  [[nodiscard]] bool AppendStreamWindow(std::string_view condition_type,
                                        const ConditionDocument& doc,
                                        std::int64_t valid_from_ns,
                                        std::uint64_t boot_session_seq,
                                        std::int64_t observed_mono_ns,
                                        ClockQuality clock_quality,
                                        std::uint64_t epoch_id,
                                        std::string& payload_sha256_out,
                                        std::uint64_t& origin_seq_out,
                                        std::string& error_out,
                                        std::string_view source_run_id = {});

  [[nodiscard]] bool InsertWindow(const WindowInsertSpec& spec,
                                  std::uint64_t& origin_seq_out,
                                  std::uint64_t& logical_seq_out,
                                  std::string& error_out);

  [[nodiscard]] bool RecordPromotionAndWindows(const PromotionRecord& promo,
                                               const std::vector<WindowInsertSpec>& windows,
                                               std::string& error_out);

  // Joins delayed [t_a_ns, t_b_ns) TBM/survey extrinsics against historical `station.attitude`
  // windows over [t_a_ns, t_b_ns) into closed `reconciled` windows (COND-010).
  [[nodiscard]] bool SynthesizeExtrinsicsWithHistoricalAttitude(
      std::int64_t t_a_ns,
      std::int64_t t_b_ns,
      const StationExtrinsics& raw_extrinsics,
      std::string_view target_timeline,
      std::string_view author,
      std::string_view reason,
      std::string& promotion_id_out,
      std::string& error_out);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Resolves a conditions SQLite DB path supporting seamless file-or-directory ergonomics
// (TD-QUAL-21): empty -> "", directory or trailing '/' / '\\' -> "<dir>/conditions.db"
// (creating `<dir>` when `for_create_or_write`), otherwise `<file>` (creating parent dir
// when `for_create_or_write`).
[[nodiscard]] std::string ResolveConditionsDbFilePath(const std::string& raw_path,
                                                      bool for_create_or_write = false);

}  // namespace muon::conditions::v3

namespace muon::conditions {

using v3::ResolveConditionsDbFilePath;

}  // namespace muon::conditions
