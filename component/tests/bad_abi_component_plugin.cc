#include "muon/component/types.hh"

extern "C" __attribute__((visibility("default"))) const ::MuonPluginInfo* MuonGetPluginInfo() {
  static const ::MuonPluginInfo info{
      999U,
      "9.9.9",
      static_cast<std::uint32_t>(::muon::component::ComponentKind::kRecipeStep),
      "test.bad_abi_plugin",
  };
  return &info;
}
