#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "muon/io/data_sinks.hh"
#include "muon/observables/observables.hh"

namespace muon::io {

// Returns the exact list of dataset export formats compiled into this `Muon::Io` binary
// (`ADR-016` §3 Option A):
// - Always enabled: `edm`, `mcap`, `arrow`, `csv`, `json`, `svg`
// - Optional native SDKs: `parquet` (`-DMUON_WITH_ARROW=ON`), `root` (`-DMUON_WITH_ROOT=ON`)
[[nodiscard]] std::vector<std::string> CompiledExportFormats();

[[nodiscard]] bool IsExportFormatCompiled(std::string_view format) noexcept;

[[nodiscard]] std::string MimeTypeForDatasetFormat(std::string_view format);

struct DatasetExportRequest {
  std::string format{};  // "csv" | "arrow" | "json" | "svg" | "mcap" | "parquet" | "root"
  std::string output_path{};
  std::string run_id{"run_001"};
  std::string source_label{};
  std::string coordinate_frame{"detector"};
  std::string pose_source{"default"};
  std::array<double, 3> mount_rotation_deg{0.0, 0.0, 0.0};
  std::string provenance_json{};
  double live_seconds{0.0};

  // Canonical reconstructed track rows (shared by `muon-pipe export` and `muon-desktop`).
  std::vector<ArrowExportTrackRow> track_rows{};
  // Optional per-track measured charge (fC) aligned 1:1 with `track_rows` when available;
  // empty or 0.0 when charge column was not retained (never fabricated!).
  std::vector<double> track_charges_fc{};

  // Optional pre-computed `Muon::Observables` artifacts (`zenith_distribution`,
  // `spatial_residuals`, `cluster_charge`, `dut_efficiency_2d`, `directional_flux`, etc.).
  // When omitted, built-in track/zenith observables are derived directly from `track_rows`.
  std::vector<muon::observables::ObservableArtifact> observables{};

  // Optional raw WireFx3 byte stream for `.mcap` export when exporting an unrecorded buffer.
  std::vector<std::byte> raw_fx3_bytes{};
  // Optional caller-rendered SVG markup (e.g. interactive publication canvas snapshot) or
  // extra metadata JSON strings (`status_json`, `metrics_json`, `tap_sample_json`).
  std::string inline_svg{};
  std::string extra_summary_json{};
  std::string status_json{};
  std::string metrics_json{};
  std::string tap_sample_json{};
};

struct DatasetExportResult {
  bool ok{false};
  std::string format{};
  std::string output_path{};
  std::size_t bytes_written{0U};
  std::string mime_type{};
  // Populated for lightweight text formats (`svg`, `csv`, `json`) when convenient for UI blobs.
  std::string text_preview{};
  std::string error{};
};

// Unified, zero-DIY dataset & observable exporter shared across `muon-pipe export` and
// `muon-desktop` (`ADR-002`, `ADR-016` §3).
[[nodiscard]] DatasetExportResult ExportDatasetToFile(const DatasetExportRequest& req);

// Canonical 21-column track CSV writer shared by `muon-pipe export --format csv` and `ExportDatasetToFile`.
[[nodiscard]] bool WriteTracksCsvFile(const std::string& out_path,
                                      const std::vector<ArrowExportTrackRow>& rows,
                                      std::string& error_out);

}  // namespace muon::io
