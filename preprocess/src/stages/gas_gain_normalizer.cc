#include "stages/gas_gain_normalizer.hh"

#include <cctype>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

#include "muon/conditions/tabular_csv.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/hit_calibrator.hh"

namespace muon::preprocess {
namespace {

std::string NormalizeCol(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) {
    if (!std::isspace(c)) {
      out.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  return out;
}

double ParseTownsendFromJson(std::string_view json_text) {
  try {
    const auto j = nlohmann::json::parse(json_text);
    const double t_c = j.value("box_temperature_c", 25.0);
    const double p_gauge = j.value("box_pressure_gauge_kpa", 0.0);
    const double p_baro = j.value("ambient_baro_kpa", 101.325);
    double v_mesh = j.value("mean_mesh_voltage_v", 880.0);
    if (j.contains("mesh_voltages_v") && j["mesh_voltages_v"].is_array() &&
        !j["mesh_voltages_v"].empty()) {
      double sum = 0.0;
      std::size_t n = 0U;
      for (const auto& item : j["mesh_voltages_v"]) {
        if (item.is_number()) {
          sum += item.get<double>();
          ++n;
        }
      }
      if (n > 0U) {
        v_mesh = sum / static_cast<double>(n);
      }
    }
    const double f = ComputeTownsendGainScaleFactor(t_c, p_gauge, p_baro, v_mesh);
    return (f > 0.0) ? f : 1.0;
  } catch (...) {
    return 1.0;
  }
}

}  // namespace

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor GasGainNormalizer::Describe() const {
  return {
      "GasGainNormalizer",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Converts ADC signals to fC charge and applies channel/plane gain calibration",
      {
          {"digis_in", "digis.cm", CalibDigi::kTypeName, true, false},
          {"digis_out", "digis.gain", CalibDigi::kTypeName, true, true},
      },
  };
}

bool GasGainNormalizer::Configure(const StageConfig& cfg,
                                  const ConditionsBundle& conds,
                                  const BatchSchema& schema,
                                  std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_in", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_out", schema, true, error_out);
  if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }

  cmap_ = conds.channel_map;
  geom_ = conds.geometry;
  cond_store_ = conds.conditions_store;
  default_fc_per_adc_ = static_cast<float>(cfg.params.GetDouble(
      "default_fc_per_adc", 15.0 * muon::conditions::kAdas2048FcCoeff));
  default_gain_ = static_cast<float>(cfg.params.GetDouble("default_gain", 1.0));
  apply_townsend_ = cfg.params.GetBool("apply_townsend_correction", true);
  static_townsend_factor_ = 1.0f;
  if (apply_townsend_) {
    if (cfg.params.Has("temperature_c") || cfg.params.Has("pressure_kpa") ||
        cfg.params.Has("mesh_hv_v")) {
      const double t_c = cfg.params.GetDouble("temperature_c", 25.0);
      const double p_kpa = cfg.params.GetDouble("pressure_kpa", 101.325);
      const double v_mesh = cfg.params.GetDouble("mesh_hv_v", 880.0);
      const double f = ComputeTownsendGainScaleFactor(t_c, 0.0, p_kpa, v_mesh);
      if (f > 0.0) {
        static_townsend_factor_ = static_cast<float>(f);
      }
    } else if (cond_store_ != nullptr && cond_store_->IsOpen()) {
      std::optional<muon::conditions::IovRecord> iov;
      std::string iov_err;
      if (cond_store_->ResolveIovAt("gas_gain_env", "default", 0, iov, iov_err) &&
          iov.has_value()) {
        muon::conditions::BlobRecord blob;
        if (cond_store_->GetBlob(iov->blob_sha256, blob, iov_err) && !blob.bytes.empty()) {
          const std::string_view sv(reinterpret_cast<const char*>(blob.bytes.data()),
                                    blob.bytes.size());
          static_townsend_factor_ = static_cast<float>(ParseTownsendFromJson(sv));
        }
      }
    }
  }

  gains_.clear();
  const std::string gain_csv = cfg.params.GetString("gain_csv", conds.gain_csv_path);
  if (!gain_csv.empty()) {
    std::ifstream ifs(gain_csv);
    if (ifs.is_open()) {
      std::ostringstream oss;
      oss << ifs.rdbuf();
      muon::conditions::TabularCsvDocument doc;
      std::string perr;
      if (muon::conditions::ParseTabularCsv(oss.str(), {}, doc, perr, true) &&
          !doc.headers.empty()) {
        std::unordered_map<std::string, std::size_t> cols;
        for (std::size_t i = 0U; i < doc.headers.size(); ++i) {
          cols[NormalizeCol(doc.headers[i])] = i;
        }
        constexpr std::size_t kNpos = std::numeric_limits<std::size_t>::max();
        auto find_col = [&](std::initializer_list<const char*> names) -> std::size_t {
          for (const char* n : names) {
            const auto it = cols.find(n);
            if (it != cols.end()) return it->second;
          }
          return kNpos;
        };
        const std::size_t idx_eid = find_col({"elec_id", "elec_id32"});
        const std::size_t idx_adm = find_col({"adm", "board"});
        const std::size_t idx_chip = find_col({"chip", "group"});
        const std::size_t idx_ch = find_col({"ch", "channel"});
        std::size_t idx_gain = find_col({"gain", "gain_scale", "scale"});
        if (idx_gain == kNpos && doc.headers.size() >= 4U) {
          idx_gain = 3U;
        }

        for (const auto& row : doc.rows) {
          std::uint32_t eid = 0U;
          if (idx_eid != kNpos && idx_eid < row.size()) {
            std::int64_t v = -1;
            if (!muon::conditions::ParseInt64Classic(row[idx_eid], v) || v < 0) continue;
            eid = static_cast<std::uint32_t>(v);
          } else if (idx_adm != kNpos && idx_chip != kNpos && idx_ch != kNpos &&
                     idx_adm < row.size() && idx_chip < row.size() && idx_ch < row.size()) {
            std::int64_t adm = 0, chip = 0, ch = 0;
            if (!muon::conditions::ParseInt64Classic(row[idx_adm], adm) ||
                !muon::conditions::ParseInt64Classic(row[idx_chip], chip) ||
                !muon::conditions::ParseInt64Classic(row[idx_ch], ch) ||
                adm < 0 || adm > 255 || chip < 0 || chip > 255 || ch < 0 || ch > 1023) {
              continue;
            }
            eid = MakeElecId32(static_cast<std::uint8_t>(adm), static_cast<std::uint8_t>(chip),
                               static_cast<std::uint16_t>(ch));
          } else {
            continue;
          }
          double g = 1.0;
          if (idx_gain != kNpos && idx_gain < row.size() &&
              muon::conditions::ParseDoubleClassic(row[idx_gain], g) && g > 0.0) {
            gains_[eid] = static_cast<float>(g);
          }
        }
      }
    }
  }
  return true;
}

bool GasGainNormalizer::Process(BatchFrame& frame,
                                StageExecContext& /*ctx*/,
                                std::string& /*error_out*/) {
  const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
  auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());

  float townsend_factor = static_townsend_factor_;
  if (apply_townsend_ && cond_store_ != nullptr && cond_store_->IsOpen() &&
      frame.timestamp_ns() > 0U) {
    std::optional<muon::conditions::IovRecord> iov;
    std::string iov_err;
    if (cond_store_->ResolveIovAt("gas_gain_env", "default",
                                  static_cast<std::int64_t>(frame.timestamp_ns()), iov, iov_err) &&
        iov.has_value()) {
      muon::conditions::BlobRecord blob;
      if (cond_store_->GetBlob(iov->blob_sha256, blob, iov_err) && !blob.bytes.empty()) {
        const std::string_view sv(reinterpret_cast<const char*>(blob.bytes.data()),
                                  blob.bytes.size());
        townsend_factor = static_cast<float>(ParseTownsendFromJson(sv));
      }
    }
  }

  for (auto d : in.rows()) {
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    const auto git = gains_.find(eid);
    const float g = ((git != gains_.end()) ? git->second : default_gain_) * townsend_factor;

    float fc_scale = default_fc_per_adc_;
    if (cmap_ && geom_) {
      if (const auto* entry = cmap_->LookupByElecId(eid);
          entry != nullptr && entry->connected) {
        if (const auto* pg = geom_->Plane(entry->layer, entry->axis)) {
          fc_scale = static_cast<float>(pg->fc_per_adc());
        }
      }
    }
    d.gain_scale = g;
    d.charge_fc = d.signal_adc * g * fc_scale;
    d.flags |= kCalibFlagGainApplied;
    out.push_back(d);
  }
  return true;
}

void RegisterGasGainNormalizerStage() {
  StageRegistry::Instance().RegisterType<GasGainNormalizer>();
}

}  // namespace muon::preprocess
