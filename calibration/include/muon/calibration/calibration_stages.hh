#pragma once

namespace muon::calibration {

// Explicitly registers calibration pipeline stages (`PedestalCalibrator`) into
// muon::pipeline::StageRegistry.
void RegisterCalibrationStages();

}  // namespace muon::calibration
