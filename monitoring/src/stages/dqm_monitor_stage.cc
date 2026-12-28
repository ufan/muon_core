#include "stages/dqm_monitor_stage.hh"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/decoded_board_frame.hh"

namespace muon::monitoring {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor DqmMonitorStage::Describe() const {
  return {
      "DqmMonitorStage",
      NodeKind::kRunReducer,
      StageConcurrency::kSerial,
      "Streaming DQM analyzer computing real occupancy, hit/cluster/track counters and gauges",
      {
          {"digis", "digis.cm", CalibDigi::kTypeName, true, false},
          {"diags", "chips.diag", ChipDiag::kTypeName, false, false},
          {"hits", "hits.strip", StripHit::kTypeName, false, false},
          {"clusters", "clusters", Cluster1D::kTypeName, false, false},
          {"tracks", "tracks.world", Track::kTypeName, false, false},
          {"summary", "dqm.summary", RunExposure::kTypeName, true, true},
      },
  };
}

bool DqmMonitorStage::Configure(const StageConfig& cfg,
                                const ConditionsBundle& conds,
                                const BatchSchema& schema,
                                std::string& error_out) {
  const auto desc = Describe();
  const std::string tag = ResolveEffectivePortTag(cfg, desc, "digis");
  digis_slot_ = schema.FindSlot(tag);
  if (digis_slot_ == kInvalidSlotId) {
    error_out = "DqmMonitorStage missing input column '" + tag + "'";
    return false;
  }
  const auto* spec = schema.Spec(digis_slot_);
  input_is_raw_ = (spec != nullptr && spec->type_name == RawDigi::kTypeName);
  diags_slot_ = ResolveConfiguredSlot(cfg, desc, "diags", schema, false, error_out);
  hits_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, false, error_out);
  clusters_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, false, error_out);
  tracks_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks", schema, false, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "summary", schema, true, error_out);
  if (out_slot_ == kInvalidSlotId) {
    return false;
  }

  openmetrics_path_ = cfg.params.GetString("openmetrics_path");

  DqmAnalyzerConfig dcfg;
  dcfg.instance_id = cfg.params.GetString("instance_id", "muon-pipe-dqm");
  dcfg.mode = "offline";
  std::shared_ptr<const muon::conditions::v3::PlanarChannelMap> cmap;
  if (conds.initial_slice) {
    const auto& creg = muon::conditions::v3::ConditionTypeRegistry::Instance();
    cmap = conds.initial_slice->Get<muon::conditions::v3::PlanarChannelMap>(
        creg.SlotForType(muon::conditions::v3::PlanarChannelMap::kTypeId));
  }
  dcfg.channel_map = cmap;
  analyzer_ = std::make_unique<DqmAnalyzer>(std::move(dcfg));

  auto& reg = analyzer_->registry();
  pipe_hits_counter_ = &reg.RegisterCounter(
      muon::monitoring::Scope::kLayer, "dqm_pipeline_hits", "Total StripHits observed by DqmMonitorStage");
  pipe_clusters_counter_ = &reg.RegisterCounter(
      muon::monitoring::Scope::kLayer, "dqm_pipeline_clusters", "Total Cluster1Ds observed by DqmMonitorStage");
  pipe_tracks_counter_ = &reg.RegisterCounter(
      muon::monitoring::Scope::kEvent, "dqm_pipeline_tracks", "Total reconstructed Tracks observed by DqmMonitorStage");
  track_rmse_gauge_ = &reg.RegisterGauge(
      muon::monitoring::Scope::kEvent, "dqm_pipeline_mean_track_rmse_mm", "Mean reconstructed track RMSE in mm");
  cluster_charge_gauge_ = &reg.RegisterGauge(
      muon::monitoring::Scope::kLayer, "dqm_pipeline_mean_cluster_charge_fc", "Mean reconstructed Cluster1D charge in fC");
  max_plane_occ_gauge_ = &reg.RegisterGauge(
      muon::monitoring::Scope::kLayer, "dqm_pipeline_max_plane_occupancy", "Max per-plane hit occupancy across triggers");

  plane_hits_.clear();
  plane_strips_.clear();
  if (cmap) {
    std::map<std::pair<std::int8_t, char>, std::int32_t> max_strip;
    for (const auto& e : cmap->entries) {
      if (!e.connected || e.chamber < 0 || e.channel_idx < 0) continue;
      if (e.view != "X" && e.view != "Y") continue;
      const char ax = e.view[0];
      const std::pair<std::int8_t, char> key{static_cast<std::int8_t>(e.chamber), ax};
      auto& mx = max_strip[key];
      mx = std::max(mx, e.channel_idx + 1);
    }
    for (const auto& [k, cnt] : max_strip) {
      plane_strips_[k] = static_cast<std::uint32_t>(cnt);
    }
  }

  frames_seen_ = 0U;
  rows_seen_ = 0U;
  hits_seen_ = 0U;
  clusters_seen_ = 0U;
  tracks_seen_ = 0U;
  track_rmse_sum_ = 0.0;
  cluster_charge_sum_ = 0.0;
  return true;
}

bool DqmMonitorStage::Accumulate(const BatchFrame& frame,
                                 StageExecContext& ctx,
                                 std::string& /*error_out*/) {
  if (!analyzer_) {
    return true;
  }
  ++frames_seen_;

  // Reconstruct synthetic DecodedBoardFrames grouped per (adm, event_key) for DqmAnalyzer.
  using FrameKey = std::pair<std::uint8_t, std::uint64_t>;
  std::map<FrameKey, muon::preprocess::DecodedBoardFrame> synth_frames;

  if (frame.SlotWritten(digis_slot_)) {
    if (input_is_raw_) {
      const auto& col = frame.ConstColumn<RawDigi>(digis_slot_);
      rows_seen_ += col.size();
      for (const auto& d : col.rows()) {
        auto& dbf = synth_frames[{d.adm, d.event_key}];
        if (dbf.chips.empty()) {
          dbf.run_id = ctx.run_id;
          dbf.source_index = d.adm;
          dbf.trigger_mode = d.trigger_mode;
          dbf.frame_index = d.frame_index;
          dbf.trigger_id = d.trigger_id;
          dbf.event_key = d.event_key;
          dbf.unwrapped_device_ticks = d.unwrapped_ticks;
          dbf.crc_ok = d.crc_ok;
          dbf.clock_policy = RawClockPolicy::kReplayRecordedTime;
        }
        auto it_chip = std::find_if(dbf.chips.begin(), dbf.chips.end(),
                                    [&](const auto& c) { return c.chip_id == d.chip; });
        if (it_chip == dbf.chips.end()) {
          muon::preprocess::DecodedChipFrame cf{};
          cf.chip_id = d.chip;
          cf.acquisition_ram_id = d.ram_id;
          dbf.chips.push_back(std::move(cf));
          it_chip = std::prev(dbf.chips.end());
        }
        it_chip->hits.push_back(muon::preprocess::DecodedHit{
            static_cast<std::uint8_t>(d.ch + 1U), d.adc_raw, d.adc_signed, d.underflow_wrapped});
      }
    } else {
      const auto& col = frame.ConstColumn<CalibDigi>(digis_slot_);
      rows_seen_ += col.size();
      for (const auto& d : col.rows()) {
        auto& dbf = synth_frames[{d.adm, d.event_key}];
        if (dbf.chips.empty()) {
          dbf.run_id = ctx.run_id;
          dbf.source_index = d.adm;
          dbf.trigger_mode = 0x0BU;
          dbf.trigger_id = d.trigger_id;
          dbf.event_key = d.event_key;
          dbf.unwrapped_device_ticks = d.unwrapped_ticks;
          dbf.crc_ok = true;
          dbf.clock_policy = RawClockPolicy::kReplayRecordedTime;
        }
        auto it_chip = std::find_if(dbf.chips.begin(), dbf.chips.end(),
                                    [&](const auto& c) { return c.chip_id == d.chip; });
        if (it_chip == dbf.chips.end()) {
          muon::preprocess::DecodedChipFrame cf{};
          cf.chip_id = d.chip;
          dbf.chips.push_back(std::move(cf));
          it_chip = std::prev(dbf.chips.end());
        }
        it_chip->hits.push_back(muon::preprocess::DecodedHit{
            static_cast<std::uint8_t>(d.ch + 1U),
            static_cast<std::uint32_t>(d.adc_signed & 0x00FFFFFF), d.adc_signed, false});
      }
    }
  }

  if (diags_slot_ != kInvalidSlotId && frame.SlotWritten(diags_slot_)) {
    const auto& diags = frame.ConstColumn<ChipDiag>(diags_slot_);
    for (const auto& cd : diags.rows()) {
      auto& dbf = synth_frames[{cd.adm, cd.event_key}];
      if (dbf.run_id.empty()) {
        dbf.run_id = ctx.run_id;
        dbf.source_index = cd.adm;
        dbf.trigger_mode = cd.trigger_mode;
        dbf.frame_index = cd.frame_index;
        dbf.trigger_id = cd.trigger_id;
        dbf.event_key = cd.event_key;
        dbf.unwrapped_device_ticks = cd.unwrapped_ticks;
        dbf.crc_ok = cd.crc_ok;
        dbf.clock_policy = RawClockPolicy::kReplayRecordedTime;
      }
      auto it_chip = std::find_if(dbf.chips.begin(), dbf.chips.end(),
                                  [&](const auto& c) { return c.chip_id == cd.chip; });
      if (it_chip == dbf.chips.end()) {
        muon::preprocess::DecodedChipFrame cf{};
        cf.chip_id = cd.chip;
        dbf.chips.push_back(std::move(cf));
        it_chip = std::prev(dbf.chips.end());
      }
      it_chip->acquisition_ram_id = cd.ram_id;
      it_chip->temp_raw = cd.temp_raw;
      it_chip->vt_raw = cd.vt_raw;
      it_chip->sr_raw = cd.sr_raw;
      it_chip->cr0_raw = cd.cr0_raw;
      it_chip->cr1_raw = cd.cr1_raw;
      it_chip->has_temp = cd.has_temp;
      it_chip->has_vt = cd.has_vt;
      it_chip->has_cr0 = cd.has_cr0;
      it_chip->has_cr1 = cd.has_cr1;
      it_chip->chip_error_flags = cd.error_flags;
    }
  }

  for (auto& [key, dbf] : synth_frames) {
    (void)key;
    analyzer_->OnDecodedFrame(dbf);
  }

  if (hits_slot_ != kInvalidSlotId && frame.SlotWritten(hits_slot_)) {
    const auto& hits = frame.ConstColumn<StripHit>(hits_slot_);
    hits_seen_ += hits.size();
    if (pipe_hits_counter_ != nullptr) {
      pipe_hits_counter_->Add(hits.size());
    }
    for (const auto& h : hits.rows()) {
      ++plane_hits_[{h.layer, h.axis}];
    }
  }

  if (clusters_slot_ != kInvalidSlotId && frame.SlotWritten(clusters_slot_)) {
    const auto& clusters = frame.ConstColumn<Cluster1D>(clusters_slot_);
    clusters_seen_ += clusters.size();
    if (pipe_clusters_counter_ != nullptr) {
      pipe_clusters_counter_->Add(clusters.size());
    }
    for (const auto& c : clusters.rows()) {
      cluster_charge_sum_ += static_cast<double>(c.total_charge_fc);
    }
    if (clusters_seen_ > 0U && cluster_charge_gauge_ != nullptr) {
      cluster_charge_gauge_->Set(cluster_charge_sum_ / static_cast<double>(clusters_seen_));
    }
  }

  if (tracks_slot_ != kInvalidSlotId && frame.SlotWritten(tracks_slot_)) {
    const auto& tracks = frame.ConstColumn<Track>(tracks_slot_);
    tracks_seen_ += tracks.size();
    if (pipe_tracks_counter_ != nullptr) {
      pipe_tracks_counter_->Add(tracks.size());
    }
    for (const auto& tr : tracks.rows()) {
      track_rmse_sum_ += std::hypot(tr.rmse_x_mm, tr.rmse_y_mm);
    }
    if (tracks_seen_ > 0U && track_rmse_gauge_ != nullptr) {
      track_rmse_gauge_->Set(track_rmse_sum_ / static_cast<double>(tracks_seen_));
    }
  }
  return true;
}

bool DqmMonitorStage::FinalizeRun(FrameLease& out_lease,
                                  StageExecContext& ctx,
                                  std::string& error_out) {
  if (ctx.event_depot == nullptr) {
    error_out = "DqmMonitorStage::FinalizeRun requires event_depot";
    return false;
  }
  out_lease = ctx.event_depot->AcquireBlocking();
  if (!out_lease.valid()) {
    error_out = "DqmMonitorStage failed to acquire FrameLease";
    return false;
  }

  analyzer_->Flush();
  const auto status = analyzer_->BuildStatusSnapshot();

  double max_occ = 0.0;
  for (const auto& p : analyzer_->BuildPlaneSnapshots()) {
    max_occ = std::max(max_occ, p.occupancy);
  }
  if (max_occ == 0.0 && status.triggers > 0U) {
    for (const auto& [la, hc] : plane_hits_) {
      const auto it_s = plane_strips_.find(la);
      const double n_strips =
          (it_s != plane_strips_.end() && it_s->second > 0U) ? static_cast<double>(it_s->second)
                                                             : 256.0;
      max_occ = std::max(max_occ,
                         static_cast<double>(hc) / (static_cast<double>(status.triggers) * n_strips));
    }
  }
  if (max_plane_occ_gauge_ != nullptr) {
    max_plane_occ_gauge_->Set(max_occ);
  }

  if (!openmetrics_path_.empty()) {
    std::ofstream ofs(openmetrics_path_, std::ios::binary | std::ios::trunc);
    if (ofs.is_open()) {
      ofs << analyzer_->RenderOpenMetrics();
    }
  }

  auto& out_col = out_lease->MutableColumn<RunExposure>(out_slot_);
  out_col.clear_keep_capacity();
  RunExposure exp;
  exp.run_id = ctx.run_id;
  exp.total_frames = frames_seen_;
  exp.total_events = std::max<std::uint64_t>(status.triggers, rows_seen_);
  exp.total_tracks = tracks_seen_;
  out_col.push_back(std::move(exp));
  return true;
}

void RegisterDqmMonitorStage() {
  StageRegistry::Instance().RegisterType<DqmMonitorStage>();
}

}  // namespace muon::monitoring
