#include "muon/io/data_sinks.hh"

#include <algorithm>
#include <fstream>
#include <limits>
#include <mutex>
#include <nlohmann/json.hpp>
#include <unordered_set>
#include <vector>

#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/reflection.hh"

namespace muon::io {

namespace {

using json = nlohmann::json;
using namespace muon::edm;

class JsonReflectedRowVisitor final : public ReflectedRowVisitor {
 public:
  explicit JsonReflectedRowVisitor() : rows_(json::array()) {}

  void BeginRow(std::size_t /*row_index*/) override { cur_ = json::object(); }
  void VisitBool(const char* name, bool value) override { cur_[name] = value; }
  void VisitChar(const char* name, char value) override {
    cur_[name] = std::string(1U, value);
  }
  void VisitInt64(const char* name, std::int64_t value) override { cur_[name] = value; }
  void VisitUint64(const char* name, std::uint64_t value) override { cur_[name] = value; }
  void VisitDouble(const char* name, double value) override { cur_[name] = value; }
  void VisitString(const char* name, std::string_view value) override { cur_[name] = value; }
  void VisitOneToOne(const char* name, std::uint32_t index) override {
    if (index == kInvalidIndex) {
      cur_[name] = nullptr;
    } else {
      cur_[name] = index;
    }
  }
  void VisitOneToMany(const char* name,
                      std::uint32_t offset,
                      std::uint32_t count) override {
    cur_[name] = json{{"offset", offset}, {"count", count}};
  }
  void EndRow(std::size_t /*row_index*/) override { rows_.push_back(std::move(cur_)); }

  [[nodiscard]] json TakeRows() { return std::move(rows_); }

 private:
  json rows_;
  json cur_{};
};

json BuildReflectedRows(const ITableColumn& col, std::size_t max_rows) {
  JsonReflectedRowVisitor visitor;
  col.VisitRows(max_rows, visitor);
  return visitor.TakeRows();
}

std::size_t RowLimitForColumn(const ColumnSpec& sp,
                              std::size_t row_count,
                              bool include_samples,
                              bool explicit_filter) {
  if (include_samples || explicit_filter) {
    return row_count;
  }
  if (sp.type_name == VoxelCell::kTypeName) {
    return std::min<std::size_t>(row_count, 64U);
  }
  if (sp.type_name == Track::kTypeName || sp.type_name == FusedEvent::kTypeName ||
      sp.type_name == RunExposure::kTypeName || sp.type_name == EventHeader::kTypeName ||
      sp.type_name == Cluster1D::kTypeName || sp.type_name == SpacePoint::kTypeName ||
      sp.type_name == TpcHit3D::kTypeName || sp.type_name == AuxSensorSample::kTypeName) {
    return row_count;
  }
  return std::min<std::size_t>(row_count, 64U);
}

}  // namespace

std::string FormatBatchColumnJson(const BatchFrame& frame,
                                  const ColumnSpec& spec,
                                  std::size_t max_rows) {
  if (!frame.SlotWritten(spec.slot)) {
    return "{}";
  }
  const auto* col = frame.RawConstSlot(spec.slot);
  if (col == nullptr) {
    return "{}";
  }
  const std::size_t rc = col->RowCount();
  const std::size_t lim = (max_rows == 0U) ? rc : std::min(rc, max_rows);
  json out{
      {"tag", spec.tag},
      {"type", spec.type_name},
      {"count", rc},
      {"rows", BuildReflectedRows(*col, lim)},
  };
  return out.dump();
}

std::string FormatBatchFrameSummaryJson(const BatchFrame& frame,
                                        const BatchSchema& schema,
                                        bool include_samples,
                                        const std::vector<std::string>& columns_filter) {
  json j{
      {"batch_id", frame.batch_id()},
      {"seq_no", frame.seq_no()},
      {"event_key", frame.event_key()},
      {"timestamp_ns", frame.timestamp_ns()},
      {"run_id", frame.run_id()},
  };

  std::unordered_set<std::string> filter_set(columns_filter.begin(), columns_filter.end());
  const bool has_filter = !filter_set.empty();

  json counts = json::object();
  json columns_obj = json::object();
  bool tracks_locked_primary = false;
  bool fused_locked_primary = false;
  bool exp_locked_primary = false;

  for (const auto& sp : schema.specs()) {
    if (has_filter && filter_set.count(sp.tag) == 0U) {
      continue;
    }
    if (!frame.SlotWritten(sp.slot)) {
      continue;
    }
    const auto* col = frame.RawConstSlot(sp.slot);
    if (col == nullptr) {
      continue;
    }
    const std::size_t rc = col->RowCount();
    counts[sp.tag] = rc;

    const std::size_t lim = RowLimitForColumn(sp, rc, include_samples, has_filter);
    json rows_json = BuildReflectedRows(*col, lim);
    columns_obj[sp.tag] = json{
        {"type", sp.type_name},
        {"count", rc},
        {"rows", rows_json},
    };

    // Preserve top-level keys without later columns clobbering primary keys.
    if (sp.type_name == Track::kTypeName) {
      const bool is_pref = (sp.tag == "tracks" || sp.tag == "tracks.world");
      if (!j.contains("tracks") || (!tracks_locked_primary && is_pref)) {
        j["tracks"] = std::move(rows_json);
        if (sp.tag == "tracks") {
          tracks_locked_primary = true;
        }
      }
    } else if (sp.type_name == FusedEvent::kTypeName) {
      const bool is_pref = (sp.tag == "events.fused");
      if (!j.contains("fused_events") || (!fused_locked_primary && is_pref)) {
        j["fused_events"] = std::move(rows_json);
        if (is_pref) {
          fused_locked_primary = true;
        }
      }
    } else if (sp.type_name == VoxelCell::kTypeName) {
      if (!j.contains("voxels_sample")) {
        j["voxels_sample"] = std::move(rows_json);
      }
    } else if (sp.type_name == RunExposure::kTypeName) {
      const bool is_pref = (sp.tag == "exposures");
      if (!j.contains("exposures") || (!exp_locked_primary && is_pref)) {
        j["exposures"] = std::move(rows_json);
        if (is_pref) {
          exp_locked_primary = true;
        }
      }
    }
  }
  j["column_rows"] = std::move(counts);
  j["columns"] = std::move(columns_obj);
  return j.dump();
}

struct JsonlSummarySink::Impl {
  std::ofstream ofs{};
  const BatchSchema* schema{nullptr};
  std::uint64_t frames_written{0};
  std::string provenance_json{};
  bool open{false};
};

void JsonlSummarySink::SetProvenanceJson(std::string provenance_json) {
  if (impl_) {
    impl_->provenance_json = std::move(provenance_json);
  }
}

JsonlSummarySink::JsonlSummarySink(std::string output_path,
                                   bool include_samples,
                                   std::vector<std::string> columns_filter)
    : output_path_(std::move(output_path)),
      include_samples_(include_samples),
      columns_filter_(std::move(columns_filter)),
      impl_(std::make_unique<Impl>()) {}

JsonlSummarySink::~JsonlSummarySink() {
  std::string err;
  (void)Close(err);
}

bool JsonlSummarySink::Open(const BatchSchema& schema, std::string& error_out) {
  impl_->schema = &schema;
  impl_->ofs.open(output_path_, std::ios::out | std::ios::trunc);
  if (!impl_->ofs.is_open()) {
    error_out = "JsonlSummarySink: failed to open '" + output_path_ + "'";
    return false;
  }
  impl_->frames_written = 0U;
  impl_->open = true;
  return true;
}

bool JsonlSummarySink::Consume(const BatchFrame& frame, std::string& error_out) {
  if (!impl_->open || impl_->schema == nullptr) {
    error_out = "JsonlSummarySink not open";
    return false;
  }
  impl_->ofs << FormatBatchFrameSummaryJson(frame, *impl_->schema, include_samples_,
                                            columns_filter_)
             << '\n';
  if (!impl_->ofs.good()) {
    error_out = "JsonlSummarySink write error on '" + output_path_ + "'";
    return false;
  }
  ++impl_->frames_written;
  return true;
}

bool JsonlSummarySink::Close(std::string& error_out) {
  if (impl_ && impl_->open) {
    if (!impl_->provenance_json.empty()) {
      try {
        json pj = json::parse(impl_->provenance_json);
        json wrap{{"record_type", "muon.provenance.v1"}, {"provenance", std::move(pj)}};
        impl_->ofs << wrap.dump() << '\n';
      } catch (...) {
      }
    }
    impl_->ofs.flush();
    const bool ok = impl_->ofs.good();
    impl_->ofs.close();
    impl_->open = false;
    if (!ok) {
      error_out = "JsonlSummarySink flush error";
      return false;
    }
  }
  return true;
}

std::uint64_t JsonlSummarySink::frames_written() const noexcept {
  return impl_ ? impl_->frames_written : 0U;
}

struct CsvMetricsSink::Impl {
  std::mutex mu{};
  std::vector<muon::pipeline::StageMetricsSnapshot> snaps{};
};

CsvMetricsSink::CsvMetricsSink(std::string csv_path)
    : csv_path_(std::move(csv_path)), impl_(std::make_unique<Impl>()) {}

CsvMetricsSink::~CsvMetricsSink() {
  std::string err;
  (void)Flush(err);
}

void CsvMetricsSink::OnStageMetrics(const muon::pipeline::StageMetricsSnapshot& snap) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->snaps.push_back(snap);
}

void CsvMetricsSink::OnTapFrame(std::string_view /*stage_id*/, const FrameLease& /*lease*/) {}

bool CsvMetricsSink::Flush(std::string& error_out) {
  std::vector<muon::pipeline::StageMetricsSnapshot> copy;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->snaps.empty()) {
      return true;
    }
    copy = impl_->snaps;
    impl_->snaps.clear();
  }
  return WriteMetricsSnapshotsCsv(csv_path_, copy, error_out);
}

bool WriteMetricsSnapshotsCsv(
    const std::string& csv_path,
    const std::vector<muon::pipeline::StageMetricsSnapshot>& snaps,
    std::string& error_out) {
  std::ofstream ofs(csv_path, std::ios::out | std::ios::trunc);
  if (!ofs.is_open()) {
    error_out = "Failed to open metrics CSV: " + csv_path;
    return false;
  }
  ofs << "stage_id,stage_type,mode,frames_in,frames_out,rows_in,rows_out,errors,"
      << "tap_received,tap_delivered,tap_dropped,latency_ns_sum,latency_ns_max,physics_hist_entries\n";
  for (const auto& s : snaps) {
    std::uint64_t hist_entries = 0U;
    for (const auto& h : s.physics_hists) {
      hist_entries += h.entries;
    }
    ofs << s.stage_id << ',' << s.stage_type << ','
        << muon::pipeline::MetricsModeName(s.mode) << ',' << s.frames_in << ',' << s.frames_out
        << ',' << s.rows_in << ',' << s.rows_out << ',' << s.errors << ',' << s.tap_received
        << ',' << s.tap_delivered << ',' << s.tap_dropped << ',' << s.latency_ns_sum << ','
        << s.latency_ns_max << ',' << hist_entries << '\n';
  }
  ofs.flush();
  return ofs.good();
}

}  // namespace muon::io
