#include "stages/multi_source_synchronizer.hh"

#include <algorithm>
#include <cmath>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/recon/track_fit_math.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor MultiSourceSynchronizer::Describe() const {
  return {
      "MultiSourceSynchronizer",
      NodeKind::kStreamJoin,
      StageConcurrency::kParallel,
      "Key-matching or timestamp_ns window stream join combining tracks & auxiliary sensors",
      {
          {"tracks", "tracks.world", Track::kTypeName, true, false},
          {"aux", "aux.samples", AuxSensorSample::kTypeName, true, false},
          {"fused", "events.fused", FusedEvent::kTypeName, true, true},
      },
  };
}

bool MultiSourceSynchronizer::Configure(const StageConfig& cfg,
                                        const ConditionsBundle& /*conds*/,
                                        const BatchSchema& schema,
                                        std::string& error_out) {
  const auto desc = Describe();
  tracks_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks", schema, true, error_out);
  aux_slot_ = ResolveConfiguredSlot(cfg, desc, "aux", schema, true, error_out);
  fused_slot_ = ResolveConfiguredSlot(cfg, desc, "fused", schema, true, error_out);
  join_on_ = cfg.params.GetString("join_on", "batch_id");
  join_mode_ = cfg.params.GetString("join_mode");
  if (join_mode_.empty() && join_on_ == "timestamp_ns") {
    join_mode_ = "timestamp_ns";
  } else if (join_mode_.empty()) {
    join_mode_ = "event_key";
  }
  if (join_mode_ != "event_key" && join_mode_ != "timestamp_ns") {
    error_out = "MultiSourceSynchronizer invalid join_mode '" + join_mode_ +
                "' (expected event_key|timestamp_ns)";
    return false;
  }
  window_ns_ = std::max<std::int64_t>(1, cfg.params.GetInt("window_ns", 1000000));
  return tracks_slot_ != kInvalidSlotId && aux_slot_ != kInvalidSlotId &&
         fused_slot_ != kInvalidSlotId;
}

std::int64_t MultiSourceSynchronizer::JoinTimestampWindowNs() const noexcept {
  return (join_mode_ == "timestamp_ns") ? window_ns_ : 0;
}

std::uint64_t MultiSourceSynchronizer::ExtractJoinTimestampNs(
    const FrameLease& lease,
    std::size_t input_idx) const {
  if (!lease.valid()) {
    return 0U;
  }
  if (lease->timestamp_ns() > 0U) {
    return lease->timestamp_ns();
  }
  if (input_idx == 0U && lease->SlotWritten(tracks_slot_)) {
    const auto& tr = lease->ConstColumn<Track>(tracks_slot_);
    if (!tr.empty() && tr[0].t0_ns > 0U) {
      return tr[0].t0_ns;
    }
  } else if (input_idx == 1U && lease->SlotWritten(aux_slot_)) {
    const auto& ax = lease->ConstColumn<AuxSensorSample>(aux_slot_);
    if (!ax.empty() && ax[0].timestamp_ns > 0U) {
      return ax[0].timestamp_ns;
    }
  }
  return 0U;
}

std::uint64_t MultiSourceSynchronizer::ExtractJoinKey(const FrameLease& lease,
                                                      std::size_t /*input_idx*/) const {
  if (!lease.valid()) {
    return 0U;
  }
  if (join_mode_ == "timestamp_ns") {
    return lease->timestamp_ns();
  }
  if (join_on_ == "event_key") {
    return lease.event_key();
  }
  return lease.batch_id();
}

bool MultiSourceSynchronizer::ProcessJoin(const std::vector<FrameLease>& inputs,
                                          FrameLease& out_lease,
                                          StageExecContext& ctx,
                                          std::string& error_out) {
  if (inputs.size() < 2U || !inputs[0].valid() || !inputs[1].valid()) {
    error_out = "MultiSourceSynchronizer requires 2 valid input frames";
    return false;
  }
  muon::edm::FrameDepot* out_depot =
      (ctx.join_depot != nullptr) ? ctx.join_depot : ctx.event_depot;
  if (out_depot == nullptr) {
    error_out = "MultiSourceSynchronizer requires StageExecContext::event_depot or join_depot";
    return false;
  }

  const auto& tracks = inputs[0]->ConstColumn<Track>(tracks_slot_);
  const auto& aux = inputs[1]->ConstColumn<AuxSensorSample>(aux_slot_);

  out_lease = out_depot->AcquireOrGrow();
  if (!out_lease.valid()) {
    error_out = "MultiSourceSynchronizer failed to acquire EventDepot FrameLease";
    return false;
  }
  out_lease->set_batch_id(inputs[0]->batch_id());
  out_lease->set_seq_no(inputs[0]->seq_no());
  out_lease->set_event_key(inputs[0]->event_key());
  out_lease->set_timestamp_ns(inputs[0]->timestamp_ns());
  out_lease->set_run_id(ctx.run_id);

  auto& fused = out_lease->MutableColumn<FusedEvent>(fused_slot_);
  fused.clear_keep_capacity();
  fused.reserve(tracks.size());

  AuxSensorSample fallback_aux{};
  const bool has_aux = !aux.empty();
  if (has_aux) {
    fallback_aux = aux[0];
  }

  for (std::size_t i = 0; i < tracks.size(); ++i) {
    const auto& tr = tracks[i];
    AuxSensorSample chosen_aux = fallback_aux;
    if (has_aux) {
      if (join_mode_ == "timestamp_ns" && tr.t0_ns > 0U) {
        std::size_t best_a = 0U;
        std::uint64_t best_dt = std::numeric_limits<std::uint64_t>::max();
        for (std::size_t k = 0U; k < aux.size(); ++k) {
          const std::uint64_t dt = (aux[k].timestamp_ns >= tr.t0_ns)
                                       ? (aux[k].timestamp_ns - tr.t0_ns)
                                       : (tr.t0_ns - aux[k].timestamp_ns);
          if (dt < best_dt) {
            best_dt = dt;
            best_a = k;
          }
        }
        chosen_aux = aux[best_a];
      } else {
        chosen_aux = aux[std::min(i, aux.size() - 1U)];
      }
    }

    Track world_tr = tr;
    const std::array<double, 3> aux_rot_deg{chosen_aux.roll_deg, chosen_aux.pitch_deg,
                                            chosen_aux.yaw_deg};
    const std::array<double, 3> aux_origin_mm{chosen_aux.pos_x_mm, chosen_aux.pos_y_mm,
                                              chosen_aux.pos_z_mm};
    const bool has_aux_rot =
        (aux_rot_deg[0] != 0.0 || aux_rot_deg[1] != 0.0 || aux_rot_deg[2] != 0.0);
    if (has_aux_rot) {
      TransformTrackToWorldFrame(aux_rot_deg, aux_origin_mm, world_tr, kTrackFrameWorld);
    } else {
      world_tr.x0_mm += chosen_aux.pos_x_mm;
      world_tr.y0_mm += chosen_aux.pos_y_mm;
      world_tr.ref_z_mm += chosen_aux.pos_z_mm;
    }

    double dx = static_cast<double>(world_tr.dir_x);
    double dy = static_cast<double>(world_tr.dir_y);
    double dz = static_cast<double>(world_tr.dir_z);
    const double dnorm = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (dnorm <= 1e-6) {
      const double sn = std::sqrt(world_tr.kx * world_tr.kx + world_tr.ky * world_tr.ky + 1.0);
      dx = world_tr.kx / sn;
      dy = world_tr.ky / sn;
      dz = 1.0 / sn;
    } else {
      dx /= dnorm;
      dy /= dnorm;
      dz /= dnorm;
    }

    FusedEvent fe;
    fe.event_key = tr.event_key;
    fe.trigger_id = tr.trigger_id;
    fe.t0_ns = tr.t0_ns;
    fe.world_x0_mm = world_tr.x0_mm;
    fe.world_y0_mm = world_tr.y0_mm;
    fe.world_z0_mm = world_tr.ref_z_mm;
    fe.dir_x = dx;
    fe.dir_y = dy;
    fe.dir_z = dz;
    fe.rmse_mm = std::hypot(tr.rmse_x_mm, tr.rmse_y_mm);
    fe.sensor_temp_c = chosen_aux.temp_c;
    fe.sensor_pressure_kpa = chosen_aux.pressure_kpa;
    fe.n_layers = static_cast<std::uint8_t>(tr.n_spacepoints);
    fused.push_back(fe);
  }
  return true;
}

void RegisterMultiSourceSynchronizerStage() {
  StageRegistry::Instance().RegisterType<MultiSourceSynchronizer>();
}

}  // namespace muon::recon
