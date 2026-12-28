#pragma once

#include "muon/calibration/chamber_response_tuner.hh"

namespace muon::calibration {

// Compatibility alias for ChamberResponseTuner (replaces v1/v2 LayerParameterTuner).
using LayerTuningOptions = ChamberResponseTuningOptions;
using LayerTuningReport = ChamberResponseTuningReport;

[[nodiscard]] inline LayerTuningReport RunOfflineLayerParameterTuning(
    const LayerTuningOptions& opts) {
  return RunChamberResponseTuning(opts);
}

}  // namespace muon::calibration
