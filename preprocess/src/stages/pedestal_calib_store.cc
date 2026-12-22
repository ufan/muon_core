#include "stages/pedestal_calib_store.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>
#include <vector>

namespace muon::preprocess {
namespace {

std::string NormalizeHeader(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) {
    if (!std::isspace(c)) {
      out.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  return out;
}

bool IsFallbackStatus(std::string_view q_raw) {
  const std::string q = NormalizeHeader(q_raw);
  return q == "nominal" || q == "uncalibrated" || q == "fallback" || q == "synthetic";
}

bool IsMaskedQuality(std::string_view q_raw) {
  const std::string q = NormalizeHeader(q_raw);
  return q == "unconnected" || q == "non_gaussian" || q == "noisy_emi" || q == "dead_stuck" ||
         q == "dead" || q == "masked" || q == "open_bond" || q == "noisy" ||
         q == "saturation" || q == "saturated" || q == "underflow_excess" ||
         q == "pedestal_out_of_range";
}

bool IsTrueText(std::string_view v) {
  const std::string s = NormalizeHeader(v);
  return s == "1" || s == "true" || s == "yes";
}

bool ParseInt64Simple(std::string_view sv, std::int64_t& out) noexcept {
  std::string s(sv);
  char* endp = nullptr;
  const long long v = std::strtoll(s.c_str(), &endp, 10);
  if (endp == s.c_str()) {
    return false;
  }
  while (*endp != '\0' && std::isspace(static_cast<unsigned char>(*endp))) {
    ++endp;
  }
  if (*endp != '\0') {
    return false;
  }
  out = static_cast<std::int64_t>(v);
  return true;
}

bool ParseDoubleSimple(std::string_view sv, double& out) noexcept {
  std::string s(sv);
  char* endp = nullptr;
  const double v = std::strtod(s.c_str(), &endp);
  if (endp == s.c_str()) {
    return false;
  }
  while (*endp != '\0' && std::isspace(static_cast<unsigned char>(*endp))) {
    ++endp;
  }
  if (*endp != '\0') {
    return false;
  }
  out = v;
  return true;
}

std::vector<std::string> SplitCsvLine(const std::string& line) {
  std::vector<std::string> cols;
  std::stringstream ss(line);
  std::string item;
  while (std::getline(ss, item, ',')) {
    std::size_t b = 0U;
    while (b < item.size() && std::isspace(static_cast<unsigned char>(item[b]))) ++b;
    std::size_t e = item.size();
    while (e > b && std::isspace(static_cast<unsigned char>(item[e - 1U]))) --e;
    cols.push_back(item.substr(b, e - b));
  }
  return cols;
}

}  // namespace

void PedestalCalibStore::Clear() noexcept {
  count_ = 0U;
  dense_.fill(PedestalCalibEntry{default_mean_, default_sigma_, false, false});
  overflow_.clear();
}

void PedestalCalibStore::SetDefaults(float default_mean, float default_sigma) noexcept {
  default_mean_ = default_mean;
  default_sigma_ = (default_sigma > 0.5f) ? default_sigma : 1.0f;
}

void PedestalCalibStore::InsertEntry(std::uint32_t elec_id, const PedestalCalibEntry& entry) {
  const auto f = muon::edm::UnpackElecId32(elec_id);
  if (f.board < kDenseAdms && f.group < kDenseChips && f.channel < kDenseChannels) {
    const std::size_t idx =
        (static_cast<std::size_t>(f.board) * kDenseChips + static_cast<std::size_t>(f.group)) *
            kDenseChannels +
        static_cast<std::size_t>(f.channel);
    if (!dense_[idx].valid) {
      ++count_;
    }
    dense_[idx] = entry;
  } else {
    const auto [it, inserted] = overflow_.emplace(elec_id, entry);
    if (!inserted) {
      it->second = entry;
    } else {
      ++count_;
    }
  }
}

void PedestalCalibStore::LoadFromPlanarPedestal(
    const muon::conditions::v3::PlanarPedestal& ped,
    const muon::conditions::v3::PlanarTriggerThreshold* thr) {
  Clear();
  for (const auto& pe : ped.entries) {
    PedestalCalibEntry entry;
    entry.mean = std::isfinite(pe.mean_adc) ? static_cast<float>(pe.mean_adc) : default_mean_;
    bool valid = true;
    bool masked = IsMaskedQuality(pe.status);
    if (!pe.status.empty()) {
      const std::string st = NormalizeHeader(pe.status);
      if (IsFallbackStatus(st)) {
        valid = false;
        masked = false;
      } else if (st != "ok" && st != "good") {
        masked = true;
      }
    }
    if (!std::isfinite(pe.sigma_adc) || pe.sigma_adc <= 0.0) {
      masked = true;
      entry.sigma = default_sigma_;
    } else {
      entry.sigma = static_cast<float>(pe.sigma_adc > 0.5 ? pe.sigma_adc : default_sigma_);
    }
    entry.valid = valid;
    entry.masked = masked;
    const std::uint32_t eid = muon::edm::MakeFx3ElecId(pe.adm, pe.chip, pe.ch);
    InsertEntry(eid, entry);
  }
  if (thr != nullptr) {
    for (const auto& te : thr->entries) {
      if (!te.masked) {
        continue;
      }
      const std::uint32_t eid = muon::edm::MakeFx3ElecId(te.adm, te.chip, te.ch);
      const auto f = muon::edm::UnpackElecId32(eid);
      if (f.board < kDenseAdms && f.group < kDenseChips && f.channel < kDenseChannels) {
        const std::size_t idx =
            (static_cast<std::size_t>(f.board) * kDenseChips + static_cast<std::size_t>(f.group)) *
                kDenseChannels +
            static_cast<std::size_t>(f.channel);
        if (dense_[idx].valid) {
          dense_[idx].masked = true;
        }
      } else {
        auto it = overflow_.find(eid);
        if (it != overflow_.end()) {
          it->second.masked = true;
        }
      }
    }
  }
}

bool PedestalCalibStore::LoadFromCsvString(std::string_view csv_text, std::string& error_out) {
  std::istringstream iss{std::string(csv_text)};
  std::string line;
  std::vector<std::string> headers;
  std::vector<std::vector<std::string>> rows;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    std::size_t first_non_ws = 0U;
    while (first_non_ws < line.size() &&
           std::isspace(static_cast<unsigned char>(line[first_non_ws]))) {
      ++first_non_ws;
    }
    if (first_non_ws == line.size() || line[first_non_ws] == '#') {
      continue;
    }
    auto cols = SplitCsvLine(line);
    if (headers.empty()) {
      headers = std::move(cols);
    } else {
      rows.push_back(std::move(cols));
    }
  }

  if (headers.empty()) {
    error_out = "pedestal CSV missing header row";
    return false;
  }

  std::unordered_map<std::string, std::size_t> cols;
  for (std::size_t i = 0U; i < headers.size(); ++i) {
    cols[NormalizeHeader(headers[i])] = i;
  }

  constexpr std::size_t kNpos = std::numeric_limits<std::size_t>::max();
  auto find_col = [&](std::initializer_list<const char*> names) -> std::size_t {
    for (const char* n : names) {
      const auto it = cols.find(n);
      if (it != cols.end()) {
        return it->second;
      }
    }
    return kNpos;
  };

  const std::size_t idx_eid = find_col({"elec_id", "elec_id32"});
  const std::size_t idx_adm = find_col({"adm", "board"});
  const std::size_t idx_chip = find_col({"chip", "group"});
  const std::size_t idx_ch = find_col({"ch", "channel"});
  std::size_t idx_mean = find_col({"fit_mean", "mean", "mean_adc", "pedestal_mean", "pedestal"});
  std::size_t idx_sigma = find_col({"fit_sigma", "sigma", "sigma_adc", "pedestal_sigma", "mad_sigma"});
  const std::size_t idx_quality = find_col({"quality", "quality_flag", "status"});
  const std::size_t idx_masked = find_col({"masked", "mask"});

  if (idx_eid == kNpos && (idx_adm == kNpos || idx_chip == kNpos || idx_ch == kNpos)) {
    error_out = "pedestal CSV header missing elec_id or (adm, chip, ch)";
    return false;
  }
  if (idx_mean == kNpos && (headers.size() == 4U || headers.size() == 5U)) {
    idx_mean = 3U;
  }
  if (idx_sigma == kNpos && headers.size() == 5U) {
    idx_sigma = 4U;
  }
  if (idx_mean == kNpos) {
    error_out = "pedestal CSV header missing mean/fit_mean column";
    return false;
  }

  Clear();
  for (const auto& row : rows) {
    std::uint32_t elec_id = 0U;
    if (idx_eid != kNpos && idx_eid < row.size()) {
      std::int64_t parsed_eid = -1;
      if (!ParseInt64Simple(row[idx_eid], parsed_eid) || parsed_eid < 0) {
        continue;
      }
      elec_id = static_cast<std::uint32_t>(parsed_eid);
    } else {
      if (idx_adm >= row.size() || idx_chip >= row.size() || idx_ch >= row.size()) {
        continue;
      }
      std::int64_t adm = 0, chip = 0, ch = 0;
      if (!ParseInt64Simple(row[idx_adm], adm) ||
          !ParseInt64Simple(row[idx_chip], chip) ||
          !ParseInt64Simple(row[idx_ch], ch) ||
          adm < 0 || adm > 255 || chip < 0 || chip > 255 || ch < 0 || ch > 1023) {
        continue;
      }
      elec_id = muon::edm::MakeElecId32(static_cast<std::uint8_t>(adm),
                                        static_cast<std::uint8_t>(chip),
                                        static_cast<std::uint16_t>(ch));
    }

    if (idx_mean >= row.size()) {
      continue;
    }
    double mean = default_mean_;
    if (!ParseDoubleSimple(row[idx_mean], mean) || !std::isfinite(mean)) {
      continue;
    }
    bool masked = false;
    double sigma = default_sigma_;
    if (idx_sigma != kNpos && idx_sigma < row.size()) {
      double s_parsed = 0.0;
      if (ParseDoubleSimple(row[idx_sigma], s_parsed) && std::isfinite(s_parsed)) {
        if (s_parsed <= 0.0) {
          masked = true;
          sigma = default_sigma_;
        } else if (s_parsed > 0.5) {
          sigma = s_parsed;
        }
      }
    }
    bool valid = true;
    if (idx_quality != kNpos && idx_quality < row.size()) {
      if (IsFallbackStatus(row[idx_quality])) {
        valid = false;
      } else if (IsMaskedQuality(row[idx_quality])) {
        masked = true;
      }
    }
    if (idx_masked != kNpos && idx_masked < row.size() && IsTrueText(row[idx_masked])) {
      masked = true;
    }

    PedestalCalibEntry entry;
    entry.mean = static_cast<float>(mean);
    entry.sigma = static_cast<float>(sigma > 0.5 ? sigma : default_sigma_);
    entry.valid = valid;
    entry.masked = masked;
    InsertEntry(elec_id, entry);
  }
  return true;
}

bool PedestalCalibStore::LoadFromCsvFile(const std::string& path, std::string& error_out) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    error_out = "failed to open pedestal CSV: " + path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return LoadFromCsvString(oss.str(), error_out);
}

}  // namespace muon::preprocess
