#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <locale>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <unistd.h>

#include <nlohmann/json.hpp>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"

using Catch::Approx;
using namespace muon::conditions::v3;

namespace {

constexpr double kPi = 3.14159265358979323846;

struct RawLegacyPlane {
  std::int8_t layer{0};
  char axis{'X'};
  std::int16_t link{-1};
  std::int16_t idx{-1};
  bool is_pos{true};
  std::int32_t lsb{15};
  double width_mm{1.6};
  double offset_mm{-204.0};
  std::uint32_t n_strips{256U};
};

struct RawLegacyBox {
  double min_x_mm{0.0};
  double max_x_mm{0.0};
  double min_y_mm{0.0};
  double max_y_mm{0.0};
};

struct RawLegacyLayer {
  std::int8_t layer{0};
  double z_mm{0.0};
  double drift_gap_mm{5.0};
  double size_x_mm{409.6};
  double size_y_mm{409.6};
  std::uint32_t n_strips_x{256U};
  std::uint32_t n_strips_y{256U};
  bool has_hitrange{false};
  double hit_min_x_mm{0.0};
  double hit_max_x_mm{0.0};
  double hit_min_y_mm{0.0};
  double hit_max_y_mm{0.0};
  RawLegacyBox readout_box_mm{};
  RawLegacyBox fiducial_box_mm{};
  RawLegacyBox calib_core_box_mm{};
  RawLegacyPlane x_plane{};
  RawLegacyPlane y_plane{};
};

struct RawLegacyGeom {
  std::vector<RawLegacyLayer> layers{};
  std::vector<RawLegacyPlane> active_planes{};

  [[nodiscard]] double StripToLocalMm(std::int8_t layer, char axis, double strip) const {
    const auto& lg = layers.at(static_cast<std::size_t>(layer));
    const auto& pg = (axis == 'X') ? lg.x_plane : lg.y_plane;
    const double sgn = pg.is_pos ? 1.0 : -1.0;
    return sgn * (pg.offset_mm + strip * pg.width_mm);
  }
};

struct RawLegacyCmapEntry {
  bool connected{false};
  std::int8_t layer{-1};
  char axis{'-'};
  std::int16_t strip{-1};
};

struct RawLegacyCmap {
  std::uint32_t adm_count{0U};
  std::uint32_t channels_per_chip{128U};
  std::vector<std::uint32_t> chips_per_adm{};
  std::vector<RawLegacyCmapEntry> entries{};
  std::vector<std::size_t> adm_base{};

  [[nodiscard]] std::uint32_t ChipsOnAdm(std::uint8_t adm) const noexcept {
    return (adm < chips_per_adm.size()) ? chips_per_adm[adm] : 0U;
  }

  [[nodiscard]] const RawLegacyCmapEntry* Lookup(std::uint8_t adm,
                                                 std::uint8_t chip,
                                                 std::uint8_t ch) const noexcept {
    if (adm >= adm_count || chip >= chips_per_adm[adm] || ch >= channels_per_chip) {
      return nullptr;
    }
    const std::size_t idx =
        adm_base[adm] + static_cast<std::size_t>(chip) * channels_per_chip + ch;
    return (idx < entries.size()) ? &entries[idx] : nullptr;
  }
};

std::string TrimStr(std::string s) {
  auto is_ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (!s.empty() && is_ws(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
  while (!s.empty() && is_ws(static_cast<unsigned char>(s.back()))) s.pop_back();
  return s;
}

std::vector<std::string> SplitCsv(const std::string& line) {
  std::vector<std::string> out;
  std::stringstream ss(line);
  std::string c;
  while (std::getline(ss, c, ',')) out.push_back(TrimStr(c));
  return out;
}

bool ParseI32(const std::string& s, std::int32_t& out) {
  const std::string t = TrimStr(s);
  if (t.empty()) return false;
  std::int32_t v = 0;
  const auto res = std::from_chars(t.data(), t.data() + t.size(), v, 10);
  if (res.ec != std::errc{} || res.ptr != t.data() + t.size()) return false;
  out = v;
  return true;
}

bool ParseF64(const std::string& s, double& out) {
  const std::string t = TrimStr(s);
  if (t.empty()) return false;
  std::istringstream iss(t);
  iss.imbue(std::locale::classic());
  double v = 0.0;
  iss >> v;
  if (iss.fail() || !iss.eof() || !std::isfinite(v)) return false;
  out = v;
  return true;
}

bool ReadDoublesList(const std::filesystem::path& p, std::vector<double>& out) {
  std::ifstream ifs(p);
  if (!ifs.is_open()) return false;
  out.clear();
  std::string tok;
  while (ifs >> tok) {
    double v = 0.0;
    if (ParseF64(tok, v)) out.push_back(v);
  }
  return true;
}

bool ParseRawLegacyDir(const std::string& legacy_dir_str,
                       RawLegacyGeom& geom_out,
                       RawLegacyCmap& cmap_out,
                       std::string& err_out) {
  namespace fs = std::filesystem;
  const fs::path legacy_dir(legacy_dir_str);
  geom_out = RawLegacyGeom{};
  cmap_out = RawLegacyCmap{};

  const fs::path sys_path = legacy_dir / "system.json";
  if (fs::is_regular_file(sys_path)) {
    std::ifstream sfs(sys_path);
    if (!sfs.is_open()) {
      err_out = "failed opening " + sys_path.string();
      return false;
    }
    const auto j = nlohmann::json::parse(sfs);
    if (j.contains("geometry") && j["geometry"].is_object()) {
      const auto& g = j["geometry"];
      const std::uint32_t layer_nr = g.value("layer_nr", 0U);
      geom_out.layers.resize(layer_nr);
      for (std::uint32_t l = 0U; l < layer_nr; ++l) {
        geom_out.layers[l].layer = static_cast<std::int8_t>(l);
      }
      if (g.contains("layer_position") && g["layer_position"].is_array()) {
        for (std::size_t l = 0; l < g["layer_position"].size() && l < geom_out.layers.size(); ++l) {
          if (g["layer_position"][l].is_array() && g["layer_position"][l].size() >= 3U) {
            geom_out.layers[l].z_mm = g["layer_position"][l][2].get<double>();
          }
        }
      }
      if (g.contains("layer_size") && g["layer_size"].is_array()) {
        for (std::size_t l = 0; l < g["layer_size"].size() && l < geom_out.layers.size(); ++l) {
          if (g["layer_size"][l].is_array() && g["layer_size"][l].size() >= 2U) {
            geom_out.layers[l].size_x_mm = g["layer_size"][l][0].get<double>();
            geom_out.layers[l].size_y_mm = g["layer_size"][l][1].get<double>();
          }
        }
      }
      if (g.contains("layer_cells") && g["layer_cells"].is_array() && !g["layer_cells"].empty()) {
        for (std::size_t l = 0; l < geom_out.layers.size(); ++l) {
          const std::size_t src =
              (l < g["layer_cells"].size()) ? l : (g["layer_cells"].size() - 1U);
          if (g["layer_cells"][src].is_array() && g["layer_cells"][src].size() >= 2U) {
            geom_out.layers[l].n_strips_x = g["layer_cells"][src][0].get<std::uint32_t>();
            geom_out.layers[l].n_strips_y = g["layer_cells"][src][1].get<std::uint32_t>();
          }
        }
      }
    }
  }

  const fs::path z_path = legacy_dir / "z_position.csv";
  if (fs::is_regular_file(z_path)) {
    std::ifstream zfs(z_path);
    std::string line;
    if (std::getline(zfs, line)) {
      const auto cells = SplitCsv(line);
      if (geom_out.layers.size() < cells.size()) {
        const std::size_t old_n = geom_out.layers.size();
        geom_out.layers.resize(cells.size());
        for (std::size_t l = old_n; l < cells.size(); ++l) {
          geom_out.layers[l].layer = static_cast<std::int8_t>(l);
        }
      }
      for (std::size_t l = 0; l < cells.size(); ++l) {
        double zv = 0.0;
        if (ParseF64(cells[l], zv)) geom_out.layers[l].z_mm = zv;
      }
    }
  }
  if (geom_out.layers.empty()) {
    err_out = "no layers in " + legacy_dir_str;
    return false;
  }

  std::uint32_t max_active_link = 0U;
  std::uint32_t max_active_idx = 0U;
  bool any_active = false;
  {
    std::ifstream lfs(legacy_dir / "link_mapping.csv");
    std::string header;
    if (!lfs.is_open() || !std::getline(lfs, header)) {
      err_out = "failed reading link_mapping.csv in " + legacy_dir_str;
      return false;
    }
    const auto hdrs = SplitCsv(header);
    bool has_is_pos = false;
    for (const auto& h : hdrs) {
      if (h == "is_pos") has_is_pos = true;
    }
    std::string line;
    while (std::getline(lfs, line)) {
      line = TrimStr(line);
      if (line.empty() || line[0] == '#') continue;
      const auto cols = SplitCsv(line);
      if (cols.size() < (has_is_pos ? 8U : 7U)) continue;
      std::int32_t link = -1, idx = -1, layer = -1, is_x = -1, is_pos = 1, lsb = 15;
      double width = 1.6, offset = 0.0;
      if (!ParseI32(cols[0], link) || !ParseI32(cols[1], idx) || !ParseI32(cols[2], layer) ||
          !ParseI32(cols[3], is_x)) {
        continue;
      }
      if (layer < 0 || static_cast<std::size_t>(layer) >= geom_out.layers.size()) continue;
      std::size_t c = 4U;
      if (has_is_pos) {
        if (!ParseI32(cols[c++], is_pos)) is_pos = 1;
      }
      if (!ParseI32(cols[c++], lsb)) lsb = 15;
      if (!ParseF64(cols[c++], width)) width = 1.6;
      if (!ParseF64(cols[c++], offset)) offset = 0.0;

      auto& lg = geom_out.layers[static_cast<std::size_t>(layer)];
      RawLegacyPlane pg{};
      pg.layer = static_cast<std::int8_t>(layer);
      pg.axis = (is_x == 1) ? 'X' : 'Y';
      pg.link = static_cast<std::int16_t>(link);
      pg.idx = static_cast<std::int16_t>(idx);
      pg.is_pos = (is_pos != 0);
      pg.lsb = lsb;
      pg.width_mm = width;
      pg.offset_mm = offset;
      pg.n_strips = (pg.axis == 'X') ? lg.n_strips_x : lg.n_strips_y;
      if (pg.axis == 'X') lg.x_plane = pg;
      else lg.y_plane = pg;
      geom_out.active_planes.push_back(pg);
      if (!any_active || static_cast<std::uint32_t>(link) > max_active_link) {
        max_active_link = static_cast<std::uint32_t>(link);
      }
      if (!any_active || static_cast<std::uint32_t>(idx) > max_active_idx) {
        max_active_idx = static_cast<std::uint32_t>(idx);
      }
      any_active = true;
    }
  }
  if (!any_active) {
    err_out = "no active links in " + legacy_dir_str;
    return false;
  }

  std::vector<double> global_hr;
  if (fs::is_regular_file(legacy_dir / "detector_hitrange.csv")) {
    ReadDoublesList(legacy_dir / "detector_hitrange.csv", global_hr);
  } else if (fs::is_regular_file(legacy_dir / "detector_hitrange.txt")) {
    ReadDoublesList(legacy_dir / "detector_hitrange.txt", global_hr);
  }
  for (std::size_t l = 0; l < geom_out.layers.size(); ++l) {
    auto& lg = geom_out.layers[l];
    std::vector<double> hr;
    if (fs::is_regular_file(legacy_dir / "detector_hitrange" / (std::to_string(l) + ".csv"))) {
      ReadDoublesList(legacy_dir / "detector_hitrange" / (std::to_string(l) + ".csv"), hr);
    } else if (fs::is_regular_file(legacy_dir / "detector_hitrange" /
                                   (std::to_string(l) + ".txt"))) {
      ReadDoublesList(legacy_dir / "detector_hitrange" / (std::to_string(l) + ".txt"), hr);
    } else {
      hr = global_hr;
    }
    if (hr.size() >= 4U) {
      lg.has_hitrange = true;
      lg.hit_min_x_mm = hr[0];
      lg.hit_max_x_mm = hr[1];
      lg.hit_min_y_mm = hr[2];
      lg.hit_max_y_mm = hr[3];
    } else if (hr.size() >= 2U) {
      lg.has_hitrange = true;
      lg.hit_min_x_mm = hr[0];
      lg.hit_max_x_mm = hr[1];
      lg.hit_min_y_mm = hr[0];
      lg.hit_max_y_mm = hr[1];
    }
    const double px = lg.x_plane.width_mm > 0.0 ? lg.x_plane.width_mm : 1.6;
    const double py = lg.y_plane.width_mm > 0.0 ? lg.y_plane.width_mm : 1.6;
    const double sx = lg.size_x_mm > 0.0 ? lg.size_x_mm : static_cast<double>(lg.n_strips_x) * px;
    const double sy = lg.size_y_mm > 0.0 ? lg.size_y_mm : static_cast<double>(lg.n_strips_y) * py;
    const double hx = 0.5 * std::max(1.0, sx);
    const double hy = 0.5 * std::max(1.0, sy);
    const double fix = std::min(hx * 0.25, std::max(2.0 * px, 3.2));
    const double fiy = std::min(hy * 0.25, std::max(2.0 * py, 3.2));
    const double cix = std::min(hx * 0.35, std::max(15.0, 3.0 * lg.drift_gap_mm));
    const double ciy = std::min(hy * 0.35, std::max(15.0, 3.0 * lg.drift_gap_mm));
    lg.readout_box_mm = {-hx, hx, -hy, hy};
    lg.fiducial_box_mm =
        lg.has_hitrange
            ? RawLegacyBox{lg.hit_min_x_mm, lg.hit_max_x_mm, lg.hit_min_y_mm, lg.hit_max_y_mm}
            : RawLegacyBox{-hx + fix, hx - fix, -hy + fiy, hy - fiy};
    lg.calib_core_box_mm = {
        std::max(lg.fiducial_box_mm.min_x_mm + 4.0, -hx + cix),
        std::min(lg.fiducial_box_mm.max_x_mm - 4.0, hx - cix),
        std::max(lg.fiducial_box_mm.min_y_mm + 4.0, -hy + ciy),
        std::min(lg.fiducial_box_mm.max_y_mm - 4.0, hy - ciy),
    };
  }

  auto load_cm_pairs = [&](const fs::path& p,
                           std::vector<std::pair<std::uint16_t, std::int16_t>>& pairs,
                           std::uint32_t& max_local_ch) -> bool {
    pairs.clear();
    max_local_ch = 0U;
    std::ifstream cfs(p);
    if (!cfs.is_open()) {
      err_out = "failed opening channel map CSV: " + p.string();
      return false;
    }
    std::string line;
    while (std::getline(cfs, line)) {
      line = TrimStr(line);
      if (line.empty() || line[0] == '#') continue;
      const auto cols = SplitCsv(line);
      if (cols.size() < 2U) continue;
      std::int32_t lch = -1, strip = -1;
      if (ParseI32(cols[0], lch) && ParseI32(cols[1], strip) && lch >= 0 && lch < 1024 &&
          strip >= 0) {
        max_local_ch = std::max<std::uint32_t>(max_local_ch, static_cast<std::uint32_t>(lch));
        pairs.emplace_back(static_cast<std::uint16_t>(lch), static_cast<std::int16_t>(strip));
      }
    }
    return true;
  };

  const fs::path cm_dir = legacy_dir / "channel_mapping";
  const fs::path single_cm = legacy_dir / "channel_mapping.csv";
  cmap_out.adm_count = max_active_link + 1U;
  cmap_out.channels_per_chip = 128U;

  if (fs::is_directory(cm_dir)) {
    std::unordered_map<std::uint8_t, std::vector<std::pair<std::uint16_t, std::int16_t>>> tables;
    std::unordered_map<std::uint8_t, std::uint32_t> chips_per_idx;
    std::vector<std::uint32_t> adm_max_idx(cmap_out.adm_count, 0U);
    for (const auto& ag : geom_out.active_planes) {
      const auto adm = static_cast<std::uint8_t>(ag.link);
      adm_max_idx[adm] =
          std::max<std::uint32_t>(adm_max_idx[adm], static_cast<std::uint32_t>(ag.idx));
      if (tables.count(adm) == 0U) {
        std::vector<std::pair<std::uint16_t, std::int16_t>> pairs;
        std::uint32_t max_lch = 0U;
        if (!load_cm_pairs(cm_dir / (std::to_string(adm) + ".csv"), pairs, max_lch)) return false;
        chips_per_idx[adm] = std::max<std::uint32_t>(3U, (max_lch + 128U) / 128U);
        tables.emplace(adm, std::move(pairs));
      }
    }
    cmap_out.chips_per_adm.resize(cmap_out.adm_count, (max_active_idx + 1U) * 3U);
    cmap_out.adm_base.resize(cmap_out.adm_count, 0U);
    std::size_t total = 0U;
    for (std::uint32_t adm = 0U; adm < cmap_out.adm_count; ++adm) {
      if (auto it = chips_per_idx.find(static_cast<std::uint8_t>(adm)); it != chips_per_idx.end()) {
        cmap_out.chips_per_adm[adm] = (adm_max_idx[adm] + 1U) * it->second;
      }
      cmap_out.adm_base[adm] = total;
      total += static_cast<std::size_t>(cmap_out.chips_per_adm[adm]) * 128U;
    }
    cmap_out.entries.resize(total);
    for (const auto& ag : geom_out.active_planes) {
      const auto adm = static_cast<std::uint8_t>(ag.link);
      const std::uint32_t c_per_idx = chips_per_idx.at(adm);
      for (const auto& [lch, strip] : tables.at(adm)) {
        const std::uint32_t chip = static_cast<std::uint32_t>(ag.idx) * c_per_idx + (lch / 128U);
        const std::uint32_t ch = lch % 128U;
        const std::size_t flat = cmap_out.adm_base[adm] + static_cast<std::size_t>(chip) * 128U + ch;
        cmap_out.entries[flat] = {true, ag.layer, ag.axis, static_cast<std::int16_t>(strip)};
      }
    }
  } else if (fs::is_regular_file(single_cm)) {
    std::vector<std::pair<std::uint16_t, std::int16_t>> pairs;
    std::uint32_t max_lch = 0U;
    if (!load_cm_pairs(single_cm, pairs, max_lch)) return false;
    std::uint32_t max_strips_geom = 0U;
    for (const auto& lg : geom_out.layers) {
      max_strips_geom = std::max(max_strips_geom, std::max(lg.n_strips_x, lg.n_strips_y));
    }
    const std::uint32_t c_per_idx =
        std::max<std::uint32_t>(3U, (std::max(max_lch + 1U, max_strips_geom) + 127U) / 128U);
    const std::uint32_t c_per_adm = (max_active_idx + 1U) * c_per_idx;
    cmap_out.chips_per_adm.assign(cmap_out.adm_count, c_per_adm);
    cmap_out.adm_base.resize(cmap_out.adm_count, 0U);
    for (std::uint32_t a = 0U; a < cmap_out.adm_count; ++a) {
      cmap_out.adm_base[a] = static_cast<std::size_t>(a) * c_per_adm * 128U;
    }
    cmap_out.entries.resize(static_cast<std::size_t>(cmap_out.adm_count) * c_per_adm * 128U);
    for (const auto& ag : geom_out.active_planes) {
      for (const auto& [lch, strip] : pairs) {
        const std::uint32_t chip = static_cast<std::uint32_t>(ag.idx) * c_per_idx + (lch / 128U);
        const std::uint32_t ch = lch % 128U;
        const std::size_t flat =
            cmap_out.adm_base[static_cast<std::uint8_t>(ag.link)] +
            static_cast<std::size_t>(chip) * 128U + ch;
        if (flat < cmap_out.entries.size()) {
          cmap_out.entries[flat] = {true, ag.layer, ag.axis, static_cast<std::int16_t>(strip)};
        }
      }
    }
  } else {
    const fs::path ws(MUON_WORKSPACE_ROOT);
    std::vector<std::pair<std::uint16_t, std::int16_t>> pairs_384, pairs_256;
    std::uint32_t max_384 = 0U, max_256 = 0U;
    if (!load_cm_pairs(ws / "legacy/config/nankeda/channel_mapping.csv", pairs_384, max_384) ||
        !load_cm_pairs(ws / "legacy/config/shentie/channel_mapping/0.csv", pairs_256, max_256)) {
      return false;
    }
    const std::uint32_t c_per_idx = 3U;
    const std::uint32_t c_per_adm = (max_active_idx + 1U) * c_per_idx;
    cmap_out.chips_per_adm.assign(cmap_out.adm_count, c_per_adm);
    cmap_out.adm_base.resize(cmap_out.adm_count, 0U);
    for (std::uint32_t a = 0U; a < cmap_out.adm_count; ++a) {
      cmap_out.adm_base[a] = static_cast<std::size_t>(a) * c_per_adm * 128U;
    }
    cmap_out.entries.resize(static_cast<std::size_t>(cmap_out.adm_count) * c_per_adm * 128U);
    for (const auto& ag : geom_out.active_planes) {
      const auto& pairs = (ag.n_strips == 384U) ? pairs_384 : pairs_256;
      for (const auto& [lch, strip] : pairs) {
        const std::uint32_t chip = static_cast<std::uint32_t>(ag.idx) * c_per_idx + (lch / 128U);
        const std::uint32_t ch = lch % 128U;
        const std::size_t flat =
            cmap_out.adm_base[static_cast<std::uint8_t>(ag.link)] +
            static_cast<std::size_t>(chip) * 128U + ch;
        if (flat < cmap_out.entries.size()) {
          cmap_out.entries[flat] = {true, ag.layer, ag.axis, static_cast<std::int16_t>(strip)};
        }
      }
    }
  }
  return true;
}

struct TempDirGuard {
  std::filesystem::path path;
  explicit TempDirGuard(std::string prefix) {
    path = std::filesystem::temp_directory_path() /
           (prefix + "_" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
  }
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void VerifyPackageAgainstLegacyDir(const std::string& pkg_dir,
                                   const std::string& legacy_dir,
                                   const std::string& station_id,
                                   const std::filesystem::path& scratch_db) {
  RegisterBuiltinConditionTypes();

  std::vector<ConditionDocument> docs;
  std::string err;
  REQUIRE(BaselineGenerator::ExpandPlanarPackage(pkg_dir, docs, err));
  REQUIRE(docs.size() == 8U);

  REQUIRE(ConditionsEditor::InitStore(scratch_db.string(), pkg_dir, station_id, "parity-test",
                                      err));

  ConditionsBindingConfig bcfg{};
  bcfg.db_path = scratch_db.string();
  bcfg.spec.defaults.condition_set = kConditionSetLiveOnline;
  std::unique_ptr<ConditionsProvider> provider;
  REQUIRE(ConditionsProvider::Open(bcfg, provider, err));

  std::shared_ptr<const ConditionsSlice> slice;
  REQUIRE(provider->AcquireSlice(1'000'000'000LL, slice, err));

  const auto geom_v3 =
      slice->Get<PlanarGeometry>(provider->ResolveSlot(PlanarGeometry::kTypeId));
  const auto cmap_v3 =
      slice->Get<PlanarChannelMap>(provider->ResolveSlot(PlanarChannelMap::kTypeId));
  const auto ped_v3 =
      slice->Get<PlanarPedestal>(provider->ResolveSlot(PlanarPedestal::kTypeId));
  const auto thr_v3 = slice->Get<PlanarTriggerThreshold>(
      provider->ResolveSlot(PlanarTriggerThreshold::kTypeId));
  const auto align_v3 =
      slice->Get<PlanarAlignment>(provider->ResolveSlot(PlanarAlignment::kTypeId));
  const auto resp_v3 =
      slice->Get<PlanarChamberResponse>(provider->ResolveSlot(PlanarChamberResponse::kTypeId));
  const auto trig_v3 =
      slice->Get<PlanarTriggerLogic>(provider->ResolveSlot(PlanarTriggerLogic::kTypeId));
  const auto imu_v3 =
      slice->Get<StationImuMount>(provider->ResolveSlot(StationImuMount::kTypeId));

  REQUIRE(geom_v3 != nullptr);
  REQUIRE(cmap_v3 != nullptr);
  REQUIRE(ped_v3 != nullptr);
  REQUIRE(thr_v3 != nullptr);
  REQUIRE(align_v3 != nullptr);
  REQUIRE(resp_v3 != nullptr);
  REQUIRE(trig_v3 != nullptr);
  REQUIRE(imu_v3 != nullptr);

  // Alignment is nominal zero (< 1e-12)
  REQUIRE(align_v3->chambers.size() == geom_v3->chambers.size());
  for (const auto& ca : align_v3->chambers) {
    REQUIRE(std::abs(ca.dx_mm) < 1e-12);
    REQUIRE(std::abs(ca.dy_mm) < 1e-12);
    REQUIRE(std::abs(ca.dz_mm) < 1e-12);
    REQUIRE(std::abs(ca.dtheta_x_rad) < 1e-12);
    REQUIRE(std::abs(ca.dtheta_y_rad) < 1e-12);
    REQUIRE(std::abs(ca.dphi_z_rad) < 1e-12);
  }

  // Pedestal & threshold parity (< 1e-12)
  REQUIRE(ped_v3->entries.size() == cmap_v3->entries.size());
  REQUIRE(thr_v3->entries.size() == cmap_v3->entries.size());
  for (const auto& ce : cmap_v3->entries) {
    const auto* pe = ped_v3->Lookup(ce.adm, ce.chip, ce.ch);
    const auto* te = thr_v3->Lookup(ce.adm, ce.chip, ce.ch);
    REQUIRE(pe != nullptr);
    REQUIRE(te != nullptr);
    REQUIRE(std::abs(pe->mean_adc - 16384.0) < 1e-12);
    REQUIRE(std::abs(pe->sigma_adc - 250.0) < 1e-12);
    REQUIRE(std::abs(te->pedestal_mean_adc - 16384.0) < 1e-12);
    REQUIRE(std::abs(te->threshold_delta_adc - 128.0) < 1e-12);
    REQUIRE(te->masked == !ce.connected);
  }

  RawLegacyGeom leg_geom;
  RawLegacyCmap leg_cmap;
  REQUIRE(ParseRawLegacyDir(legacy_dir, leg_geom, leg_cmap, err));

  // 1. Geometry parity (< 1e-12)
  REQUIRE(geom_v3->chambers.size() == leg_geom.layers.size());
  for (std::size_t i = 0; i < leg_geom.layers.size(); ++i) {
    const auto* lg = &leg_geom.layers[i];
    const auto* ch = geom_v3->FindChamber(static_cast<std::int32_t>(i));
    REQUIRE(ch != nullptr);
    REQUIRE(std::abs(ch->z_center_mm - lg->z_mm) < 1e-12);
    REQUIRE(std::abs(ch->drift_gap_mm - lg->drift_gap_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.readout.min_x_mm - lg->readout_box_mm.min_x_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.readout.max_x_mm - lg->readout_box_mm.max_x_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.fiducial.min_x_mm - lg->fiducial_box_mm.min_x_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.fiducial.max_x_mm - lg->fiducial_box_mm.max_x_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.calib_core.min_x_mm - lg->calib_core_box_mm.min_x_mm) < 1e-12);
    REQUIRE(std::abs(ch->apertures.calib_core.max_x_mm - lg->calib_core_box_mm.max_x_mm) < 1e-12);

    const auto* vx = ch->FindView("X");
    const auto* vy = ch->FindView("Y");
    REQUIRE(vx != nullptr);
    REQUIRE(vy != nullptr);
    REQUIRE(vx->n_channels == lg->n_strips_x);
    REQUIRE(vy->n_channels == lg->n_strips_y);
    REQUIRE(std::abs(vx->pitch_mm - lg->x_plane.width_mm) < 1e-12);
    REQUIRE(std::abs(vy->pitch_mm - lg->y_plane.width_mm) < 1e-12);

    // Strip-to-local coordinate parity across edge & interior strips (incl. is_pos = 0).
    const auto eff_geom = slice->GetDerived<PlanarEffectiveGeometry>();
    REQUIRE(eff_geom != nullptr);
    const auto* eff_ch = eff_geom->FindChamber(ch->chamber_id);
    REQUIRE(eff_ch != nullptr);
    const auto* eff_vx = eff_ch->FindView("X");
    const auto* eff_vy = eff_ch->FindView("Y");
    REQUIRE(eff_vx != nullptr);
    REQUIRE(eff_vy != nullptr);

    for (double s : {0.0, 17.25, static_cast<double>(lg->n_strips_x - 1U)}) {
      const double u_x =
          (vx->offset_mm + (s + 0.5) * vx->pitch_mm) * std::cos(vx->angle_deg * kPi / 180.0);
      const double eff_u_x = eff_vx->StripToLocalCoordMm(s) * eff_vx->cos_alpha;
      const double leg_x = leg_geom.StripToLocalMm(lg->layer, 'X', s);
      REQUIRE(std::abs(u_x - leg_x) < 1e-12);
      REQUIRE(std::abs(eff_u_x - leg_x) < 1e-12);
    }
    for (double s : {0.0, 17.25, static_cast<double>(lg->n_strips_y - 1U)}) {
      const double u_y =
          (vy->offset_mm + (s + 0.5) * vy->pitch_mm) * std::sin(vy->angle_deg * kPi / 180.0);
      const double eff_u_y = eff_vy->StripToLocalCoordMm(s) * eff_vy->sin_alpha;
      const double leg_y = leg_geom.StripToLocalMm(lg->layer, 'Y', s);
      REQUIRE(std::abs(u_y - leg_y) < 1e-12);
      REQUIRE(std::abs(eff_u_y - leg_y) < 1e-12);
    }
  }

  // 2. Channel map parity (0 diffs)
  REQUIRE(cmap_v3->adm_count == leg_cmap.adm_count);
  for (std::uint32_t adm = 0U; adm < leg_cmap.adm_count; ++adm) {
    const std::uint32_t chips_leg = leg_cmap.ChipsOnAdm(static_cast<std::uint8_t>(adm));
    const std::uint32_t chips_v3 = cmap_v3->ChipsOnAdm(static_cast<std::uint8_t>(adm));
    REQUIRE(chips_v3 == chips_leg);
    for (std::uint32_t chip = 0U; chip < chips_leg; ++chip) {
      for (std::uint32_t ch = 0U; ch < leg_cmap.channels_per_chip; ++ch) {
        const auto* le = leg_cmap.Lookup(static_cast<std::uint8_t>(adm),
                                         static_cast<std::uint8_t>(chip),
                                         static_cast<std::uint8_t>(ch));
        const auto* ve = cmap_v3->Lookup(static_cast<std::uint8_t>(adm),
                                         static_cast<std::uint8_t>(chip),
                                         static_cast<std::uint8_t>(ch), 0U);
        REQUIRE(le != nullptr);
        REQUIRE(ve != nullptr);
        REQUIRE(ve->connected == le->connected);
        if (le->connected) {
          REQUIRE(ve->chamber == le->layer);
          REQUIRE(ve->view == std::string(1, le->axis));
          REQUIRE(ve->channel_idx == le->strip);
        } else {
          REQUIRE(ve->chamber == -1);
          REQUIRE(ve->channel_idx == -1);
        }
      }
    }
  }
}

}  // namespace

TEST_CASE("Committed canonical reference packages match legacy loaders bit-for-bit",
          "[v3][legacy_convert][parity]") {
  TempDirGuard tmp("v3_legacy_parity");
  const std::filesystem::path ws(MUON_WORKSPACE_ROOT);
  const std::filesystem::path cfg_root(MUON_CORE_CONFIGS_DIR);

  struct SiteSpec {
    const char* name;
    const char* legacy_rel;
  };
  const SiteSpec sites[4] = {
      {"shentie", "legacy/config/shentie"},
      {"nankeda", "legacy/config/nankeda"},
      {"150only", "legacy/config/150test/150only"},
      {"150fullsys", "legacy/config/150test/fullsys"},
  };

  for (const auto& s : sites) {
    INFO("Checking site package: " << s.name);
    const std::string pkg_dir = (cfg_root / "conditions" / s.name).string();
    const std::string leg_dir = (ws / s.legacy_rel).string();
    VerifyPackageAgainstLegacyDir(pkg_dir, leg_dir, s.name,
                                  tmp.path / (std::string(s.name) + ".cond.db"));
  }
}

TEST_CASE("muon-legacy-convert CLI handles mixed 6/8-chip ADMs and dead-link-0",
          "[v3][legacy_convert][mixed_adm][dead_link_0]") {
  TempDirGuard tmp("v3_legacy_mixed_dl0");
  const std::filesystem::path leg_dir = tmp.path / "legacy_mixed";
  const std::filesystem::path cm_dir = leg_dir / "channel_mapping";
  const std::filesystem::path out_pkg = tmp.path / "out_pkg";
  std::filesystem::create_directories(cm_dir);

  {
    std::ofstream zfs(leg_dir / "z_position.csv");
    zfs << "-70,140\n";
  }
  {
    std::ofstream sfs(leg_dir / "system.json");
    sfs << R"({
      "category": "micromegas",
      "geometry": {
        "layer_nr": 2,
        "layer_position": [[0,0,-70],[0,0,140]],
        "layer_size": [[153.6,153.6],[409.6,409.6]],
        "layer_cells": [[384,384],[512,512]]
      }
    })";
  }
  {
    // link 0: dead link 0 (-1); link 1: 6-chip ADM (384 ch, 0.4 mm); link 2: 8-chip ADM (512 ch, 0.8 mm)
    std::ofstream lfs(leg_dir / "link_mapping.csv");
    lfs << "link,idx,layer,is_x,is_pos,lsb,width,offset\n"
        << "0,0,-1,-1,-1,-1,-1,-1\n"
        << "0,1,-1,-1,-1,-1,-1,-1\n"
        << "1,0,0,1,1,15,0.4,-76.6\n"
        << "1,1,0,0,1,15,0.4,-76.6\n"
        << "2,0,1,1,1,15,0.8,-204.4\n"
        << "2,1,1,0,0,15,0.8,-204.4\n";
  }
  {
    std::ofstream c1(cm_dir / "1.csv");
    for (int ch = 0; ch < 384; ++ch) {
      c1 << ch << "," << ch << "\n";
    }
    std::ofstream c2(cm_dir / "2.csv");
    for (int ch = 0; ch < 512; ++ch) {
      c2 << ch << "," << ch << "\n";
    }
  }

  const std::string cmd = std::string("\"") + MUON_LEGACY_CONVERT_BIN + "\" --from \"" +
                          leg_dir.string() + "\" --out \"" + out_pkg.string() +
                          "\" --package-id mixed_dl0";
  REQUIRE(std::system(cmd.c_str()) == 0);

  VerifyPackageAgainstLegacyDir(out_pkg.string(), leg_dir.string(), "mixed-dl0",
                                tmp.path / "mixed_dl0.cond.db");

  std::vector<ConditionDocument> docs;
  std::string err;
  REQUIRE(BaselineGenerator::ExpandPlanarPackage(out_pkg.string(), docs, err));
  const auto cmap_codec = ConditionTypeRegistry::Instance().FindCodec(PlanarChannelMap::kTypeId);
  REQUIRE(cmap_codec != nullptr);
  for (const auto& d : docs) {
    if (d.condition_type() == PlanarChannelMap::kTypeId) {
      CompiledPayloadPtr cp;
      REQUIRE(cmap_codec->Compile(d, cp, err));
      const auto* cmap = static_cast<const PlanarChannelMap*>(cp.get());
      REQUIRE(cmap->adm_count == 3U);
      REQUIRE(cmap->ChipsOnAdm(0U) == 6U);
      REQUIRE(cmap->ChipsOnAdm(1U) == 6U);
      REQUIRE(cmap->ChipsOnAdm(2U) == 8U);
      REQUIRE_FALSE(cmap->Lookup(0U, 0U, 0U)->connected);
      REQUIRE(cmap->Lookup(2U, 7U, 127U)->connected);
      REQUIRE(cmap->Lookup(2U, 7U, 127U)->channel_idx == 511);
    }
  }
}
