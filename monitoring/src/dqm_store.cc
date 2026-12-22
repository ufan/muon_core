#include "muon/monitoring/dqm_store.hh"

#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <SQLiteCpp/SQLiteCpp.h>

namespace muon::monitoring {

namespace {

bool EnsureDirectoryRecursive(const std::string& path, std::string& error_out) {
  std::error_code ec;
  std::filesystem::create_directories(path, ec);
  if (ec) {
    error_out = "failed to create directory '" + path + "': " + ec.message();
    return false;
  }
  return true;
}

std::string JoinPath(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (a.back() == '/') return a + b;
  return a + "/" + b;
}

}  // namespace

struct SqliteDqmStore::Impl {
  mutable std::mutex mu;
  std::string store_dir;
  std::string db_file_path;
  std::unique_ptr<SQLite::Database> db;
};

SqliteDqmStore::SqliteDqmStore() : impl_(std::make_unique<Impl>()) {}
SqliteDqmStore::~SqliteDqmStore() { Close(); }
SqliteDqmStore::SqliteDqmStore(SqliteDqmStore&&) noexcept = default;
SqliteDqmStore& SqliteDqmStore::operator=(SqliteDqmStore&&) noexcept = default;

bool SqliteDqmStore::Open(const std::string& store_dir, std::string& error_out) {
  error_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);

  if (impl_->db) {
    impl_->db.reset();
  }
  if (!EnsureDirectoryRecursive(store_dir, error_out)) {
    return false;
  }

  const std::string db_path = JoinPath(store_dir, "dqm.db");
  try {
    auto database = std::make_unique<SQLite::Database>(
        db_path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);

    database->exec("PRAGMA busy_timeout=5000;");
    {
      SQLite::Statement mode_stmt(*database, "PRAGMA journal_mode=WAL;");
      if (!mode_stmt.executeStep()) {
        error_out = "failed to set PRAGMA journal_mode=WAL on dqm.db";
        return false;
      }
      const std::string mode = mode_stmt.getColumn(0).getString();
      if (mode != "wal" && mode != "WAL") {
        error_out = "expected WAL journal_mode on dqm.db, got: " + mode;
        return false;
      }
    }
    database->exec("PRAGMA synchronous=NORMAL;");
    database->exec("PRAGMA wal_autocheckpoint=1000;");

    SQLite::Transaction txn(*database);
    database->exec(R"sql(
      CREATE TABLE IF NOT EXISTS dqm_metrics_10s (
        source_id TEXT NOT NULL,
        ts_utc_ns INTEGER NOT NULL,
        trigger_rate_hz REAL NOT NULL,
        burst_count INTEGER NOT NULL,
        temp_mean_max REAL NOT NULL,
        vt_mean_min REAL NOT NULL,
        regime TEXT NOT NULL,
        summary_json TEXT NOT NULL,
        PRIMARY KEY(source_id, ts_utc_ns)
      ) WITHOUT ROWID;

      CREATE TABLE IF NOT EXISTS dqm_alerts (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        ts_utc_ns INTEGER NOT NULL,
        severity TEXT NOT NULL,
        alarm_type TEXT NOT NULL,
        detail_json TEXT NOT NULL
      );

      CREATE INDEX IF NOT EXISTS idx_dqm_alerts_ts
        ON dqm_alerts(ts_utc_ns);

      CREATE TABLE IF NOT EXISTS regime_intervals (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        campaign_id TEXT NOT NULL,
        regime TEXT NOT NULL,
        start_utc_ns INTEGER NOT NULL,
        end_utc_ns INTEGER,
        source TEXT NOT NULL DEFAULT ''
      );

      CREATE INDEX IF NOT EXISTS idx_regime_intervals_lookup
        ON regime_intervals(campaign_id, start_utc_ns DESC);
    )sql");
    txn.commit();

    impl_->store_dir = store_dir;
    impl_->db_file_path = db_path;
    impl_->db = std::move(database);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("SqliteDqmStore::Open failed: ") + ex.what();
    return false;
  }
}

void SqliteDqmStore::Close() {
  if (!impl_) {
    return;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->db.reset();
}

bool SqliteDqmStore::IsOpen() const noexcept {
  if (!impl_) {
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->db != nullptr;
}

const std::string& SqliteDqmStore::db_path() const noexcept {
  return impl_->db_file_path;
}

bool SqliteDqmStore::InsertDqmMetricsBatch(const std::vector<DqmMetric10sRecord>& records,
                                           std::string& error_out) {
  error_out.clear();
  if (records.empty()) {
    return true;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Transaction txn(*impl_->db);
    SQLite::Statement stmt(
        *impl_->db,
        "INSERT OR REPLACE INTO dqm_metrics_10s "
        "(source_id, ts_utc_ns, trigger_rate_hz, burst_count, temp_mean_max, "
        " vt_mean_min, regime, summary_json) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?);");
    for (const auto& r : records) {
      stmt.bind(1, r.source_id);
      stmt.bind(2, static_cast<std::int64_t>(r.ts_utc_ns));
      stmt.bind(3, r.trigger_rate_hz);
      stmt.bind(4, static_cast<std::int64_t>(r.burst_count));
      stmt.bind(5, r.temp_mean_max);
      stmt.bind(6, r.vt_mean_min);
      stmt.bind(7, r.regime);
      stmt.bind(8, r.summary_json);
      stmt.exec();
      stmt.reset();
      stmt.clearBindings();
    }
    txn.commit();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("InsertDqmMetricsBatch failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::InsertDqmAlert(const DqmAlertRecord& alert,
                                    std::int64_t& id_out,
                                    std::string& error_out) {
  error_out.clear();
  id_out = 0;

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Transaction txn(*impl_->db);
    SQLite::Statement stmt(
        *impl_->db,
        "INSERT INTO dqm_alerts (ts_utc_ns, severity, alarm_type, detail_json) "
        "VALUES (?, ?, ?, ?);");
    stmt.bind(1, static_cast<std::int64_t>(alert.ts_utc_ns));
    stmt.bind(2, alert.severity);
    stmt.bind(3, alert.alarm_type);
    stmt.bind(4, alert.detail_json);
    stmt.exec();
    id_out = static_cast<std::int64_t>(impl_->db->getLastInsertRowid());
    txn.commit();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("InsertDqmAlert failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::RecordRegimeInterval(const RegimeIntervalRecord& interval,
                                          std::int64_t& id_out,
                                          std::string& error_out) {
  error_out.clear();
  id_out = 0;

  if (interval.end_utc_ns.has_value() && *interval.end_utc_ns < interval.start_utc_ns) {
    error_out = "RecordRegimeInterval requires end_utc_ns >= start_utc_ns";
    return false;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Transaction txn(*impl_->db);
    SQLite::Statement stmt(
        *impl_->db,
        "INSERT INTO regime_intervals (campaign_id, regime, start_utc_ns, end_utc_ns, source) "
        "VALUES (?, ?, ?, ?, ?);");
    stmt.bind(1, interval.campaign_id);
    stmt.bind(2, interval.regime);
    stmt.bind(3, static_cast<std::int64_t>(interval.start_utc_ns));
    if (interval.end_utc_ns.has_value()) {
      stmt.bind(4, static_cast<std::int64_t>(*interval.end_utc_ns));
    } else {
      stmt.bind(4);
    }
    stmt.bind(5, interval.source);
    stmt.exec();
    id_out = static_cast<std::int64_t>(impl_->db->getLastInsertRowid());
    txn.commit();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("RecordRegimeInterval failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::PruneDqmOlderThan(std::int64_t cutoff_utc_ns,
                                       std::size_t& deleted_metrics_out,
                                       std::size_t& deleted_alerts_out,
                                       std::string& error_out) {
  error_out.clear();
  deleted_metrics_out = 0;
  deleted_alerts_out = 0;

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    {
      SQLite::Transaction txn(*impl_->db);
      {
        SQLite::Statement stmt(*impl_->db, "DELETE FROM dqm_metrics_10s WHERE ts_utc_ns < ?;");
        stmt.bind(1, static_cast<std::int64_t>(cutoff_utc_ns));
        deleted_metrics_out = static_cast<std::size_t>(stmt.exec());
      }
      {
        SQLite::Statement stmt(*impl_->db, "DELETE FROM dqm_alerts WHERE ts_utc_ns < ?;");
        stmt.bind(1, static_cast<std::int64_t>(cutoff_utc_ns));
        deleted_alerts_out = static_cast<std::size_t>(stmt.exec());
      }
      txn.commit();
    }

    SQLite::Statement ckpt(*impl_->db, "PRAGMA wal_checkpoint(TRUNCATE);");
    (void)ckpt.executeStep();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("PruneDqmOlderThan failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::QueryDqmMetrics(std::string_view source_id,
                                     std::int64_t from_utc_ns,
                                     std::int64_t to_utc_ns,
                                     std::vector<DqmMetric10sRecord>& out,
                                     std::string& error_out) const {
  error_out.clear();
  out.clear();

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Statement stmt(
        *impl_->db,
        "SELECT source_id, ts_utc_ns, trigger_rate_hz, burst_count, temp_mean_max, "
        "       vt_mean_min, regime, summary_json "
        "FROM dqm_metrics_10s "
        "WHERE source_id = ? AND ts_utc_ns >= ? AND ts_utc_ns <= ? "
        "ORDER BY ts_utc_ns ASC;");
    stmt.bind(1, std::string(source_id));
    stmt.bind(2, static_cast<std::int64_t>(from_utc_ns));
    stmt.bind(3, static_cast<std::int64_t>(to_utc_ns));

    while (stmt.executeStep()) {
      DqmMetric10sRecord rec{};
      rec.source_id = stmt.getColumn(0).getString();
      rec.ts_utc_ns = static_cast<std::int64_t>(stmt.getColumn(1).getInt64());
      rec.trigger_rate_hz = stmt.getColumn(2).getDouble();
      rec.burst_count = static_cast<std::int64_t>(stmt.getColumn(3).getInt64());
      rec.temp_mean_max = stmt.getColumn(4).getDouble();
      rec.vt_mean_min = stmt.getColumn(5).getDouble();
      rec.regime = stmt.getColumn(6).getString();
      rec.summary_json = stmt.getColumn(7).getString();
      out.push_back(std::move(rec));
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("QueryDqmMetrics failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::QueryDqmAlerts(std::int64_t from_utc_ns,
                                    std::int64_t to_utc_ns,
                                    std::vector<DqmAlertRecord>& out,
                                    std::string& error_out) const {
  error_out.clear();
  out.clear();

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Statement stmt(
        *impl_->db,
        "SELECT id, ts_utc_ns, severity, alarm_type, detail_json "
        "FROM dqm_alerts "
        "WHERE ts_utc_ns >= ? AND ts_utc_ns <= ? "
        "ORDER BY ts_utc_ns ASC, id ASC;");
    stmt.bind(1, static_cast<std::int64_t>(from_utc_ns));
    stmt.bind(2, static_cast<std::int64_t>(to_utc_ns));

    while (stmt.executeStep()) {
      DqmAlertRecord rec{};
      rec.id = static_cast<std::int64_t>(stmt.getColumn(0).getInt64());
      rec.ts_utc_ns = static_cast<std::int64_t>(stmt.getColumn(1).getInt64());
      rec.severity = stmt.getColumn(2).getString();
      rec.alarm_type = stmt.getColumn(3).getString();
      rec.detail_json = stmt.getColumn(4).getString();
      out.push_back(std::move(rec));
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("QueryDqmAlerts failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::VerifyIntegrity(std::string& detail_out) const {
  detail_out.clear();

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    detail_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Statement stmt(*impl_->db, "PRAGMA integrity_check;");
    std::vector<std::string> rows;
    while (stmt.executeStep()) {
      rows.push_back(stmt.getColumn(0).getString());
    }
    if (rows.size() != 1U || rows[0] != "ok") {
      detail_out = "dqm.db PRAGMA integrity_check failed";
      return false;
    }
    detail_out = "ok";
    return true;
  } catch (const std::exception& ex) {
    detail_out = std::string("SqliteDqmStore::VerifyIntegrity exception: ") + ex.what();
    return false;
  }
}

}  // namespace muon::monitoring
