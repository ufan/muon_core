#include "muon/conditions/channel_map.hh"

#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "muon/conditions/tabular_csv.hh"

namespace muon::conditions {
namespace {

constexpr std::string_view kChannelMapMetaSchemaRelPath =
    "science/conditions/channel_map_meta.schema.json";

const std::vector<std::string>& CanonicalChannelMapHeaders() {
  static const std::vector<std::string> kHeaders = {
      "adm", "chip", "ch", "connected", "layer", "axis", "strip"};
  return kHeaders;
}

const std::vector<ChannelMappingEntry>& EmptyPlaneVector() {
  static const std::vector<ChannelMappingEntry> kEmpty{};
  return kEmpty;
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

bool WriteStringToFile(const std::string& path,
                       std::string_view content,
                       std::string& error_out) {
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

bool EnsureDirectoryExists(const std::string& path, std::string& error_out) {
  if (path.empty()) {
    error_out = "directory path is empty";
    return false;
  }
  std::string current;
  std::size_t pos = 0;
  if (path.front() == '/') {
    current = "/";
    pos = 1;
  }
  while (pos <= path.size()) {
    const std::size_t slash = path.find('/', pos);
    const std::size_t end = (slash == std::string::npos) ? path.size() : slash;
    if (end > pos) {
      if (!current.empty() && current.back() != '/') {
        current.push_back('/');
      }
      current.append(path, pos, end - pos);
      if (::mkdir(current.c_str(), 0755) != 0 && errno != EEXIST) {
        error_out = "mkdir(" + current + ") failed: " + std::strerror(errno);
        return false;
      }
    }
    if (slash == std::string::npos) {
      break;
    }
    pos = slash + 1;
  }
  return true;
}

std::string JoinPath(const std::string& dir, const std::string& name) {
  if (dir.empty()) {
    return name;
  }
  if (dir.back() == '/') {
    return dir + name;
  }
  return dir + "/" + name;
}

std::string PathBasename(std::string path) {
  while (path.size() > 1 && path.back() == '/') {
    path.pop_back();
  }
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string::npos) {
    return path;
  }
  return path.substr(slash + 1);
}

nlohmann::json ChannelMapMetaToJson(const ChannelMapMeta& meta) {
  nlohmann::json j{
      {"schema_version", meta.schema_version},
      {"map_id", meta.map_id},
      {"detector_model", meta.detector_model},
      {"layer_count", meta.layer_count},
      {"adm_count", meta.adm_count},
      {"chips_per_adm", meta.chips_per_adm},
      {"channels_per_chip", meta.channels_per_chip},
      {"mapped_count", meta.mapped_count},
      {"unconnected_count", meta.unconnected_count},
      {"payload_format", meta.payload_format},
      {"payload_sha256", meta.payload_sha256},
  };
  if (!meta.site_id.empty()) {
    j["site_id"] = meta.site_id;
  }
  if (!meta.chips_per_adm_list.empty()) {
    j["chips_per_adm_list"] = meta.chips_per_adm_list;
  }
  return j;
}

bool EntriesToTabularDoc(const std::vector<ChannelMappingEntry>& entries,
                         TabularCsvDocument& doc_out) {
  doc_out.headers = CanonicalChannelMapHeaders();
  doc_out.rows.clear();
  doc_out.rows.reserve(entries.size());
  for (const auto& e : entries) {
    doc_out.rows.push_back({
        std::to_string(static_cast<unsigned>(e.adm)),
        std::to_string(static_cast<unsigned>(e.chip)),
        std::to_string(static_cast<unsigned>(e.ch)),
        e.connected ? "1" : "0",
        std::to_string(static_cast<int>(e.layer)),
        std::string(1, e.axis),
        std::to_string(static_cast<int>(e.strip)),
    });
  }
  return true;
}

}  // namespace

bool ChannelMap::Build(ChannelMapMeta meta,
                       std::vector<ChannelMappingEntry> entries,
                       ChannelMap& out,
                       std::string& error_out) {
  error_out.clear();
  if (meta.adm_count == 0 || meta.adm_count > 8U) {
    error_out = "invalid adm_count in ChannelMapMeta";
    return false;
  }
  if (!meta.chips_per_adm_list.empty()) {
    if (meta.chips_per_adm_list.size() != meta.adm_count) {
      error_out = "chips_per_adm_list size must equal adm_count";
      return false;
    }
    std::uint32_t max_c = 0U;
    for (std::uint32_t c : meta.chips_per_adm_list) {
      if (c == 0U || c > 24U) {
        error_out = "invalid chip count in chips_per_adm_list";
        return false;
      }
      max_c = std::max(max_c, c);
    }
    if (meta.chips_per_adm < max_c) {
      meta.chips_per_adm = max_c;
    }
  }
  if (meta.chips_per_adm == 0 || meta.chips_per_adm > 24U) {
    error_out = "invalid chips_per_adm in ChannelMapMeta";
    return false;
  }
  if (meta.channels_per_chip != kDefaultChannelsPerChip) {
    error_out = "channels_per_chip must be 128";
    return false;
  }

  const std::size_t expected_total = static_cast<std::size_t>(meta.adm_count) *
                                     static_cast<std::size_t>(meta.chips_per_adm) *
                                     static_cast<std::size_t>(meta.channels_per_chip);
  if (entries.size() != expected_total) {
    error_out = "ChannelMap entry count " + std::to_string(entries.size()) +
                " does not match expected total " + std::to_string(expected_total);
    return false;
  }

  std::vector<ChannelMappingEntry> dense(expected_total);
  std::vector<bool> seen(expected_total, false);
  std::set<std::tuple<std::int8_t, char, std::int16_t>> seen_strips;
  std::set<std::int8_t> seen_layers;
  std::map<std::pair<std::int8_t, char>, std::vector<ChannelMappingEntry>> plane_idx;
  std::size_t mapped = 0;
  std::size_t unconnected = 0;

  for (const auto& e : entries) {
    if (e.adm >= meta.adm_count || e.chip >= meta.chips_per_adm ||
        e.ch >= meta.channels_per_chip) {
      error_out = "ChannelMappingEntry address out of bounds";
      return false;
    }
    const std::size_t flat =
        (static_cast<std::size_t>(e.adm) * meta.chips_per_adm + e.chip) * meta.channels_per_chip +
        e.ch;
    if (seen[flat]) {
      error_out = "duplicate ChannelMappingEntry for (adm, chip, ch)";
      return false;
    }
    seen[flat] = true;

    if (e.connected) {
      const bool valid_axis =
          (e.axis == 'X' || e.axis == 'Y' || e.axis == 'U' || e.axis == 'V' || e.axis == 'P');
      if (e.layer < 0 || !valid_axis || e.strip < 0) {
        error_out = "connected ChannelMappingEntry has invalid (layer, axis, strip)";
        return false;
      }
      if (!seen_strips.emplace(e.layer, e.axis, e.strip).second) {
        error_out = "duplicate strip mapping on plane";
        return false;
      }
      seen_layers.insert(e.layer);
      plane_idx[{e.layer, e.axis}].push_back(e);
      ++mapped;
    } else {
      if (e.layer != -1 || e.axis != '-' || e.strip != -1) {
        error_out = "unconnected ChannelMappingEntry must have layer=-1, axis='-', strip=-1";
        return false;
      }
      ++unconnected;
    }
    dense[flat] = e;
  }

  if (mapped == 0) {
    error_out = "ChannelMap must contain at least one mapped channel";
    return false;
  }

  for (auto& kv : plane_idx) {
    std::sort(kv.second.begin(), kv.second.end(),
              [](const ChannelMappingEntry& a, const ChannelMappingEntry& b) {
                return a.strip < b.strip;
              });
  }

  meta.schema_version = 1;
  meta.mapped_count = static_cast<std::uint32_t>(mapped);
  meta.unconnected_count = static_cast<std::uint32_t>(unconnected);
  if (meta.layer_count == 0) {
    meta.layer_count = static_cast<std::uint32_t>(seen_layers.size());
  }
  if (meta.map_id.empty()) {
    meta.map_id = "channel-map";
  }
  if (meta.detector_model.empty()) {
    meta.detector_model = "micromegas";
  }

  // Compute default canonical CSV SHA-256 if not yet set.
  if (meta.payload_sha256.empty()) {
    TabularCsvDocument doc;
    EntriesToTabularDoc(dense, doc);
    std::string payload;
    std::string format;
    std::string sha;
    if (!EncodeCanonicalCsvPayload(doc, false, payload, format, sha, error_out)) {
      return false;
    }
    meta.payload_format = std::move(format);
    meta.payload_sha256 = std::move(sha);
  }

  ChannelMap result;
  result.meta_ = std::move(meta);
  result.entries_ = std::move(dense);
  result.mapped_count_ = mapped;
  result.unconnected_count_ = unconnected;
  result.plane_index_ = std::move(plane_idx);
  out = std::move(result);
  return true;
}

const ChannelMappingEntry* ChannelMap::Lookup(std::uint8_t adm,
                                              std::uint8_t chip,
                                              std::uint8_t ch) const noexcept {
  if (adm >= meta_.adm_count || chip >= meta_.chips_per_adm || ch >= meta_.channels_per_chip) {
    return nullptr;
  }
  const std::size_t flat =
      (static_cast<std::size_t>(adm) * meta_.chips_per_adm + chip) * meta_.channels_per_chip + ch;
  if (flat >= entries_.size()) {
    return nullptr;
  }
  return &entries_[flat];
}

const ChannelMappingEntry* ChannelMap::LookupByElecId(std::uint32_t elec_id) const noexcept {
  const std::uint8_t adm = static_cast<std::uint8_t>((elec_id >> 20U) & 0xFFU);
  const std::uint8_t chip = static_cast<std::uint8_t>((elec_id >> 10U) & 0xFFU);
  const std::uint8_t ch = static_cast<std::uint8_t>(elec_id & 0x3FFU);
  return Lookup(adm, chip, ch);
}

const std::vector<ChannelMappingEntry>& ChannelMap::MuxCandidates(
    std::uint8_t adm,
    std::uint8_t chip,
    std::uint8_t ch) const noexcept {
  const std::uint32_t key =
      (static_cast<std::uint32_t>(adm) << 20U) | (static_cast<std::uint32_t>(chip) << 10U) |
      static_cast<std::uint32_t>(ch);
  const auto it = mux_index_.find(key);
  if (it != mux_index_.end()) {
    return it->second;
  }
  return EmptyPlaneVector();
}

void ChannelMap::RegisterMuxCandidates(std::uint8_t adm,
                                       std::uint8_t chip,
                                       std::uint8_t ch,
                                       std::vector<ChannelMappingEntry> candidates) {
  const std::uint32_t key =
      (static_cast<std::uint32_t>(adm) << 20U) | (static_cast<std::uint32_t>(chip) << 10U) |
      static_cast<std::uint32_t>(ch);
  mux_index_[key] = std::move(candidates);
}

const std::vector<ChannelMappingEntry>& ChannelMap::PlaneChannels(
    std::int8_t layer,
    char axis) const noexcept {
  const auto it = plane_index_.find({layer, axis});
  if (it == plane_index_.end()) {
    return EmptyPlaneVector();
  }
  return it->second;
}

std::vector<std::pair<std::int8_t, char>> ChannelMap::Planes() const {
  std::vector<std::pair<std::int8_t, char>> result;
  result.reserve(plane_index_.size());
  for (const auto& kv : plane_index_) {
    result.push_back(kv.first);
  }
  return result;
}

bool ChannelMap::SerializeToCanonicalPayload(bool compress_zstd,
                                             std::string& meta_json_out,
                                             std::string& payload_out,
                                             std::string& error_out) const {
  error_out.clear();
  meta_json_out.clear();
  payload_out.clear();

  TabularCsvDocument doc;
  EntriesToTabularDoc(entries_, doc);

  std::string format;
  std::string sha256;
  if (!EncodeCanonicalCsvPayload(
          doc, compress_zstd, payload_out, format, sha256, error_out)) {
    return false;
  }

  ChannelMapMeta meta_copy = meta_;
  meta_copy.payload_format = std::move(format);
  meta_copy.payload_sha256 = std::move(sha256);
  meta_json_out = ChannelMapMetaToJson(meta_copy).dump();
  return true;
}

bool ChannelMap::LoadFromCanonicalPayload(std::string_view meta_json,
                                          std::string_view payload,
                                          const SchemaValidator* validator,
                                          ChannelMap& out,
                                          std::string& error_out) {
  error_out.clear();
  if (validator != nullptr) {
    if (!validator->ValidateJsonString(kChannelMapMetaSchemaRelPath, meta_json, error_out)) {
      return false;
    }
  }

  ChannelMapMeta meta{};
  try {
    const nlohmann::json j = nlohmann::json::parse(meta_json.begin(), meta_json.end());
    meta.schema_version = j.at("schema_version").get<int>();
    meta.map_id = j.at("map_id").get<std::string>();
    meta.detector_model = j.at("detector_model").get<std::string>();
    meta.site_id = j.value("site_id", std::string{});
    meta.layer_count = j.at("layer_count").get<std::uint32_t>();
    meta.adm_count = j.at("adm_count").get<std::uint32_t>();
    meta.chips_per_adm = j.at("chips_per_adm").get<std::uint32_t>();
    if (j.contains("chips_per_adm_list") && j["chips_per_adm_list"].is_array()) {
      meta.chips_per_adm_list = j["chips_per_adm_list"].get<std::vector<std::uint32_t>>();
    }
    meta.channels_per_chip = j.at("channels_per_chip").get<std::uint32_t>();
    meta.mapped_count = j.at("mapped_count").get<std::uint32_t>();
    meta.unconnected_count = j.at("unconnected_count").get<std::uint32_t>();
    meta.payload_format = j.at("payload_format").get<std::string>();
    meta.payload_sha256 = j.at("payload_sha256").get<std::string>();
  } catch (const std::exception& ex) {
    error_out = std::string("failed to parse ChannelMapMeta JSON: ") + ex.what();
    return false;
  }

  const std::string actual_sha256 = ComputeSha256Hex(payload);
  if (actual_sha256 != meta.payload_sha256) {
    error_out = "ChannelMap payload SHA-256 mismatch: expected " + meta.payload_sha256 +
                ", got " + actual_sha256;
    return false;
  }

  TabularCsvDocument doc;
  if (!DecodeCanonicalCsvPayload(
          payload, meta.payload_format, CanonicalChannelMapHeaders(), doc, error_out)) {
    return false;
  }

  std::vector<ChannelMappingEntry> entries;
  entries.reserve(doc.rows.size());
  for (std::size_t r = 0; r < doc.rows.size(); ++r) {
    const auto& row = doc.rows[r];
    std::int64_t adm = 0;
    std::int64_t chip = 0;
    std::int64_t ch = 0;
    std::int64_t connected = 0;
    std::int64_t layer = 0;
    std::int64_t strip = 0;
    if (!ParseInt64Classic(row[0], adm) || !ParseInt64Classic(row[1], chip) ||
        !ParseInt64Classic(row[2], ch) || !ParseInt64Classic(row[3], connected) ||
        !ParseInt64Classic(row[4], layer) || !ParseInt64Classic(row[6], strip) ||
        row[5].size() != 1 || (connected != 0 && connected != 1)) {
      error_out = "malformed ChannelMap CSV row " + std::to_string(r);
      return false;
    }
    if (adm < 0 || adm > 255 || chip < 0 || chip > 255 || ch < 0 || ch > 255 || layer < -1 ||
        layer > 127 || strip < -1 || strip > 32767) {
      error_out = "out-of-range ChannelMap CSV row " + std::to_string(r);
      return false;
    }

    ChannelMappingEntry e{};
    e.adm = static_cast<std::uint8_t>(adm);
    e.chip = static_cast<std::uint8_t>(chip);
    e.ch = static_cast<std::uint8_t>(ch);
    e.connected = (connected == 1);
    e.layer = static_cast<std::int8_t>(layer);
    e.axis = row[5][0];
    e.strip = static_cast<std::int16_t>(strip);
    entries.push_back(e);
  }

  const std::uint32_t expected_mapped = meta.mapped_count;
  const std::uint32_t expected_unconnected = meta.unconnected_count;
  ChannelMap built;
  if (!Build(std::move(meta), std::move(entries), built, error_out)) {
    return false;
  }
  if (built.mapped_count() != expected_mapped ||
      built.unconnected_count() != expected_unconnected) {
    error_out = "ChannelMap metadata counts do not match CSV contents";
    return false;
  }
  out = std::move(built);
  return true;
}

bool ChannelMap::SaveToDirectory(const std::string& dir_path,
                                 bool compress_zstd,
                                 std::string& error_out) const {
  if (!EnsureDirectoryExists(dir_path, error_out)) {
    return false;
  }
  std::string meta_json;
  std::string payload;
  if (!SerializeToCanonicalPayload(compress_zstd, meta_json, payload, error_out)) {
    return false;
  }
  const std::string payload_name =
      compress_zstd ? "channel_map.csv.zst" : "channel_map.csv";
  if (!WriteStringToFile(JoinPath(dir_path, payload_name), payload, error_out)) {
    return false;
  }
  if (!WriteStringToFile(JoinPath(dir_path, "meta.json"), meta_json, error_out)) {
    return false;
  }
  return true;
}

bool ChannelMap::LoadFromDirectory(const std::string& dir_path,
                                   const SchemaValidator* validator,
                                   ChannelMap& out,
                                   std::string& error_out) {
  std::string meta_json;
  if (!ReadFileToString(JoinPath(dir_path, "meta.json"), meta_json, error_out)) {
    return false;
  }

  std::string payload_format;
  try {
    const nlohmann::json j = nlohmann::json::parse(meta_json);
    payload_format = j.at("payload_format").get<std::string>();
  } catch (const std::exception& ex) {
    error_out = std::string("failed to inspect meta.json payload_format: ") + ex.what();
    return false;
  }

  const std::string payload_name = (payload_format == kPayloadFormatCsvZstV1)
                                       ? "channel_map.csv.zst"
                                       : "channel_map.csv";
  std::string payload;
  if (!ReadFileToString(JoinPath(dir_path, payload_name), payload, error_out)) {
    return false;
  }
  return LoadFromCanonicalPayload(meta_json, payload, validator, out, error_out);
}

bool LoadChannelMapFromLegacySiteDir(const std::string& legacy_site_dir,
                                     ChannelMap& out,
                                     std::string& error_out) {
  error_out.clear();

  // 1. Read optional/standard system.json for detector model and layer_nr.
  std::string detector_model = "micromegas";
  std::uint32_t system_layer_nr = 0;
  {
    std::string sys_text;
    std::string sys_err;
    if (ReadFileToString(JoinPath(legacy_site_dir, "system.json"), sys_text, sys_err)) {
      try {
        const nlohmann::json sys_json = nlohmann::json::parse(sys_text);
        if (sys_json.contains("category") && sys_json["category"].is_string()) {
          detector_model = sys_json["category"].get<std::string>();
        }
        if (sys_json.contains("geometry") && sys_json["geometry"].is_object() &&
            sys_json["geometry"].contains("layer_nr")) {
          system_layer_nr = sys_json["geometry"]["layer_nr"].get<std::uint32_t>();
        }
      } catch (const std::exception& ex) {
        error_out = std::string("failed to parse legacy system.json: ") + ex.what();
        return false;
      }
    }
  }

  // 2. Read link_mapping.csv (header: link, idx, layer, is_x, is_pos, lsb, width, offset).
  std::string link_csv_text;
  if (!ReadFileToString(
          JoinPath(legacy_site_dir, "link_mapping.csv"), link_csv_text, error_out)) {
    return false;
  }

  TabularCsvDocument link_doc;
  const std::vector<std::string> expected_link_headers = {
      "link", "idx", "layer", "is_x", "is_pos", "lsb", "width", "offset"};
  if (!ParseTabularCsv(link_csv_text, expected_link_headers, link_doc, error_out, true)) {
    return false;
  }

  struct ActiveLinkGroup {
    std::uint8_t link{0};
    std::uint8_t idx{0};
    std::int8_t layer{-1};
    char axis{'-'};
  };

  std::vector<ActiveLinkGroup> active_groups;
  std::uint32_t max_active_link = 0;
  std::uint32_t max_active_idx = 0;
  bool any_active = false;
  std::set<std::int8_t> distinct_layers;

  for (std::size_t r = 0; r < link_doc.rows.size(); ++r) {
    const auto& row = link_doc.rows[r];
    std::int64_t link = 0;
    std::int64_t idx = 0;
    std::int64_t layer = -1;
    std::int64_t is_x = -1;
    if (!ParseInt64Classic(row[0], link) || !ParseInt64Classic(row[1], idx) ||
        !ParseInt64Classic(row[2], layer) || !ParseInt64Classic(row[3], is_x)) {
      error_out = "malformed row " + std::to_string(r) + " in legacy link_mapping.csv";
      return false;
    }
    if (layer < 0) {
      continue;  // Inactive link/group
    }
    if (link < 0 || link > 7 || idx < 0 || idx > 7 || layer > 15 || (is_x != 0 && is_x != 1)) {
      error_out = "out-of-range active row " + std::to_string(r) + " in legacy link_mapping.csv";
      return false;
    }
    ActiveLinkGroup g{};
    g.link = static_cast<std::uint8_t>(link);
    g.idx = static_cast<std::uint8_t>(idx);
    g.layer = static_cast<std::int8_t>(layer);
    g.axis = (is_x == 1) ? 'X' : 'Y';
    active_groups.push_back(g);

    if (!any_active || static_cast<std::uint32_t>(link) > max_active_link) {
      max_active_link = static_cast<std::uint32_t>(link);
    }
    if (!any_active || static_cast<std::uint32_t>(idx) > max_active_idx) {
      max_active_idx = static_cast<std::uint32_t>(idx);
    }
    any_active = true;
    distinct_layers.insert(g.layer);
  }

  if (!any_active) {
    error_out = "legacy link_mapping.csv contains no active links";
    return false;
  }

  const std::uint32_t adm_count = max_active_link + 1U;
  const std::uint32_t channels_per_chip = kDefaultChannelsPerChip;

  // Pre-parse channel_mapping/<link>.csv per active link so 6-chip (<=384 ch/plane) and
  // 8-chip (512 ch/plane, 0.8 mm x 512) ADMs can be freely mixed in one station.
  std::unordered_map<std::uint8_t, std::vector<std::pair<std::uint16_t, std::int16_t>>>
      link_tables;
  std::unordered_map<std::uint8_t, std::uint32_t> link_chips_per_idx;
  std::vector<std::uint32_t> adm_max_idx(adm_count, 0U);
  const std::string cm_dir = JoinPath(legacy_site_dir, "channel_mapping");

  for (const auto& group : active_groups) {
    adm_max_idx[group.link] =
        std::max<std::uint32_t>(adm_max_idx[group.link], static_cast<std::uint32_t>(group.idx));
    if (link_tables.find(group.link) != link_tables.end()) {
      continue;
    }
    const std::string csv_path = JoinPath(cm_dir, std::to_string(group.link) + ".csv");
    std::string csv_text;
    if (!ReadFileToString(csv_path, csv_text, error_out)) {
      return false;
    }
    std::vector<std::vector<std::string>> rows;
    if (!ParseTabularCsvNoHeader(csv_text, 2U, rows, error_out, true)) {
      return false;
    }
    std::vector<std::pair<std::uint16_t, std::int16_t>> pairs;
    pairs.reserve(rows.size());
    std::uint32_t max_local_ch = 0U;
    for (std::size_t r = 0; r < rows.size(); ++r) {
      std::int64_t local_ch = -1;
      std::int64_t strip = -1;
      if (!ParseInt64Classic(rows[r][0], local_ch) || !ParseInt64Classic(rows[r][1], strip) ||
          local_ch < 0 || local_ch >= 1024 || strip < 0 || strip > 32767) {
        error_out = "invalid mapping entry at row " + std::to_string(r) + " in " + csv_path;
        return false;
      }
      max_local_ch = std::max<std::uint32_t>(max_local_ch, static_cast<std::uint32_t>(local_ch));
      pairs.emplace_back(static_cast<std::uint16_t>(local_ch),
                         static_cast<std::int16_t>(strip));
    }
    const std::uint32_t chips_for_idx =
        std::max<std::uint32_t>(3U, (max_local_ch + channels_per_chip) / channels_per_chip);
    link_chips_per_idx[group.link] = chips_for_idx;
    link_tables.emplace(group.link, std::move(pairs));
  }

  std::vector<std::uint32_t> chips_per_adm_list(adm_count, (max_active_idx + 1U) * 3U);
  std::uint32_t chips_per_adm = 0U;
  bool heterogeneous_adms = false;
  for (std::uint32_t adm = 0U; adm < adm_count; ++adm) {
    const auto it = link_chips_per_idx.find(static_cast<std::uint8_t>(adm));
    if (it != link_chips_per_idx.end()) {
      chips_per_adm_list[adm] = (adm_max_idx[adm] + 1U) * it->second;
    } else {
      chips_per_adm_list[adm] = (max_active_idx + 1U) * 3U;
    }
    chips_per_adm = std::max(chips_per_adm, chips_per_adm_list[adm]);
    if (adm > 0U && chips_per_adm_list[adm] != chips_per_adm_list[0]) {
      heterogeneous_adms = true;
    }
  }
  const std::size_t total_channels = static_cast<std::size_t>(adm_count) *
                                     static_cast<std::size_t>(chips_per_adm) *
                                     static_cast<std::size_t>(channels_per_chip);

  std::vector<ChannelMappingEntry> entries;
  entries.resize(total_channels);
  for (std::uint32_t adm = 0; adm < adm_count; ++adm) {
    for (std::uint32_t chip = 0; chip < chips_per_adm; ++chip) {
      for (std::uint32_t ch = 0; ch < channels_per_chip; ++ch) {
        const std::size_t flat =
            (static_cast<std::size_t>(adm) * chips_per_adm + chip) * channels_per_chip + ch;
        entries[flat].adm = static_cast<std::uint8_t>(adm);
        entries[flat].chip = static_cast<std::uint8_t>(chip);
        entries[flat].ch = static_cast<std::uint8_t>(ch);
        entries[flat].connected = false;
        entries[flat].layer = -1;
        entries[flat].axis = '-';
        entries[flat].strip = -1;
      }
    }
  }

  for (const auto& group : active_groups) {
    const auto it = link_tables.find(group.link);
    const std::uint32_t c_per_idx = link_chips_per_idx[group.link];
    for (const auto& [local_ch, strip] : it->second) {
      const std::uint32_t chip = static_cast<std::uint32_t>(group.idx) * c_per_idx +
                                 static_cast<std::uint32_t>(local_ch / 128U);
      const std::uint32_t ch = static_cast<std::uint32_t>(local_ch % 128U);
      const std::size_t flat =
          (static_cast<std::size_t>(group.link) * chips_per_adm + chip) * channels_per_chip + ch;
      if (entries[flat].connected) {
        error_out = "overlapping legacy mapping at adm=" + std::to_string(group.link) +
                    " chip=" + std::to_string(chip) + " ch=" + std::to_string(ch);
        return false;
      }
      entries[flat].connected = true;
      entries[flat].layer = group.layer;
      entries[flat].axis = group.axis;
      entries[flat].strip = strip;
    }
  }

  const std::string site_id = PathBasename(legacy_site_dir);
  ChannelMapMeta meta{};
  meta.schema_version = 1;
  meta.map_id = "legacy-" + (site_id.empty() ? std::string("site") : site_id);
  meta.detector_model = std::move(detector_model);
  meta.site_id = site_id;
  meta.layer_count = (system_layer_nr > 0) ? system_layer_nr
                                           : static_cast<std::uint32_t>(distinct_layers.size());
  meta.adm_count = adm_count;
  meta.chips_per_adm = chips_per_adm;
  if (heterogeneous_adms) {
    meta.chips_per_adm_list = std::move(chips_per_adm_list);
  }
  meta.channels_per_chip = channels_per_chip;

  return ChannelMap::Build(std::move(meta), std::move(entries), out, error_out);
}

}  // namespace muon::conditions
