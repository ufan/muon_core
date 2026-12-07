#include "muon/monitoring/monitoring_stages.hh"

#include <mutex>

#include "stages/dqm_monitor_stage.hh"

namespace muon::monitoring {
namespace {

struct AutoMonitoringRegistrar {
  AutoMonitoringRegistrar() { RegisterMonitoringStages(); }
} g_auto_monitoring_registrar;

}  // namespace

void RegisterMonitoringStages() {
  static std::once_flag once;
  std::call_once(once, []() {
    RegisterDqmMonitorStage();
  });
}

}  // namespace muon::monitoring
