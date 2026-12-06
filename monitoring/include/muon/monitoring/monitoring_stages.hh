#pragma once

namespace muon::monitoring {

// Explicitly registers monitoring pipeline stages (`DqmMonitorStage`) into
// muon::pipeline::StageRegistry.
void RegisterMonitoringStages();

}  // namespace muon::monitoring
