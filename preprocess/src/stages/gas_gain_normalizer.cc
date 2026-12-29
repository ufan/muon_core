#include "stages/gas_gain_normalizer.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"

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

bool ParseInt64Simple(std::string_view sv, std::int64_t& out) noexcept {
  std::string s(sv);
  char* endp = nullptr;
  const long long v = std::strtoll(s.c_str(), &endp, 10);
  if (endp == s.c_str()) return false;
  while (*endp != '\0' && std::isspace(static_cast<unsigned char>(*endp))) ++endp;
  if (*endp != '\0') return false;
  out = static_cast<std::int64_t>(v);
  return true;
}

bool ParseDoubleSimple(std::string_view sv, double& out) noexcept {
  std::string s(sv);
  char* endp = nullptr;
  const double v = std::strtod(s.c_str(), &endp);
  if (endp == s.c_str()) return false;
  while (*endp != '\0' && std::isspace(static_cast<unsigned char>(*endp))) ++endp;
  if (*endp != '\0') return false;
  out = v;
  return true;
}

double ComputeTownsendGainScale(double box_t_c,
                                double abs_pressure_kpa,
                                double mesh_v,
                                double ref_t_c,
                                double ref_p_kpa,
                                double ref_v) noexcept {
  const double t_k = std::max(1.0, box_t_c + 273.15);
  const double t_ref_k = std::max(1.0, ref_t_c + 273.15);
  const double p_kpa = std::max(1e-3, abs_pressure_kpa);
  const double p_ref_kpa = std::max(1e-3, ref_p_kpa);
  const double rho_ratio = (p_kpa / p_ref_kpa) * (t_ref_k / t_k);
  constexpr double kDefaultAlphaV = 0.022;
  constexpr double kDefaultAlphaRho = 6.5;
  const double ln_gain = kDefaultAlphaV * (mesh_v - ref_v) - kDefaultAlphaRho * (rho_ratio - 1.0);
  const double f = std::exp(std::clamp(ln_gain, -6.0, 6.0));
  return std::isfinite(f) ? f : 1.0;
}

}  // namespace

using namespace muon::edm;
using namespace muon::pipeline;
using namespace muon::conditions::v3;

StageDescriptor GasGainNormalizer::Describe() const {
  muon::component::ParamSchemaSpec schema{};
  schema.json_schema = R"({
    "type": "object",
    "properties": {
      "auto_scale_reg0_gain": { "type": "boolean", "default": true },
      "apply_townsend_correction": { "type": "boolean", "default": true },
      "default_fc_per_adc": { "type": "number" },
      "default_gain": { "type": "number", "default": 1.0 },
      "ref_temperature_c": { "type": "number", "default": 25.0 },
      "ref_pressure_kpa": { "type": "number", "default": 101.325 },
      "ref_mesh_hv_v": { "type": "number", "default": 880.0 },
      "temperature_c": { "type": "number" },
      "pressure_kpa": { "type": "number" },
      "mesh_hv_v": { "type": "number" },
      "gain_csv": { "type": "string" }
    },
    "additionalProperties": true
  })";
  schema.defaults_json = R"({"auto_scale_reg0_gain":true,"apply_townsend_correction":true})";
  schema.default_toml = "auto_scale_reg0_gain = true\napply_townsend_correction = true\n";

  return {
      "GasGainNormalizer",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Converts ADC signals to fC charge and stabilizes channel/layer Townsend gas gain",
      {
          {"digis_in", "digis.cm", CalibDigi::kTypeName, true, false},
          {"diags", "chips.diag", ChipDiag::kTypeName, false, false},
          {"digis_out", "digis.gain", CalibDigi::kTypeName, true, true},
      },
      std::move(schema),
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
                                  const ConditionsBundle& /*conds*/,
                                  const BatchSchema& schema,
                                  std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_in", schema, true, error_out);
  diags_slot_ = ResolveConfiguredSlot(cfg, desc, "diags", schema, false, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_out", schema, true, error_out);
  if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }

  auto& reg = ConditionTypeRegistry::Instance();
  cmap_slot_ = reg.SlotForType(PlanarChannelMap::kTypeId);
  resp_slot_ = reg.SlotForType(PlanarChamberResponse::kTypeId);

  default_fc_per_adc_ =
      static_cast<float>(cfg.params.GetDouble("default_fc_per_adc", detail::kDefaultFcPerAdc));
  default_gain_ = static_cast<float>(cfg.params.GetDouble("default_gain", 1.0));
  ref_temperature_c_ = cfg.params.GetDouble("ref_temperature_c", 25.0);
  ref_pressure_kpa_ = cfg.params.GetDouble("ref_pressure_kpa", 101.325);
  ref_mesh_hv_v_ = cfg.params.GetDouble("ref_mesh_hv_v", 880.0);
  apply_townsend_ = cfg.params.GetBool("apply_townsend_correction", true);
  auto_scale_reg0_gain_ = cfg.params.GetBool("auto_scale_reg0_gain", true);

  has_static_env_override_ = cfg.params.Has("temperature_c") || cfg.params.Has("pressure_kpa") ||
                             cfg.params.Has("mesh_hv_v");
  override_temp_c_ = cfg.params.GetDouble("temperature_c", ref_temperature_c_);
  override_pressure_kpa_ = cfg.params.GetDouble("pressure_kpa", ref_pressure_kpa_);
  has_override_mesh_hv_ = cfg.params.Has("mesh_hv_v");
  override_mesh_hv_v_ = cfg.params.GetDouble("mesh_hv_v", ref_mesh_hv_v_);

  dense_gains_.fill(default_gain_);
  dense_gain_valid_.fill(0U);
  overflow_gains_.clear();

  const std::string gain_csv = cfg.params.GetString("gain_csv");
  if (!gain_csv.empty()) {
    std::ifstream ifs(gain_csv);
    if (!ifs.is_open()) {
      error_out = "GasGainNormalizer failed to open gain_csv: " + gain_csv;
      return false;
    }
    std::string line;
    std::vector<std::string> headers;
    std::vector<std::vector<std::string>> rows;
    while (std::getline(ifs, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      std::size_t first = 0U;
      while (first < line.size() && std::isspace(static_cast<unsigned char>(line[first]))) ++first;
      if (first == line.size() || line[first] == '#') continue;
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
      if (headers.empty()) {
        headers = std::move(cols);
      } else {
        rows.push_back(std::move(cols));
      }
    }
    if (headers.empty()) {
      error_out = "GasGainNormalizer invalid gain_csv '" + gain_csv + "'";
      return false;
    }
    std::unordered_map<std::string, std::size_t> cols;
    for (std::size_t i = 0U; i < headers.size(); ++i) {
      cols[NormalizeCol(headers[i])] = i;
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
    if (idx_gain == kNpos && headers.size() >= 4U) idx_gain = 3U;
    if (idx_gain == kNpos) {
      error_out = "GasGainNormalizer gain_csv missing gain/gain_scale column: " + gain_csv;
      return false;
    }

    for (const auto& row : rows) {
      std::uint32_t eid = 0U;
      if (idx_eid != kNpos && idx_eid < row.size()) {
        std::int64_t v = -1;
        if (!ParseInt64Simple(row[idx_eid], v) || v < 0) continue;
        eid = static_cast<std::uint32_t>(v);
      } else if (idx_adm != kNpos && idx_chip != kNpos && idx_ch != kNpos &&
                 idx_adm < row.size() && idx_chip < row.size() && idx_ch < row.size()) {
        std::int64_t adm = 0, chip = 0, ch = 0;
        if (!ParseInt64Simple(row[idx_adm], adm) || !ParseInt64Simple(row[idx_chip], chip) ||
            !ParseInt64Simple(row[idx_ch], ch) || adm < 0 || adm > 255 || chip < 0 ||
            chip > 255 || ch < 0 || ch > 1023) {
          continue;
        }
        eid = MakeElecId32(static_cast<std::uint8_t>(adm), static_cast<std::uint8_t>(chip),
                           static_cast<std::uint16_t>(ch));
      } else {
        continue;
      }
      double g = 1.0;
      if (idx_gain < row.size() && ParseDoubleSimple(row[idx_gain], g) && std::isfinite(g) &&
          g > 0.0) {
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
                                StageExecContext& ctx,
                                std::string& /*error_out*/) {
  const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
  auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());

  const auto* slice = detail::ResolveSlicePtr(frame, ctx);
  std::shared_ptr<const detail::DenseChannelMapCache> cmap;
  const PlanarChamberResponse* resp = nullptr;
  const PlanarGasGainTable* gain_tbl = nullptr;
  if (slice != nullptr) {
    cmap = cmap_cache_.Get(slice->Get<PlanarChannelMap>(cmap_slot_));
    resp = slice->Get<PlanarChamberResponse>(resp_slot_).get();
    if (apply_townsend_ && !has_static_env_override_) {
      gain_tbl = slice->GetDerived<PlanarGasGainTable>().get();
    }
  }

  std::uint8_t batch_f[kMaxDiagAdms][kMaxDiagChips]{};
  std::uint8_t observed_hw_f = 0U;
  if (diags_slot_ != kInvalidSlotId && frame.SlotWritten(diags_slot_)) {
    const auto& diags = frame.ConstColumn<ChipDiag>(diags_slot_);
    for (const auto& cd : diags.rows()) {
      const std::uint8_t hw_f = ExtractValidAdas1128Reg0GainCode(cd);
      if (hw_f != 0U) {
        observed_hw_f = hw_f;
        if (cd.adm < kMaxDiagAdms && cd.chip < kMaxDiagChips) {
          batch_f[cd.adm][cd.chip] = hw_f;
        }
      }
    }
  }

  std::uint64_t mismatch_digis = 0U;
  for (auto d : in.rows()) {
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    const auto f_eid = UnpackElecId32(eid);
    const float g_ch = LookupChannelGain(eid);

    float nominal_fc_per_lsb = default_fc_per_adc_;
    std::int32_t chamber_id = -1;
    if (cmap) {
      if (const auto* entry = cmap->LookupByElecId(eid);
          entry != nullptr && entry->connected) {
        chamber_id = entry->chamber_id;
        nominal_fc_per_lsb = entry->fc_per_adc;
      } else {
        nominal_fc_per_lsb =
            cmap->NominalFcPerAdcForAdm(static_cast<std::uint8_t>(f_eid.board), default_fc_per_adc_);
      }
    }

    float fc_scale = nominal_fc_per_lsb;
    const std::uint8_t hw_f =
        (f_eid.board < kMaxDiagAdms && f_eid.group < kMaxDiagChips)
            ? batch_f[f_eid.board][f_eid.group]
            : 0U;
    if (hw_f != 0U) {
      observed_hw_f = hw_f;
      if (auto_scale_reg0_gain_) {
        const float hw_fc_per_lsb = static_cast<float>(
            static_cast<double>(hw_f) * detail::kDefaultAdas2048FcCoeff);
        if (std::fabs(hw_fc_per_lsb - nominal_fc_per_lsb) >
            1e-3f * std::max(1e-6f, nominal_fc_per_lsb)) {
          ++mismatch_digis;
        }
        fc_scale = hw_fc_per_lsb;
      }
    }

    float townsend_f = 1.0f;
    if (apply_townsend_) {
      if (has_static_env_override_) {
        double r_t = ref_temperature_c_;
        double r_p = ref_pressure_kpa_;
        double r_v = ref_mesh_hv_v_;
        if (resp != nullptr) {
          r_t = resp->gas_gain_model.ref_temp_c;
          r_p = resp->gas_gain_model.ref_abs_pressure_kpa;
          if (const auto* ch = resp->FindChamber(chamber_id);
              ch != nullptr && ch->ref_mesh_hv_v > 0.0) {
            r_v = ch->ref_mesh_hv_v;
          }
        }
        const double v_mesh = has_override_mesh_hv_ ? override_mesh_hv_v_ : r_v;
        const double f = ComputeTownsendGainScale(override_temp_c_, override_pressure_kpa_, v_mesh,
                                                  r_t, r_p, r_v);
        townsend_f = static_cast<float>(std::max(0.05, (f > 0.0) ? f : 1.0));
      } else if (gain_tbl != nullptr) {
        const double f = gain_tbl->GainScaleForChamber(chamber_id);
        townsend_f = static_cast<float>(std::max(0.05, (f > 0.0) ? f : 1.0));
      }
    }

    const float g_eff = g_ch / townsend_f;
    d.gain_scale = g_eff;
    d.charge_fc = d.signal_adc * g_eff * fc_scale;
    d.flags |= kCalibFlagGainApplied;
    out.push_back(d);
  }

  frame.MarkSlotWritten(out_slot_);
  if (ctx.metrics != nullptr && observed_hw_f != 0U) {
    ctx.metrics->SetCustomGauge("observed_adc_gain_code_f", static_cast<double>(observed_hw_f));
    ctx.metrics->AddCustomGauge("reg0_gain_mismatch_digis", static_cast<double>(mismatch_digis));
  }
  return true;
}

void RegisterGasGainNormalizerStage() {
  StageRegistry::Instance().RegisterType<GasGainNormalizer>();
}

}  // namespace muon::preprocess
