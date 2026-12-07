#include "muon/calibration/calibration_stages.hh"

#include <mutex>

#include "stages/pedestal_calibrator.hh"

namespace muon::calibration {
namespace {

struct AutoCalibrationRegistrar {
  AutoCalibrationRegistrar() { RegisterCalibrationStages(); }
} g_auto_calib_registrar;

}  // namespace

void RegisterCalibrationStages() {
  static std::once_flag once;
  std::call_once(once, []() {
    RegisterPedestalCalibratorStage();
  });
}

}  // namespace muon::calibration
