#include "muon/recon/recon_stages.hh"

#include <mutex>

#include "planar/cluster_centroid_fitter.hh"
#include "planar/planar_space_point_builder.hh"
#include "planar/strip_cluster_finder.hh"
#include "stages/linear_track_fitter.hh"
#include "stages/multi_source_synchronizer.hh"
#include "stages/ransac_weighted_track_fitter.hh"
#include "stages/site_frame_transformer.hh"
#include "stages/space_point_merger.hh"
#include "stages/trigger_event_builder.hh"
#include "tpc/tpc_drift_hit_builder.hh"

namespace muon::recon {
namespace {

struct AutoReconRegistrar {
  AutoReconRegistrar() { RegisterReconStages(); }
} g_auto_recon_registrar;

}  // namespace

void RegisterReconStages() {
  static std::once_flag once;
  std::call_once(once, []() {
    RegisterStripClusterFinderStage();
    RegisterClusterCentroidFitterStage();
    RegisterTriggerEventBuilderStage();
    RegisterPlanarSpacePointBuilderStage();
    RegisterTpcDriftHitBuilderStage();
    RegisterSpacePointMergerStage();
    RegisterLinearTrackFitterStage();
    RegisterRansacWeightedTrackFitterStage();
    RegisterSiteFrameTransformerStage();
    RegisterMultiSourceSynchronizerStage();
  });
}

}  // namespace muon::recon
