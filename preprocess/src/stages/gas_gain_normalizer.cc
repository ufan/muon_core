#include "stages/gas_gain_normalizer.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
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

bool ParseTownsendEnvFactorsFromJson(
    std::string_view json_text,
    double ref_t_c,
    double ref_p_kpa,
    double ref_v_mesh,
    const std::array<double, GasGainNormalizer::kMaxGainLayers>& layer_ref_v_mesh,
    GasGainNormalizer::TownsendEnvFactors& out,
    std::string& error_out) {
  try {
    const auto j = nlohmann::json::parse(json_text);
    const double t_c = j.value("box_temperature_c", ref_t_c);
    const double p_gauge = j.value("box_pressure_gauge_kpa", 0.0);
    const double p_baro = j.value("ambient_baro_kpa", ref_p_kpa);
    double v_mean = j.value("mean_mesh_voltage_v", ref_v_mesh);

    out = GasGainNormalizer::TownsendEnvFactors{};
    out.layer_factors.fill(1.0f);

    if (j.contains("mesh_voltages_v") && j["mesh_voltages_v"].is_array() &&
        !j["mesh_voltages_v"].empty()) {
      double sum_v = 0.0;
      std::size_t n_v = 0U;
      const auto& arr = j["mesh_voltages_v"];
      for (std::size_t l = 0U; l < arr.size() && l < GasGainNormalizer::kMaxGainLayers; ++l) {
        if (arr[l].is_number()) {
          const double vl = arr[l].get<double>();
          sum_v += vl;
          ++n_v;
          const double ref_vl = (layer_ref_v_mesh[l] > 0.0) ? layer_ref_v_mesh[l] : ref_v_mesh;
          const double fl =
              ComputeTownsendGainScaleFactor(t_c, p_gauge, p_baro, vl, ref_t_c, ref_p_kpa, ref_vl);
          out.layer_factors[l] = static_cast<float>(std::max(0.05, fl));
          out.layer_count = l + 1U;
        }
      }
      if (n_v > 0U) {
        v_mean = sum_v / static_cast<double>(n_v);
      }
    }

    double f_mean =
        j.contains("gain_scale_factor") && j["gain_scale_factor"].is_number()
            ? j["gain_scale_factor"].get<double>()
            : ComputeTownsendGainScaleFactor(t_c, p_gauge, p_baro, v_mean, ref_t_c, ref_p_kpa,
                                             ref_v_mesh);
    if (!std::isfinite(f_mean) || f_mean <= 0.0) {
      f_mean = 1.0;
    }
    out.mean_factor = static_cast<float>(std::max(0.05, f_mean));
    if (out.layer_count == 0U) {
      out.layer_factors.fill(out.mean_factor);
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("GasGainNormalizer failed parsing gas_gain_env JSON: ") + ex.what();
    return false;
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
      "Converts ADC signals to fC charge and stabilizes channel/layer Townsend gas gain",
      {
          {"digis_in", "digis.cm", CalibDigi::kTypeName, true, false},
          {"digis_out", "digis.gain", CalibDigi::kTypeName, true, true},
      },
  };
}

float GasGainNormalizer::LookupChannelGain(std::uint32_t eid) const noexcept {
  const auto f = UnpackElecId32(eid);
  if (f.board < 8U && f.group < 8U && f.channel < 128U) {
    const std::size_t idx =
        (static_cast<std::size_t>(f.board) * 8U + static_cast<std::size_t>(f.group)) * 128U +
        static_cast<std::size_t>(f.channel);
    if (dense_gain_valid_[idx] != 0U) {
      return dense_gains_[idx];
    }
    return default_gain_;
  }
  const auto it = overflow_gains_.find(eid);
  return (it != overflow_gains_.end()) ? it->second : default_gain_;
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
  default_fc_per_adc_ = static_cast<float>(cfg.params.GetDouble(
      "default_fc_per_adc", 15.0 * muon::conditions::kAdas2048FcCoeff));
  default_gain_ = static_cast<float>(cfg.params.GetDouble("default_gain", 1.0));
  ref_temperature_c_ = cfg.params.GetDouble("ref_temperature_c", 25.0);
  ref_pressure_kpa_ = cfg.params.GetDouble("ref_pressure_kpa", 101.325);
  ref_mesh_hv_v_ = cfg.params.GetDouble("ref_mesh_hv_v", 880.0);
  layer_ref_mesh_hv_v_.fill(ref_mesh_hv_v_);
  if (geom_) {
    for (const auto& lg : geom_->layers()) {
      if (lg.layer >= 0 && static_cast<std::size_t>(lg.layer) < kMaxGainLayers &&
          lg.ref_mesh_hv_v > 0.0) {
        layer_ref_mesh_hv_v_[static_cast<std::size_t>(lg.layer)] = lg.ref_mesh_hv_v;
      }
    }
  }
  if (conds.layer_tuning) {
    for (const auto& te : conds.layer_tuning->layers) {
      if (te.layer >= 0 && static_cast<std::size_t>(te.layer) < kMaxGainLayers &&
          te.ref_mesh_hv_v > 0.0) {
        layer_ref_mesh_hv_v_[static_cast<std::size_t>(te.layer)] = te.ref_mesh_hv_v;
      }
    }
  }
  apply_townsend_ = cfg.params.GetBool("apply_townsend_correction", true);

  static_townsend_ = TownsendEnvFactors{};
  static_townsend_.mean_factor = 1.0f;
  static_townsend_.layer_factors.fill(1.0f);
  has_static_env_override_ = false;
  gain_iov_resolver_.Reset();

  if (apply_townsend_) {
    if (cfg.params.Has("temperature_c") || cfg.params.Has("pressure_kpa") ||
        cfg.params.Has("mesh_hv_v")) {
      const double t_c = cfg.params.GetDouble("temperature_c", ref_temperature_c_);
      const double p_kpa = cfg.params.GetDouble("pressure_kpa", ref_pressure_kpa_);
      const double v_mesh = cfg.params.GetDouble("mesh_hv_v", ref_mesh_hv_v_);
      const double f_mean = ComputeTownsendGainScaleFactor(
          t_c, 0.0, p_kpa, v_mesh, ref_temperature_c_, ref_pressure_kpa_, ref_mesh_hv_v_);
      static_townsend_.mean_factor =
          static_cast<float>((f_mean > 0.0) ? std::max(0.05, f_mean) : 1.0);
      for (std::size_t l = 0U; l < static_townsend_.layer_factors.size(); ++l) {
        const double l_ref_v =
            (l < layer_ref_mesh_hv_v_.size() && layer_ref_mesh_hv_v_[l] > 0.0)
                ? layer_ref_mesh_hv_v_[l]
                : ref_mesh_hv_v_;
        const double v_l = cfg.params.Has("mesh_hv_v") ? v_mesh : l_ref_v;
        const double f_l = ComputeTownsendGainScaleFactor(
            t_c, 0.0, p_kpa, v_l, ref_temperature_c_, ref_pressure_kpa_, l_ref_v);
        static_townsend_.layer_factors[l] =
            static_cast<float>((f_l > 0.0) ? std::max(0.05, f_l) : 1.0);
      }
      static_townsend_.layer_count =
          geom_ ? std::min(geom_->layer_count(), static_townsend_.layer_factors.size())
                : static_townsend_.layer_factors.size();
      has_static_env_override_ = true;
    } else if (conds.conditions_store != nullptr && conds.conditions_store->IsOpen()) {
      const double rt = ref_temperature_c_;
      const double rp = ref_pressure_kpa_;
      const double rv = ref_mesh_hv_v_;
      const auto layer_rv = layer_ref_mesh_hv_v_;
      const std::string gain_tag = cfg.params.GetString("gas_gain_tag", "default");
      gain_iov_resolver_.Configure(
          conds.conditions_store, "gas_gain_env", gain_tag,
          [rt, rp, rv, layer_rv](const muon::conditions::BlobRecord& blob,
                                 const muon::conditions::IovRecord& /*iov*/,
                                 TownsendEnvFactors& parsed_out,
                                 std::string& perr) -> bool {
            return ParseTownsendEnvFactorsFromJson(blob.bytes, rt, rp, rv, layer_rv, parsed_out,
                                                   perr);
          });
    }
  }

  dense_gains_.fill(default_gain_);
  dense_gain_valid_.fill(0U);
  overflow_gains_.clear();

  const std::string gain_csv = cfg.params.GetString("gain_csv", conds.gain_csv_path);
  if (!gain_csv.empty()) {
    std::ifstream ifs(gain_csv);
    if (!ifs.is_open()) {
      error_out = "GasGainNormalizer failed to open gain_csv: " + gain_csv;
      return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    muon::conditions::TabularCsvDocument doc;
    if (!muon::conditions::ParseTabularCsv(oss.str(), {}, doc, error_out, true) ||
        doc.headers.empty()) {
      error_out = "GasGainNormalizer invalid gain_csv '" + gain_csv + "': " + error_out;
      return false;
    }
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
    if (idx_gain == kNpos) {
      error_out = "GasGainNormalizer gain_csv missing gain/gain_scale column: " + gain_csv;
      return false;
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
      if (idx_gain < row.size() && muon::conditions::ParseDoubleClassic(row[idx_gain], g) &&
          std::isfinite(g) && g > 0.0) {
        const auto f = UnpackElecId32(eid);
        if (f.board < 8U && f.group < 8U && f.channel < 128U) {
          const std::size_t idx =
              (static_cast<std::size_t>(f.board) * 8U + static_cast<std::size_t>(f.group)) * 128U +
              static_cast<std::size_t>(f.channel);
          dense_gains_[idx] = static_cast<float>(g);
          dense_gain_valid_[idx] = 1U;
        } else {
          overflow_gains_[eid] = static_cast<float>(g);
        }
      }
    }
  }
  return true;
}

bool GasGainNormalizer::Process(BatchFrame& frame,
                                StageExecContext& /*ctx*/,
                                std::string& error_out) {
  const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
  auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());

  const TownsendEnvFactors* active_env = &static_townsend_;
  std::shared_ptr<const TownsendEnvFactors> iov_env;
  if (apply_townsend_ && !has_static_env_override_ && gain_iov_resolver_.enabled()) {
    if (!gain_iov_resolver_.Resolve(static_cast<std::int64_t>(frame.timestamp_ns()), iov_env,
                                    error_out)) {
      return false;
    }
    if (iov_env) {
      active_env = iov_env.get();
    }
  }

  for (auto d : in.rows()) {
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    const float g_ch = LookupChannelGain(eid);

    float fc_scale = default_fc_per_adc_;
    std::int8_t layer = -1;
    if (cmap_) {
      if (const auto* entry = cmap_->LookupByElecId(eid);
          entry != nullptr && entry->connected) {
        layer = entry->layer;
        if (geom_) {
          if (const auto* pg = geom_->Plane(entry->layer, entry->axis)) {
            fc_scale = static_cast<float>(pg->fc_per_adc());
          }
        }
      }
    }
    const float townsend_f =
        apply_townsend_ ? std::max(0.05f, active_env->ForLayer(layer)) : 1.0f;
    // Stabilize gas gain by DIVIDING by G_l(t) / G_{l,ref} (fixing HIGH-01).
    const float g_eff = g_ch / townsend_f;
    d.gain_scale = g_eff;
    d.charge_fc = d.signal_adc * g_eff * fc_scale;
    d.flags |= kCalibFlagGainApplied;
    out.push_back(d);
  }
  return true;
}

void RegisterGasGainNormalizerStage() {
  StageRegistry::Instance().RegisterType<GasGainNormalizer>();
}

}  // namespace muon::preprocess
