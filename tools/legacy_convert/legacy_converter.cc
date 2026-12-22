#include "legacy_converter.hh"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/edm/sha256.hh"

namespace muon::tools::legacy_convert {
namespace {

constexpr double kAdas2048FcCoeff = 2.048 * 0.15492 * 0.001;
constexpr std::uint32_t kDefaultChannelsPerChip = 128U;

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

bool ParseInt64(const std::string& s, std::int64_t& out) {
  const std::string t = Trim(s);
  if (t.empty()) {
    return false;
  }
  std::int64_t v = 0;
  const auto* begin = t.data();
  const auto* end = t.data() + t.size();
  const auto res = std::from_chars(begin, end, v, 10);
  if (res.ec != std::errc{} || res.ptr != end) {
    return false;
  }
  out = v;
  return true;
}

bool ParseDouble(const std::string& s, double& out) {
  const std::string t = Trim(s);
  if (t.empty()) {
    return false;
  }
  std::istringstream iss(t);
  iss.imbue(std::locale::classic());
  double v = 0.0;
  iss >> v;
  if (iss.fail() || !iss.eof() || !std::isfinite(v)) {
    return false;
  }
  out = v;
  return true;
}

bool ReadFileToString(const std::string& path, std::string& out, std::string& error_out) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open file: " + path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (!ifs.good() && !ifs.eof()) {
    error_out = "failed reading file: " + path;
    return false;
  }
  out = oss.str();
  return true;
}

bool WriteTextFile(const std::string& path, std::string_view content, std::string& error_out) {
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    error_out = "failed to open file for write: " + path;
    return false;
  }
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
  if (!ofs.good()) {
    error_out = "failed writing file: " + path;
    return false;
  }
  return true;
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
    if (ParseDouble(token, v)) {
      values.push_back(v);
    }
  }
  return true;
}

std::string FormatNum(double v) {
  if (v == 0.0) {
    return "0.0";
  }
  char buf[64];
  const auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::general, 15);
  std::string s(buf, res.ptr);
  if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
      s.find('E') == std::string::npos) {
    s += ".0";
  }
  return s;
}

std::string EscapeTomlString(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 2U);
  out.push_back('"');
  for (char c : s) {
    switch (c) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  out.push_back('"');
  return out;
}

struct LegacyView {
  std::int32_t chamber{0};
  char axis{'X'};
  std::int16_t link{-1};
  std::int16_t idx{-1};
  bool is_pos{true};
  std::int32_t lsb{15};
  double pitch_mm{1.6};
  double legacy_offset_mm{-204.0};
  double canonical_offset_mm{-204.8};
  double angle_deg{0.0};
  std::uint32_t n_channels{256U};
};

struct LegacyChamber {
  std::int32_t chamber_id{0};
  double z_center_mm{0.0};
  double size_x_mm{409.6};
  double size_y_mm{409.6};
  std::uint32_t n_strips_x{256U};
  std::uint32_t n_strips_y{256U};
  double drift_gap_mm{5.0};
  double drift_broadening{0.58};
  double ref_mesh_hv_v{880.0};
  bool has_hitrange{false};
  double hit_min_x_mm{0.0};
  double hit_max_x_mm{0.0};
  double hit_min_y_mm{0.0};
  double hit_max_y_mm{0.0};
  double readout[4]{0.0, 0.0, 0.0, 0.0};
  double fiducial[4]{0.0, 0.0, 0.0, 0.0};
  double calib_core[4]{0.0, 0.0, 0.0, 0.0};
  LegacyView x_view{};
  LegacyView y_view{};
};

void ComputeZonesAndDefaults(LegacyChamber& c) {
  const double px = (c.x_view.pitch_mm > 0.0) ? c.x_view.pitch_mm : 1.6;
  const double py = (c.y_view.pitch_mm > 0.0) ? c.y_view.pitch_mm : 1.6;
  if (c.size_x_mm <= 0.0) {
    c.size_x_mm = static_cast<double>(c.n_strips_x) * px;
  }
  if (c.size_y_mm <= 0.0) {
    c.size_y_mm = static_cast<double>(c.n_strips_y) * py;
  }
  const double half_x = 0.5 * std::max(1.0, c.size_x_mm);
  const double half_y = 0.5 * std::max(1.0, c.size_y_mm);
  const double fid_inset_x = std::min(half_x * 0.25, std::max(2.0 * px, 3.2));
  const double fid_inset_y = std::min(half_y * 0.25, std::max(2.0 * py, 3.2));
  const double core_inset_x = std::min(half_x * 0.35, std::max(15.0, 3.0 * c.drift_gap_mm));
  const double core_inset_y = std::min(half_y * 0.35, std::max(15.0, 3.0 * c.drift_gap_mm));

  c.readout[0] = -half_x;
  c.readout[1] = half_x;
  c.readout[2] = -half_y;
  c.readout[3] = half_y;

  if (c.has_hitrange) {
    c.fiducial[0] = c.hit_min_x_mm;
    c.fiducial[1] = c.hit_max_x_mm;
    c.fiducial[2] = c.hit_min_y_mm;
    c.fiducial[3] = c.hit_max_y_mm;
  } else {
    c.fiducial[0] = -half_x + fid_inset_x;
    c.fiducial[1] = half_x - fid_inset_x;
    c.fiducial[2] = -half_y + fid_inset_y;
    c.fiducial[3] = half_y - fid_inset_y;
  }

  c.calib_core[0] = std::max(c.fiducial[0] + 4.0, -half_x + core_inset_x);
  c.calib_core[1] = std::min(c.fiducial[1] - 4.0, half_x - core_inset_x);
  c.calib_core[2] = std::max(c.fiducial[2] + 4.0, -half_y + core_inset_y);
  c.calib_core[3] = std::min(c.fiducial[3] - 4.0, half_y - core_inset_y);

  if (std::fabs(px - 0.4) < 0.05 && c.n_strips_x == 384U) {
    c.drift_broadening = 0.25;
  } else if (std::fabs(px - 0.8) < 0.05 && c.n_strips_x == 512U) {
    c.drift_broadening = 0.38;
  } else {
    c.drift_broadening = 0.116 * c.drift_gap_mm;
  }
}

struct ChannelMapRow {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
  std::uint8_t mux_idx{0};
  bool connected{false};
  std::int16_t chamber{-1};
  std::string view{"-"};
  std::int32_t channel_idx{-1};
};

struct PedestalRow {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
  double mean_adc{16384.0};
  double sigma_adc{250.0};
  std::string status{"ok"};
};

struct ThresholdRow {
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
  double pedestal_mean_adc{16384.0};
  double threshold_delta_adc{128.0};
  bool masked{false};
  std::string mask_reason{};
};

void WriteEnvelopeMetaToml(std::ostringstream& oss,
                           std::string_view condition_type,
                           std::string_view schema_id,
                           const LegacyConvertOptions& opts,
                           std::string_view label,
                           std::string_view description) {
  oss << "format = \"muon.condition.v1\"\n"
      << "condition_type = " << EscapeTomlString(condition_type) << "\n"
      << "schema_id = " << EscapeTomlString(schema_id) << "\n\n"
      << "[meta]\n"
      << "author = " << EscapeTomlString(opts.author) << "\n"
      << "created_utc = " << EscapeTomlString(opts.created_utc) << "\n"
      << "detector_model = " << EscapeTomlString(opts.detector_model) << "\n"
      << "pedigree = " << EscapeTomlString(opts.pedigree) << "\n"
      << "label = " << EscapeTomlString(label) << "\n"
      << "description = " << EscapeTomlString(description) << "\n\n";
}

void WriteLegacyCalibrationToml(std::ostringstream& oss,
                                std::string_view solver_name,
                                const nlohmann::json& solver_params,
                                const nlohmann::json& diagnostics) {
  oss << "[calibration]\n"
      << "[calibration.inputs]\n"
      << "source_runs = []\n"
      << "[calibration.inputs.upstream_conditions]\n\n"
      << "[calibration.method]\n"
      << "solver = " << EscapeTomlString(solver_name) << "\n"
      << "core_git_sha = \"legacy-convert\"\n"
      << "[calibration.method.solver_params]\n";
  for (auto it = solver_params.begin(); it != solver_params.end(); ++it) {
    if (it.value().is_string()) {
      oss << it.key() << " = " << EscapeTomlString(it.value().get<std::string>()) << "\n";
    } else if (it.value().is_boolean()) {
      oss << it.key() << " = " << (it.value().get<bool>() ? "true" : "false") << "\n";
    } else if (it.value().is_number_integer()) {
      oss << it.key() << " = " << it.value().get<std::int64_t>() << "\n";
    } else if (it.value().is_number_float()) {
      oss << it.key() << " = " << FormatNum(it.value().get<double>()) << "\n";
    }
  }
  oss << "\n[calibration.diagnostics]\n";
  for (auto it = diagnostics.begin(); it != diagnostics.end(); ++it) {
    if (it.value().is_string()) {
      oss << it.key() << " = " << EscapeTomlString(it.value().get<std::string>()) << "\n";
    } else if (it.value().is_boolean()) {
      oss << it.key() << " = " << (it.value().get<bool>() ? "true" : "false") << "\n";
    } else if (it.value().is_number_integer()) {
      oss << it.key() << " = " << it.value().get<std::int64_t>() << "\n";
    } else if (it.value().is_number_float()) {
      oss << it.key() << " = " << FormatNum(it.value().get<double>()) << "\n";
    } else if (it.value().is_array()) {
      oss << it.key() << " = " << it.value().dump() << "\n";
    }
  }
  oss << "\n";
}

nlohmann::json BuildCalibrationJson(std::string_view solver_name,
                                    const nlohmann::json& solver_params,
                                    const nlohmann::json& diagnostics) {
  return nlohmann::json{
      {"inputs",
       {{"source_runs", nlohmann::json::array()},
        {"upstream_conditions", nlohmann::json::object()}}},
      {"method",
       {{"solver", solver_name},
        {"core_git_sha", "legacy-convert"},
        {"solver_params", solver_params}}},
      {"diagnostics", diagnostics},
  };
}

}  // namespace

bool ConvertLegacySiteDir(const LegacyConvertOptions& raw_opts, LegacyConvertReport& report_out) {
  report_out = LegacyConvertReport{};
  namespace fs = std::filesystem;

  const fs::path legacy_dir(raw_opts.legacy_dir);
  const fs::path out_dir(raw_opts.out_dir);
  if (!fs::is_directory(legacy_dir)) {
    report_out.error = "legacy_dir does not exist or is not a directory: " + raw_opts.legacy_dir;
    return false;
  }

  LegacyConvertOptions opts = raw_opts;
  if (opts.package_id.empty()) {
    std::string base = legacy_dir.filename().string();
    if (base.empty() && legacy_dir.has_parent_path()) {
      base = legacy_dir.parent_path().filename().string();
    }
    opts.package_id = base.empty() ? std::string("legacy-site") : base;
  }

  // 1. Parse system.json if present.
  std::vector<LegacyChamber> chambers;
  std::string sys_category = "micromegas";
  const fs::path sys_path = legacy_dir / "system.json";
  if (fs::is_regular_file(sys_path)) {
    std::string sys_text;
    if (!ReadFileToString(sys_path.string(), sys_text, report_out.error)) {
      return false;
    }
    try {
      const nlohmann::json j = nlohmann::json::parse(sys_text);
      if (j.contains("category") && j["category"].is_string()) {
        sys_category = j["category"].get<std::string>();
      }
      if (j.contains("geometry") && j["geometry"].is_object()) {
        const auto& g = j["geometry"];
        const std::uint32_t layer_nr = g.value("layer_nr", 0U);
        if (layer_nr > 0U) {
          chambers.resize(layer_nr);
          for (std::uint32_t l = 0; l < layer_nr; ++l) {
            chambers[l].chamber_id = static_cast<std::int32_t>(l);
          }
        }
        if (g.contains("layer_position") && g["layer_position"].is_array()) {
          for (std::size_t l = 0; l < g["layer_position"].size() && l < chambers.size(); ++l) {
            if (g["layer_position"][l].is_array() && g["layer_position"][l].size() >= 3U) {
              chambers[l].z_center_mm = g["layer_position"][l][2].get<double>();
            }
          }
        }
        if (g.contains("layer_size") && g["layer_size"].is_array()) {
          for (std::size_t l = 0; l < g["layer_size"].size() && l < chambers.size(); ++l) {
            if (g["layer_size"][l].is_array() && g["layer_size"][l].size() >= 2U) {
              chambers[l].size_x_mm = g["layer_size"][l][0].get<double>();
              chambers[l].size_y_mm = g["layer_size"][l][1].get<double>();
            }
          }
        }
        if (g.contains("layer_cells") && g["layer_cells"].is_array() &&
            !g["layer_cells"].empty()) {
          for (std::size_t l = 0; l < chambers.size(); ++l) {
            const std::size_t src =
                (l < g["layer_cells"].size()) ? l : (g["layer_cells"].size() - 1U);
            if (g["layer_cells"][src].is_array() && g["layer_cells"][src].size() >= 2U) {
              chambers[l].n_strips_x = g["layer_cells"][src][0].get<std::uint32_t>();
              chambers[l].n_strips_y = g["layer_cells"][src][1].get<std::uint32_t>();
            }
          }
        }
      }
    } catch (const std::exception& ex) {
      report_out.error = std::string("failed parsing system.json: ") + ex.what();
      return false;
    }
  }

  // 2. Parse z_position.csv if present.
  const fs::path z_path = legacy_dir / "z_position.csv";
  if (fs::is_regular_file(z_path)) {
    std::string z_text;
    if (!ReadFileToString(z_path.string(), z_text, report_out.error)) {
      return false;
    }
    std::istringstream zss(z_text);
    std::string first_line;
    if (std::getline(zss, first_line)) {
      const auto cells = SplitCsvLine(first_line);
      if (chambers.size() < cells.size()) {
        const std::size_t old_n = chambers.size();
        chambers.resize(cells.size());
        for (std::size_t l = old_n; l < cells.size(); ++l) {
          chambers[l].chamber_id = static_cast<std::int32_t>(l);
        }
      }
      for (std::size_t l = 0; l < cells.size(); ++l) {
        double zv = 0.0;
        if (ParseDouble(cells[l], zv)) {
          chambers[l].z_center_mm = zv;
        }
      }
    }
  }

  if (chambers.empty()) {
    report_out.error = "no chambers discovered in " + opts.legacy_dir;
    return false;
  }

  // 3. Parse link_mapping.csv.
  struct ActiveLinkGroup {
    std::uint8_t link{0};
    std::uint8_t idx{0};
    std::int32_t layer{0};
    char axis{'X'};
    bool is_pos{true};
    std::int32_t lsb{15};
    double width{1.6};
    double offset{0.0};
  };

  std::vector<ActiveLinkGroup> active_groups;
  std::uint32_t max_active_link = 0U;
  std::uint32_t max_active_idx = 0U;
  bool any_active = false;
  {
    const fs::path link_path = legacy_dir / "link_mapping.csv";
    std::string link_text;
    if (!ReadFileToString(link_path.string(), link_text, report_out.error)) {
      return false;
    }
    std::istringstream lss(link_text);
    std::string header_line;
    if (!std::getline(lss, header_line)) {
      report_out.error = "empty link_mapping.csv in " + opts.legacy_dir;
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
    while (std::getline(lss, line)) {
      line = Trim(line);
      if (line.empty() || line[0] == '#') {
        continue;
      }
      const auto cols = SplitCsvLine(line);
      if (cols.size() < (has_is_pos ? 8U : 7U)) {
        continue;
      }
      std::int64_t link = -1, idx = -1, layer = -1, is_x = -1, is_pos = 1, lsb = 15;
      double width = 1.6, offset = 0.0;
      if (!ParseInt64(cols[0], link) || !ParseInt64(cols[1], idx) || !ParseInt64(cols[2], layer) ||
          !ParseInt64(cols[3], is_x)) {
        report_out.error = "malformed row in link_mapping.csv: " + line;
        return false;
      }
      if (layer < 0) {
        continue;  // Inactive link (e.g. dead-link-0)
      }
      if (link < 0 || link > 15 || idx < 0 || idx > 7 ||
          static_cast<std::size_t>(layer) >= chambers.size() || (is_x != 0 && is_x != 1)) {
        report_out.error = "out-of-range active row in link_mapping.csv: " + line;
        return false;
      }
      std::size_t next_col = 4U;
      if (has_is_pos) {
        if (!ParseInt64(cols[next_col++], is_pos)) {
          is_pos = 1;
        }
      }
      if (!ParseInt64(cols[next_col++], lsb)) {
        lsb = 15;
      }
      if (!ParseDouble(cols[next_col++], width)) {
        width = 1.6;
      }
      if (!ParseDouble(cols[next_col++], offset)) {
        offset = 0.0;
      }

      ActiveLinkGroup ag{};
      ag.link = static_cast<std::uint8_t>(link);
      ag.idx = static_cast<std::uint8_t>(idx);
      ag.layer = static_cast<std::int32_t>(layer);
      ag.axis = (is_x == 1) ? 'X' : 'Y';
      ag.is_pos = (is_pos != 0);
      ag.lsb = static_cast<std::int32_t>(lsb);
      ag.width = width;
      ag.offset = offset;
      active_groups.push_back(ag);

      if (!any_active || ag.link > max_active_link) {
        max_active_link = ag.link;
      }
      if (!any_active || ag.idx > max_active_idx) {
        max_active_idx = ag.idx;
      }
      any_active = true;

      auto& ch = chambers[static_cast<std::size_t>(ag.layer)];
      LegacyView v{};
      v.chamber = ag.layer;
      v.axis = ag.axis;
      v.link = static_cast<std::int16_t>(ag.link);
      v.idx = static_cast<std::int16_t>(ag.idx);
      v.is_pos = ag.is_pos;
      v.lsb = ag.lsb;
      v.pitch_mm = ag.width;
      v.legacy_offset_mm = ag.offset;
      v.canonical_offset_mm = ag.offset - 0.5 * ag.width;
      if (ag.axis == 'X') {
        v.angle_deg = ag.is_pos ? 0.0 : 180.0;
        v.n_channels = ch.n_strips_x;
        ch.x_view = v;
      } else {
        v.angle_deg = ag.is_pos ? 90.0 : 270.0;
        v.n_channels = ch.n_strips_y;
        ch.y_view = v;
      }
    }
  }

  if (!any_active) {
    report_out.error = "link_mapping.csv contains zero active links";
    return false;
  }

  // 4. Parse detector_hitrange and compute zones.
  std::vector<double> global_hr;
  if (fs::is_regular_file(legacy_dir / "detector_hitrange.csv")) {
    LoadTextMatrixDoubles((legacy_dir / "detector_hitrange.csv").string(), global_hr);
  } else if (fs::is_regular_file(legacy_dir / "detector_hitrange.txt")) {
    LoadTextMatrixDoubles((legacy_dir / "detector_hitrange.txt").string(), global_hr);
  }
  for (std::size_t l = 0; l < chambers.size(); ++l) {
    std::vector<double> hr_vals;
    const fs::path lc = legacy_dir / "detector_hitrange" / (std::to_string(l) + ".csv");
    const fs::path lt = legacy_dir / "detector_hitrange" / (std::to_string(l) + ".txt");
    if (fs::is_regular_file(lc)) {
      LoadTextMatrixDoubles(lc.string(), hr_vals);
    } else if (fs::is_regular_file(lt)) {
      LoadTextMatrixDoubles(lt.string(), hr_vals);
    } else {
      hr_vals = global_hr;
    }
    if (hr_vals.size() >= 4U) {
      chambers[l].has_hitrange = true;
      chambers[l].hit_min_x_mm = hr_vals[0];
      chambers[l].hit_max_x_mm = hr_vals[1];
      chambers[l].hit_min_y_mm = hr_vals[2];
      chambers[l].hit_max_y_mm = hr_vals[3];
    } else if (hr_vals.size() >= 2U) {
      chambers[l].has_hitrange = true;
      chambers[l].hit_min_x_mm = hr_vals[0];
      chambers[l].hit_max_x_mm = hr_vals[1];
      chambers[l].hit_min_y_mm = hr_vals[0];
      chambers[l].hit_max_y_mm = hr_vals[1];
    }
    ComputeZonesAndDefaults(chambers[l]);
  }

  // Infer detector_model if not explicitly provided.
  if (opts.detector_model.empty()) {
    bool all_same = true;
    for (std::size_t l = 1; l < chambers.size(); ++l) {
      if (chambers[l].n_strips_x != chambers[0].n_strips_x ||
          std::fabs(chambers[l].x_view.pitch_mm - chambers[0].x_view.pitch_mm) > 1e-6) {
        all_same = false;
        break;
      }
    }
    if (!all_same) {
      opts.detector_model = (opts.package_id == "150fullsys" || opts.package_id == "fullsys")
                                ? "150fullsys"
                                : "mixed";
    } else if (chambers.size() == 4U && chambers[0].n_strips_x == 384U) {
      opts.detector_model = "nankeda";
    } else if (chambers.size() == 3U && chambers[0].n_strips_x == 256U) {
      opts.detector_model = "shentie";
    } else if (chambers.size() == 3U && chambers[0].n_strips_x == 384U) {
      opts.detector_model = "150only";
    } else {
      opts.detector_model = sys_category;
    }
  }

  // 5. Build exact ChannelMap rows from channel_mapping/<link>.csv or channel_mapping.csv.
  std::uint32_t adm_count = max_active_link + 1U;
  std::vector<std::uint32_t> chips_per_adm_list;
  std::vector<double> adc_fc_per_lsb;
  std::vector<ChannelMapRow> cmap_rows;
  std::size_t mapped_count = 0U;
  std::size_t unconnected_count = 0U;

  const fs::path cm_dir = legacy_dir / "channel_mapping";
  const fs::path single_cm = legacy_dir / "channel_mapping.csv";
  if (fs::is_directory(cm_dir)) {
    std::unordered_map<std::uint8_t, std::vector<std::pair<std::uint16_t, std::int16_t>>>
        link_tables;
    std::unordered_map<std::uint8_t, std::uint32_t> link_chips_per_idx;
    std::vector<std::uint32_t> adm_max_idx(adm_count, 0U);
    std::vector<std::int32_t> adm_lsb(adm_count, 15);

    for (const auto& ag : active_groups) {
      adm_max_idx[ag.link] = std::max<std::uint32_t>(adm_max_idx[ag.link], ag.idx);
      adm_lsb[ag.link] = ag.lsb;
      if (link_tables.count(ag.link) != 0U) {
        continue;
      }
      const fs::path csv_path = cm_dir / (std::to_string(ag.link) + ".csv");
      std::string csv_text;
      if (!ReadFileToString(csv_path.string(), csv_text, report_out.error)) {
        return false;
      }
      std::istringstream css(csv_text);
      std::string line;
      std::vector<std::pair<std::uint16_t, std::int16_t>> pairs;
      std::uint32_t max_local_ch = 0U;
      while (std::getline(css, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#') {
          continue;
        }
        const auto cols = SplitCsvLine(line);
        if (cols.size() < 2U) {
          continue;
        }
        std::int64_t local_ch = -1, strip = -1;
        if (!ParseInt64(cols[0], local_ch) || !ParseInt64(cols[1], strip) || local_ch < 0 ||
            local_ch >= 1024 || strip < 0 || strip > 32767) {
          report_out.error = "invalid channel_mapping row in " + csv_path.string();
          return false;
        }
        max_local_ch = std::max<std::uint32_t>(max_local_ch, static_cast<std::uint32_t>(local_ch));
        pairs.emplace_back(static_cast<std::uint16_t>(local_ch), static_cast<std::int16_t>(strip));
      }
      const std::uint32_t chips_for_idx =
          std::max<std::uint32_t>(3U, (max_local_ch + kDefaultChannelsPerChip) / kDefaultChannelsPerChip);
      link_chips_per_idx[ag.link] = chips_for_idx;
      link_tables.emplace(ag.link, std::move(pairs));
    }

    chips_per_adm_list.resize(adm_count, (max_active_idx + 1U) * 3U);
    adc_fc_per_lsb.resize(adm_count, 15.0 * kAdas2048FcCoeff);
    std::vector<std::size_t> adm_base(adm_count, 0U);
    std::size_t total_rows = 0U;
    for (std::uint32_t adm = 0U; adm < adm_count; ++adm) {
      const auto it = link_chips_per_idx.find(static_cast<std::uint8_t>(adm));
      if (it != link_chips_per_idx.end()) {
        chips_per_adm_list[adm] = (adm_max_idx[adm] + 1U) * it->second;
      }
      adc_fc_per_lsb[adm] = static_cast<double>(adm_lsb[adm]) * kAdas2048FcCoeff;
      adm_base[adm] = total_rows;
      total_rows += static_cast<std::size_t>(chips_per_adm_list[adm]) * kDefaultChannelsPerChip;
    }

    cmap_rows.resize(total_rows);
    for (std::uint32_t adm = 0U; adm < adm_count; ++adm) {
      for (std::uint32_t chip = 0U; chip < chips_per_adm_list[adm]; ++chip) {
        for (std::uint32_t ch = 0U; ch < kDefaultChannelsPerChip; ++ch) {
          const std::size_t flat =
              adm_base[adm] + static_cast<std::size_t>(chip) * kDefaultChannelsPerChip + ch;
          cmap_rows[flat].adm = static_cast<std::uint8_t>(adm);
          cmap_rows[flat].chip = static_cast<std::uint8_t>(chip);
          cmap_rows[flat].ch = static_cast<std::uint8_t>(ch);
        }
      }
    }

    for (const auto& ag : active_groups) {
      const auto& pairs = link_tables.at(ag.link);
      const std::uint32_t c_per_idx = link_chips_per_idx.at(ag.link);
      for (const auto& [local_ch, strip] : pairs) {
        const std::uint32_t chip =
            static_cast<std::uint32_t>(ag.idx) * c_per_idx + (local_ch / kDefaultChannelsPerChip);
        const std::uint32_t ch = local_ch % kDefaultChannelsPerChip;
        const std::size_t flat =
            adm_base[ag.link] + static_cast<std::size_t>(chip) * kDefaultChannelsPerChip + ch;
        if (flat >= cmap_rows.size() || cmap_rows[flat].connected) {
          report_out.error = "overlapping or out-of-bounds legacy mapping at adm=" +
                             std::to_string(ag.link) + " chip=" + std::to_string(chip) +
                             " ch=" + std::to_string(ch);
          return false;
        }
        cmap_rows[flat].connected = true;
        cmap_rows[flat].chamber = static_cast<std::int16_t>(ag.layer);
        cmap_rows[flat].view = std::string(1, ag.axis);
        cmap_rows[flat].channel_idx = strip;
      }
    }
  } else if (fs::is_regular_file(single_cm)) {
    std::string cm_text;
    if (!ReadFileToString(single_cm.string(), cm_text, report_out.error)) {
      return false;
    }
    std::vector<std::int16_t> idx_to_strip(512U, -1);
    std::uint32_t max_raw_idx = 0U;
    std::istringstream css(cm_text);
    std::string line;
    while (std::getline(css, line)) {
      line = Trim(line);
      if (line.empty() || line[0] == '#') {
        continue;
      }
      const auto cols = SplitCsvLine(line);
      if (cols.size() < 2U) {
        continue;
      }
      std::int64_t raw_idx = -1, strip = -1;
      if (ParseInt64(cols[0], raw_idx) && ParseInt64(cols[1], strip) && raw_idx >= 0 &&
          raw_idx < 512) {
        idx_to_strip[static_cast<std::size_t>(raw_idx)] = static_cast<std::int16_t>(strip);
        max_raw_idx = std::max<std::uint32_t>(max_raw_idx, static_cast<std::uint32_t>(raw_idx));
      }
    }

    adm_count = std::max<std::uint32_t>(adm_count, static_cast<std::uint32_t>(chambers.size()));
    std::uint32_t max_strips_geom = 0U;
    for (const auto& c : chambers) {
      max_strips_geom = std::max(max_strips_geom, std::max(c.n_strips_x, c.n_strips_y));
    }
    const std::uint32_t chips_per_plane = std::max<std::uint32_t>(
        3U, (std::max(max_raw_idx + 1U, max_strips_geom) + kDefaultChannelsPerChip - 1U) /
                kDefaultChannelsPerChip);
    const std::uint32_t chips_per_adm = chips_per_plane * 2U;
    chips_per_adm_list.assign(adm_count, chips_per_adm);
    adc_fc_per_lsb.assign(adm_count, 15.0 * kAdas2048FcCoeff);

    cmap_rows.reserve(adm_count * chips_per_adm * kDefaultChannelsPerChip);
    for (std::uint32_t adm = 0U; adm < adm_count; ++adm) {
      const auto& fallback_c = chambers[std::min<std::size_t>(adm, chambers.size() - 1U)];
      for (std::uint32_t chip = 0U; chip < chips_per_adm; ++chip) {
        const std::int16_t target_idx = static_cast<std::int16_t>(chip / chips_per_plane);
        const LegacyView* target_v = nullptr;
        for (const auto& cand_c : chambers) {
          if (cand_c.x_view.link == static_cast<std::int16_t>(adm) &&
              cand_c.x_view.idx == target_idx) {
            target_v = &cand_c.x_view;
            break;
          }
          if (cand_c.y_view.link == static_cast<std::int16_t>(adm) &&
              cand_c.y_view.idx == target_idx) {
            target_v = &cand_c.y_view;
            break;
          }
        }
        const char axis = (target_v != nullptr)
                              ? target_v->axis
                              : ((target_idx == fallback_c.x_view.idx) ? fallback_c.x_view.axis
                                                                       : fallback_c.y_view.axis);
        const std::int32_t ch_id =
            (target_v != nullptr) ? target_v->chamber : fallback_c.chamber_id;
        for (std::uint32_t ch = 0U; ch < kDefaultChannelsPerChip; ++ch) {
          const std::uint32_t local_idx = (chip % chips_per_plane) * kDefaultChannelsPerChip + ch;
          const std::int16_t strip =
              (local_idx < idx_to_strip.size()) ? idx_to_strip[local_idx] : -1;
          ChannelMapRow row{};
          row.adm = static_cast<std::uint8_t>(adm);
          row.chip = static_cast<std::uint8_t>(chip);
          row.ch = static_cast<std::uint8_t>(ch);
          if (strip >= 0 && (axis == 'X' || axis == 'Y')) {
            row.connected = true;
            row.chamber = static_cast<std::int16_t>(ch_id);
            row.view = std::string(1, axis);
            row.channel_idx = strip;
          }
          cmap_rows.push_back(std::move(row));
        }
      }
    }
  } else {
    report_out.error = "neither channel_mapping/ nor channel_mapping.csv found in " + opts.legacy_dir;
    return false;
  }

  for (const auto& r : cmap_rows) {
    if (r.connected) {
      ++mapped_count;
    } else {
      ++unconnected_count;
    }
  }
  if (mapped_count == 0U) {
    report_out.error = "converted channel map contains zero mapped channels";
    return false;
  }

  // 6. Prepare pedestal & threshold tables (optional CSV overrides or nominal defaults).
  std::map<std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>, PedestalRow> ped_map;
  if (opts.pedestal_csv_path.has_value()) {
    std::string ptext;
    if (!ReadFileToString(*opts.pedestal_csv_path, ptext, report_out.error)) {
      return false;
    }
    std::istringstream pss(ptext);
    std::string line;
    bool first = true;
    while (std::getline(pss, line)) {
      line = Trim(line);
      if (line.empty() || line[0] == '#') {
        continue;
      }
      if (first) {
        first = false;
        if (line.find("adm") != std::string::npos) {
          continue;
        }
      }
      const auto cols = SplitCsvLine(line);
      std::int64_t adm = 0, chip = 0, ch = 0;
      double mean = 16384.0, sigma = 32.0;
      if (cols.size() >= 6U && ParseInt64(cols[0], adm) && ParseInt64(cols[1], chip) &&
          ParseInt64(cols[2], ch) && ParseDouble(cols[3], mean) && ParseDouble(cols[4], sigma)) {
        PedestalRow pr{};
        pr.adm = static_cast<std::uint8_t>(adm);
        pr.chip = static_cast<std::uint8_t>(chip);
        pr.ch = static_cast<std::uint8_t>(ch);
        pr.mean_adc = mean;
        pr.sigma_adc = std::max(0.0, sigma);
        pr.status = cols[5].empty() ? std::string("ok") : cols[5];
        ped_map[{pr.adm, pr.chip, pr.ch}] = std::move(pr);
      }
    }
  }

  std::map<std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>, ThresholdRow> thr_map;
  if (opts.threshold_csv_path.has_value()) {
    std::string ttext;
    if (!ReadFileToString(*opts.threshold_csv_path, ttext, report_out.error)) {
      return false;
    }
    std::istringstream tss(ttext);
    std::string line;
    bool first = true;
    while (std::getline(tss, line)) {
      line = Trim(line);
      if (line.empty() || line[0] == '#') {
        continue;
      }
      if (first) {
        first = false;
        if (line.find("adm") != std::string::npos) {
          continue;
        }
      }
      const auto cols = SplitCsvLine(line);
      std::int64_t adm = 0, chip = 0, ch = 0;
      double pmean = 16384.0, delta = 128.0;
      if (cols.size() >= 7U && ParseInt64(cols[0], adm) && ParseInt64(cols[1], chip) &&
          ParseInt64(cols[2], ch) && ParseDouble(cols[3], pmean) && ParseDouble(cols[4], delta)) {
        ThresholdRow tr{};
        tr.adm = static_cast<std::uint8_t>(adm);
        tr.chip = static_cast<std::uint8_t>(chip);
        tr.ch = static_cast<std::uint8_t>(ch);
        tr.pedestal_mean_adc = pmean;
        tr.threshold_delta_adc = std::max(0.0, delta);
        tr.masked = (cols[5] == "true" || cols[5] == "1");
        tr.mask_reason = cols[6];
        thr_map[{tr.adm, tr.chip, tr.ch}] = std::move(tr);
      }
    }
  }

  // 7. Create output directory and write all 8 condition files + condition_package.toml.
  std::error_code ec;
  fs::create_directories(out_dir, ec);
  if (ec) {
    report_out.error = "failed creating out_dir '" + out_dir.string() + "': " + ec.message();
    return false;
  }

  auto write_out = [&](const std::string& filename, std::string_view content) -> bool {
    const std::string full = (out_dir / filename).string();
    if (!WriteTextFile(full, content, report_out.error)) {
      return false;
    }
    report_out.written_files.push_back(full);
    return true;
  };

  // 7a. planar.geometry.cond.toml
  {
    std::ostringstream oss;
    WriteEnvelopeMetaToml(oss, "planar.geometry", "planar.geometry.v1", opts,
                          opts.package_id + "-geometry",
                          "Converted mechanical planar geometry from legacy site config");
    oss << "[params]\n"
        << "frame_id = \"detector_local\"\n\n";
    for (const auto& c : chambers) {
      oss << "[[params.chambers]]\n"
          << "chamber_id = " << c.chamber_id << "\n"
          << "z_center_mm = " << FormatNum(c.z_center_mm) << "\n"
          << "drift_gap_mm = " << FormatNum(c.drift_gap_mm) << "\n"
          << "[params.chambers.apertures]\n"
          << "readout = [" << FormatNum(c.readout[0]) << ", " << FormatNum(c.readout[1]) << ", "
          << FormatNum(c.readout[2]) << ", " << FormatNum(c.readout[3]) << "]\n"
          << "fiducial = [" << FormatNum(c.fiducial[0]) << ", " << FormatNum(c.fiducial[1]) << ", "
          << FormatNum(c.fiducial[2]) << ", " << FormatNum(c.fiducial[3]) << "]\n"
          << "calib_core = [" << FormatNum(c.calib_core[0]) << ", " << FormatNum(c.calib_core[1])
          << ", " << FormatNum(c.calib_core[2]) << ", " << FormatNum(c.calib_core[3]) << "]\n";
      for (const LegacyView* vp : {&c.x_view, &c.y_view}) {
        oss << "[[params.chambers.views]]\n"
            << "view_id = \"" << vp->axis << "\"\n"
            << "kind = \"strip_1d\"\n"
            << "z_offset_mm = 0.0\n"
            << "angle_deg = " << FormatNum(vp->angle_deg) << "\n"
            << "n_channels = " << vp->n_channels << "\n"
            << "pitch_mm = " << FormatNum(vp->pitch_mm) << "\n"
            << "offset_mm = " << FormatNum(vp->canonical_offset_mm) << "\n";
      }
      oss << "\n";
    }
    if (!write_out("planar.geometry.cond.toml", oss.str())) {
      return false;
    }
  }

  // 7b. planar.channel_map.cond.ecsv
  {
    nlohmann::json hdr{
        {"datatype",
         {{{"name", "adm"}, {"datatype", "uint8"}},
          {{"name", "chip"}, {"datatype", "uint8"}},
          {{"name", "ch"}, {"datatype", "uint8"}},
          {{"name", "mux_idx"}, {"datatype", "uint8"}},
          {{"name", "connected"}, {"datatype", "bool"}},
          {{"name", "chamber"}, {"datatype", "int8"}},
          {{"name", "view"}, {"datatype", "string"}},
          {{"name", "channel_idx"}, {"datatype", "int16"}}}},
        {"meta",
         {{"format", "muon.condition.v1"},
          {"condition_type", "planar.channel_map"},
          {"schema_id", "planar.channel_map.v1"},
          {"meta",
           {{"author", opts.author},
            {"created_utc", opts.created_utc},
            {"detector_model", opts.detector_model},
            {"pedigree", opts.pedigree},
            {"label", opts.package_id + "-channel-map"},
            {"description", "Converted planar channel map from legacy site config"}}},
          {"params",
           {{"adm_count", adm_count},
            {"chips_per_adm_list", chips_per_adm_list},
            {"channels_per_chip", kDefaultChannelsPerChip},
            {"adc_fc_per_lsb", adc_fc_per_lsb}}}}},
    };
    const std::string hdr_dump = hdr.dump(2);
    std::ostringstream oss;
    oss << "# %ECSV 1.0\n# ---\n";
    std::istringstream hss(hdr_dump);
    std::string hline;
    while (std::getline(hss, hline)) {
      oss << "# " << hline << "\n";
    }
    oss << "adm,chip,ch,mux_idx,connected,chamber,view,channel_idx\n";
    for (const auto& r : cmap_rows) {
      oss << static_cast<unsigned>(r.adm) << ',' << static_cast<unsigned>(r.chip) << ','
          << static_cast<unsigned>(r.ch) << ',' << static_cast<unsigned>(r.mux_idx) << ','
          << (r.connected ? "true" : "false") << ',' << static_cast<int>(r.chamber) << ','
          << r.view << ',' << r.channel_idx << '\n';
    }
    if (!write_out("planar.channel_map.cond.ecsv", oss.str())) {
      return false;
    }
  }

  // 7c. planar.trigger_logic.cond.toml
  {
    std::ostringstream oss;
    WriteEnvelopeMetaToml(oss, "planar.trigger_logic", "planar.trigger_logic.v1", opts,
                          opts.package_id + "-trigger-logic",
                          "Default legacy coincidence trigger logic");
    oss << "[params]\n"
        << "trigger_chambers_min = " << std::min<std::size_t>(3U, chambers.size()) << "\n"
        << "fired_strips_min = 1\n"
        << "window_ticks = 16\n"
        << "deadtime_ticks = 0\n";
    if (!write_out("planar.trigger_logic.cond.toml", oss.str())) {
      return false;
    }
  }

  // 7d. planar.pedestal.cond.ecsv
  {
    const nlohmann::json calib = BuildCalibrationJson(
        "LegacyConvert",
        {{"mode", opts.pedestal_csv_path.has_value() ? "imported_csv" : "nominal_baseline"},
         {"default_mean_adc", 16384.0},
         {"default_sigma_adc", 250.0}},
        {{"quality_grade", "PASS"},
         {"residual_warnings", nlohmann::json::array()},
         {"channel_count", cmap_rows.size()}});
    nlohmann::json hdr{
        {"datatype",
         {{{"name", "adm"}, {"datatype", "uint8"}},
          {{"name", "chip"}, {"datatype", "uint8"}},
          {{"name", "ch"}, {"datatype", "uint8"}},
          {{"name", "mean_adc"}, {"datatype", "float64"}},
          {{"name", "sigma_adc"}, {"datatype", "float64"}},
          {{"name", "status"}, {"datatype", "string"}}}},
        {"meta",
         {{"format", "muon.condition.v1"},
          {"condition_type", "planar.pedestal"},
          {"schema_id", "planar.pedestal.v1"},
          {"meta",
           {{"author", opts.author},
            {"created_utc", opts.created_utc},
            {"detector_model", opts.detector_model},
            {"pedigree", opts.pedigree},
            {"label", opts.package_id + "-pedestal"},
            {"description", "Legacy pedestal baseline"}}},
          {"calibration", calib},
          {"params", {{"polarity", "negative"}}}}},
    };
    const std::string hdr_dump = hdr.dump(2);
    std::ostringstream oss;
    oss << "# %ECSV 1.0\n# ---\n";
    std::istringstream hss(hdr_dump);
    std::string hline;
    while (std::getline(hss, hline)) {
      oss << "# " << hline << "\n";
    }
    oss << "adm,chip,ch,mean_adc,sigma_adc,status\n";
    for (const auto& r : cmap_rows) {
      const auto it = ped_map.find({r.adm, r.chip, r.ch});
      const double mean = (it != ped_map.end()) ? it->second.mean_adc : 16384.0;
      const double sigma = (it != ped_map.end()) ? it->second.sigma_adc : 250.0;
      const std::string status =
          (it != ped_map.end()) ? it->second.status : (r.connected ? "nominal" : "unconnected");
      oss << static_cast<unsigned>(r.adm) << ',' << static_cast<unsigned>(r.chip) << ','
          << static_cast<unsigned>(r.ch) << ',' << FormatNum(mean) << ',' << FormatNum(sigma)
          << ',' << status << '\n';
    }
    if (!write_out("planar.pedestal.cond.ecsv", oss.str())) {
      return false;
    }
  }

  // 7e. planar.trigger_threshold.cond.ecsv
  {
    const nlohmann::json calib = BuildCalibrationJson(
        "LegacyConvert",
        {{"mode", opts.threshold_csv_path.has_value() ? "imported_csv" : "nominal_4sigma"},
         {"default_threshold_delta_adc", 128.0}},
        {{"quality_grade", "PASS"},
         {"residual_warnings", nlohmann::json::array()},
         {"channel_count", cmap_rows.size()}});
    nlohmann::json hdr{
        {"datatype",
         {{{"name", "adm"}, {"datatype", "uint8"}},
          {{"name", "chip"}, {"datatype", "uint8"}},
          {{"name", "ch"}, {"datatype", "uint8"}},
          {{"name", "pedestal_mean_adc"}, {"datatype", "float64"}},
          {{"name", "threshold_delta_adc"}, {"datatype", "float64"}},
          {{"name", "masked"}, {"datatype", "bool"}},
          {{"name", "mask_reason"}, {"datatype", "string"}}}},
        {"meta",
         {{"format", "muon.condition.v1"},
          {"condition_type", "planar.trigger_threshold"},
          {"schema_id", "planar.trigger_threshold.v1"},
          {"meta",
           {{"author", opts.author},
            {"created_utc", opts.created_utc},
            {"detector_model", opts.detector_model},
            {"pedigree", opts.pedigree},
            {"label", opts.package_id + "-trigger-threshold"},
            {"description", "Board-independent legacy trigger threshold table"}}},
          {"calibration", calib},
          {"params", nlohmann::json::object()}}},
    };
    const std::string hdr_dump = hdr.dump(2);
    std::ostringstream oss;
    oss << "# %ECSV 1.0\n# ---\n";
    std::istringstream hss(hdr_dump);
    std::string hline;
    while (std::getline(hss, hline)) {
      oss << "# " << hline << "\n";
    }
    oss << "adm,chip,ch,pedestal_mean_adc,threshold_delta_adc,masked,mask_reason\n";
    for (const auto& r : cmap_rows) {
      const auto it = thr_map.find({r.adm, r.chip, r.ch});
      const double pmean = (it != thr_map.end()) ? it->second.pedestal_mean_adc : 16384.0;
      const double delta = (it != thr_map.end()) ? it->second.threshold_delta_adc : 128.0;
      const bool masked = (it != thr_map.end()) ? it->second.masked : (!r.connected);
      const std::string reason =
          (it != thr_map.end()) ? it->second.mask_reason : (r.connected ? "" : "unconnected");
      oss << static_cast<unsigned>(r.adm) << ',' << static_cast<unsigned>(r.chip) << ','
          << static_cast<unsigned>(r.ch) << ',' << FormatNum(pmean) << ',' << FormatNum(delta)
          << ',' << (masked ? "true" : "false") << ',' << reason << '\n';
    }
    if (!write_out("planar.trigger_threshold.cond.ecsv", oss.str())) {
      return false;
    }
  }

  // 7f. planar.alignment.cond.toml
  {
    std::ostringstream oss;
    WriteEnvelopeMetaToml(oss, "planar.alignment", "planar.alignment.v1", opts,
                          opts.package_id + "-alignment",
                          "Nominal zero internal alignment (legacy alignmentbase ignored)");
    WriteLegacyCalibrationToml(
        oss, "LegacyConvert",
        {{"ignored_legacy_alignmentbase", true}},
        {{"quality_grade", "PASS"},
         {"residual_warnings", nlohmann::json::array()},
         {"chambers", chambers.size()}});
    oss << "[params]\n\n";
    for (const auto& c : chambers) {
      oss << "[[params.chambers]]\n"
          << "chamber_id = " << c.chamber_id << "\n"
          << "dx_mm = 0.0\n"
          << "dy_mm = 0.0\n"
          << "dz_mm = 0.0\n"
          << "dtheta_x_rad = 0.0\n"
          << "dtheta_y_rad = 0.0\n"
          << "dphi_z_rad = 0.0\n\n";
    }
    if (!write_out("planar.alignment.cond.toml", oss.str())) {
      return false;
    }
  }

  // 7g. planar.chamber_response.cond.toml
  {
    std::ostringstream oss;
    WriteEnvelopeMetaToml(oss, "planar.chamber_response", "planar.chamber_response.v1", opts,
                          opts.package_id + "-chamber-response",
                          "Nominal planar chamber response and Townsend gas gain reference");
    WriteLegacyCalibrationToml(
        oss, "LegacyConvert",
        {{"gas_mixture", "Ar:CO2(93:7)"}},
        {{"quality_grade", "PASS"},
         {"residual_warnings", nlohmann::json::array()},
         {"chambers", chambers.size()}});
    oss << "[params]\n"
        << "[params.gas_gain_model]\n"
        << "ref_temp_c = 20.0\n"
        << "ref_abs_pressure_kpa = 101.325\n"
        << "gas_mixture = \"Ar:CO2(93:7)\"\n"
        << "townsend_a = 0.0\n"
        << "townsend_b = 0.0\n\n";
    for (const auto& c : chambers) {
      oss << "[[params.chambers]]\n"
          << "chamber_id = " << c.chamber_id << "\n"
          << "enabled = true\n"
          << "ref_mesh_hv_v = " << FormatNum(c.ref_mesh_hv_v) << "\n"
          << "log_w0 = 4.5\n"
          << "pos_sigma_scale = 1.0\n"
          << "drift_broadening_mm_per_slope = " << FormatNum(c.drift_broadening) << "\n";
      for (const char* vid : {"X", "Y"}) {
        oss << "[[params.chambers.views]]\n"
            << "view_id = \"" << vid << "\"\n"
            << "eff = 1.0\n"
            << "sigma_eff = 0.0\n";
      }
      oss << "\n";
    }
    if (!write_out("planar.chamber_response.cond.toml", oss.str())) {
      return false;
    }
  }

  // 7h. station.imu_mount.cond.toml
  {
    std::ostringstream oss;
    WriteEnvelopeMetaToml(oss, "station.imu_mount", "station.imu_mount.v1", opts,
                          opts.package_id + "-imu-mount",
                          "Nominal identity chassis tare between detector_local and inclinometer_body");
    oss << "[params]\n"
        << "parent_frame_id = \"inclinometer_body\"\n"
        << "child_frame_id = \"detector_local\"\n"
        << "q_xyzw = [0.0, 0.0, 0.0, 1.0]\n"
        << "t_mm = [0.0, 0.0, 0.0]\n";
    if (!write_out("station.imu_mount.cond.toml", oss.str())) {
      return false;
    }
  }

  // 7i. condition_package.toml
  {
    std::ostringstream oss;
    oss << "[package]\n"
        << "package_id = " << EscapeTomlString(opts.package_id) << "\n"
        << "detector_model = " << EscapeTomlString(opts.detector_model) << "\n"
        << "author = " << EscapeTomlString(opts.author) << "\n"
        << "description = \"Canonical v3 conditions package converted from legacy site config\"\n\n";
    const std::pair<const char*, const char*> entries[8] = {
        {"planar.geometry", "planar.geometry.cond.toml"},
        {"planar.channel_map", "planar.channel_map.cond.ecsv"},
        {"planar.trigger_logic", "planar.trigger_logic.cond.toml"},
        {"planar.pedestal", "planar.pedestal.cond.ecsv"},
        {"planar.trigger_threshold", "planar.trigger_threshold.cond.ecsv"},
        {"planar.alignment", "planar.alignment.cond.toml"},
        {"planar.chamber_response", "planar.chamber_response.cond.toml"},
        {"station.imu_mount", "station.imu_mount.cond.toml"},
    };
    for (const auto& [ctype, file] : entries) {
      oss << "[[payloads]]\n"
          << "condition_type = \"" << ctype << "\"\n"
          << "file = \"" << file << "\"\n"
          << "epoch_id = 1\n"
          << "pedigree = " << EscapeTomlString(opts.pedigree) << "\n\n";
    }
    if (!write_out("condition_package.toml", oss.str())) {
      return false;
    }
  }

  report_out.ok = true;
  report_out.package_id = opts.package_id;
  report_out.detector_model = opts.detector_model;
  report_out.chamber_count = static_cast<std::uint32_t>(chambers.size());
  report_out.adm_count = adm_count;
  report_out.chips_per_adm_list = std::move(chips_per_adm_list);
  report_out.mapped_channels = mapped_count;
  report_out.unconnected_channels = unconnected_count;
  return true;
}

}  // namespace muon::tools::legacy_convert
