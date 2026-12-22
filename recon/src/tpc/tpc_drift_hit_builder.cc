#include "tpc/tpc_drift_hit_builder.hh"

#include <algorithm>
#include <cmath>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/edm/tpc_edm.hh"
#include "muon/pipeline/stage_registry.hh"
#include "v3_recon_helpers.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor TpcDriftHitBuilder::Describe() const {
  return {
      "TpcDriftHitBuilder",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Reconstructs 3D TPC drift hits (TpcHit3D) from WaveformDigi pad signals",
      {
          {"waveforms", "digis.waveform", WaveformDigi::kTypeName, true, false},
          {"tpc_hits", "hits.tpc", TpcHit3D::kTypeName, true, true},
      },
  };
}

bool TpcDriftHitBuilder::Configure(const StageConfig& cfg,
                                   const ConditionsBundle& /*conds*/,
                                   const BatchSchema& schema,
                                   std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "waveforms", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "tpc_hits", schema, true, error_out);
  cmap_slot_ = muon::conditions::v3::ConditionTypeRegistry::Instance().SlotForType(
      muon::conditions::v3::PlanarChannelMap::kTypeId);
  layer_ = static_cast<std::int8_t>(cfg.params.GetInt("layer", 3));
  v_drift_mm_per_ns_ = cfg.params.GetDouble("v_drift_mm_per_ns", 0.05);
  t0_ns_ = cfg.params.GetDouble("t0_ns", 0.0);
  z_offset_mm_ = cfg.params.GetDouble("z_offset_mm", 0.0);
  pad_pitch_x_mm_ = cfg.params.GetDouble("pad_pitch_x_mm", 2.0);
  pad_pitch_y_mm_ = cfg.params.GetDouble("pad_pitch_y_mm", 2.0);
  n_pad_cols_ = static_cast<std::uint16_t>(
      std::max<std::int64_t>(1, cfg.params.GetInt("n_pad_cols", 16)));
  n_pad_rows_ = static_cast<std::uint16_t>(
      std::max<std::int64_t>(1, cfg.params.GetInt("n_pad_rows", 16)));
  fc_per_adc_ = cfg.params.GetDouble("fc_per_adc", 0.05);
  sigma_xy_mm_ = cfg.params.GetDouble("sigma_xy_mm", pad_pitch_x_mm_ / std::sqrt(12.0));
  sigma_z_mm_ = cfg.params.GetDouble("sigma_z_mm", 1.2);
  max_drift_time_ns_ = std::max(1.0, cfg.params.GetDouble("max_drift_time_ns", 20000.0));
  return in_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
}

bool TpcDriftHitBuilder::Process(BatchFrame& frame,
                                 StageExecContext& ctx,
                                 std::string& /*error_out*/) {
  const auto* slice = detail::ResolveSlicePtr(frame, ctx);
  const auto cmap = slice ? slice->Get<muon::conditions::v3::PlanarChannelMap>(cmap_slot_)
                          : nullptr;

  const auto& in = frame.ConstColumn<WaveformDigi>(in_slot_);
  auto& out = frame.MutableColumn<TpcHit3D>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());

  const double cx = (static_cast<double>(n_pad_cols_) - 1.0) * 0.5;
  const double cy = (static_cast<double>(n_pad_rows_) - 1.0) * 0.5;

  for (const auto& wf : in.rows()) {
    const auto ef = UnpackElecId32(wf.elec_id);
    std::uint16_t pad_col = static_cast<std::uint16_t>(ef.channel % n_pad_cols_);
    std::uint16_t pad_row = static_cast<std::uint16_t>(
        (ef.group * n_pad_cols_ + ef.channel / n_pad_cols_) % n_pad_rows_);
    if (cmap) {
      if (const auto* entry = cmap->Lookup(ef.board, ef.group, static_cast<std::uint8_t>(ef.channel));
          entry != nullptr && entry->connected && entry->channel_idx >= 0) {
        pad_col = static_cast<std::uint16_t>(entry->channel_idx % n_pad_cols_);
        pad_row = static_cast<std::uint16_t>((entry->channel_idx / n_pad_cols_) % n_pad_rows_);
      }
    }

    const double drift_t = static_cast<double>(wf.t0_ns) - t0_ns_;
    // Minimal physical drift-window & positive-charge bounds check (User #9).
    if (!std::isfinite(drift_t) || drift_t < 0.0 || drift_t > max_drift_time_ns_ ||
        wf.integral_adc <= 0) {
      continue;
    }
    TpcHit3D hit;
    hit.event_key = wf.event_key;
    hit.timestamp_ns = wf.timestamp_ns;
    hit.sector = ef.board;
    hit.pad_row = pad_row;
    hit.pad_col = pad_col;
    hit.det_id = MakeDetId32(
        layer_, 'P', static_cast<std::int32_t>(pad_row) * n_pad_cols_ + pad_col,
        SubdetKind::kTpcPad);
    hit.x_mm = (static_cast<double>(pad_col) - cx) * pad_pitch_x_mm_;
    hit.y_mm = (static_cast<double>(pad_row) - cy) * pad_pitch_y_mm_;
    hit.drift_time_ns = static_cast<float>(drift_t);
    hit.z_mm = z_offset_mm_ + drift_t * v_drift_mm_per_ns_;
    hit.charge_fc = static_cast<float>(static_cast<double>(wf.integral_adc) * fc_per_adc_);
    hit.sigma_xy_mm = static_cast<float>(sigma_xy_mm_);
    hit.sigma_z_mm = static_cast<float>(sigma_z_mm_);
    out.push_back(hit);
  }
  return true;
}

void RegisterTpcDriftHitBuilderStage() {
  StageRegistry::Instance().RegisterType<TpcDriftHitBuilder>();
}

}  // namespace muon::recon
