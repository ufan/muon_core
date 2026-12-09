#include "stages/pedestal_calib_store.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
#include <sstream>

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

bool IsMaskedQuality(std::string_view q_raw) {
  const std::string q = NormalizeHeader(q_raw);
  return q == "unconnected" || q == "non_gaussian" || q == "noisy_emi" || q == "dead_stuck" ||
         q == "dead" || q == "masked" || q == "saturation" || q == "saturated" ||
         q == "underflow_excess" || q == "pedestal_out_of_range";
}

bool IsTrueText(std::string_view v) {
  const std::string s = NormalizeHeader(v);
  return s == "1" || s == "true" || s == "yes";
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

bool PedestalCalibStore::LoadFromTabularDoc(const muon::conditions::TabularCsvDocument& doc,
                                            std::string& error_out) {
  if (doc.headers.empty()) {
    error_out = "pedestal CSV missing header row";
    return false;
  }

  std::unordered_map<std::string, std::size_t> cols;
  for (std::size_t i = 0U; i < doc.headers.size(); ++i) {
    cols[NormalizeHeader(doc.headers[i])] = i;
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
  std::size_t idx_mean = find_col({"fit_mean", "mean", "pedestal_mean", "pedestal"});
  std::size_t idx_sigma = find_col({"fit_sigma", "sigma", "pedestal_sigma", "mad_sigma"});
  const std::size_t idx_quality = find_col({"quality", "quality_flag"});
  const std::size_t idx_masked = find_col({"masked", "mask"});

  if (idx_eid == kNpos && (idx_adm == kNpos || idx_chip == kNpos || idx_ch == kNpos)) {
    error_out = "pedestal CSV header missing elec_id or (adm, chip, ch)";
    return false;
  }
  if (idx_mean == kNpos && (doc.headers.size() == 4U || doc.headers.size() == 5U)) {
    idx_mean = 3U;
  }
  if (idx_sigma == kNpos && doc.headers.size() == 5U) {
    idx_sigma = 4U;
  }
  if (idx_mean == kNpos) {
    error_out = "pedestal CSV header missing mean/fit_mean column";
    return false;
  }

  Clear();
  for (const auto& row : doc.rows) {
    std::uint32_t elec_id = 0U;
    if (idx_eid != kNpos && idx_eid < row.size()) {
      std::int64_t parsed_eid = -1;
      if (!muon::conditions::ParseInt64Classic(row[idx_eid], parsed_eid) || parsed_eid < 0) {
        continue;
      }
      elec_id = static_cast<std::uint32_t>(parsed_eid);
    } else {
      if (idx_adm >= row.size() || idx_chip >= row.size() || idx_ch >= row.size()) {
        continue;
      }
      std::int64_t adm = 0, chip = 0, ch = 0;
      if (!muon::conditions::ParseInt64Classic(row[idx_adm], adm) ||
          !muon::conditions::ParseInt64Classic(row[idx_chip], chip) ||
          !muon::conditions::ParseInt64Classic(row[idx_ch], ch) ||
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
    if (!muon::conditions::ParseDoubleClassic(row[idx_mean], mean) || !std::isfinite(mean)) {
      continue;
    }
    bool masked = false;
    double sigma = default_sigma_;
    if (idx_sigma != kNpos && idx_sigma < row.size()) {
      double s_parsed = 0.0;
      if (muon::conditions::ParseDoubleClassic(row[idx_sigma], s_parsed) &&
          std::isfinite(s_parsed)) {
        if (s_parsed <= 0.0) {
          masked = true;
          sigma = default_sigma_;
        } else if (s_parsed > 0.5) {
          sigma = s_parsed;
        }
      }
    }
    if (idx_quality != kNpos && idx_quality < row.size() && IsMaskedQuality(row[idx_quality])) {
      masked = true;
    }
    if (idx_masked != kNpos && idx_masked < row.size() && IsTrueText(row[idx_masked])) {
      masked = true;
    }

    PedestalCalibEntry entry;
    entry.mean = static_cast<float>(mean);
    entry.sigma = static_cast<float>(sigma > 0.5 ? sigma : default_sigma_);
    entry.valid = true;
    entry.masked = masked;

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
  return true;
}

bool PedestalCalibStore::LoadFromCsvString(std::string_view csv_text, std::string& error_out) {
  muon::conditions::TabularCsvDocument doc;
  if (!muon::conditions::ParseTabularCsv(csv_text, {}, doc, error_out, true)) {
    return false;
  }
  return LoadFromTabularDoc(doc, error_out);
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

bool PedestalCalibStore::LoadFromBlob(const muon::conditions::BlobRecord& blob,
                                      std::string& error_out) {
  if (blob.bytes.empty()) {
    error_out = "pedestal blob is empty";
    return false;
  }
  muon::conditions::TabularCsvDocument doc;
  if (blob.payload_format == "csv.zst.v1" || blob.payload_format == "csv.v1") {
    if (!muon::conditions::DecodeCanonicalCsvPayload(blob.bytes, blob.payload_format, {}, doc,
                                                     error_out)) {
      return false;
    }
    return LoadFromTabularDoc(doc, error_out);
  }
  return LoadFromCsvString(blob.bytes, error_out);
}

}  // namespace muon::preprocess
