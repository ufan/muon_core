#include "muon/daq/hardware/fx3_threshold_loader.hh"

#include <algorithm>
#include <array>
#include <bitset>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/daq/persistence/sha256.hh"

namespace muon::daq {

namespace {

std::string Trim(std::string_view sv) {
  std::size_t start = 0;
  while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start])) != 0) {
    ++start;
  }
  std::size_t end = sv.size();
  while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1])) != 0) {
    --end;
  }
  return std::string(sv.substr(start, end - start));
}

std::string ToLower(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

bool ParseUint32Token(const std::string& token, std::uint32_t& out) {
  const std::string t = Trim(token);
  if (t.empty() || t[0] == '-' || t[0] == '+') {
    return false;
  }
  errno = 0;
  char* end = nullptr;
  const unsigned long long val = std::strtoull(t.c_str(), &end, 0);
  if (errno != 0 || end == nullptr || *end != '\0' || val > 0xFFFFFFFFULL) {
    return false;
  }
  out = static_cast<std::uint32_t>(val);
  return true;
}

bool ParseJsonUint32(const nlohmann::json& v, std::uint32_t& out) {
  if (v.is_number_unsigned()) {
    const auto u = v.get<std::uint64_t>();
    if (u > 0xFFFFFFFFULL) {
      return false;
    }
    out = static_cast<std::uint32_t>(u);
    return true;
  }
  if (v.is_number_integer()) {
    const auto i = v.get<std::int64_t>();
    if (i < 0 || i > 0xFFFFFFFFLL) {
      return false;
    }
    out = static_cast<std::uint32_t>(i);
    return true;
  }
  if (v.is_string()) {
    return ParseUint32Token(v.get<std::string>(), out);
  }
  return false;
}

bool NormalizeToAbsolute(std::uint32_t raw_value,
                         bool is_wire_domain,
                         ThresholdConvention convention,
                         std::uint32_t& out_abs,
                         std::string& out_error) {
  if (is_wire_domain) {
    if (raw_value > kFx3MaxUInt24) {
      out_error = "wire threshold exceeds 24-bit unsigned max (0x00FFFFFF)";
      return false;
    }
    if (convention == ThresholdConvention::kFieldRelative) {
      if (raw_value > kFx3MaxUInt24 - kFx3PedestalCenter) {
        out_error = "wire threshold overflows 24-bit absolute representation under field_relative";
        return false;
      }
      out_abs = raw_value + kFx3PedestalCenter;
    } else {
      out_abs = raw_value;
    }
  } else {
    out_abs = raw_value;
  }

  std::uint32_t check_wire = 0;
  if (!ConvertFx3ThresholdToWire(out_abs, convention, check_wire)) {
    out_error =
        (convention == ThresholdConvention::kFieldRelative)
            ? "absolute threshold out of valid field_relative range [0x4000, 0x01003FFF]"
            : "absolute threshold out of valid 24-bit lab_absolute range [0, 0x00FFFFFF]";
    return false;
  }
  return true;
}

struct ChipAccum {
  std::array<std::uint32_t, kFx3ChannelsPerChip> values{};
  std::bitset<kFx3ChannelsPerChip> seen{};
};

Fx3ThresholdLoadResult FinalizeAccum(
    const std::map<std::pair<std::size_t, std::size_t>, ChipAccum>& chips_map,
    std::size_t chips_per_adm,
    ThresholdConvention convention,
    std::uint32_t default_absolute_threshold,
    std::string_view raw_text) {
  Fx3ThresholdLoadResult res{};
  if (chips_map.empty()) {
    res.error = "threshold file contains no channel entries";
    return res;
  }

  std::uint32_t default_wire = 0;
  if (!ConvertFx3ThresholdToWire(default_absolute_threshold, convention, default_wire)) {
    res.error = "default_absolute_threshold is out of range for active threshold_convention";
    return res;
  }

  std::set<std::size_t> adms;
  std::size_t max_adm = 0;
  std::size_t total_channels = 0;

  for (const auto& [key, acc] : chips_map) {
    const std::size_t adm = key.first;
    const std::size_t chip = key.second;
    if (acc.seen.count() != kFx3ChannelsPerChip) {
      std::ostringstream oss;
      oss << "incomplete channel table for (adm=" << adm << ", chip=" << chip << "): got "
          << acc.seen.count() << "/" << kFx3ChannelsPerChip << " channels";
      res.error = oss.str();
      return res;
    }
    adms.insert(adm);
    max_adm = std::max(max_adm, adm);
    total_channels += acc.seen.count();
  }

  const std::size_t total_chip_slots = (max_adm + 1U) * chips_per_adm;
  std::array<std::uint32_t, kFx3ChannelsPerChip> default_chip{};
  default_chip.fill(default_absolute_threshold);
  res.chip_thresholds.assign(total_chip_slots, default_chip);

  for (const auto& [key, acc] : chips_map) {
    const std::size_t flat_idx = key.first * chips_per_adm + key.second;
    res.chip_thresholds[flat_idx] = acc.values;
  }

  res.ok = true;
  res.adm_count = adms.size();
  res.chip_count = chips_map.size();
  res.channel_count = total_channels;
  res.content_sha256 = ComputeSha256Hex(raw_text);
  return res;
}

bool ValidateCommonInputs(std::size_t chips_per_adm, std::string& out_error) {
  if (chips_per_adm == 0U || chips_per_adm > kFx3MaxRegisterChips) {
    out_error = "invalid chips_per_adm (must be in [1, 255])";
    return false;
  }
  return true;
}

}  // namespace

Fx3ThresholdLoadResult LoadFx3ThresholdsFromJson(std::string_view json_text,
                                                 std::size_t chips_per_adm,
                                                 ThresholdConvention convention,
                                                 std::uint32_t default_absolute_threshold) {
  Fx3ThresholdLoadResult res{};
  if (!ValidateCommonInputs(chips_per_adm, res.error)) {
    return res;
  }

  nlohmann::json root;
  try {
    root = nlohmann::json::parse(json_text.begin(), json_text.end());
  } catch (const std::exception& e) {
    res.error = std::string("failed to parse threshold JSON: ") + e.what();
    return res;
  }

  if (!root.is_object()) {
    res.error = "threshold JSON root must be an object";
    return res;
  }

  if (root.contains("chips_per_adm")) {
    std::uint32_t declared_chips = 0;
    if (!ParseJsonUint32(root["chips_per_adm"], declared_chips) ||
        declared_chips != chips_per_adm) {
      std::ostringstream oss;
      oss << "threshold JSON chips_per_adm mismatch (expected " << chips_per_adm << ")";
      res.error = oss.str();
      return res;
    }
  }

  if (root.contains("threshold_convention") || root.contains("threshold_mode")) {
    const auto& conv_field = root.contains("threshold_convention") ? root["threshold_convention"]
                                                                   : root["threshold_mode"];
    if (!conv_field.is_string()) {
      res.error = "threshold_convention in JSON must be a string";
      return res;
    }
    const std::string cstr = ToLower(conv_field.get<std::string>());
    const std::string expected =
        (convention == ThresholdConvention::kFieldRelative) ? "field_relative" : "lab_absolute";
    if (cstr != expected) {
      res.error = "threshold file convention '" + cstr +
                  "' does not match active threshold_convention '" + expected + "'";
      return res;
    }
  }

  bool is_wire_domain = false;
  if (root.contains("value_domain")) {
    if (!root["value_domain"].is_string()) {
      res.error = "value_domain in threshold JSON must be 'absolute' or 'wire'";
      return res;
    }
    const std::string dom = ToLower(root["value_domain"].get<std::string>());
    if (dom == "wire") {
      is_wire_domain = true;
    } else if (dom == "absolute") {
      is_wire_domain = false;
    } else {
      res.error = "invalid value_domain '" + dom + "' (expected 'absolute' or 'wire')";
      return res;
    }
  }

  if (root.contains("default_absolute_threshold")) {
    std::uint32_t parsed_def = 0;
    if (!ParseJsonUint32(root["default_absolute_threshold"], parsed_def)) {
      res.error = "invalid default_absolute_threshold in threshold JSON";
      return res;
    }
    default_absolute_threshold = parsed_def;
  }

  const bool has_channels = root.contains("channels");
  const bool has_chips = root.contains("chips");
  if (!has_channels && !has_chips) {
    res.error = "threshold JSON must contain either 'channels' or 'chips' array";
    return res;
  }
  if (has_channels && has_chips) {
    res.error = "threshold JSON must specify only one of 'channels' or 'chips'";
    return res;
  }

  std::map<std::pair<std::size_t, std::size_t>, ChipAccum> chips_map;

  if (has_chips) {
    const auto& chips = root["chips"];
    if (!chips.is_array() || chips.empty()) {
      res.error = "'chips' in threshold JSON must be a non-empty array";
      return res;
    }
    for (std::size_t i = 0; i < chips.size(); ++i) {
      const auto& item = chips[i];
      if (!item.is_object() || !item.contains("adm") || !item.contains("chip") ||
          !item.contains("thresholds") || !item["thresholds"].is_array()) {
        res.error = "invalid chip entry at index " + std::to_string(i) +
                    " (expected {adm, chip, thresholds[128]})";
        return res;
      }
      std::uint32_t adm = 0;
      std::uint32_t chip = 0;
      if (!ParseJsonUint32(item["adm"], adm) || adm >= kFx3MaxAdmsCount) {
        res.error = "chip entry adm out of range [0, 7] at index " + std::to_string(i);
        return res;
      }
      if (!ParseJsonUint32(item["chip"], chip) || chip >= chips_per_adm) {
        res.error = "chip entry chip out of range [0, " + std::to_string(chips_per_adm - 1U) +
                    "] at index " + std::to_string(i);
        return res;
      }
      const auto& arr = item["thresholds"];
      if (arr.size() != kFx3ChannelsPerChip) {
        res.error = "chip entry (adm=" + std::to_string(adm) + ", chip=" + std::to_string(chip) +
                    ") must have exactly 128 thresholds (got " + std::to_string(arr.size()) + ")";
        return res;
      }
      const auto key = std::make_pair(static_cast<std::size_t>(adm), static_cast<std::size_t>(chip));
      if (chips_map.count(key) != 0U) {
        res.error = "duplicate chip entry for (adm=" + std::to_string(adm) +
                    ", chip=" + std::to_string(chip) + ")";
        return res;
      }
      ChipAccum acc{};
      for (std::size_t ch = 0; ch < kFx3ChannelsPerChip; ++ch) {
        std::uint32_t raw_val = 0;
        if (!ParseJsonUint32(arr[ch], raw_val)) {
          res.error = "invalid threshold number at (adm=" + std::to_string(adm) +
                      ", chip=" + std::to_string(chip) + ", ch=" + std::to_string(ch) + ")";
          return res;
        }
        std::uint32_t abs_val = 0;
        std::string norm_err;
        if (!NormalizeToAbsolute(raw_val, is_wire_domain, convention, abs_val, norm_err)) {
          res.error = "at (adm=" + std::to_string(adm) + ", chip=" + std::to_string(chip) +
                      ", ch=" + std::to_string(ch) + "): " + norm_err;
          return res;
        }
        acc.values[ch] = abs_val;
        acc.seen.set(ch);
      }
      chips_map.emplace(key, std::move(acc));
    }
  } else {
    const auto& channels = root["channels"];
    if (!channels.is_array() || channels.empty()) {
      res.error = "'channels' in threshold JSON must be a non-empty array";
      return res;
    }
    for (std::size_t i = 0; i < channels.size(); ++i) {
      const auto& item = channels[i];
      if (!item.is_object() || !item.contains("adm") || !item.contains("chip")) {
        res.error = "invalid channel entry at index " + std::to_string(i);
        return res;
      }
      const bool has_ch = item.contains("ch") || item.contains("channel");
      const bool has_th = item.contains("threshold") || item.contains("wire_threshold");
      if (!has_ch || !has_th) {
        res.error = "channel entry missing ch/channel or threshold at index " + std::to_string(i);
        return res;
      }
      std::uint32_t adm = 0;
      std::uint32_t chip = 0;
      std::uint32_t ch = 0;
      std::uint32_t raw_val = 0;
      const auto& ch_field = item.contains("ch") ? item["ch"] : item["channel"];
      const bool entry_wire = item.contains("wire_threshold") || is_wire_domain;
      const auto& th_field =
          item.contains("wire_threshold") ? item["wire_threshold"] : item["threshold"];

      if (!ParseJsonUint32(item["adm"], adm) || adm >= kFx3MaxAdmsCount) {
        res.error = "channel entry adm out of range [0, 7] at index " + std::to_string(i);
        return res;
      }
      if (!ParseJsonUint32(item["chip"], chip) || chip >= chips_per_adm) {
        res.error = "channel entry chip out of range at index " + std::to_string(i);
        return res;
      }
      if (!ParseJsonUint32(ch_field, ch) || ch >= kFx3ChannelsPerChip) {
        res.error = "channel entry ch out of range [0, 127] at index " + std::to_string(i);
        return res;
      }
      if (!ParseJsonUint32(th_field, raw_val)) {
        res.error = "invalid threshold value at index " + std::to_string(i);
        return res;
      }
      std::uint32_t abs_val = 0;
      std::string norm_err;
      if (!NormalizeToAbsolute(raw_val, entry_wire, convention, abs_val, norm_err)) {
        res.error = "at (adm=" + std::to_string(adm) + ", chip=" + std::to_string(chip) +
                    ", ch=" + std::to_string(ch) + "): " + norm_err;
        return res;
      }
      auto& acc = chips_map[{static_cast<std::size_t>(adm), static_cast<std::size_t>(chip)}];
      if (acc.seen.test(ch)) {
        res.error = "duplicate channel entry for (adm=" + std::to_string(adm) +
                    ", chip=" + std::to_string(chip) + ", ch=" + std::to_string(ch) + ")";
        return res;
      }
      acc.values[ch] = abs_val;
      acc.seen.set(ch);
    }
  }

  return FinalizeAccum(chips_map, chips_per_adm, convention, default_absolute_threshold, json_text);
}

Fx3ThresholdLoadResult LoadFx3ThresholdsFromCsv(std::string_view csv_text,
                                                std::size_t chips_per_adm,
                                                ThresholdConvention convention,
                                                std::uint32_t default_absolute_threshold) {
  Fx3ThresholdLoadResult res{};
  if (!ValidateCommonInputs(chips_per_adm, res.error)) {
    return res;
  }

  std::istringstream iss{std::string(csv_text)};
  std::string line;
  std::size_t line_no = 0;
  bool header_seen = false;
  bool is_wire_domain = false;
  std::map<std::pair<std::size_t, std::size_t>, ChipAccum> chips_map;

  while (std::getline(iss, line)) {
    ++line_no;
    const std::string trimmed = Trim(line);
    if (trimmed.empty() || trimmed[0] == '#') {
      continue;
    }

    std::vector<std::string> cols;
    std::size_t pos = 0;
    while (pos <= trimmed.size()) {
      const std::size_t comma = trimmed.find(',', pos);
      if (comma == std::string::npos) {
        cols.push_back(Trim(trimmed.substr(pos)));
        break;
      }
      cols.push_back(Trim(trimmed.substr(pos, comma - pos)));
      pos = comma + 1U;
    }

    if (cols.size() != 4U) {
      res.error = "CSV line " + std::to_string(line_no) + " must have exactly 4 columns "
                  "(adm,chip,ch,threshold)";
      return res;
    }

    if (!header_seen && !std::isdigit(static_cast<unsigned char>(cols[0][0]))) {
      const std::string c0 = ToLower(cols[0]);
      const std::string c1 = ToLower(cols[1]);
      const std::string c2 = ToLower(cols[2]);
      const std::string c3 = ToLower(cols[3]);
      if (c0 != "adm" || c1 != "chip" || (c2 != "ch" && c2 != "channel") ||
          (c3 != "threshold" && c3 != "absolute_threshold" && c3 != "wire_threshold")) {
        res.error = "invalid CSV header at line " + std::to_string(line_no) +
                    " (expected adm,chip,ch,threshold or adm,chip,ch,wire_threshold)";
        return res;
      }
      is_wire_domain = (c3 == "wire_threshold");
      header_seen = true;
      continue;
    }
    header_seen = true;

    std::uint32_t adm = 0;
    std::uint32_t chip = 0;
    std::uint32_t ch = 0;
    std::uint32_t raw_val = 0;
    if (!ParseUint32Token(cols[0], adm) || adm >= kFx3MaxAdmsCount) {
      res.error = "CSV line " + std::to_string(line_no) + ": adm out of range [0, 7]";
      return res;
    }
    if (!ParseUint32Token(cols[1], chip) || chip >= chips_per_adm) {
      res.error = "CSV line " + std::to_string(line_no) + ": chip out of range [0, " +
                  std::to_string(chips_per_adm - 1U) + "]";
      return res;
    }
    if (!ParseUint32Token(cols[2], ch) || ch >= kFx3ChannelsPerChip) {
      res.error = "CSV line " + std::to_string(line_no) + ": ch out of range [0, 127]";
      return res;
    }
    if (!ParseUint32Token(cols[3], raw_val)) {
      res.error = "CSV line " + std::to_string(line_no) + ": invalid threshold value";
      return res;
    }

    std::uint32_t abs_val = 0;
    std::string norm_err;
    if (!NormalizeToAbsolute(raw_val, is_wire_domain, convention, abs_val, norm_err)) {
      res.error = "CSV line " + std::to_string(line_no) + ": " + norm_err;
      return res;
    }

    auto& acc = chips_map[{static_cast<std::size_t>(adm), static_cast<std::size_t>(chip)}];
    if (acc.seen.test(ch)) {
      res.error = "CSV line " + std::to_string(line_no) + ": duplicate entry for (adm=" +
                  std::to_string(adm) + ", chip=" + std::to_string(chip) +
                  ", ch=" + std::to_string(ch) + ")";
      return res;
    }
    acc.values[ch] = abs_val;
    acc.seen.set(ch);
  }

  return FinalizeAccum(chips_map, chips_per_adm, convention, default_absolute_threshold, csv_text);
}

Fx3ThresholdLoadResult LoadFx3ThresholdsFromFile(const std::string& path,
                                                 std::size_t chips_per_adm,
                                                 ThresholdConvention convention,
                                                 std::uint32_t default_absolute_threshold) {
  Fx3ThresholdLoadResult res{};
  if (path.empty()) {
    res.error = "threshold file path is empty";
    return res;
  }

  std::ifstream in(path, std::ios::binary);
  if (!in) {
    res.error = "failed to open threshold file: " + path;
    return res;
  }
  std::ostringstream oss;
  oss << in.rdbuf();
  if (!in.good() && !in.eof()) {
    res.error = "failed to read threshold file: " + path;
    return res;
  }
  const std::string content = oss.str();
  const std::string trimmed = Trim(content);
  if (trimmed.empty()) {
    res.error = "threshold file is empty: " + path;
    return res;
  }

  const std::string lower_path = ToLower(path);
  const bool looks_json = (trimmed[0] == '{' || trimmed[0] == '[') ||
                          (lower_path.size() >= 5U &&
                           lower_path.substr(lower_path.size() - 5U) == ".json");
  if (looks_json) {
    return LoadFx3ThresholdsFromJson(content, chips_per_adm, convention,
                                     default_absolute_threshold);
  }
  return LoadFx3ThresholdsFromCsv(content, chips_per_adm, convention, default_absolute_threshold);
}

}  // namespace muon::daq
