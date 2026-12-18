#include "muon/conditions/detector_geometry.hh"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/conditions/detector_alignment.hh"
#include "muon/conditions/layer_tuning_profile.hh"
#include "muon/conditions/tabular_csv.hh"

namespace muon::conditions {
namespace {

constexpr double kPi = 3.14159265358979323846;

bool FileExists(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool DirExists(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string Trim(std::string s) {
  auto is_ws = [](unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  };
  while (!s.empty() && is_ws(static_cast<unsigned char>(s.front()))) {
    s.erase(s.begin());
  }
  while (!s.empty() && is_ws(static_cast<unsigned char>(s.back()))) {
    s.pop_back();
  }
  return s;
}

std::vector<std::string> SplitCsvLine(const std::string& line) {
  std::vector<std::string> out;
  std::stringstream ss(line);
  std::string cell;
  while (std::getline(ss, cell, ',')) {
    out.push_back(Trim(cell));
  }
  return out;
}

bool ParseInt(const std::string& s, std::int32_t& out) {
  try {
    std::size_t idx = 0;
    const std::string t = Trim(s);
    if (t.empty()) {
      return false;
    }
    const long v = std::stol(t, &idx, 10);
    if (idx != t.size()) {
      return false;
    }
    out = static_cast<std::int32_t>(v);
    return true;
  } catch (...) {
    return false;
  }
}

bool LoadTextMatrixDoubles(const std::string& path, std::vector<double>& values) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return false;
  }
  values.clear();
  std::string token;
  while (ifs >> token) {
    double v = 0.0;
    if (ParseDoubleClassic(token, v)) {
      values.push_back(v);
    }
  }
  return true;
}

void ApplyEulerDeg(double rx_deg,
                   double ry_deg,
                   double rz_deg,
                   double& x,
                   double& y,
                   double& z) noexcept {
  const double to_rad = kPi / 180.0;
  if (rx_deg != 0.0) {
    const double a = rx_deg * to_rad;
    const double c = std::cos(a);
    const double s = std::sin(a);
    const double ny = c * y - s * z;
    const double nz = s * y + c * z;
    y = ny;
    z = nz;
  }
  if (ry_deg != 0.0) {
    const double a = ry_deg * to_rad;
    const double c = std::cos(a);
    const double s = std::sin(a);
    const double nx = c * x + s * z;
    const double nz = -s * x + c * z;
    x = nx;
    z = nz;
  }
  if (rz_deg != 0.0) {
    const double a = rz_deg * to_rad;
    const double c = std::cos(a);
    const double s = std::sin(a);
    const double nx = c * x - s * y;
    const double ny = s * x + c * y;
    x = nx;
    y = ny;
  }
}

}  // namespace

void DetectorGeometry::ComputeDefaultZones(LayerGeom& lg) noexcept {
  const double half_x = 0.5 * std::max(1.0, lg.size_x_mm);
  const double half_y = 0.5 * std::max(1.0, lg.size_y_mm);
  const double px = (lg.x_plane.width_mm > 0.0) ? lg.x_plane.width_mm : 1.6;
  const double py = (lg.y_plane.width_mm > 0.0) ? lg.y_plane.width_mm : 1.6;
  const double fid_inset_x = std::min(half_x * 0.25, std::max(2.0 * px, 3.2));
  const double fid_inset_y = std::min(half_y * 0.25, std::max(2.0 * py, 3.2));
  const double core_inset_x = std::min(half_x * 0.35, std::max(15.0, 3.0 * lg.drift_gap_mm));
  const double core_inset_y = std::min(half_y * 0.35, std::max(15.0, 3.0 * lg.drift_gap_mm));

  if (!lg.has_zones) {
    lg.readout_box_mm = Box2dMm{-half_x, half_x, -half_y, half_y};
    if (lg.has_hitrange) {
      lg.fiducial_box_mm =
          Box2dMm{lg.hit_min_x_mm, lg.hit_max_x_mm, lg.hit_min_y_mm, lg.hit_max_y_mm};
    } else {
      lg.fiducial_box_mm =
          Box2dMm{-half_x + fid_inset_x, half_x - fid_inset_x, -half_y + fid_inset_y,
                  half_y - fid_inset_y};
    }
    lg.calib_core_box_mm = Box2dMm{
        std::max(lg.fiducial_box_mm.min_x_mm + 4.0, -half_x + core_inset_x),
        std::min(lg.fiducial_box_mm.max_x_mm - 4.0, half_x - core_inset_x),
        std::max(lg.fiducial_box_mm.min_y_mm + 4.0, -half_y + core_inset_y),
        std::min(lg.fiducial_box_mm.max_y_mm - 4.0, half_y - core_inset_y),
    };
    lg.has_zones = true;
  }
  lg.has_hitrange = true;
  lg.hit_min_x_mm = lg.fiducial_box_mm.min_x_mm;
  lg.hit_max_x_mm = lg.fiducial_box_mm.max_x_mm;
  lg.hit_min_y_mm = lg.fiducial_box_mm.min_y_mm;
  lg.hit_max_y_mm = lg.fiducial_box_mm.max_y_mm;

  if (lg.variant_id.empty()) {
    if (lg.subdet_kind == 1U) {
      lg.variant_id = "tpc_proto";
    } else if (std::fabs(px - 0.4) < 0.05 && lg.n_strips_x == 384U) {
      lg.variant_id = "0.4x384";
      if (std::fabs(lg.mcs_sigma_mm - 0.15) < 1e-6) {
        lg.mcs_sigma_mm = 0.05;
      }
      if (lg.drift_broadening_mm_per_slope <= 0.0) {
        lg.drift_broadening_mm_per_slope = 0.25;
      }
    } else if (std::fabs(px - 0.8) < 0.05 && lg.n_strips_x == 512U) {
      lg.variant_id = "0.8x512";
      if (lg.drift_broadening_mm_per_slope <= 0.0) {
        lg.drift_broadening_mm_per_slope = 0.38;
      }
    } else if (std::fabs(px - 1.0) < 0.05 && lg.n_strips_x == 384U) {
      lg.variant_id = "1.0x384";
    } else if (std::fabs(px - 1.6) < 0.05 && lg.n_strips_x == 256U) {
      lg.variant_id = "1.6x256";
    } else {
      lg.variant_id = "planar_custom";
    }
  }
}

DetectorGeometry DetectorGeometry::MakeDefaultShentie() {
  DetectorGeometry geom;
  geom.detector_model_ = "shentie";
  const std::array<double, 3> zs = {150.0, 0.0, -147.0};
  geom.layers_.resize(3U);
  for (std::size_t i = 0; i < 3U; ++i) {
    auto& l = geom.layers_[i];
    l.layer = static_cast<std::int8_t>(i);
    l.variant_id = "1.6x256";
    l.z_mm = zs[i];
    l.n_strips_x = 256U;
    l.n_strips_y = 256U;
    l.size_x_mm = 409.6;
    l.size_y_mm = 409.6;
    l.drift_gap_mm = 5.0;
    l.mcs_sigma_mm = 0.15;
    l.ref_mesh_hv_v = 880.0;
    l.mpv_charge_fc = 45.0;
    l.x_plane = PlaneGeom{l.layer, 'X', static_cast<std::int16_t>(i), 1, i != 2U, 15, 1.6,
                          -204.0, zs[i], 256U};
    l.y_plane = PlaneGeom{l.layer, 'Y', static_cast<std::int16_t>(i), 0, true, 15, 1.6, -204.0,
                          zs[i], 256U};
    l.has_hitrange = true;
    l.hit_min_x_mm = -200.0;
    l.hit_max_x_mm = 200.0;
    l.hit_min_y_mm = -200.0;
    l.hit_max_y_mm = 200.0;
    ComputeDefaultZones(l);
  }
  return geom;
}

DetectorGeometry DetectorGeometry::MakeDefaultNankeda() {
  DetectorGeometry geom;
  geom.detector_model_ = "nankeda";
  const std::array<double, 4> zs = {154.0, 89.0, -89.0, -154.0};
  geom.layers_.resize(4U);
  for (std::size_t i = 0; i < 4U; ++i) {
    auto& l = geom.layers_[i];
    l.layer = static_cast<std::int8_t>(i);
    l.variant_id = "0.4x384";
    l.z_mm = zs[i];
    l.n_strips_x = 384U;
    l.n_strips_y = 384U;
    l.size_x_mm = 153.6;
    l.size_y_mm = 153.6;
    l.drift_gap_mm = 5.0;
    l.mcs_sigma_mm = 0.15;
    l.ref_mesh_hv_v = 880.0;
    l.mpv_charge_fc = 45.0;
    l.x_plane = PlaneGeom{l.layer, 'X', static_cast<std::int16_t>(i), 0, true, 15, 0.4, -76.6,
                          zs[i], 384U};
    l.y_plane = PlaneGeom{l.layer, 'Y', static_cast<std::int16_t>(i), 1, true, 15, 0.4, -76.6,
                          zs[i], 384U};
    l.has_hitrange = true;
    l.hit_min_x_mm = -73.0;
    l.hit_max_x_mm = 73.0;
    l.hit_min_y_mm = -73.0;
    l.hit_max_y_mm = 73.0;
    ComputeDefaultZones(l);
  }
  return geom;
}

bool DetectorGeometry::LoadFromJson(std::string_view json_text,
                                    DetectorGeometry& out,
                                    std::string& error_out) {
  error_out.clear();
  try {
    const auto j = nlohmann::json::parse(json_text.begin(), json_text.end());
    DetectorGeometry geom;
    geom.detector_model_ = j.value("detector_model", std::string("mixed"));
    geom.geometry_epoch_id_ = j.value("geometry_epoch_id", 1ULL);
    if (j.contains("site_origin_mm") && j["site_origin_mm"].is_array() &&
        j["site_origin_mm"].size() == 3U) {
      for (std::size_t k = 0; k < 3U; ++k) {
        geom.site_origin_mm_[k] = j["site_origin_mm"][k].get<double>();
      }
    }
    if (j.contains("site_rotation_deg") && j["site_rotation_deg"].is_array() &&
        j["site_rotation_deg"].size() == 3U) {
      for (std::size_t k = 0; k < 3U; ++k) {
        geom.site_rotation_deg_[k] = j["site_rotation_deg"][k].get<double>();
      }
    }
    if (!j.contains("layers") || !j["layers"].is_array() || j["layers"].empty()) {
      error_out = "detector_geometry JSON missing non-empty 'layers' array";
      return false;
    }
    geom.layers_.reserve(j["layers"].size());
    for (const auto& lj : j["layers"]) {
      LayerGeom lg{};
      lg.layer = static_cast<std::int8_t>(lj.at("layer").get<int>());
      const std::string role_str = lj.value("role", std::string("tracker"));
      if (!ParseLayerRole(role_str, lg.role)) {
        error_out = "detector_geometry JSON invalid layer role '" + role_str +
                    "' (expected 'tracker' or 'dut')";
        return false;
      }
      lg.variant_id = lj.value("variant_id", std::string{});
      const std::string sk = lj.value("subdet_kind", std::string("planar_strip"));
      lg.subdet_kind = (sk == "tpc_pad") ? 1U : ((sk == "pixel") ? 2U : 0U);
      lg.z_mm = lj.at("z_mm").get<double>();

      // Variant defaults when pitch/strip counts are omitted.
      std::uint32_t def_n = 256U;
      double def_p = 1.6;
      if (lg.variant_id == "0.4x384") {
        def_n = 384U;
        def_p = 0.4;
      } else if (lg.variant_id == "0.8x512") {
        def_n = 512U;
        def_p = 0.8;
      } else if (lg.variant_id == "1.0x384") {
        def_n = 384U;
        def_p = 1.0;
      } else if (lg.variant_id == "1.6x256") {
        def_n = 256U;
        def_p = 1.6;
      }
      lg.n_strips_x = lj.value("n_strips_x", def_n);
      lg.n_strips_y = lj.value("n_strips_y", def_n);
      const double px = lj.value("pitch_x_mm", def_p);
      const double py = lj.value("pitch_y_mm", def_p);
      lg.size_x_mm = static_cast<double>(lg.n_strips_x) * px;
      lg.size_y_mm = static_cast<double>(lg.n_strips_y) * py;
      lg.drift_gap_mm = lj.value("drift_gap_mm", 5.0);
      const double default_mcs = (std::max(px, py) <= 0.6) ? 0.05 : 0.15;
      lg.mcs_sigma_mm = lj.value("mcs_sigma_mm", default_mcs);
      lg.ref_mesh_hv_v = lj.value("ref_mesh_hv_v", 880.0);
      lg.mpv_charge_fc = lj.value("mpv_charge_fc", 45.0);

      const double off_x = lj.value("offset_x_mm", -0.5 * lg.size_x_mm + 0.5 * px);
      const double off_y = lj.value("offset_y_mm", -0.5 * lg.size_y_mm + 0.5 * py);
      const int lsb = lj.value("lsb", 15);
      lg.x_plane = PlaneGeom{lg.layer,
                             'X',
                             static_cast<std::int16_t>(lj.value("link_x", static_cast<int>(lg.layer))),
                             static_cast<std::int16_t>(lj.value("idx_x", 0)),
                             lj.value("is_pos_x", true),
                             lsb,
                             px,
                             off_x,
                             lg.z_mm,
                             lg.n_strips_x};
      lg.y_plane = PlaneGeom{lg.layer,
                             'Y',
                             static_cast<std::int16_t>(lj.value("link_y", static_cast<int>(lg.layer))),
                             static_cast<std::int16_t>(lj.value("idx_y", 1)),
                             lj.value("is_pos_y", true),
                             lsb,
                             py,
                             off_y,
                             lg.z_mm,
                             lg.n_strips_y};

      ComputeDefaultZones(lg);
      auto load_box = [&](const char* key, Box2dMm& dst) {
        if (lj.contains(key) && lj[key].is_array() && lj[key].size() == 4U) {
          dst.min_x_mm = lj[key][0].get<double>();
          dst.max_x_mm = lj[key][1].get<double>();
          dst.min_y_mm = lj[key][2].get<double>();
          dst.max_y_mm = lj[key][3].get<double>();
        }
      };
      load_box("readout_box_mm", lg.readout_box_mm);
      load_box("fiducial_box_mm", lg.fiducial_box_mm);
      load_box("calib_core_box_mm", lg.calib_core_box_mm);
      lg.hit_min_x_mm = lg.fiducial_box_mm.min_x_mm;
      lg.hit_max_x_mm = lg.fiducial_box_mm.max_x_mm;
      lg.hit_min_y_mm = lg.fiducial_box_mm.min_y_mm;
      lg.hit_max_y_mm = lg.fiducial_box_mm.max_y_mm;
      geom.layers_.push_back(std::move(lg));
    }
    std::sort(geom.layers_.begin(), geom.layers_.end(),
              [](const LayerGeom& a, const LayerGeom& b) { return a.layer < b.layer; });
    out = std::move(geom);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("detector_geometry JSON parse error: ") + ex.what();
    return false;
  }
}

bool DetectorGeometry::LoadFromJsonFile(const std::string& json_path,
                                        DetectorGeometry& out,
                                        std::string& error_out) {
  std::ifstream ifs(json_path);
  if (!ifs.is_open()) {
    error_out = "failed to open detector_geometry JSON '" + json_path + "'";
    return false;
  }
  const std::string text((std::istreambuf_iterator<char>(ifs)),
                         std::istreambuf_iterator<char>());
  return LoadFromJson(text, out, error_out);
}

bool DetectorGeometry::LoadFromLegacySiteDir(const std::string& site_dir,
                                             DetectorGeometry& out,
                                             std::string& error_out) {
  DetectorGeometry geom;
  const std::string sys_path = site_dir + "/system.json";
  std::uint32_t layer_nr = 0U;
  if (FileExists(sys_path)) {
    std::ifstream ifs(sys_path);
    if (!ifs.is_open()) {
      error_out = "failed to open " + sys_path;
      return false;
    }
    try {
      const auto j = nlohmann::json::parse(ifs);
      if (j.contains("geometry") && j["geometry"].is_object()) {
        const auto& g = j["geometry"];
        if (g.contains("layer_nr") && g["layer_nr"].is_number_unsigned()) {
          layer_nr = g["layer_nr"].get<std::uint32_t>();
        }
        if (g.contains("origin") && g["origin"].is_array() && g["origin"].size() == 3U) {
          for (std::size_t k = 0; k < 3U; ++k) {
            geom.site_origin_mm_[k] = g["origin"][k].get<double>();
          }
        }
        if (g.contains("rotation") && g["rotation"].is_array() && g["rotation"].size() == 3U) {
          for (std::size_t k = 0; k < 3U; ++k) {
            geom.site_rotation_deg_[k] = g["rotation"][k].get<double>();
          }
        }
        if (layer_nr > 0U) {
          geom.layers_.resize(layer_nr);
          for (std::uint32_t l = 0; l < layer_nr; ++l) {
            geom.layers_[l].layer = static_cast<std::int8_t>(l);
          }
        }
        if (g.contains("layer_position") && g["layer_position"].is_array()) {
          for (std::size_t l = 0; l < g["layer_position"].size() && l < geom.layers_.size(); ++l) {
            if (g["layer_position"][l].is_array() && g["layer_position"][l].size() >= 3U) {
              geom.layers_[l].z_mm = g["layer_position"][l][2].get<double>();
            }
          }
        }
        if (g.contains("layer_size") && g["layer_size"].is_array()) {
          for (std::size_t l = 0; l < g["layer_size"].size() && l < geom.layers_.size(); ++l) {
            if (g["layer_size"][l].is_array() && g["layer_size"][l].size() >= 2U) {
              geom.layers_[l].size_x_mm = g["layer_size"][l][0].get<double>();
              geom.layers_[l].size_y_mm = g["layer_size"][l][1].get<double>();
            }
          }
        }
        if (g.contains("layer_cells") && g["layer_cells"].is_array()) {
          for (std::size_t l = 0; l < geom.layers_.size(); ++l) {
            const std::size_t src =
                (l < g["layer_cells"].size()) ? l : (g["layer_cells"].size() - 1U);
            if (!g["layer_cells"].empty() && g["layer_cells"][src].is_array() &&
                g["layer_cells"][src].size() >= 2U) {
              geom.layers_[l].n_strips_x = g["layer_cells"][src][0].get<std::uint32_t>();
              geom.layers_[l].n_strips_y = g["layer_cells"][src][1].get<std::uint32_t>();
            }
          }
        }
      }
    } catch (const std::exception& ex) {
      error_out = std::string("system.json parse error: ") + ex.what();
      return false;
    }
  }

  // Fallback / override z_position.csv if present.
  const std::string z_path = site_dir + "/z_position.csv";
  if (FileExists(z_path)) {
    std::ifstream zfs(z_path);
    std::string line;
    if (std::getline(zfs, line)) {
      const auto cells = SplitCsvLine(line);
      if (geom.layers_.size() < cells.size()) {
        const std::size_t old_n = geom.layers_.size();
        geom.layers_.resize(cells.size());
        for (std::size_t l = old_n; l < cells.size(); ++l) {
          geom.layers_[l].layer = static_cast<std::int8_t>(l);
        }
      }
      for (std::size_t l = 0; l < cells.size(); ++l) {
        double zv = 0.0;
        if (ParseDoubleClassic(cells[l], zv)) {
          geom.layers_[l].z_mm = zv;
        }
      }
    }
  }

  if (geom.layers_.empty()) {
    error_out = "no detector layers configured in " + site_dir;
    return false;
  }

  // Parse link_mapping.csv.
  const std::string link_path = site_dir + "/link_mapping.csv";
  if (!FileExists(link_path)) {
    error_out = "missing link_mapping.csv in " + site_dir;
    return false;
  }
  {
    std::ifstream lfs(link_path);
    std::string header_line;
    if (!std::getline(lfs, header_line)) {
      error_out = "empty link_mapping.csv";
      return false;
    }
    const auto headers = SplitCsvLine(header_line);
    bool has_is_pos = false;
    for (const auto& h : headers) {
      if (h == "is_pos") {
        has_is_pos = true;
      }
    }
    std::string line;
    while (std::getline(lfs, line)) {
      line = Trim(line);
      if (line.empty()) {
        continue;
      }
      const auto cols = SplitCsvLine(line);
      if (cols.size() < (has_is_pos ? 8U : 7U)) {
        continue;
      }
      std::int32_t link = -1;
      std::int32_t idx = -1;
      std::int32_t layer = -1;
      std::int32_t is_x = -1;
      std::int32_t is_pos = 1;
      std::int32_t lsb = 15;
      double width = 1.6;
      double offset = 0.0;
      if (!ParseInt(cols[0], link) || !ParseInt(cols[1], idx) || !ParseInt(cols[2], layer) ||
          !ParseInt(cols[3], is_x)) {
        continue;
      }
      if (layer < 0 || static_cast<std::size_t>(layer) >= geom.layers_.size()) {
        continue;
      }
      std::size_t next_col = 4U;
      if (has_is_pos) {
        if (!ParseInt(cols[next_col++], is_pos)) {
          is_pos = 1;
        }
      }
      if (!ParseInt(cols[next_col++], lsb)) {
        lsb = 15;
      }
      if (!ParseDoubleClassic(cols[next_col++], width)) {
        width = 1.6;
      }
      if (!ParseDoubleClassic(cols[next_col++], offset)) {
        offset = 0.0;
      }
      auto& lg = geom.layers_[static_cast<std::size_t>(layer)];
      PlaneGeom pg;
      pg.layer = static_cast<std::int8_t>(layer);
      pg.axis = (is_x == 1) ? 'X' : 'Y';
      pg.link = static_cast<std::int16_t>(link);
      pg.idx = static_cast<std::int16_t>(idx);
      pg.is_pos = (is_pos != 0);
      pg.lsb = lsb;
      pg.width_mm = width;
      pg.offset_mm = offset;
      pg.z_mm = lg.z_mm;
      pg.n_strips = (pg.axis == 'X') ? lg.n_strips_x : lg.n_strips_y;
      if (pg.axis == 'X') {
        lg.x_plane = pg;
      } else {
        lg.y_plane = pg;
      }
    }
  }

  // Legacy alignmentbase.{csv,txt} and rotatebase.{csv,txt} are intentionally NOT loaded:
  // legacy site configs can contain stale or wrong-convention alignment parameters.
  // Nominal mechanical geometry (alignment_params = 0, rotation_3x3 = I) is the authoritative
  // base survey, and v3 CosmicTrackAligner (`detector_alignment` IOV) provides the sole
  // authoritative internal layer alignment.

  // Optional fiducial detector_hitrange/{0..N}.{csv,txt} or detector_hitrange.{csv,txt}.
  std::vector<double> global_hr;
  if (FileExists(site_dir + "/detector_hitrange.csv")) {
    LoadTextMatrixDoubles(site_dir + "/detector_hitrange.csv", global_hr);
  } else if (FileExists(site_dir + "/detector_hitrange.txt")) {
    LoadTextMatrixDoubles(site_dir + "/detector_hitrange.txt", global_hr);
  }
  for (std::size_t l = 0; l < geom.layers_.size(); ++l) {
    std::vector<double> hr_vals;
    const std::string layer_csv = site_dir + "/detector_hitrange/" + std::to_string(l) + ".csv";
    const std::string layer_txt = site_dir + "/detector_hitrange/" + std::to_string(l) + ".txt";
    if (FileExists(layer_csv)) {
      LoadTextMatrixDoubles(layer_csv, hr_vals);
    } else if (FileExists(layer_txt)) {
      LoadTextMatrixDoubles(layer_txt, hr_vals);
    } else {
      hr_vals = global_hr;
    }
    if (hr_vals.size() >= 4U) {
      geom.layers_[l].has_hitrange = true;
      geom.layers_[l].hit_min_x_mm = hr_vals[0];
      geom.layers_[l].hit_max_x_mm = hr_vals[1];
      geom.layers_[l].hit_min_y_mm = hr_vals[2];
      geom.layers_[l].hit_max_y_mm = hr_vals[3];
    } else if (hr_vals.size() >= 2U) {
      geom.layers_[l].has_hitrange = true;
      geom.layers_[l].hit_min_x_mm = hr_vals[0];
      geom.layers_[l].hit_max_x_mm = hr_vals[1];
      geom.layers_[l].hit_min_y_mm = hr_vals[0];
      geom.layers_[l].hit_max_y_mm = hr_vals[1];
    }
  }

  for (auto& lg : geom.layers_) {
    ComputeDefaultZones(lg);
  }

  bool all_same_variant = !geom.layers_.empty();
  for (std::size_t l = 1U; l < geom.layers_.size(); ++l) {
    if (geom.layers_[l].variant_id != geom.layers_[0].variant_id) {
      all_same_variant = false;
      break;
    }
  }
  if (!all_same_variant) {
    geom.detector_model_ = "mixed";
  } else if (geom.layers_.size() == 4U && geom.layers_[0].n_strips_x == 384U) {
    geom.detector_model_ = "nankeda";
  } else if (geom.layers_.size() == 3U && geom.layers_[0].n_strips_x == 256U) {
    geom.detector_model_ = "shentie";
  } else {
    geom.detector_model_ = geom.layers_[0].variant_id;
  }
  out = std::move(geom);
  return true;
}

bool DetectorGeometry::LoadChannelMapFromLegacySiteDir(const std::string& site_dir,
                                                       ChannelMap& out,
                                                       std::string& error_out) const {
  if (DirExists(site_dir + "/channel_mapping")) {
    return muon::conditions::LoadChannelMapFromLegacySiteDir(site_dir, out, error_out);
  }
  const std::string single_map = site_dir + "/channel_mapping.csv";
  if (!FileExists(single_map)) {
    error_out = "neither channel_mapping/ directory nor channel_mapping.csv exists in " + site_dir;
    return false;
  }
  // Single-file channel_mapping.csv importer supporting both 6-chip (<=384 ch/plane) and
  // 8-chip (512 ch/plane, 0.8 mm x 512) ADMs.
  std::ifstream ifs(single_map);
  if (!ifs.is_open()) {
    error_out = "failed to open " + single_map;
    return false;
  }
  std::vector<std::int16_t> idx_to_strip(512U, -1);
  std::uint32_t max_raw_idx = 0U;
  std::string line;
  while (std::getline(ifs, line)) {
    line = Trim(line);
    if (line.empty()) {
      continue;
    }
    const auto cols = SplitCsvLine(line);
    if (cols.size() < 2U) {
      continue;
    }
    std::int32_t raw_idx = -1;
    std::int32_t strip = -1;
    if (ParseInt(cols[0], raw_idx) && ParseInt(cols[1], strip) && raw_idx >= 0 &&
        raw_idx < 512) {
      idx_to_strip[static_cast<std::size_t>(raw_idx)] = static_cast<std::int16_t>(strip);
      max_raw_idx = std::max<std::uint32_t>(max_raw_idx, static_cast<std::uint32_t>(raw_idx));
    }
  }

  const std::uint32_t adm_count = static_cast<std::uint32_t>(layers_.size());
  std::uint32_t max_strips_geom = 0U;
  for (const auto& lg : layers_) {
    max_strips_geom = std::max(max_strips_geom, std::max(lg.n_strips_x, lg.n_strips_y));
  }
  const std::uint32_t chips_per_plane = std::max<std::uint32_t>(
      3U, (std::max(max_raw_idx + 1U, max_strips_geom) + kDefaultChannelsPerChip - 1U) /
              kDefaultChannelsPerChip);
  const std::uint32_t chips_per_adm = chips_per_plane * 2U;
  std::vector<ChannelMappingEntry> entries;
  entries.reserve(adm_count * chips_per_adm * kDefaultChannelsPerChip);
  for (std::uint32_t adm = 0U; adm < adm_count; ++adm) {
    const auto& fallback_lg = layers_[adm];
    for (std::uint32_t chip = 0U; chip < chips_per_adm; ++chip) {
      const std::int16_t target_idx = static_cast<std::int16_t>(chip / chips_per_plane);
      const PlaneGeom* target_pg = nullptr;
      for (const auto& candidate_lg : layers_) {
        if (candidate_lg.x_plane.link == static_cast<std::int16_t>(adm) &&
            candidate_lg.x_plane.idx == target_idx) {
          target_pg = &candidate_lg.x_plane;
          break;
        }
        if (candidate_lg.y_plane.link == static_cast<std::int16_t>(adm) &&
            candidate_lg.y_plane.idx == target_idx) {
          target_pg = &candidate_lg.y_plane;
          break;
        }
      }
      const char axis =
          (target_pg != nullptr)
              ? target_pg->axis
              : ((target_idx == fallback_lg.x_plane.idx) ? fallback_lg.x_plane.axis
                                                         : fallback_lg.y_plane.axis);
      const std::int8_t layer_id =
          (target_pg != nullptr) ? target_pg->layer : fallback_lg.layer;
      for (std::uint32_t ch = 0U; ch < kDefaultChannelsPerChip; ++ch) {
        const std::uint32_t local_idx = (chip % chips_per_plane) * 128U + ch;
        const std::int16_t strip =
            (local_idx < idx_to_strip.size()) ? idx_to_strip[local_idx] : -1;
        ChannelMappingEntry e;
        e.adm = static_cast<std::uint8_t>(adm);
        e.chip = static_cast<std::uint8_t>(chip);
        e.ch = static_cast<std::uint8_t>(ch);
        if (strip >= 0 && (axis == 'X' || axis == 'Y')) {
          e.connected = true;
          e.layer = layer_id;
          e.axis = axis;
          e.strip = strip;
        }
        entries.push_back(e);
      }
    }
  }

  ChannelMapMeta meta;
  meta.map_id = detector_model_ + "-default";
  meta.detector_model = detector_model_;
  meta.site_id = detector_model_;
  meta.layer_count = adm_count;
  meta.adm_count = adm_count;
  meta.chips_per_adm = chips_per_adm;
  meta.channels_per_chip = kDefaultChannelsPerChip;
  return ChannelMap::Build(std::move(meta), std::move(entries), out, error_out);
}

const LayerGeom* DetectorGeometry::Layer(std::int8_t layer) const noexcept {
  if (layer < 0 || static_cast<std::size_t>(layer) >= layers_.size()) {
    return nullptr;
  }
  return &layers_[static_cast<std::size_t>(layer)];
}

bool DetectorGeometry::IsDutLayer(std::int8_t layer) const noexcept {
  const auto* lg = Layer(layer);
  return lg != nullptr && lg->role == LayerRole::kDut;
}

bool DetectorGeometry::IsDisabledLayer(std::int8_t layer) const noexcept {
  const auto* lg = Layer(layer);
  return lg != nullptr && lg->role == LayerRole::kDisabled;
}

bool DetectorGeometry::IsTrackerLayer(std::int8_t layer) const noexcept {
  const auto* lg = Layer(layer);
  return lg != nullptr && lg->role == LayerRole::kTracker;
}

bool DetectorGeometry::HasDutLayers() const noexcept {
  for (const auto& lg : layers_) {
    if (lg.role == LayerRole::kDut) return true;
  }
  return false;
}

bool DetectorGeometry::HasDisabledLayers() const noexcept {
  for (const auto& lg : layers_) {
    if (lg.role == LayerRole::kDisabled) return true;
  }
  return false;
}

std::size_t DetectorGeometry::TrackerLayerCount() const noexcept {
  std::size_t cnt = 0U;
  for (const auto& lg : layers_) {
    if (lg.role == LayerRole::kTracker) ++cnt;
  }
  return cnt;
}

std::vector<std::int8_t> DetectorGeometry::TrackerLayerIndices() const {
  std::vector<std::int8_t> out;
  out.reserve(layers_.size());
  for (const auto& lg : layers_) {
    if (lg.role == LayerRole::kTracker) out.push_back(lg.layer);
  }
  return out;
}

std::vector<std::int8_t> DetectorGeometry::DutLayerIndices() const {
  std::vector<std::int8_t> out;
  for (const auto& lg : layers_) {
    if (lg.role == LayerRole::kDut) out.push_back(lg.layer);
  }
  return out;
}

std::vector<std::int8_t> DetectorGeometry::DisabledLayerIndices() const {
  std::vector<std::int8_t> out;
  for (const auto& lg : layers_) {
    if (lg.role == LayerRole::kDisabled) out.push_back(lg.layer);
  }
  return out;
}

DetectorGeometry DetectorGeometry::WithLayerRoles(
    const std::vector<std::int8_t>& dut_layers,
    const std::vector<std::int8_t>& disabled_layers) const {
  DetectorGeometry out = *this;
  if (dut_layers.empty() && disabled_layers.empty()) {
    return out;
  }
  for (auto& lg : out.layers_) {
    lg.role = LayerRole::kTracker;
  }
  for (std::int8_t dl : dut_layers) {
    if (dl >= 0 && static_cast<std::size_t>(dl) < out.layers_.size()) {
      out.layers_[static_cast<std::size_t>(dl)].role = LayerRole::kDut;
    }
  }
  for (std::int8_t dis : disabled_layers) {
    if (dis >= 0 && static_cast<std::size_t>(dis) < out.layers_.size()) {
      out.layers_[static_cast<std::size_t>(dis)].role = LayerRole::kDisabled;
    }
  }
  return out;
}

bool DetectorGeometry::ComputeTrackerIlluminatedBox(std::int8_t target_layer,
                                                    Box2dMm& out_box) const noexcept {
  const auto* target = Layer(target_layer);
  if (target == nullptr) {
    return false;
  }
  const LayerGeom* z_min_tr = nullptr;
  const LayerGeom* z_max_tr = nullptr;
  for (const auto& lg : layers_) {
    if (lg.role != LayerRole::kTracker) continue;
    if (z_min_tr == nullptr || lg.z_mm < z_min_tr->z_mm) z_min_tr = &lg;
    if (z_max_tr == nullptr || lg.z_mm > z_max_tr->z_mm) z_max_tr = &lg;
  }
  if (z_min_tr == nullptr || z_max_tr == nullptr ||
      std::fabs(z_max_tr->z_mm - z_min_tr->z_mm) < 1e-3) {
    return false;
  }
  const double dz_tele = z_max_tr->z_mm - z_min_tr->z_mm;
  const double alpha = (target->z_mm - z_min_tr->z_mm) / dz_tele;
  const double beta = 1.0 - alpha;

  auto project_interval = [&](double a_min, double a_max, double b_min, double b_max,
                              double& p_min, double& p_max) noexcept {
    // x(z_t) = beta * x_a + alpha * x_b
    const double t1 = beta * a_min;
    const double t2 = beta * a_max;
    const double u1 = alpha * b_min;
    const double u2 = alpha * b_max;
    p_min = std::min(t1, t2) + std::min(u1, u2);
    p_max = std::max(t1, t2) + std::max(u1, u2);
  };

  const Box2dMm& ba = z_min_tr->fiducial_box_mm;
  const Box2dMm& bb = z_max_tr->fiducial_box_mm;
  // Convert tracker fiducial boxes to detector frame via translation offset, project, then
  // transform back into target local frame.
  const double ax_min = ba.min_x_mm + z_min_tr->alignment_params[0];
  const double ax_max = ba.max_x_mm + z_min_tr->alignment_params[0];
  const double ay_min = ba.min_y_mm + z_min_tr->alignment_params[1];
  const double ay_max = ba.max_y_mm + z_min_tr->alignment_params[1];
  const double bx_min = bb.min_x_mm + z_max_tr->alignment_params[0];
  const double bx_max = bb.max_x_mm + z_max_tr->alignment_params[0];
  const double by_min = bb.min_y_mm + z_max_tr->alignment_params[1];
  const double by_max = bb.max_y_mm + z_max_tr->alignment_params[1];

  double px_min = 0.0, px_max = 0.0, py_min = 0.0, py_max = 0.0;
  project_interval(ax_min, ax_max, bx_min, bx_max, px_min, px_max);
  project_interval(ay_min, ay_max, by_min, by_max, py_min, py_max);

  // Transform projected detector-frame box corners into target local frame.
  double lx_min = 1e9, lx_max = -1e9, ly_min = 1e9, ly_max = -1e9;
  const double xs[2] = {px_min, px_max};
  const double ys[2] = {py_min, py_max};
  for (int ix = 0; ix < 2; ++ix) {
    for (int iy = 0; iy < 2; ++iy) {
      double lx = xs[ix], ly = ys[iy];
      GlobalToLocalMm(target_layer, xs[ix], ys[iy], lx, ly);
      lx_min = std::min(lx_min, lx);
      lx_max = std::max(lx_max, lx);
      ly_min = std::min(ly_min, ly);
      ly_max = std::max(ly_max, ly);
    }
  }

  const Box2dMm& tf = target->fiducial_box_mm;
  out_box.min_x_mm = std::max(lx_min, tf.min_x_mm);
  out_box.max_x_mm = std::min(lx_max, tf.max_x_mm);
  out_box.min_y_mm = std::max(ly_min, tf.min_y_mm);
  out_box.max_y_mm = std::min(ly_max, tf.max_y_mm);
  return out_box.max_x_mm > out_box.min_x_mm && out_box.max_y_mm > out_box.min_y_mm;
}

const PlaneGeom* DetectorGeometry::Plane(std::int8_t layer, char axis) const noexcept {
  const auto* lg = Layer(layer);
  if (lg == nullptr) {
    return nullptr;
  }
  if (axis == 'X' || axis == 'x') {
    return &lg->x_plane;
  }
  if (axis == 'Y' || axis == 'y') {
    return &lg->y_plane;
  }
  return nullptr;
}

double DetectorGeometry::StripToLocalMm(std::int8_t layer,
                                        char axis,
                                        double strip_coord) const noexcept {
  const auto* pg = Plane(layer, axis);
  if (pg == nullptr) {
    return 0.0;
  }
  const double mag = strip_coord * pg->width_mm + pg->offset_mm;
  return pg->is_pos ? mag : -mag;
}

double DetectorGeometry::AdcToChargeFc(std::int8_t layer,
                                       char axis,
                                       double signal_adc) const noexcept {
  const auto* pg = Plane(layer, axis);
  if (pg == nullptr) {
    return signal_adc * 15.0 * kAdas2048FcCoeff;
  }
  return signal_adc * pg->fc_per_adc();
}

void DetectorGeometry::LocalToWorld(std::int8_t layer,
                                    double local_x_mm,
                                    double local_y_mm,
                                    double& world_x_mm,
                                    double& world_y_mm,
                                    double& world_z_mm) const noexcept {
  const auto* lg = Layer(layer);
  if (lg == nullptr) {
    world_x_mm = local_x_mm;
    world_y_mm = local_y_mm;
    world_z_mm = 0.0;
    return;
  }
  const auto& r = lg->rotation_3x3;
  const double lx = local_x_mm;
  const double ly = local_y_mm;
  const double lz = lg->z_mm;
  double rx = r[0] * lx + r[1] * ly + r[2] * lz + lg->alignment_params[0];
  double ry = r[3] * lx + r[4] * ly + r[5] * lz + lg->alignment_params[1];
  double rz = r[6] * lx + r[7] * ly + r[8] * lz + lg->alignment_params[2];
  ApplyEulerDeg(site_rotation_deg_[0], site_rotation_deg_[1], site_rotation_deg_[2], rx, ry, rz);
  world_x_mm = rx + site_origin_mm_[0];
  world_y_mm = ry + site_origin_mm_[1];
  world_z_mm = rz + site_origin_mm_[2];
}

void DetectorGeometry::GlobalToLocalMm(std::int8_t layer,
                                       double det_x_mm,
                                       double det_y_mm,
                                       double& local_x_mm,
                                       double& local_y_mm) const noexcept {
  const auto* lg = Layer(layer);
  if (lg == nullptr) {
    local_x_mm = det_x_mm;
    local_y_mm = det_y_mm;
    return;
  }
  const auto& r = lg->rotation_3x3;
  const double dx = det_x_mm - lg->alignment_params[0] - r[2] * lg->z_mm;
  const double dy = det_y_mm - lg->alignment_params[1] - r[5] * lg->z_mm;
  const double det2 = r[0] * r[4] - r[1] * r[3];
  if (std::fabs(det2) > 1e-12) {
    local_x_mm = (r[4] * dx - r[1] * dy) / det2;
    local_y_mm = (-r[3] * dx + r[0] * dy) / det2;
  } else {
    local_x_mm = r[0] * dx + r[3] * dy;
    local_y_mm = r[1] * dx + r[4] * dy;
  }
}

bool DetectorGeometry::WithinReadoutBox(std::int8_t layer,
                                        double local_x_mm,
                                        double local_y_mm) const noexcept {
  const auto* lg = Layer(layer);
  if (lg == nullptr) {
    return true;
  }
  if (lg->has_zones) {
    return lg->readout_box_mm.Contains(local_x_mm, local_y_mm);
  }
  const double hx = 0.5 * std::max(1.0, lg->size_x_mm);
  const double hy = 0.5 * std::max(1.0, lg->size_y_mm);
  return std::fabs(local_x_mm) <= hx && std::fabs(local_y_mm) <= hy;
}

bool DetectorGeometry::WithinFiducialHitRange(std::int8_t layer,
                                              double local_x_mm,
                                              double local_y_mm) const noexcept {
  const auto* lg = Layer(layer);
  if (lg == nullptr || (!lg->has_hitrange && !lg->has_zones)) {
    return true;
  }
  if (lg->has_zones) {
    return lg->fiducial_box_mm.Contains(local_x_mm, local_y_mm);
  }
  return local_x_mm >= lg->hit_min_x_mm && local_x_mm <= lg->hit_max_x_mm &&
         local_y_mm >= lg->hit_min_y_mm && local_y_mm <= lg->hit_max_y_mm;
}

bool DetectorGeometry::WithinCalibCoreBox(std::int8_t layer,
                                          double local_x_mm,
                                          double local_y_mm) const noexcept {
  const auto* lg = Layer(layer);
  if (lg == nullptr || !lg->has_zones) {
    return WithinFiducialHitRange(layer, local_x_mm, local_y_mm);
  }
  return lg->calib_core_box_mm.Contains(local_x_mm, local_y_mm);
}

double DetectorGeometry::InwardMarginToFiducialBoxMm(std::int8_t layer,
                                                     double local_x_mm,
                                                     double local_y_mm) const noexcept {
  const auto* lg = Layer(layer);
  if (lg == nullptr) {
    return 100.0;
  }
  if (lg->has_zones) {
    return lg->fiducial_box_mm.InwardMarginMm(local_x_mm, local_y_mm);
  }
  const Box2dMm box{lg->hit_min_x_mm, lg->hit_max_x_mm, lg->hit_min_y_mm, lg->hit_max_y_mm};
  return box.InwardMarginMm(local_x_mm, local_y_mm);
}

DetectorGeometry DetectorGeometry::WithInternalAlignment(const DetectorAlignmentPayload& align,
                                                         bool include_rotation) const {
  DetectorGeometry out = *this;
  if (align.geometry_epoch_id > 0U) {
    out.geometry_epoch_id_ = align.geometry_epoch_id;
  }
  for (const auto& le : align.layers) {
    if (le.layer < 0 || static_cast<std::size_t>(le.layer) >= out.layers_.size()) {
      continue;
    }
    auto& lg = out.layers_[static_cast<std::size_t>(le.layer)];
    const double phi = include_rotation ? le.dphi_rad : 0.0;
    const double c = std::cos(phi);
    const double s = std::sin(phi);
    const auto r_old = lg.rotation_3x3;
    const double tx_old = lg.alignment_params[0];
    const double ty_old = lg.alignment_params[1];
    const double tz_old = lg.alignment_params[2];

    // Compose SE(3) group action: p_new = R_z(dphi) * (R_old * p_loc + t_old) + [dx, dy, dz]^T.
    lg.rotation_3x3[0] = c * r_old[0] - s * r_old[3];
    lg.rotation_3x3[1] = c * r_old[1] - s * r_old[4];
    lg.rotation_3x3[2] = c * r_old[2] - s * r_old[5];
    lg.rotation_3x3[3] = s * r_old[0] + c * r_old[3];
    lg.rotation_3x3[4] = s * r_old[1] + c * r_old[4];
    lg.rotation_3x3[5] = s * r_old[2] + c * r_old[5];
    lg.rotation_3x3[6] = r_old[6];
    lg.rotation_3x3[7] = r_old[7];
    lg.rotation_3x3[8] = r_old[8];

    lg.alignment_params[0] = c * tx_old - s * ty_old + le.dx_mm;
    lg.alignment_params[1] = s * tx_old + c * ty_old + le.dy_mm;
    lg.alignment_params[2] = tz_old + le.dz_mm;
  }
  return out;
}

DetectorGeometry DetectorGeometry::WithLayerTuning(const LayerTuningProfilePayload& profile) const {
  DetectorGeometry out = *this;
  for (const auto& te : profile.layers) {
    if (te.layer < 0 || static_cast<std::size_t>(te.layer) >= out.layers_.size()) {
      continue;
    }
    auto& lg = out.layers_[static_cast<std::size_t>(te.layer)];
    if (!te.variant_id.empty()) {
      lg.variant_id = te.variant_id;
    }
    if (te.drift_gap_mm > 0.0) {
      lg.drift_gap_mm = te.drift_gap_mm;
    }
    if (te.drift_broadening_mm_per_slope > 0.0) {
      lg.drift_broadening_mm_per_slope = te.drift_broadening_mm_per_slope;
    }
    if (te.mcs_sigma_mm >= 0.0) {
      lg.mcs_sigma_mm = te.mcs_sigma_mm;
    }
    if (te.ref_mesh_hv_v > 0.0) {
      lg.ref_mesh_hv_v = te.ref_mesh_hv_v;
    }
    if (te.mpv_charge_fc > 0.0) {
      lg.mpv_charge_fc = te.mpv_charge_fc;
    }
    if (te.has_readout_box) {
      lg.readout_box_mm = te.readout_box_mm;
      lg.has_zones = true;
    }
    if (te.has_fiducial_box) {
      lg.fiducial_box_mm = te.fiducial_box_mm;
      lg.has_zones = true;
      lg.has_hitrange = true;
      lg.hit_min_x_mm = te.fiducial_box_mm.min_x_mm;
      lg.hit_max_x_mm = te.fiducial_box_mm.max_x_mm;
      lg.hit_min_y_mm = te.fiducial_box_mm.min_y_mm;
      lg.hit_max_y_mm = te.fiducial_box_mm.max_y_mm;
    }
    if (te.has_calib_core_box) {
      lg.calib_core_box_mm = te.calib_core_box_mm;
      lg.has_zones = true;
    }
  }
  return out;
}

double DetectorGeometry::PlaneMeasurementAngleRad(std::int8_t layer, char axis) const noexcept {
  const auto* lg = Layer(layer);
  if (lg == nullptr) {
    return (axis == 'Y' || axis == 'y') ? (0.5 * kPi) : 0.0;
  }
  const auto& r = lg->rotation_3x3;
  // For an X measurement (`lx` fixed, `ly` free), the unmeasured strip direction in detector XY is
  // the 2nd column `(r[1], r[4])`, so the orthogonal measurement normal is `(r[4], -r[1])`
  // (which equals `(cos phi, sin phi)` for proper R_z(phi)).
  // For a Y measurement (`ly` fixed, `lx` free), the unmeasured strip direction is `(r[0], r[3])`,
  // so the orthogonal measurement normal is `(-r[3], r[0])` (`(-sin phi, cos phi)`).
  if (axis == 'Y' || axis == 'y') {
    const double nx = -r[3];
    const double ny = r[0];
    return (nx == 0.0 && ny == 0.0) ? (0.5 * kPi) : std::atan2(ny, nx);
  }
  const double nx = r[4];
  const double ny = -r[1];
  return (nx == 0.0 && ny == 0.0) ? 0.0 : std::atan2(ny, nx);
}

}  // namespace muon::conditions
