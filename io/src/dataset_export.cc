#include "muon/io/dataset_export.hh"

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/edm/column_schema.hh"
#include "muon/io/mcap_io.hh"

#if defined(MUON_WITH_ROOT) && MUON_WITH_ROOT
#include <TFile.h>
#include <TH1D.h>
#include <TNamed.h>
#include <TTree.h>
#endif

#if defined(MUON_WITH_ARROW) && MUON_WITH_ARROW
#include <arrow/api.h>
#include <arrow/io/file.h>
#include <parquet/arrow/writer.h>
#include <parquet/properties.h>
#endif

namespace muon::io {

namespace {

namespace fs = std::filesystem;

constexpr double kPi = 3.14159265358979323846;

std::string CsvEscapeField(std::string_view s) {
  if (s.find_first_of(",\"\n\r") == std::string_view::npos) {
    return std::string(s);
  }
  std::string out;
  out.reserve(s.size() + 4U);
  out.push_back('"');
  for (char c : s) {
    if (c == '"') out.push_back('"');
    out.push_back(c);
  }
  out.push_back('"');
  return out;
}

bool WriteTextOrBytesFile(const fs::path& path,
                          const void* data,
                          std::size_t size,
                          std::string& error_out) {
  std::error_code ec;
  if (path.has_parent_path()) {
    fs::create_directories(path.parent_path(), ec);
  }
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    error_out = "Failed to open output file for writing: " + path.string();
    return false;
  }
  if (size > 0U && data != nullptr) {
    ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
  }
  ofs.flush();
  if (!ofs.good()) {
    error_out = "I/O error writing output file: " + path.string();
    return false;
  }
  return true;
}

// Derives standard `Muon::Observables` artifacts from `DatasetExportRequest::track_rows`
// whenever the caller has not already supplied pre-computed observables.
std::vector<muon::observables::ObservableArtifact> EnsureObservablesFromRequest(
    const DatasetExportRequest& req) {
  if (!req.observables.empty()) {
    return req.observables;
  }
  muon::edm::RegisterBuiltinEdmColumns();
  muon::observables::RegisterBuiltinObservables();

  muon::edm::BatchSchema schema;
  std::string ignore_err;
  const auto tr_slot =
      schema.DeclareColumn("tracks", muon::edm::Track::kTypeName, "export", &ignore_err);
  if (tr_slot == muon::edm::kInvalidSlotId) {
    return {};
  }

  muon::observables::ObservableSession sess;
  if (!sess.Configure({"observables.track_distributions", "observables.planar_dut_efficiency"}, {},
                      ignore_err)) {
    return {};
  }
  sess.SetFallbackLiveSeconds(req.live_seconds);
  if (!sess.Bind(schema, ignore_err)) {
    return {};
  }

  if (!req.track_rows.empty()) {
    muon::edm::BatchFrame frame(schema);
    auto& tbl = frame.MutableColumn<muon::edm::Track>(tr_slot);
    for (const auto& r : req.track_rows) {
      tbl.push_back(r.track);
    }
    frame.CommitSlotWritten(tr_slot);
    sess.Accumulate(frame);
  }

  std::vector<muon::observables::ObservableArtifact> out;
  (void)sess.Finalize(out, ignore_err);

  // If explicit per-track measured charges were captured upstream, populate `cluster_charge`
  // strictly from those measured values (never synthesizing fallback charge when empty).
  if (!req.track_charges_fc.empty()) {
    for (auto& art : out) {
      if (art.id == "cluster_charge" && !art.axes.empty() && art.axes[0].bins > 0U) {
        const std::size_t nbins = art.axes[0].bins;
        const double qmax = art.axes[0].max_value > 0.0 ? art.axes[0].max_value : 200.0;
        const double bw = qmax / static_cast<double>(nbins);
        std::vector<double> bins(nbins, 0.0);
        std::uint64_t entries = 0U;
        for (double q : req.track_charges_fc) {
          if (q > 0.0 && q < qmax) {
            const auto idx = static_cast<std::size_t>(q / bw);
            if (idx < nbins) {
              bins[idx] += 1.0;
              ++entries;
            }
          }
        }
        art.series["counts"] = std::move(bins);
        art.scalars["entries"] = static_cast<double>(entries);
      }
    }
  }
  return out;
}

const muon::observables::ObservableArtifact* FindArtifactById(
    const std::vector<muon::observables::ObservableArtifact>& arts,
    std::string_view id) {
  for (const auto& a : arts) {
    if (a.id == id) return &a;
  }
  return nullptr;
}

std::vector<double> ExtractSeriesOrZeros(
    const std::vector<muon::observables::ObservableArtifact>& arts,
    std::string_view id,
    std::string_view series_name,
    std::size_t expected_len) {
  const auto* a = FindArtifactById(arts, id);
  if (a != nullptr) {
    const auto it = a->series.find(std::string(series_name));
    if (it != a->series.end() && it->second.size() == expected_len) {
      return it->second;
    }
  }
  return std::vector<double>(expected_len, 0.0);
}

std::string BuildZenithObservablesSvg(
    const DatasetExportRequest& req,
    const std::vector<muon::observables::ObservableArtifact>& arts) {
  const auto zenith_bins = ExtractSeriesOrZeros(arts, "zenith_distribution", "counts", 30U);
  double max_bin = 1.0;
  double total_entries = 0.0;
  for (double v : zenith_bins) {
    max_bin = std::max(max_bin, v);
    total_entries += v;
  }

  std::ostringstream svg;
  svg << std::fixed << std::setprecision(2);
  svg << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"920\" height=\"520\" viewBox=\"0 0 920 520\">\n";
  svg << "  <rect width=\"920\" height=\"520\" fill=\"#ffffff\"/>\n";
  svg << "  <rect x=\"1\" y=\"1\" width=\"918\" height=\"518\" fill=\"none\" stroke=\"#cbd5e1\" stroke-width=\"1\"/>\n";
  svg << "  <text x=\"48\" y=\"34\" font-family=\"monospace\" font-size=\"14\" font-weight=\"700\" fill=\"#0f172a\">"
      << "MuonCore Observables · Reconstructed Zenith Distribution (Run " << req.run_id << ")</text>\n";
  svg << "  <text x=\"48\" y=\"54\" font-family=\"monospace\" font-size=\"11\" fill=\"#475569\">"
      << "Tracks N = " << req.track_rows.size()
      << " (binned = " << static_cast<std::uint64_t>(std::llround(total_entries))
      << ") · Frame = " << req.coordinate_frame
      << " · Live = " << req.live_seconds << " s</text>\n";

  const double plot_x = 72.0;
  const double plot_y = 76.0;
  const double plot_w = 790.0;
  const double plot_h = 376.0;
  svg << "  <rect x=\"" << plot_x << "\" y=\"" << plot_y << "\" width=\"" << plot_w
      << "\" height=\"" << plot_h << "\" fill=\"#f8fafc\" stroke=\"#94a3b8\" stroke-width=\"1\"/>\n";

  svg << "  <polyline fill=\"none\" stroke=\"#0284c7\" stroke-width=\"2\" points=\"";
  for (std::size_t i = 0; i < zenith_bins.size(); ++i) {
    const double x0 = plot_x + (static_cast<double>(i) / 30.0) * plot_w;
    const double x1 = plot_x + (static_cast<double>(i + 1U) / 30.0) * plot_w;
    const double y = plot_y + plot_h - (zenith_bins[i] / (max_bin * 1.25)) * plot_h;
    if (i == 0U) {
      svg << x0 << "," << (plot_y + plot_h) << " ";
    }
    svg << x0 << "," << y << " " << x1 << "," << y << " ";
    if (i + 1U == zenith_bins.size()) {
      svg << x1 << "," << (plot_y + plot_h);
    }
  }
  svg << "\"/>\n";

  for (int deg = 0; deg <= 90; deg += 15) {
    const double x = plot_x + (static_cast<double>(deg) / 90.0) * plot_w;
    svg << "  <line x1=\"" << x << "\" y1=\"" << (plot_y + plot_h) << "\" x2=\"" << x
        << "\" y2=\"" << (plot_y + plot_h + 6.0) << "\" stroke=\"#334155\" stroke-width=\"1\"/>\n";
    svg << "  <text x=\"" << (x - 8.0) << "\" y=\"" << (plot_y + plot_h + 22.0)
        << "\" font-family=\"monospace\" font-size=\"11\" fill=\"#334155\">" << deg << " deg</text>\n";
  }
  svg << "  <text x=\"390\" y=\"498\" font-family=\"monospace\" font-size=\"12\" fill=\"#0f172a\">Zenith Angle theta (deg)</text>\n";
  svg << "</svg>\n";
  return svg.str();
}

#if defined(MUON_WITH_ROOT) && MUON_WITH_ROOT
bool WriteNativeRootDataset(const DatasetExportRequest& req,
                            const std::vector<muon::observables::ObservableArtifact>& arts,
                            std::size_t& bytes_written_out,
                            std::string& error_out) {
  std::error_code ec;
  const fs::path p(req.output_path);
  if (p.has_parent_path()) {
    fs::create_directories(p.parent_path(), ec);
  }
  TFile rfile(req.output_path.c_str(), "RECREATE");
  if (rfile.IsZombie() || !rfile.IsOpen()) {
    error_out = "CERN ROOT TFile::Open(RECREATE) failed for '" + req.output_path + "'";
    return false;
  }

  const auto zenith_bins = ExtractSeriesOrZeros(arts, "zenith_distribution", "counts", 30U);
  const auto residual_bins = ExtractSeriesOrZeros(arts, "spatial_residuals", "counts", 36U);
  const auto charge_bins = ExtractSeriesOrZeros(arts, "cluster_charge", "counts", 40U);

  TH1D h_zenith("h_zenith", "Track Zenith Distribution;theta (deg);Tracks", 30, 0.0, 90.0);
  double zen_entries = 0.0;
  for (std::size_t i = 0; i < zenith_bins.size(); ++i) {
    h_zenith.SetBinContent(static_cast<int>(i + 1U), zenith_bins[i]);
    zen_entries += zenith_bins[i];
  }
  h_zenith.SetEntries(zen_entries);

  TH1D h_charge("h_charge", "Cluster Charge Distribution;Charge (fC);Entries", 40, 0.0, 200.0);
  double chg_entries = 0.0;
  for (std::size_t i = 0; i < charge_bins.size(); ++i) {
    h_charge.SetBinContent(static_cast<int>(i + 1U), charge_bins[i]);
    chg_entries += charge_bins[i];
  }
  h_charge.SetEntries(chg_entries);

  TH1D h_residual("h_residual", "Track Spatial Residual;Residual (mm);Entries", 36, -1.5, 1.5);
  double res_entries = 0.0;
  for (std::size_t i = 0; i < residual_bins.size(); ++i) {
    h_residual.SetBinContent(static_cast<int>(i + 1U), residual_bins[i]);
    res_entries += residual_bins[i];
  }
  h_residual.SetEntries(res_entries);

  TTree tree("tracks", "MuonCore Reconstructed Tracks");
  ULong64_t b_event_key = 0;
  UInt_t b_trigger_id = 0;
  ULong64_t b_timestamp_ns = 0;
  Double_t b_ref_z_mm = 0.0;
  Double_t b_x0_mm = 0.0;
  Double_t b_y0_mm = 0.0;
  Double_t b_kx = 0.0;
  Double_t b_ky = 0.0;
  Double_t b_theta_deg = 0.0;
  Double_t b_phi_deg = 0.0;
  Double_t b_rmse_mm = 0.0;
  Double_t b_chi2 = 0.0;
  UShort_t b_ndf = 0;
  UShort_t b_n_planes = 0;
  UChar_t b_quality_flags = 0;
  Double_t b_charge_fc = 0.0;

  tree.Branch("event_key", &b_event_key, "event_key/l");
  tree.Branch("trigger_id", &b_trigger_id, "trigger_id/i");
  tree.Branch("timestamp_ns", &b_timestamp_ns, "timestamp_ns/l");
  tree.Branch("ref_z_mm", &b_ref_z_mm, "ref_z_mm/D");
  tree.Branch("x0_mm", &b_x0_mm, "x0_mm/D");
  tree.Branch("y0_mm", &b_y0_mm, "y0_mm/D");
  tree.Branch("kx", &b_kx, "kx/D");
  tree.Branch("ky", &b_ky, "ky/D");
  tree.Branch("theta_deg", &b_theta_deg, "theta_deg/D");
  tree.Branch("phi_deg", &b_phi_deg, "phi_deg/D");
  tree.Branch("rmse_mm", &b_rmse_mm, "rmse_mm/D");
  tree.Branch("chi2", &b_chi2, "chi2/D");
  tree.Branch("ndf", &b_ndf, "ndf/s");
  tree.Branch("n_planes", &b_n_planes, "n_planes/s");
  tree.Branch("quality_flags", &b_quality_flags, "quality_flags/b");
  tree.Branch("charge_fc", &b_charge_fc, "charge_fc/D");

  for (std::size_t i = 0; i < req.track_rows.size(); ++i) {
    const auto& tr = req.track_rows[i].track;
    b_event_key = static_cast<ULong64_t>(tr.event_key);
    b_trigger_id = static_cast<UInt_t>(tr.trigger_id);
    b_timestamp_ns = static_cast<ULong64_t>(tr.t0_ns);
    b_ref_z_mm = tr.ref_z_mm;
    b_x0_mm = tr.x0_mm;
    b_y0_mm = tr.y0_mm;
    b_kx = tr.kx;
    b_ky = tr.ky;
    b_theta_deg = (tr.theta_deg > 0.0 || (tr.kx == 0.0 && tr.ky == 0.0))
                      ? tr.theta_deg
                      : (std::atan(std::hypot(tr.kx, tr.ky)) * (180.0 / kPi));
    b_phi_deg = tr.phi_deg;
    b_rmse_mm = std::hypot(tr.rmse_x_mm, tr.rmse_y_mm);
    b_chi2 = tr.chi2;
    b_ndf = tr.ndf;
    b_n_planes = static_cast<UShort_t>(tr.n_layers_x + tr.n_layers_y);
    b_quality_flags = tr.quality_flags;
    b_charge_fc = (i < req.track_charges_fc.size()) ? req.track_charges_fc[i] : 0.0;
    tree.Fill();
  }

  if (!req.provenance_json.empty()) {
    TNamed prov("muon_provenance_v1", req.provenance_json.c_str());
    prov.Write();
  }
  h_zenith.Write();
  h_charge.Write();
  h_residual.Write();
  tree.Write();
  rfile.Close();

  bytes_written_out = static_cast<std::size_t>(fs::file_size(p, ec));
  return bytes_written_out > 0U;
}
#endif

#if defined(MUON_WITH_ARROW) && MUON_WITH_ARROW
bool WriteNativeParquetDataset(const DatasetExportRequest& req,
                               std::size_t& bytes_written_out,
                               std::string& error_out) {
  std::error_code ec;
  const fs::path p(req.output_path);
  if (p.has_parent_path()) {
    fs::create_directories(p.parent_path(), ec);
  }

  arrow::UInt64Builder b_ev, b_ts, b_utc;
  arrow::UInt32Builder b_trig, b_fidx, b_ep;
  arrow::DoubleBuilder b_rz, b_x0, b_y0, b_kx, b_ky, b_th, b_ph, b_rm, b_c2;
  arrow::UInt16Builder b_ndf, b_np;
  arrow::UInt8Builder b_qf, b_fid;
  arrow::StringBuilder b_src, b_tsq;

  for (const auto& r : req.track_rows) {
    const auto& t = r.track;
    if (!b_ev.Append(t.event_key).ok() || !b_trig.Append(t.trigger_id).ok() ||
        !b_ts.Append(t.t0_ns).ok() || !b_rz.Append(t.ref_z_mm).ok() ||
        !b_x0.Append(t.x0_mm).ok() || !b_y0.Append(t.y0_mm).ok() || !b_kx.Append(t.kx).ok() ||
        !b_ky.Append(t.ky).ok() || !b_th.Append(t.theta_deg).ok() ||
        !b_ph.Append(t.phi_deg).ok() ||
        !b_rm.Append(std::hypot(t.rmse_x_mm, t.rmse_y_mm)).ok() || !b_c2.Append(t.chi2).ok() ||
        !b_ndf.Append(t.ndf).ok() ||
        !b_np.Append(static_cast<std::uint16_t>(t.n_layers_x + t.n_layers_y)).ok() ||
        !b_qf.Append(t.quality_flags).ok() || !b_fidx.Append(r.file_index).ok() ||
        !b_src.Append(r.source_file).ok() || !b_utc.Append(r.utc_timestamp_ns).ok() ||
        !b_tsq.Append(r.timestamp_quality).ok() || !b_fid.Append(t.frame_id).ok() ||
        !b_ep.Append(t.exposure_epoch_idx).ok()) {
      error_out = "Apache Arrow array builder Append failed";
      return false;
    }
  }

  std::vector<std::shared_ptr<arrow::Array>> cols(21);
  if (!b_ev.Finish(&cols[0]).ok() || !b_trig.Finish(&cols[1]).ok() ||
      !b_ts.Finish(&cols[2]).ok() || !b_rz.Finish(&cols[3]).ok() ||
      !b_x0.Finish(&cols[4]).ok() || !b_y0.Finish(&cols[5]).ok() ||
      !b_kx.Finish(&cols[6]).ok() || !b_ky.Finish(&cols[7]).ok() ||
      !b_th.Finish(&cols[8]).ok() || !b_ph.Finish(&cols[9]).ok() ||
      !b_rm.Finish(&cols[10]).ok() || !b_c2.Finish(&cols[11]).ok() ||
      !b_ndf.Finish(&cols[12]).ok() || !b_np.Finish(&cols[13]).ok() ||
      !b_qf.Finish(&cols[14]).ok() || !b_fidx.Finish(&cols[15]).ok() ||
      !b_src.Finish(&cols[16]).ok() || !b_utc.Finish(&cols[17]).ok() ||
      !b_tsq.Finish(&cols[18]).ok() || !b_fid.Finish(&cols[19]).ok() ||
      !b_ep.Finish(&cols[20]).ok()) {
    error_out = "Apache Arrow array builder Finish failed";
    return false;
  }

  auto meta = arrow::key_value_metadata({"muon.coordinate_frame", "muon.pose_source", "muon.provenance.v1"},
                                        {req.coordinate_frame, req.pose_source, req.provenance_json});
  auto schema = arrow::schema(
      {arrow::field("event_key", arrow::uint64()),
       arrow::field("trigger_id", arrow::uint32()),
       arrow::field("timestamp_ns", arrow::uint64()),
       arrow::field("ref_z_mm", arrow::float64()),
       arrow::field("x0_mm", arrow::float64()),
       arrow::field("y0_mm", arrow::float64()),
       arrow::field("kx", arrow::float64()),
       arrow::field("ky", arrow::float64()),
       arrow::field("theta_deg", arrow::float64()),
       arrow::field("phi_deg", arrow::float64()),
       arrow::field("rmse_mm", arrow::float64()),
       arrow::field("chi2", arrow::float64()),
       arrow::field("ndf", arrow::uint16()),
       arrow::field("n_planes", arrow::uint16()),
       arrow::field("quality_flags", arrow::uint8()),
       arrow::field("file_index", arrow::uint32()),
       arrow::field("source_file", arrow::utf8()),
       arrow::field("utc_timestamp_ns", arrow::uint64()),
       arrow::field("timestamp_quality", arrow::utf8()),
       arrow::field("frame_id", arrow::uint8()),
       arrow::field("exposure_epoch_idx", arrow::uint32())},
      meta);

  auto table = arrow::Table::Make(schema, cols);
  auto out_res = arrow::io::FileOutputStream::Open(req.output_path);
  if (!out_res.ok()) {
    error_out = "Apache Parquet FileOutputStream::Open failed: " + out_res.status().ToString();
    return false;
  }
  const auto arrow_props = parquet::ArrowWriterProperties::Builder().store_schema()->build();
  auto st = parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), *out_res,
                                       parquet::DEFAULT_MAX_ROW_GROUP_LENGTH,
                                       parquet::default_writer_properties(), arrow_props);
  if (!st.ok()) {
    error_out = "Apache Parquet WriteTable failed: " + st.ToString();
    return false;
  }
  (void)(*out_res)->Close();
  bytes_written_out = static_cast<std::size_t>(fs::file_size(p, ec));
  return bytes_written_out > 0U;
}
#endif

}  // namespace

std::vector<std::string> CompiledExportFormats() {
  std::vector<std::string> fmts = {"edm", "mcap", "arrow", "csv", "json", "svg"};
#if defined(MUON_WITH_ARROW) && MUON_WITH_ARROW
  fmts.emplace_back("parquet");
#endif
#if defined(MUON_WITH_ROOT) && MUON_WITH_ROOT
  fmts.emplace_back("root");
#endif
  return fmts;
}

bool IsExportFormatCompiled(std::string_view format) noexcept {
  if (format == "edm" || format == "mcap" || format == "arrow" || format == "csv" ||
      format == "json" || format == "svg") {
    return true;
  }
#if defined(MUON_WITH_ARROW) && MUON_WITH_ARROW
  if (format == "parquet") return true;
#endif
#if defined(MUON_WITH_ROOT) && MUON_WITH_ROOT
  if (format == "root") return true;
#endif
  return false;
}

std::string MimeTypeForDatasetFormat(std::string_view format) {
  if (format == "svg") return "image/svg+xml;charset=utf-8";
  if (format == "csv") return "text/csv;charset=utf-8";
  if (format == "json") return "application/json;charset=utf-8";
  if (format == "arrow") return "application/vnd.apache.arrow.file";
  if (format == "parquet") return "application/vnd.apache.parquet";
  return "application/octet-stream";
}

bool WriteTracksCsvFile(const std::string& out_path,
                        const std::vector<ArrowExportTrackRow>& rows,
                        std::string& error_out) {
  std::error_code ec;
  const fs::path p(out_path);
  if (p.has_parent_path()) {
    fs::create_directories(p.parent_path(), ec);
  }
  std::ofstream ofs(p, std::ios::out | std::ios::trunc);
  if (!ofs.is_open()) {
    error_out = "failed to open '" + out_path + "'";
    return false;
  }
  ofs << "event_key,trigger_id,timestamp_ns,ref_z_mm,x0_mm,y0_mm,kx,ky,theta_deg,phi_deg,"
         "rmse_mm,chi2,ndf,n_planes,quality_flags,file_index,source_file,utc_timestamp_ns,"
         "timestamp_quality,frame_id,exposure_epoch_idx\n";
  for (const auto& r : rows) {
    const auto& t = r.track;
    const double theta = (t.theta_deg > 0.0 || (t.kx == 0.0 && t.ky == 0.0))
                             ? t.theta_deg
                             : (std::atan(std::hypot(t.kx, t.ky)) * (180.0 / kPi));
    ofs << t.event_key << ',' << t.trigger_id << ',' << t.t0_ns << ',' << t.ref_z_mm << ','
        << t.x0_mm << ',' << t.y0_mm << ',' << t.kx << ',' << t.ky << ',' << theta << ','
        << t.phi_deg << ',' << std::hypot(t.rmse_x_mm, t.rmse_y_mm) << ',' << t.chi2 << ','
        << t.ndf << ',' << (t.n_layers_x + t.n_layers_y) << ','
        << static_cast<unsigned>(t.quality_flags) << ',' << r.file_index << ','
        << CsvEscapeField(r.source_file) << ',' << r.utc_timestamp_ns << ','
        << r.timestamp_quality << ',' << static_cast<unsigned>(t.frame_id) << ','
        << t.exposure_epoch_idx << '\n';
  }
  ofs.flush();
  if (!ofs.good()) {
    error_out = "I/O error flushing CSV '" + out_path + "'";
    return false;
  }
  return true;
}

DatasetExportResult ExportDatasetToFile(const DatasetExportRequest& req) {
  DatasetExportResult res{};
  res.format = req.format;
  res.output_path = req.output_path;
  res.mime_type = MimeTypeForDatasetFormat(req.format);

  if (req.output_path.empty()) {
    res.error = "ExportDatasetToFile requires a non-empty output_path";
    return res;
  }

  std::error_code ec;
  const fs::path out_p(req.output_path);
  if (out_p.has_parent_path()) {
    fs::create_directories(out_p.parent_path(), ec);
  }

  if (req.format == "csv") {
    if (!WriteTracksCsvFile(req.output_path, req.track_rows, res.error)) {
      return res;
    }
    res.bytes_written = static_cast<std::size_t>(fs::file_size(out_p, ec));
    if (res.bytes_written <= 256U * 1024U) {
      std::ifstream ifs(out_p, std::ios::binary);
      res.text_preview.assign(std::istreambuf_iterator<char>(ifs),
                              std::istreambuf_iterator<char>());
    }
    res.ok = true;
    return res;
  }

  if (req.format == "arrow") {
    if (!WriteTracksArrowIpcFile(req.output_path, req.track_rows, req.coordinate_frame,
                                 req.pose_source, req.mount_rotation_deg, req.provenance_json,
                                 res.error)) {
      return res;
    }
    res.bytes_written = static_cast<std::size_t>(fs::file_size(out_p, ec));
    res.ok = true;
    return res;
  }

  if (req.format == "svg") {
    const auto arts = EnsureObservablesFromRequest(req);
    const std::string svg_text =
        (!req.inline_svg.empty() && req.inline_svg.find("<svg") != std::string::npos)
            ? req.inline_svg
            : BuildZenithObservablesSvg(req, arts);
    if (!WriteTextOrBytesFile(out_p, svg_text.data(), svg_text.size(), res.error)) {
      return res;
    }
    res.bytes_written = svg_text.size();
    res.text_preview = svg_text;
    res.ok = true;
    return res;
  }

  if (req.format == "json") {
    const auto arts = EnsureObservablesFromRequest(req);
    const auto zenith_bins = ExtractSeriesOrZeros(arts, "zenith_distribution", "counts", 30U);
    const auto residual_bins = ExtractSeriesOrZeros(arts, "spatial_residuals", "counts", 36U);
    const auto charge_bins = ExtractSeriesOrZeros(arts, "cluster_charge", "counts", 40U);
    const auto dut_passes = ExtractSeriesOrZeros(arts, "dut_efficiency_2d", "passes", 400U);
    const auto dut_trials = ExtractSeriesOrZeros(arts, "dut_efficiency_2d", "trials", 400U);

    const auto obs_parsed =
        nlohmann::json::parse(muon::observables::FormatObservableArtifactsJson(arts, -1), nullptr,
                              false);

    nlohmann::json root = {
        {"schema", "muon.dataset_export.v1"},
        {"run_id", req.run_id},
        {"run_label", req.run_id},
        {"source_label", req.source_label},
        {"hardware_label", req.source_label},
        {"coordinate_frame", req.coordinate_frame},
        {"pose_source", req.pose_source},
        {"mount_rotation_deg", req.mount_rotation_deg},
        {"live_seconds", req.live_seconds},
        {"elapsed_sec", req.live_seconds},
        {"collected_tracks", req.track_rows.size()},
        {"compiled_export_formats", CompiledExportFormats()},
        {"zenith_bins_3deg_0_90", zenith_bins},
        {"residual_bins_mm", residual_bins},
        {"charge_bins_5fc_0_200", charge_bins},
        {"dut_pass_grid_20x20", dut_passes},
        {"dut_trial_grid_20x20", dut_trials},
        {"observables", obs_parsed.is_discarded() ? nlohmann::json::object() : obs_parsed},
    };
    if (!req.provenance_json.empty()) {
      const auto p = nlohmann::json::parse(req.provenance_json, nullptr, false);
      if (!p.is_discarded()) {
        root["provenance"] = p;
      }
    }
    if (!req.tap_sample_json.empty()) {
      const auto p = nlohmann::json::parse(req.tap_sample_json, nullptr, false);
      if (!p.is_discarded()) root["latest_tap_sample"] = p;
    }
    if (!req.extra_summary_json.empty()) {
      const auto p = nlohmann::json::parse(req.extra_summary_json, nullptr, false);
      if (!p.is_discarded()) root["analysis_summary"] = p;
    }
    if (!req.status_json.empty()) {
      const auto p = nlohmann::json::parse(req.status_json, nullptr, false);
      if (!p.is_discarded()) root["desktop_status"] = p;
    }
    if (!req.metrics_json.empty()) {
      const auto p = nlohmann::json::parse(req.metrics_json, nullptr, false);
      if (!p.is_discarded()) root["pipeline_metrics"] = p;
    }

    nlohmann::json tracks_arr = nlohmann::json::array();
    for (std::size_t i = 0; i < req.track_rows.size(); ++i) {
      const auto& r = req.track_rows[i];
      const auto& t = r.track;
      const double theta = (t.theta_deg > 0.0 || (t.kx == 0.0 && t.ky == 0.0))
                               ? t.theta_deg
                               : (std::atan(std::hypot(t.kx, t.ky)) * (180.0 / kPi));
      const double q_fc = (i < req.track_charges_fc.size()) ? req.track_charges_fc[i] : 0.0;
      tracks_arr.push_back({
          {"track_id", i + 1U},
          {"event_key", t.event_key},
          {"trigger_id", t.trigger_id},
          {"timestamp_ns", t.t0_ns},
          {"ref_z_mm", t.ref_z_mm},
          {"x0_mm", t.x0_mm},
          {"y0_mm", t.y0_mm},
          {"kx", t.kx},
          {"ky", t.ky},
          {"theta_deg", theta},
          {"phi_deg", t.phi_deg},
          {"chi2", t.chi2},
          {"ndf", t.ndf},
          {"n_layers", t.n_layers_x + t.n_layers_y},
          {"n_planes", t.n_layers_x + t.n_layers_y},
          {"rmse_mm", std::hypot(t.rmse_x_mm, t.rmse_y_mm)},
          {"quality_flags", t.quality_flags},
          {"frame_id", t.frame_id},
          {"exposure_epoch_idx", t.exposure_epoch_idx},
          {"charge_fc", q_fc},
      });
    }
    root["tracks"] = std::move(tracks_arr);
    const std::string text = root.dump(2) + "\n";
    if (!WriteTextOrBytesFile(out_p, text.data(), text.size(), res.error)) {
      return res;
    }
    res.bytes_written = text.size();
    if (text.size() <= 256U * 1024U) {
      res.text_preview = text;
    }
    res.ok = true;
    return res;
  }

  if (req.format == "mcap") {
    if (req.raw_fx3_bytes.empty()) {
      res.error = "Cannot export raw MCAP: no raw WireFx3 frames recorded in session";
      return res;
    }
    const fs::path tmp_dat =
        out_p.parent_path() /
        (".tmp_" + req.run_id + "_" + std::to_string(static_cast<long>(::getpid())) + ".dat");
    if (!WriteTextOrBytesFile(tmp_dat, req.raw_fx3_bytes.data(), req.raw_fx3_bytes.size(),
                              res.error)) {
      return res;
    }
    const bool converted = ConvertDatToMcap(tmp_dat.string(), req.output_path, req.run_id, 16U,
                                            res.error);
    fs::remove(tmp_dat, ec);
    if (!converted) {
      return res;
    }
    McapInspectSummary summary{};
    if (!InspectMcapFile(req.output_path, summary, res.error) || summary.byte_size == 0U ||
        summary.raw_frame_messages == 0U) {
      if (res.error.empty()) {
        res.error = "MCAP verification failed after ConvertDatToMcap";
      }
      return res;
    }
    res.bytes_written = static_cast<std::size_t>(summary.byte_size);
    res.ok = true;
    return res;
  }

  if (req.format == "parquet") {
#if defined(MUON_WITH_ARROW) && MUON_WITH_ARROW
    if (!WriteNativeParquetDataset(req, res.bytes_written, res.error)) {
      return res;
    }
    res.ok = true;
    return res;
#else
    res.error =
        "Export format 'parquet' is not compiled into this build (-DMUON_WITH_ARROW=OFF; "
        "no Apache Parquet C++ SDK linked). Use 'arrow' (official Apache Arrow IPC / Feather v2) "
        "or rebuild with -DMUON_WITH_ARROW=ON.";
    return res;
#endif
  }

  if (req.format == "root") {
#if defined(MUON_WITH_ROOT) && MUON_WITH_ROOT
    const auto arts = EnsureObservablesFromRequest(req);
    if (!WriteNativeRootDataset(req, arts, res.bytes_written, res.error)) {
      return res;
    }
    res.ok = true;
    return res;
#else
    res.error =
        "Export format 'root' is not compiled into this build (-DMUON_WITH_ROOT=OFF; "
        "no CERN ROOT SDK linked). Rebuild with -DMUON_WITH_ROOT=ON to enable native TFile/TTree.";
    return res;
#endif
  }

  res.error = "Unsupported export format: '" + req.format + "'";
  return res;
}

}  // namespace muon::io
