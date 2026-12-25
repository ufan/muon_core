#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muon::monitoring {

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

// Dedicated rolling 14-30 day operational monitoring store (`dqm.db`, ADR-018) owned by
// `muon::monitoring`, physically separated from scientific conditions stores.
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

}  // namespace muon::monitoring
