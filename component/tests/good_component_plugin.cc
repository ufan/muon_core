#include "muon/component/types.hh"

extern "C" __attribute__((visibility("default"))) const char* MuonTestPluginGreeting() {
  return "good-plugin-v1";
}

MUON_DEFINE_PLUGIN_INFO(::muon::component::ComponentKind::kRecipeStep, "test.good_recipe_plugin")
