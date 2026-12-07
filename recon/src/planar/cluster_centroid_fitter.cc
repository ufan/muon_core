#include "planar/cluster_centroid_fitter.hh"

#include <algorithm>
#include <cmath>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor ClusterCentroidFitter::Describe() const {
  return {
      "ClusterCentroidFitter",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Fits calibrated charge-weighted cluster centroids & converts to local mm with pos_sigma_mm",
      {
          {"hits", "hits.strip", StripHit::kTypeName, false, false},
          {"clusters_in", "clusters.raw", Cluster1D::kTypeName, true, false},
          {"clusters", "clusters", Cluster1D::kTypeName, true, true},
      },
  };
}

bool ClusterCentroidFitter::Configure(const StageConfig& cfg,
                                      const ConditionsBundle& conds,
                                      const BatchSchema& schema,
                                      std::string& error_out) {
  const auto desc = Describe();
  hits_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, false, error_out);
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters_in", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
  geom_ = conds.geometry;
  return in_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
}

bool ClusterCentroidFitter::Process(BatchFrame& frame,
                                    StageExecContext& ctx,
                                    std::string& /*error_out*/) {
  const auto& in = frame.ConstColumn<Cluster1D>(in_slot_);
  auto& out = frame.MutableColumn<Cluster1D>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());

  const FlatTable<StripHit>* hits =
      (hits_slot_ != kInvalidSlotId && frame.SlotWritten(hits_slot_))
          ? &frame.ConstColumn<StripHit>(hits_slot_)
          : nullptr;
  const auto& rel_pool = in.relation_pool();

  for (auto c : in.rows()) {
    if (hits != nullptr && c.hit_count > 0U &&
        static_cast<std::size_t>(c.first_hit_idx) + c.hit_count <= rel_pool.size()) {
      double wsum = 0.0;
      double ws = 0.0;
      for (std::uint32_t k = 0U; k < c.hit_count; ++k) {
        const std::uint32_t ridx = rel_pool[c.first_hit_idx + k];
        if (ridx < hits->size()) {
          const auto& h = (*hits)[ridx];
          const double w = (h.charge_fc > 0.0f)
                               ? static_cast<double>(h.charge_fc)
                               : ((h.signal_adc > 0.0f) ? static_cast<double>(h.signal_adc) : 1.0);
          wsum += w;
          ws += w * static_cast<double>(h.strip);
        }
      }
      if (wsum > 0.0) {
        c.centroid_strip = static_cast<float>(ws / wsum);
      }
    }

    double pitch_mm = 1.6;
    if (geom_) {
      c.pos_local_mm = static_cast<float>(
          geom_->StripToLocalMm(c.layer, c.axis, static_cast<double>(c.centroid_strip)));
      if (const auto* pg = geom_->Plane(c.layer, c.axis)) {
        pitch_mm = std::max(0.05, pg->width_mm);
      }
    } else {
      c.pos_local_mm = c.centroid_strip;
    }

    const double n_strips = static_cast<double>(std::max<std::uint16_t>(1U, c.strip_count));
    double sigma_mm = pitch_mm / std::sqrt(12.0 * std::min(n_strips, 4.0));
    if (n_strips > 4.0) {
      sigma_mm = std::max(sigma_mm, pitch_mm * (n_strips / 6.0));
    }
    c.pos_sigma_mm = static_cast<float>(std::clamp(sigma_mm, 0.12 * pitch_mm, 4.0 * pitch_mm));

    out.push_back(c);

    if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
      ctx.metrics->ObservePhysics("cluster_strip_count", static_cast<double>(c.strip_count), 0.0,
                                  32.0, 32U);
    }
  }
  return true;
}

void RegisterClusterCentroidFitterStage() {
  StageRegistry::Instance().RegisterType<ClusterCentroidFitter>();
}

}  // namespace muon::recon
