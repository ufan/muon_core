#pragma once

namespace muon::recon {

// Explicitly registers all modular reconstruction & fusion stages into
// muon::pipeline::StageRegistry: StripClusterFinder, ClusterCentroidFitter,
// TriggerEventBuilder, LayerSpacePointBuilder, LinearTrackFitter,
// SiteFrameTransformer, MultiSourceSynchronizer.
void RegisterReconStages();

}  // namespace muon::recon
