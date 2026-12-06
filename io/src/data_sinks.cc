#include "muon/io/data_sinks.hh"

#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <vector>

#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/planar_edm.hh"

namespace muon::io {

namespace {

using json = nlohmann::json;
using namespace muon::edm;

}  // namespace

std::string FormatBatchFrameSummaryJson(const BatchFrame& frame,
                                        const BatchSchema& schema,
                                        bool include_samples) {
  json j{
      {"batch_id", frame.batch_id()},
      {"seq_no", frame.seq_no()},
      {"event_key", frame.event_key()},
      {"timestamp_ns", frame.timestamp_ns()},
      {"run_id", frame.run_id()},
  };

  json counts = json::object();
  for (const auto& sp : schema.specs()) {
    if (!frame.SlotWritten(sp.slot)) {
      continue;
    }
    const auto* col = frame.RawConstSlot(sp.slot);
    if (col == nullptr) {
      continue;
    }
    counts[sp.tag] = col->RowCount();

    if (sp.type_name == Track::kTypeName) {
      const auto& tcol = frame.ConstColumn<Track>(sp.slot);
      json arr = json::array();
      for (const auto& tr : tcol.rows()) {
        arr.push_back(json{
            {"event_key", tr.event_key},
            {"trigger_id", tr.trigger_id},
            {"x0_mm", tr.x0_mm},
            {"y0_mm", tr.y0_mm},
            {"kx", tr.kx},
            {"ky", tr.ky},
            {"theta_deg", tr.theta_deg},
            {"phi_deg", tr.phi_deg},
            {"rmse_x_mm", tr.rmse_x_mm},
            {"rmse_y_mm", tr.rmse_y_mm},
            {"n_spacepoints", tr.n_spacepoints},
        });
      }
      j["tracks"] = std::move(arr);
    } else if (sp.type_name == FusedEvent::kTypeName) {
      const auto& fcol = frame.ConstColumn<FusedEvent>(sp.slot);
      json arr = json::array();
      for (const auto& fe : fcol.rows()) {
        arr.push_back(json{
            {"event_key", fe.event_key},
            {"trigger_id", fe.trigger_id},
            {"world_x0_mm", fe.world_x0_mm},
            {"world_y0_mm", fe.world_y0_mm},
            {"dir_x", fe.dir_x},
            {"dir_y", fe.dir_y},
            {"dir_z", fe.dir_z},
            {"rmse_mm", fe.rmse_mm},
            {"sensor_temp_c", fe.sensor_temp_c},
            {"sensor_pressure_kpa", fe.sensor_pressure_kpa},
        });
      }
      j["fused_events"] = std::move(arr);
    } else if (sp.type_name == VoxelCell::kTypeName) {
      const auto& vcol = frame.ConstColumn<VoxelCell>(sp.slot);
      json arr = json::array();
      const std::size_t lim = include_samples ? vcol.size() : std::min<std::size_t>(vcol.size(), 64U);
      for (std::size_t i = 0; i < lim; ++i) {
        const auto& vc = vcol[i];
        arr.push_back(json{
            {"vx", vc.vx},
            {"vy", vc.vy},
            {"vz", vc.vz},
            {"track_count", vc.track_count},
            {"total_path_mm", vc.total_path_mm},
            {"density_score", vc.density_score},
        });
      }
      j["voxels_sample"] = std::move(arr);
    } else if (sp.type_name == RunExposure::kTypeName) {
      const auto& ecol = frame.ConstColumn<RunExposure>(sp.slot);
      json arr = json::array();
      for (const auto& ex : ecol.rows()) {
        arr.push_back(json{
            {"run_id", ex.run_id},
            {"conditions_sha256", ex.conditions_sha256},
            {"total_frames", ex.total_frames},
            {"total_events", ex.total_events},
            {"total_tracks", ex.total_tracks},
        });
      }
      j["exposures"] = std::move(arr);
    }
  }
  j["column_rows"] = std::move(counts);
  return j.dump();
}

struct JsonlSummarySink::Impl {
  std::ofstream ofs{};
  const BatchSchema* schema{nullptr};
  std::uint64_t frames_written{0};
  bool open{false};
};

JsonlSummarySink::JsonlSummarySink(std::string output_path, bool include_samples)
    : output_path_(std::move(output_path)),
      include_samples_(include_samples),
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
  impl_->ofs << FormatBatchFrameSummaryJson(frame, *impl_->schema, include_samples_) << '\n';
  if (!impl_->ofs.good()) {
    error_out = "JsonlSummarySink write error on '" + output_path_ + "'";
    return false;
  }
  ++impl_->frames_written;
  return true;
}

bool JsonlSummarySink::Close(std::string& error_out) {
  if (impl_ && impl_->open) {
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
