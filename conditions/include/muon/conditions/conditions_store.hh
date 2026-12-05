#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muon::conditions {

enum class IovResolutionMode {
  kReconciledHighestRevision = 0,
  kOnlineCausal = 1,
};

struct BlobRecord {
  std::string sha256{};
  std::string kind{};
  std::string payload_format{};
  std::uint64_t byte_size{0};
  std::string meta_json{};
  std::int64_t created_utc_ns{0};
  std::string bytes{};
};

struct IovRecord {
  std::int64_t id{0};
  std::string subsystem{};
  std::string tag{};
  std::int64_t valid_from_ns{0};
  std::optional<std::int64_t> valid_to_ns{};  // nullopt = open-ended (+inf)
  std::string blob_sha256{};
  std::string run_id{};
  std::string campaign_id{};
  std::int32_t revision{1};
  std::string origin_tier{"online_causal"};
};

struct RegimeIntervalRecord {
  std::int64_t id{0};
  std::string campaign_id{};
  std::string regime{};
  std::int64_t start_utc_ns{0};
  std::optional<std::int64_t> end_utc_ns{};
  std::string source{};
};

struct DqmMetric10sRecord {
  std::string source_id{};
  std::int64_t ts_utc_ns{0};
  double trigger_rate_hz{0.0};
  std::int64_t burst_count{0};
  double temp_mean_max{0.0};
  double vt_mean_min{0.0};
  std::string regime{};
  std::string summary_json{};
};

struct DqmAlertRecord {
  std::int64_t id{0};
  std::int64_t ts_utc_ns{0};
  std::string severity{};
  std::string alarm_type{};
  std::string detail_json{};
};

// Pure, permanent, append-only scientific conditions store (`conditions.db` + content-addressed
// `blobs/`, ADR-018). Never mixes prunable rolling DQM tables (`dqm.db`) or mutable backfill scratch.
class IConditionsStore {
 public:
  virtual ~IConditionsStore() = default;

  [[nodiscard]] virtual bool Open(const std::string& store_dir, std::string& error_out) = 0;
  [[nodiscard]] virtual bool OpenReadOnly(const std::string& store_dir,
                                          std::string& error_out) = 0;
  virtual void Close() = 0;
  [[nodiscard]] virtual bool IsOpen() const noexcept = 0;

  [[nodiscard]] virtual bool PutBlob(std::string_view kind,
                                     std::string_view bytes,
                                     std::string_view meta_json,
                                     std::string& sha256_out,
                                     std::string& error_out,
                                     std::string_view payload_format = "raw",
                                     std::int64_t created_utc_ns = 0) = 0;

  [[nodiscard]] virtual bool GetBlob(std::string_view sha256,
                                     BlobRecord& out,
                                     std::string& error_out) const = 0;

  [[nodiscard]] virtual bool PublishIov(const IovRecord& iov,
                                        std::int64_t& id_out,
                                        std::string& error_out) = 0;

  [[nodiscard]] virtual bool ResolveIovAt(
      std::string_view subsystem,
      std::string_view tag,
      std::int64_t ts_utc_ns,
      std::optional<IovRecord>& out,
      std::string& error_out,
      IovResolutionMode mode = IovResolutionMode::kReconciledHighestRevision) const = 0;

  // Resolves bracketing IOVs (`before.valid_from_ns <= ts_utc_ns` and `after.valid_from_ns > ts_utc_ns`)
  // for `offline_bracketed` pedestal / slow-control interpolation (ADR-018).
  [[nodiscard]] virtual bool ResolveBracketedIovsAt(
      std::string_view subsystem,
      std::string_view tag,
      std::int64_t ts_utc_ns,
      std::optional<IovRecord>& before_out,
      std::optional<IovRecord>& after_out,
      std::string& error_out,
      IovResolutionMode mode = IovResolutionMode::kReconciledHighestRevision) const = 0;

  [[nodiscard]] virtual bool VerifyIntegrity(std::string& detail_out) const = 0;
};

// Dedicated rolling 14-30 day operational monitoring store (`dqm.db`, ADR-018) owned solely by
// `muon_dqm`, physically separated from permanent scientific `conditions.db`.
class IDqmStore {
 public:
  virtual ~IDqmStore() = default;

  [[nodiscard]] virtual bool Open(const std::string& store_dir, std::string& error_out) = 0;
  virtual void Close() = 0;
  [[nodiscard]] virtual bool IsOpen() const noexcept = 0;

  [[nodiscard]] virtual bool InsertDqmMetricsBatch(
      const std::vector<DqmMetric10sRecord>& records,
      std::string& error_out) = 0;

  [[nodiscard]] virtual bool InsertDqmAlert(const DqmAlertRecord& alert,
                                            std::int64_t& id_out,
                                            std::string& error_out) = 0;

  [[nodiscard]] virtual bool RecordRegimeInterval(const RegimeIntervalRecord& interval,
                                                  std::int64_t& id_out,
                                                  std::string& error_out) = 0;

  [[nodiscard]] virtual bool PruneDqmOlderThan(std::int64_t cutoff_utc_ns,
                                               std::size_t& deleted_metrics_out,
                                               std::size_t& deleted_alerts_out,
                                               std::string& error_out) = 0;

  [[nodiscard]] virtual bool QueryDqmMetrics(std::string_view source_id,
                                             std::int64_t from_utc_ns,
                                             std::int64_t to_utc_ns,
                                             std::vector<DqmMetric10sRecord>& out,
                                             std::string& error_out) const = 0;

  [[nodiscard]] virtual bool QueryDqmAlerts(std::int64_t from_utc_ns,
                                            std::int64_t to_utc_ns,
                                            std::vector<DqmAlertRecord>& out,
                                            std::string& error_out) const = 0;

  [[nodiscard]] virtual bool VerifyIntegrity(std::string& detail_out) const = 0;
};

class SqliteConditionsStore final : public IConditionsStore {
 public:
  SqliteConditionsStore();
  ~SqliteConditionsStore() override;

  SqliteConditionsStore(const SqliteConditionsStore&) = delete;
  SqliteConditionsStore& operator=(const SqliteConditionsStore&) = delete;
  SqliteConditionsStore(SqliteConditionsStore&&) noexcept;
  SqliteConditionsStore& operator=(SqliteConditionsStore&&) noexcept;

  [[nodiscard]] bool Open(const std::string& store_dir, std::string& error_out) override;
  [[nodiscard]] bool OpenReadOnly(const std::string& store_dir, std::string& error_out) override;
  void Close() override;
  [[nodiscard]] bool IsOpen() const noexcept override;
  [[nodiscard]] bool is_read_only() const noexcept;

  [[nodiscard]] std::size_t last_swept_orphan_count() const noexcept;
  [[nodiscard]] const std::string& store_dir() const noexcept;

  [[nodiscard]] bool PutBlob(std::string_view kind,
                             std::string_view bytes,
                             std::string_view meta_json,
                             std::string& sha256_out,
                             std::string& error_out,
                             std::string_view payload_format = "raw",
                             std::int64_t created_utc_ns = 0) override;

  [[nodiscard]] bool GetBlob(std::string_view sha256,
                             BlobRecord& out,
                             std::string& error_out) const override;

  [[nodiscard]] bool PublishIov(const IovRecord& iov,
                                std::int64_t& id_out,
                                std::string& error_out) override;

  [[nodiscard]] bool ResolveIovAt(
      std::string_view subsystem,
      std::string_view tag,
      std::int64_t ts_utc_ns,
      std::optional<IovRecord>& out,
      std::string& error_out,
      IovResolutionMode mode = IovResolutionMode::kReconciledHighestRevision) const override;

  [[nodiscard]] bool ResolveBracketedIovsAt(
      std::string_view subsystem,
      std::string_view tag,
      std::int64_t ts_utc_ns,
      std::optional<IovRecord>& before_out,
      std::optional<IovRecord>& after_out,
      std::string& error_out,
      IovResolutionMode mode = IovResolutionMode::kReconciledHighestRevision) const override;

  [[nodiscard]] bool VerifyIntegrity(std::string& detail_out) const override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

class SqliteDqmStore final : public IDqmStore {
 public:
  SqliteDqmStore();
  ~SqliteDqmStore() override;

  SqliteDqmStore(const SqliteDqmStore&) = delete;
  SqliteDqmStore& operator=(const SqliteDqmStore&) = delete;
  SqliteDqmStore(SqliteDqmStore&&) noexcept;
  SqliteDqmStore& operator=(SqliteDqmStore&&) noexcept;

  [[nodiscard]] bool Open(const std::string& store_dir, std::string& error_out) override;
  void Close() override;
  [[nodiscard]] bool IsOpen() const noexcept override;
  [[nodiscard]] const std::string& db_path() const noexcept;

  [[nodiscard]] bool InsertDqmMetricsBatch(const std::vector<DqmMetric10sRecord>& records,
                                           std::string& error_out) override;

  [[nodiscard]] bool InsertDqmAlert(const DqmAlertRecord& alert,
                                    std::int64_t& id_out,
                                    std::string& error_out) override;

  [[nodiscard]] bool RecordRegimeInterval(const RegimeIntervalRecord& interval,
                                          std::int64_t& id_out,
                                          std::string& error_out) override;

  [[nodiscard]] bool PruneDqmOlderThan(std::int64_t cutoff_utc_ns,
                                       std::size_t& deleted_metrics_out,
                                       std::size_t& deleted_alerts_out,
                                       std::string& error_out) override;

  [[nodiscard]] bool QueryDqmMetrics(std::string_view source_id,
                                     std::int64_t from_utc_ns,
                                     std::int64_t to_utc_ns,
                                     std::vector<DqmMetric10sRecord>& out,
                                     std::string& error_out) const override;

  [[nodiscard]] bool QueryDqmAlerts(std::int64_t from_utc_ns,
                                    std::int64_t to_utc_ns,
                                    std::vector<DqmAlertRecord>& out,
                                    std::string& error_out) const override;

  [[nodiscard]] bool VerifyIntegrity(std::string& detail_out) const override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::conditions
