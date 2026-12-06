#include "muon/edm/time.hh"

#include <chrono>
#include <fstream>
#include <string>

namespace muon::edm {

namespace {

std::string ReadBootIdCached() {
  static const std::string cached = []() -> std::string {
    std::ifstream ifs("/proc/sys/kernel/random/boot_id");
    std::string line;
    if (std::getline(ifs, line)) {
      return line;
    }
    return "unknown-boot";
  }();
  return cached;
}

}  // namespace

HostTimestamp CaptureHostTimestamp() {
  HostTimestamp ts;
  const auto sys_now = std::chrono::system_clock::now().time_since_epoch();
  const auto mono_now = std::chrono::steady_clock::now().time_since_epoch();
  ts.utc_ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(sys_now).count());
  ts.mono_ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(mono_now).count());
  ts.boot_id = ReadBootIdCached();
  ts.uncertainty_ns = 1000000U;
  ts.sync_state = SyncState::kUnsynced;
  return ts;
}

}  // namespace muon::edm
