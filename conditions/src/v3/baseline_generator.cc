#include "muon/conditions/v3/inspector_editor.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <jsoncons_ext/jsonschema/jsonschema.hpp>
#include <nanoarrow/nanoarrow.hpp>
#include <toml.hpp>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/registry.hh"

namespace muon::conditions::v3 {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kAdas2048FcCoeff = 2.048 * 0.15492 * 0.001;
constexpr std::string_view kCondUriPrefix = "https://muon.local/contracts/system/conditions/";
constexpr const char* kDefaultCreatedUtc = "2026-12-22T00:00:00Z";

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

bool TomlNodeToJsoncons(const toml::node& node, jsoncons::ojson& out, std::string& error_out) {
  if (node.is_table()) {
    const auto& tbl = *node.as_table();
    jsoncons::ojson obj(jsoncons::json_object_arg);
    for (const auto& [k, v] : tbl) {
      jsoncons::ojson child;
      if (!TomlNodeToJsoncons(v, child, error_out)) {
        return false;
      }
      obj.insert_or_assign(std::string(k.str()), std::move(child));
    }
    out = std::move(obj);
    return true;
  }
  if (node.is_array()) {
    const auto& arr = *node.as_array();
    jsoncons::ojson jarr(jsoncons::json_array_arg);
    for (const auto& elem : arr) {
      jsoncons::ojson child;
      if (!TomlNodeToJsoncons(elem, child, error_out)) {
        return false;
      }
      jarr.push_back(std::move(child));
    }
    out = std::move(jarr);
    return true;
  }
  if (node.is_string()) {
    out = jsoncons::ojson(node.as_string()->get());
    return true;
  }
  if (node.is_integer()) {
    const std::int64_t val = node.as_integer()->get();
    constexpr std::int64_t kMaxSafe = 9007199254740991LL;
    if (val < -kMaxSafe || val > kMaxSafe) {
      error_out = "integer exceeds IEEE-754 safe range +/-(2^53-1)";
      return false;
    }
    out = jsoncons::ojson(val);
    return true;
  }
  if (node.is_floating_point()) {
    const double val = node.as_floating_point()->get();
    if (!std::isfinite(val)) {
      error_out = "non-finite floating point value in TOML";
      return false;
    }
    out = jsoncons::ojson(val);
    return true;
  }
  if (node.is_boolean()) {
    out = jsoncons::ojson(node.as_boolean()->get());
    return true;
  }
  error_out = "unsupported TOML node type (dates/times must be RFC 3339 Z strings)";
  return false;
}

bool ValidateAgainstEmbeddedSchema(std::string_view rel_schema_path,
                                   const jsoncons::ojson& instance,
                                   std::string& error_out) {
  const auto schema_sv = LookupEmbeddedSchema(rel_schema_path);
  if (!schema_sv.has_value()) {
    error_out = "missing embedded schema: " + std::string(rel_schema_path);
    return false;
  }
  try {
    jsoncons::ojson root_schema = jsoncons::ojson::parse(*schema_sv);
    const std::string retrieval_uri = std::string(kCondUriPrefix) + std::string(rel_schema_path);
    auto resolver = [](const jsoncons::uri& uri) -> jsoncons::ojson {
      const std::string uri_str = uri.base().string();
      if (uri_str.rfind(kCondUriPrefix.data(), 0, kCondUriPrefix.size()) != 0) {
        throw jsoncons::jsonschema::schema_error("rejected external schema URI: " + uri_str);
      }
      const std::string rel = uri_str.substr(kCondUriPrefix.size());
      const auto ref_sv = LookupEmbeddedSchema(rel);
      if (!ref_sv.has_value()) {
        throw jsoncons::jsonschema::schema_error("missing embedded $ref schema: " + rel);
      }
      return jsoncons::ojson::parse(*ref_sv);
    };
    jsoncons::jsonschema::evaluation_options opts;
    opts.default_version(jsoncons::jsonschema::schema_version::draft202012());
    auto compiled =
        jsoncons::jsonschema::make_json_schema(std::move(root_schema), retrieval_uri, resolver, opts);
    std::vector<std::string> violations;
    compiled.validate(instance,
                      [&](const jsoncons::jsonschema::validation_message& msg)
                          -> jsoncons::jsonschema::walk_state {
                        std::string loc = msg.instance_location().string();
                        if (loc.empty()) {
                          loc = "/";
                        }
                        violations.push_back(loc + ": " + msg.message());
                        if (violations.size() >= 16U) {
                          return jsoncons::jsonschema::walk_state::abort;
                        }
                        return jsoncons::jsonschema::walk_state::advance;
                      });
    if (!violations.empty()) {
      std::ostringstream oss;
      for (std::size_t i = 0; i < violations.size(); ++i) {
        if (i > 0U) {
          oss << "; ";
        }
        oss << violations[i];
      }
      error_out = oss.str();
      return false;
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("schema validation error: ") + ex.what();
    return false;
  }
}

struct VariantSpec {
  std::uint32_t n_channels{256U};
  double pitch_mm{1.6};
  double drift_gap_mm{5.0};
  double ref_mesh_hv_v{880.0};
  double drift_broadening{0.58};
};

bool ParseVariantSpec(std::string_view variant, VariantSpec& out, std::string& error_out) {
  if (variant == "0.4x384" || variant == "mm_0p4_384") {
    out = VariantSpec{384U, 0.4, 5.0, 820.0, 0.25};
    return true;
  }
  if (variant == "0.8x512" || variant == "mm_0p8_512") {
    out = VariantSpec{512U, 0.8, 5.0, 850.0, 0.38};
    return true;
  }
  if (variant == "1.0x384" || variant == "mm_1p0_384") {
    out = VariantSpec{384U, 1.0, 5.0, 860.0, 0.58};
    return true;
  }
  if (variant == "1.6x256" || variant == "mm_1p6_256") {
    out = VariantSpec{256U, 1.6, 5.0, 880.0, 0.58};
    return true;
  }
  const std::size_t x_pos = variant.find('x');
  if (x_pos != std::string_view::npos && x_pos > 0 && x_pos + 1 < variant.size()) {
    try {
      const double pitch = std::stod(std::string(variant.substr(0, x_pos)));
      const unsigned long n_ch = std::stoul(std::string(variant.substr(x_pos + 1)));
      if (std::isfinite(pitch) && pitch > 0.0 && n_ch >= 1UL && n_ch <= 32767UL) {
        out.n_channels = static_cast<std::uint32_t>(n_ch);
        out.pitch_mm = pitch;
        out.drift_gap_mm = 5.0;
        out.ref_mesh_hv_v = 880.0;
        out.drift_broadening = (pitch <= 0.6) ? 0.25 : ((pitch <= 0.9) ? 0.38 : 0.58);
        return true;
      }
    } catch (...) {
    }
  }
  error_out = "unknown planar variant specification '" + std::string(variant) + "'";
  return false;
}

std::array<double, 4> EulerIntrinsicZyxDegToQuat(const std::array<double, 3>& zyx_deg) noexcept {
  const double to_rad = kPi / 180.0;
  const double hz = 0.5 * zyx_deg[0] * to_rad;
  const double hy = 0.5 * zyx_deg[1] * to_rad;
  const double hx = 0.5 * zyx_deg[2] * to_rad;
  const double cz = std::cos(hz);
  const double sz = std::sin(hz);
  const double cy = std::cos(hy);
  const double sy = std::sin(hy);
  const double cx = std::cos(hx);
  const double sx = std::sin(hx);

  // q = qz * qy * qx (active intrinsic Z-Y-X rotation)
  double qx = cz * cy * sx - sz * sy * cx;
  double qy = cz * sy * cx + sz * cy * sx;
  double qz = sz * cy * cx - cz * sy * sx;
  double qw = cz * cy * cx + sz * sy * sx;
  const double norm = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
  if (norm > 0.0) {
    qx /= norm;
    qy /= norm;
    qz /= norm;
    qw /= norm;
  } else {
    qx = 0.0;
    qy = 0.0;
    qz = 0.0;
    qw = 1.0;
  }
  return {{qx, qy, qz, qw}};
}

std::array<double, 4> NormalizeQuat(std::array<double, 4> q) noexcept {
  const double norm = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
  if (norm > 0.0) {
    for (double& v : q) {
      v /= norm;
    }
    return q;
  }
  return {{0.0, 0.0, 0.0, 1.0}};
}

ChamberApertures ComputeDefaultApertures(double size_x_mm,
                                         double size_y_mm,
                                         double pitch_x_mm,
                                         double pitch_y_mm,
                                         double drift_gap_mm) noexcept {
  const double half_x = 0.5 * std::max(1.0, size_x_mm);
  const double half_y = 0.5 * std::max(1.0, size_y_mm);
  const double px = (pitch_x_mm > 0.0) ? pitch_x_mm : 1.6;
  const double py = (pitch_y_mm > 0.0) ? pitch_y_mm : 1.6;
  const double fid_inset_x = std::min(half_x * 0.25, std::max(2.0 * px, 3.2));
  const double fid_inset_y = std::min(half_y * 0.25, std::max(2.0 * py, 3.2));
  const double core_inset_x = std::min(half_x * 0.35, std::max(15.0, 3.0 * drift_gap_mm));
  const double core_inset_y = std::min(half_y * 0.35, std::max(15.0, 3.0 * drift_gap_mm));

  ChamberApertures ap{};
  ap.readout = Box2dMm{-half_x, half_x, -half_y, half_y};
  ap.fiducial = Box2dMm{-half_x + fid_inset_x, half_x - fid_inset_x,
                        -half_y + fid_inset_y, half_y - fid_inset_y};
  ap.calib_core = Box2dMm{
      std::max(ap.fiducial.min_x_mm + 4.0, -half_x + core_inset_x),
      std::min(ap.fiducial.max_x_mm - 4.0, half_x - core_inset_x),
      std::max(ap.fiducial.min_y_mm + 4.0, -half_y + core_inset_y),
      std::min(ap.fiducial.max_y_mm - 4.0, half_y - core_inset_y),
  };
  return ap;
}

bool BuildChannelMapDoc(const ConditionMeta& meta,
                        const PlanarChannelMap& cmap,
                        ConditionDocument& doc_out,
                        std::string& error_out) {
  jsoncons::ojson params(jsoncons::json_object_arg);
  params["adm_count"] = static_cast<std::int64_t>(cmap.adm_count);
  jsoncons::ojson chips_arr(jsoncons::json_array_arg);
  for (std::uint32_t c : cmap.chips_per_adm_list) {
    chips_arr.push_back(static_cast<std::int64_t>(c));
  }
  params["chips_per_adm_list"] = std::move(chips_arr);
  params["channels_per_chip"] = static_cast<std::int64_t>(cmap.channels_per_chip);
  jsoncons::ojson adc_arr(jsoncons::json_array_arg);
  for (double v : cmap.adc_fc_per_lsb) {
    adc_arr.push_back(v);
  }
  params["adc_fc_per_lsb"] = std::move(adc_arr);

  nanoarrow::UniqueSchema schema;
  ArrowSchemaInit(schema.get());
  if (ArrowSchemaSetTypeStruct(schema.get(), 8) != NANOARROW_OK) {
    error_out = "failed to init Arrow struct schema for planar.channel_map";
    return false;
  }
  struct ColDef {
    const char* name;
    ArrowType type;
  };
  const ColDef cols[8] = {
      {"adm", NANOARROW_TYPE_UINT8},
      {"chip", NANOARROW_TYPE_UINT8},
      {"ch", NANOARROW_TYPE_UINT8},
      {"mux_idx", NANOARROW_TYPE_UINT8},
      {"connected", NANOARROW_TYPE_BOOL},
      {"chamber", NANOARROW_TYPE_INT8},
      {"view", NANOARROW_TYPE_STRING},
      {"channel_idx", NANOARROW_TYPE_INT16},
  };
  for (int i = 0; i < 8; ++i) {
    if (ArrowSchemaSetType(schema->children[i], cols[i].type) != NANOARROW_OK ||
        ArrowSchemaSetName(schema->children[i], cols[i].name) != NANOARROW_OK) {
      error_out = "failed to set Arrow column schema for planar.channel_map";
      return false;
    }
    schema->children[i]->flags &= ~ARROW_FLAG_NULLABLE;
  }

  nanoarrow::UniqueArray array;
  ArrowError arrow_err{};
  if (ArrowArrayInitFromSchema(array.get(), schema.get(), &arrow_err) != NANOARROW_OK ||
      ArrowArrayStartAppending(array.get()) != NANOARROW_OK) {
    error_out = std::string("failed to init Arrow array: ") + ArrowErrorMessage(&arrow_err);
    return false;
  }

  for (const auto& e : cmap.entries) {
    if (ArrowArrayAppendUInt(array->children[0], e.adm) != NANOARROW_OK ||
        ArrowArrayAppendUInt(array->children[1], e.chip) != NANOARROW_OK ||
        ArrowArrayAppendUInt(array->children[2], e.ch) != NANOARROW_OK ||
        ArrowArrayAppendUInt(array->children[3], e.mux_idx) != NANOARROW_OK ||
        ArrowArrayAppendInt(array->children[4], e.connected ? 1 : 0) != NANOARROW_OK ||
        ArrowArrayAppendInt(array->children[5], e.chamber) != NANOARROW_OK ||
        ArrowArrayAppendString(array->children[6], ArrowCharView(e.view.c_str())) != NANOARROW_OK ||
        ArrowArrayAppendInt(array->children[7], e.channel_idx) != NANOARROW_OK ||
        ArrowArrayFinishElement(array.get()) != NANOARROW_OK) {
      error_out = "failed appending row into planar.channel_map Arrow array";
      return false;
    }
  }
  if (ArrowArrayFinishBuildingDefault(array.get(), &arrow_err) != NANOARROW_OK) {
    error_out = std::string("failed finishing Arrow array: ") + ArrowErrorMessage(&arrow_err);
    return false;
  }

  std::string params_json;
  params.dump(params_json);
  return ConditionDocument::FromArrowCData(
      PlanarChannelMap::kTypeId, "planar.channel_map.v1", meta, std::nullopt, params_json,
      schema.get(), array.get(), doc_out, error_out);
}

struct WiringItem {
  std::uint8_t adm{0};
  std::vector<std::uint8_t> chips{};
  std::int32_t chamber{0};
  std::string view{};
  bool inverted{false};
};

}  // namespace

bool BaselineGenerator::ExpandPlanarPackage(const std::string& package_dir,
                                            std::vector<ConditionDocument>& docs_out,
                                            std::string& error_out) {
  error_out.clear();
  docs_out.clear();
  if (package_dir.empty()) {
    error_out = "ExpandPlanarPackage requires non-empty package_dir";
    return false;
  }

  namespace fs = std::filesystem;
  const bool is_bare_canonical =
      package_dir != "." && package_dir != ".." &&
      package_dir.find('/') == std::string::npos &&
      package_dir.find('\\') == std::string::npos &&
      !fs::path(package_dir).is_absolute();

  fs::path dir;
  if (is_bare_canonical) {
    std::error_code ec;
    auto has_manifest = [&](const fs::path& cand) -> bool {
      return fs::exists(cand / "condition_package.toml", ec);
    };
    if (const char* env_dir = std::getenv("MUON_CORE_CONDITIONS_DIR");
        env_dir != nullptr && env_dir[0] != '\0') {
      const fs::path cand = fs::path(env_dir) / package_dir;
      if (has_manifest(cand)) {
        dir = cand;
      }
    }
    if (dir.empty()) {
      const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
      if (!ec && !exe.empty()) {
        const fs::path cand = exe.parent_path().parent_path() / "share" / "muon_core" /
                              "conditions" / package_dir;
        if (has_manifest(cand)) {
          dir = cand;
        }
      }
    }
#ifdef MUON_CORE_CONDITIONS_DIR
    if (dir.empty()) {
      const fs::path cand = fs::path(MUON_CORE_CONDITIONS_DIR) / package_dir;
      if (has_manifest(cand)) {
        dir = cand;
      }
    }
#endif
    if (dir.empty()) {
      error_out = "unknown canonical conditions package '" + package_dir +
                  "' (not found in MUON_CORE_CONDITIONS_DIR, install prefix, or built-in conditions dir)";
      return false;
    }
  } else {
    dir = fs::path(package_dir);
  }

  const fs::path manifest = dir / "condition_package.toml";
  std::string toml_text;
  if (!ReadFileToString(manifest.string(), toml_text, error_out)) {
    return false;
  }
  return ExpandPlanarPackageToml(toml_text, dir.string(), docs_out, error_out);
}

bool BaselineGenerator::ExpandPlanarPackageToml(std::string_view package_toml,
                                                const std::string& base_dir,
                                                std::vector<ConditionDocument>& docs_out,
                                                std::string& error_out) {
  error_out.clear();
  docs_out.clear();
  RegisterBuiltinConditionTypes();

  toml::table tbl;
  try {
    tbl = toml::parse(package_toml);
  } catch (const toml::parse_error& err) {
    error_out = std::string("condition_package.toml parse error: ") + err.what();
    return false;
  }

  jsoncons::ojson pkg_json;
  if (!TomlNodeToJsoncons(tbl, pkg_json, error_out)) {
    return false;
  }
  if (!ValidateAgainstEmbeddedSchema("condition_package.schema.json", pkg_json, error_out)) {
    error_out = "condition_package.toml schema validation failed: " + error_out;
    return false;
  }

  const auto& pkg = pkg_json["package"];
  const std::string package_id = pkg["package_id"].as<std::string>();
  const std::string detector_model = pkg["detector_model"].as<std::string>();
  const std::string author =
      pkg.contains("author") ? pkg["author"].as<std::string>() : std::string("Commissioning");
  const std::string description =
      pkg.contains("description") ? pkg["description"].as<std::string>() : std::string{};

  ConditionMeta base_meta{};
  base_meta.author = author;
  base_meta.created_utc = kDefaultCreatedUtc;
  base_meta.detector_model = detector_model;
  base_meta.pedigree = "COMMISSIONED";
  base_meta.label = package_id;
  base_meta.description = description;

  // 1. Load any explicit [[payloads]] first so we know which types are explicitly overridden.
  std::vector<ConditionDocument> explicit_docs;
  std::set<std::string> explicit_types;
  if (pkg_json.contains("payloads") && pkg_json["payloads"].is_array()) {
    for (const auto& entry : pkg_json["payloads"].array_range()) {
      const std::string ctype = entry["condition_type"].as<std::string>();
      const std::string rel_file = entry["file"].as<std::string>();
      if (base_dir.empty()) {
        error_out = "[[payloads]] external file loading requires non-empty base_dir";
        return false;
      }
      const std::filesystem::path rel_path(rel_file);
      if (rel_file.empty() || rel_path.is_absolute()) {
        error_out = "[[payloads]] file must be a relative path within base_dir (rejected '" +
                    rel_file + "')";
        return false;
      }
      for (const auto& part : rel_path) {
        if (part == "..") {
          error_out = "[[payloads]] file forbids '..' traversal (rejected '" + rel_file + "')";
          return false;
        }
      }
      std::error_code ec;
      const auto base_canon = std::filesystem::weakly_canonical(std::filesystem::path(base_dir), ec);
      if (ec) {
        error_out = "failed resolving base_dir '" + base_dir + "': " + ec.message();
        return false;
      }
      const auto file_path =
          std::filesystem::weakly_canonical(std::filesystem::path(base_dir) / rel_path, ec);
      if (ec) {
        error_out = "failed resolving [[payloads]] file '" + rel_file + "': " + ec.message();
        return false;
      }
      auto b_it = base_canon.begin();
      auto t_it = file_path.begin();
      for (; b_it != base_canon.end(); ++b_it, ++t_it) {
        if (b_it->empty()) break;
        if (t_it == file_path.end() || *b_it != *t_it) {
          error_out = "[[payloads]] file escapes base_dir (rejected '" + rel_file + "')";
          return false;
        }
      }
      if (t_it == file_path.end() || t_it->empty()) {
        error_out = "[[payloads]] file must reference a file inside base_dir (rejected '" +
                    rel_file + "')";
        return false;
      }
      ConditionDocument doc;
      if (!ParseConditionFile(file_path.string(), doc, error_out)) {
        error_out = "failed loading [[payloads]] file '" + file_path.string() + "': " + error_out;
        return false;
      }
      if (doc.condition_type() != ctype) {
        error_out = "[[payloads]] condition_type '" + ctype + "' does not match file type '" +
                    doc.condition_type() + "' in " + file_path.string();
        return false;
      }
      if (entry.contains("pedigree")) {
        ConditionMeta updated = doc.meta();
        updated.pedigree = entry["pedigree"].as<std::string>();
        doc.set_meta(std::move(updated));
      }
      if (!ValidateDocumentAgainstEmbeddedSchema(doc, error_out)) {
        error_out = "schema validation failed for '" + file_path.string() + "': " + error_out;
        return false;
      }
      if (auto codec = ConditionTypeRegistry::Instance().FindCodec(ctype)) {
        if (!codec->Validate(doc, error_out)) {
          error_out = "codec validation failed for '" + file_path.string() + "': " + error_out;
          return false;
        }
      }
      explicit_types.insert(ctype);
      explicit_docs.push_back(std::move(doc));
    }
  }

  // 2. Expand [generator.planar] if present.
  std::vector<ConditionDocument> generated_docs;
  if (pkg_json.contains("generator") && pkg_json["generator"].contains("planar")) {
    const auto& gen = pkg_json["generator"]["planar"];
    const auto& z_arr = gen["z_chambers_mm"];
    const auto& v_arr = gen["variants"];
    if (z_arr.size() != v_arr.size()) {
      error_out = "[generator.planar] z_chambers_mm length (" + std::to_string(z_arr.size()) +
                  ") must match variants length (" + std::to_string(v_arr.size()) + ")";
      return false;
    }

    const std::size_t n_chambers = z_arr.size();
    std::vector<VariantSpec> vspecs(n_chambers);
    for (std::size_t c = 0; c < n_chambers; ++c) {
      if (!ParseVariantSpec(v_arr[c].as<std::string>(), vspecs[c], error_out)) {
        return false;
      }
    }

    std::vector<WiringItem> wirings;
    std::map<std::pair<std::int32_t, std::string>, bool> view_inverted;
    std::uint32_t max_adm = 0U;
    std::unordered_map<std::uint8_t, std::uint32_t> adm_max_chip;

    for (const auto& wj : gen["wiring"].array_range()) {
      WiringItem wi{};
      const auto adm_val = wj["adm"].as<std::int64_t>();
      const auto chamber_val = wj["chamber"].as<std::int64_t>();
      if (adm_val < 0 || adm_val > 15) {
        error_out = "[generator.planar].wiring adm out of range [0, 15]";
        return false;
      }
      if (chamber_val < 0 || static_cast<std::size_t>(chamber_val) >= n_chambers) {
        error_out = "[generator.planar].wiring chamber out of range";
        return false;
      }
      wi.adm = static_cast<std::uint8_t>(adm_val);
      wi.chamber = static_cast<std::int32_t>(chamber_val);
      wi.view = wj["view"].as<std::string>();
      wi.inverted = (wj["polarity"].as<std::string>() == "inverted");
      view_inverted[{wi.chamber, wi.view}] = wi.inverted;

      std::vector<std::uint8_t> raw_chips;
      for (const auto& cj : wj["chips"].array_range()) {
        const auto cval = cj.as<std::int64_t>();
        if (cval < 0 || cval > 23) {
          error_out = "[generator.planar].wiring chip index out of range [0, 23]";
          return false;
        }
        raw_chips.push_back(static_cast<std::uint8_t>(cval));
      }
      const std::uint32_t n_view_ch = vspecs[static_cast<std::size_t>(wi.chamber)].n_channels;
      const std::uint32_t needed_chips = (n_view_ch + 127U) / 128U;
      if (raw_chips.size() == 2U && raw_chips[1] > raw_chips[0] + 1U &&
          static_cast<std::uint32_t>(raw_chips[1] - raw_chips[0] + 1U) == needed_chips) {
        for (std::uint8_t ch_i = raw_chips[0]; ch_i <= raw_chips[1]; ++ch_i) {
          wi.chips.push_back(ch_i);
        }
      } else {
        wi.chips = std::move(raw_chips);
      }

      max_adm = std::max<std::uint32_t>(max_adm, wi.adm);
      for (std::uint8_t cidx : wi.chips) {
        adm_max_chip[wi.adm] = std::max<std::uint32_t>(adm_max_chip[wi.adm], cidx);
      }
      wirings.push_back(std::move(wi));
    }

    // Optional orientation in [generator.planar].
    std::optional<std::array<double, 4>> generator_quat;
    if (gen.contains("euler_intrinsic_zyx_deg")) {
      const auto& e = gen["euler_intrinsic_zyx_deg"];
      generator_quat = EulerIntrinsicZyxDegToQuat(
          {{e[0].as<double>(), e[1].as<double>(), e[2].as<double>()}});
    } else if (gen.contains("q_xyzw")) {
      const auto& q = gen["q_xyzw"];
      generator_quat = NormalizeQuat(
          {{q[0].as<double>(), q[1].as<double>(), q[2].as<double>(), q[3].as<double>()}});
    }

    // 2a. planar.geometry
    if (explicit_types.find(PlanarGeometry::kTypeId) == explicit_types.end()) {
      jsoncons::ojson params(jsoncons::json_object_arg);
      params["frame_id"] = "detector_local";
      jsoncons::ojson chambers_arr(jsoncons::json_array_arg);
      for (std::size_t c = 0; c < n_chambers; ++c) {
        const auto& vs = vspecs[c];
        const double size_mm = static_cast<double>(vs.n_channels) * vs.pitch_mm;
        const double off_mm = -0.5 * size_mm;
        const ChamberApertures ap =
            ComputeDefaultApertures(size_mm, size_mm, vs.pitch_mm, vs.pitch_mm, vs.drift_gap_mm);

        jsoncons::ojson ch_obj(jsoncons::json_object_arg);
        ch_obj["chamber_id"] = static_cast<std::int64_t>(c);
        ch_obj["z_center_mm"] = z_arr[c].as<double>();
        ch_obj["drift_gap_mm"] = vs.drift_gap_mm;

        auto box_json = [](const Box2dMm& b) {
          jsoncons::ojson arr(jsoncons::json_array_arg);
          arr.push_back(b.min_x_mm);
          arr.push_back(b.max_x_mm);
          arr.push_back(b.min_y_mm);
          arr.push_back(b.max_y_mm);
          return arr;
        };
        jsoncons::ojson ap_obj(jsoncons::json_object_arg);
        ap_obj["readout"] = box_json(ap.readout);
        ap_obj["fiducial"] = box_json(ap.fiducial);
        ap_obj["calib_core"] = box_json(ap.calib_core);
        ch_obj["apertures"] = std::move(ap_obj);

        jsoncons::ojson views_arr(jsoncons::json_array_arg);
        for (const char* vid : {"X", "Y"}) {
          const bool inv = view_inverted[{static_cast<std::int32_t>(c), std::string(vid)}];
          const double base_ang = (std::string_view(vid) == "X") ? 0.0 : 90.0;
          const double ang = inv ? (base_ang + 180.0) : base_ang;
          jsoncons::ojson v_obj(jsoncons::json_object_arg);
          v_obj["view_id"] = vid;
          v_obj["kind"] = "strip_1d";
          v_obj["z_offset_mm"] = 0.0;
          v_obj["angle_deg"] = ang;
          v_obj["n_channels"] = static_cast<std::int64_t>(vs.n_channels);
          v_obj["pitch_mm"] = vs.pitch_mm;
          v_obj["offset_mm"] = off_mm;
          views_arr.push_back(std::move(v_obj));
        }
        ch_obj["views"] = std::move(views_arr);
        chambers_arr.push_back(std::move(ch_obj));
      }
      params["chambers"] = std::move(chambers_arr);

      std::string params_json;
      params.dump(params_json);
      ConditionDocument geom_doc;
      if (!ConditionDocument::FromJsonTreeString(
              PlanarGeometry::kTypeId, "planar.geometry.v1", base_meta, std::nullopt,
              params_json, geom_doc, error_out)) {
        return false;
      }
      if (!ValidateDocumentAgainstEmbeddedSchema(geom_doc, error_out)) {
        return false;
      }
      generated_docs.push_back(std::move(geom_doc));
    }

    // 2b. planar.channel_map
    if (explicit_types.find(PlanarChannelMap::kTypeId) == explicit_types.end()) {
      PlanarChannelMap cmap{};
      cmap.adm_count = max_adm + 1U;
      cmap.channels_per_chip = 128U;
      cmap.chips_per_adm_list.resize(cmap.adm_count, 6U);
      cmap.adc_fc_per_lsb.resize(cmap.adm_count, 15.0 * kAdas2048FcCoeff);

      std::size_t total_rows = 0U;
      for (std::uint32_t a = 0; a < cmap.adm_count; ++a) {
        const auto it = adm_max_chip.find(static_cast<std::uint8_t>(a));
        if (it != adm_max_chip.end()) {
          cmap.chips_per_adm_list[a] = std::max<std::uint32_t>(6U, it->second + 1U);
        }
        total_rows += static_cast<std::size_t>(cmap.chips_per_adm_list[a]) * 128U;
      }

      cmap.entries.reserve(total_rows);
      std::vector<std::size_t> adm_base_offset(cmap.adm_count, 0U);
      std::size_t running = 0U;
      for (std::uint32_t a = 0; a < cmap.adm_count; ++a) {
        adm_base_offset[a] = running;
        for (std::uint32_t c = 0; c < cmap.chips_per_adm_list[a]; ++c) {
          for (std::uint32_t ch = 0; ch < 128U; ++ch) {
            PlanarChannelMapEntry e{};
            e.adm = static_cast<std::uint8_t>(a);
            e.chip = static_cast<std::uint8_t>(c);
            e.ch = static_cast<std::uint8_t>(ch);
            e.mux_idx = 0U;
            e.connected = false;
            e.chamber = -1;
            e.view = "-";
            e.channel_idx = -1;
            cmap.entries.push_back(std::move(e));
          }
        }
        running += static_cast<std::size_t>(cmap.chips_per_adm_list[a]) * 128U;
      }

      for (const auto& wi : wirings) {
        const std::uint32_t n_view_ch = vspecs[static_cast<std::size_t>(wi.chamber)].n_channels;
        std::uint32_t local_strip = 0U;
        for (std::uint8_t chip : wi.chips) {
          for (std::uint32_t ch = 0; ch < 128U; ++ch) {
            if (local_strip >= n_view_ch) {
              break;
            }
            const std::size_t flat =
                adm_base_offset[wi.adm] + static_cast<std::size_t>(chip) * 128U + ch;
            if (cmap.entries[flat].connected) {
              error_out = "[generator.planar].wiring duplicate assignment at adm=" +
                          std::to_string(wi.adm) + " chip=" + std::to_string(chip) +
                          " ch=" + std::to_string(ch);
              return false;
            }
            cmap.entries[flat].connected = true;
            cmap.entries[flat].chamber = static_cast<std::int16_t>(wi.chamber);
            cmap.entries[flat].view = wi.view;
            cmap.entries[flat].channel_idx = static_cast<std::int32_t>(local_strip);
            ++local_strip;
          }
        }
      }

      ConditionDocument cmap_doc;
      if (!BuildChannelMapDoc(base_meta, cmap, cmap_doc, error_out)) {
        return false;
      }
      if (!ValidateDocumentAgainstEmbeddedSchema(cmap_doc, error_out)) {
        return false;
      }
      generated_docs.push_back(std::move(cmap_doc));
    }

    // 2c. Default planar.trigger_logic if not in [[payloads]]
    if (explicit_types.find(PlanarTriggerLogic::kTypeId) == explicit_types.end()) {
      jsoncons::ojson params(jsoncons::json_object_arg);
      params["trigger_chambers_min"] =
          static_cast<std::int64_t>(std::min<std::size_t>(3U, n_chambers));
      params["fired_strips_min"] = 1;
      params["window_ticks"] = 16;
      params["deadtime_ticks"] = 0;
      std::string params_json;
      params.dump(params_json);
      ConditionDocument tl_doc;
      if (!ConditionDocument::FromJsonTreeString(
              PlanarTriggerLogic::kTypeId, "planar.trigger_logic.v1", base_meta, std::nullopt,
              params_json, tl_doc, error_out)) {
        return false;
      }
      generated_docs.push_back(std::move(tl_doc));
    }

    // 2d. Default planar.alignment if not in [[payloads]]
    if (explicit_types.find(PlanarAlignment::kTypeId) == explicit_types.end()) {
      jsoncons::ojson params(jsoncons::json_object_arg);
      jsoncons::ojson chs(jsoncons::json_array_arg);
      for (std::size_t c = 0; c < n_chambers; ++c) {
        jsoncons::ojson entry(jsoncons::json_object_arg);
        entry["chamber_id"] = static_cast<std::int64_t>(c);
        entry["dx_mm"] = 0.0;
        entry["dy_mm"] = 0.0;
        entry["dz_mm"] = 0.0;
        entry["dtheta_x_rad"] = 0.0;
        entry["dtheta_y_rad"] = 0.0;
        entry["dphi_z_rad"] = 0.0;
        chs.push_back(std::move(entry));
      }
      params["chambers"] = std::move(chs);
      std::string params_json;
      params.dump(params_json);
      ConditionDocument al_doc;
      if (!ConditionDocument::FromJsonTreeString(
              PlanarAlignment::kTypeId, "planar.alignment.v1", base_meta, std::nullopt,
              params_json, al_doc, error_out)) {
        return false;
      }
      generated_docs.push_back(std::move(al_doc));
    }

    // 2e. Default planar.chamber_response if not in [[payloads]]
    if (explicit_types.find(PlanarChamberResponse::kTypeId) == explicit_types.end()) {
      jsoncons::ojson params(jsoncons::json_object_arg);
      jsoncons::ojson ggm(jsoncons::json_object_arg);
      ggm["ref_temp_c"] = 20.0;
      ggm["ref_abs_pressure_kpa"] = 101.325;
      ggm["gas_mixture"] = "Ar:CO2(93:7)";
      ggm["townsend_a"] = 0.0;
      ggm["townsend_b"] = 0.0;
      params["gas_gain_model"] = std::move(ggm);

      jsoncons::ojson chs(jsoncons::json_array_arg);
      for (std::size_t c = 0; c < n_chambers; ++c) {
        const auto& vs = vspecs[c];
        jsoncons::ojson entry(jsoncons::json_object_arg);
        entry["chamber_id"] = static_cast<std::int64_t>(c);
        entry["enabled"] = true;
        entry["ref_mesh_hv_v"] = vs.ref_mesh_hv_v;
        entry["log_w0"] = 4.5;
        entry["pos_sigma_scale"] = 1.0;
        entry["drift_broadening_mm_per_slope"] = vs.drift_broadening;
        jsoncons::ojson views_arr(jsoncons::json_array_arg);
        for (const char* vid : {"X", "Y"}) {
          jsoncons::ojson vo(jsoncons::json_object_arg);
          vo["view_id"] = vid;
          vo["eff"] = 1.0;
          vo["sigma_eff"] = 0.0;
          views_arr.push_back(std::move(vo));
        }
        entry["views"] = std::move(views_arr);
        chs.push_back(std::move(entry));
      }
      params["chambers"] = std::move(chs);
      std::string params_json;
      params.dump(params_json);
      ConditionDocument cr_doc;
      if (!ConditionDocument::FromJsonTreeString(
              PlanarChamberResponse::kTypeId, "planar.chamber_response.v1", base_meta,
              std::nullopt, params_json, cr_doc, error_out)) {
        return false;
      }
      generated_docs.push_back(std::move(cr_doc));
    }

    // 2f. If generator specified euler/q_xyzw and station.extrinsics is not explicit, seed it.
    if (generator_quat.has_value() &&
        explicit_types.find(StationExtrinsics::kTypeId) == explicit_types.end()) {
      jsoncons::ojson params(jsoncons::json_object_arg);
      params["parent_frame_id"] = "site_metric";
      params["child_frame_id"] = "detector_local";
      params["site_origin_id"] = package_id;
      params["position_source"] = "commissioned_default";
      jsoncons::ojson t_m(jsoncons::json_array_arg);
      t_m.push_back(0.0);
      t_m.push_back(0.0);
      t_m.push_back(0.0);
      params["t_m"] = std::move(t_m);
      jsoncons::ojson q_arr(jsoncons::json_array_arg);
      for (double v : *generator_quat) {
        q_arr.push_back(v);
      }
      params["q_xyzw"] = std::move(q_arr);
      jsoncons::ojson cov(jsoncons::json_array_arg);
      for (int i = 0; i < 36; ++i) {
        cov.push_back(0.0);
      }
      params["cov_6x6"] = std::move(cov);
      std::string params_json;
      params.dump(params_json);
      ConditionDocument ex_doc;
      if (!ConditionDocument::FromJsonTreeString(
              StationExtrinsics::kTypeId, "station.extrinsics.v1", base_meta, std::nullopt,
              params_json, ex_doc, error_out)) {
        return false;
      }
      generated_docs.push_back(std::move(ex_doc));
    }
  }

  docs_out.reserve(generated_docs.size() + explicit_docs.size());
  for (auto& d : generated_docs) {
    docs_out.push_back(std::move(d));
  }
  for (auto& d : explicit_docs) {
    docs_out.push_back(std::move(d));
  }

  if (docs_out.empty()) {
    error_out = "condition_package.toml produced zero condition documents";
    return false;
  }
  return true;
}

}  // namespace muon::conditions::v3
