#include "muon/component/types.hh"

extern "C" MUON_PLUGIN_EXPORT const ::MuonPluginInfo* MuonGetPluginInfo() {
  static const ::MuonPluginInfo info{
      static_cast<std::uint32_t>(sizeof(::MuonPluginInfo)),
      999U,
      "9.9.9",
      static_cast<std::uint32_t>(::muon::component::ComponentKind::kRecipeStep),
      "test.bad_abi_plugin",
      ::muon::component::kMuonCxxAbiTag,
  };
  return &info;
}
