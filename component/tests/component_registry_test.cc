#include "muon/component/component_registry.hh"
#include "muon/component/param_validator.hh"
#include "muon/component/plugin_loader.hh"
#include "muon/component/types.hh"

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

class IDummyStep {
 public:
  virtual ~IDummyStep() = default;
  virtual std::string Name() const = 0;
};

class SampleStep final : public IDummyStep {
 public:
  std::string Name() const override { return "sample"; }
};

}  // namespace

TEST_CASE("ComponentRegistry stores metadata and validates Draft 2020-12 param schemas",
          "[core:component]") {
  muon::component::ComponentRegistry<IDummyStep> reg(muon::component::ComponentKind::kRecipeStep);

  muon::component::ComponentMeta meta{};
  meta.type_id = "sample_step";
  meta.display_name = "Sample Step";
  meta.description = "Checks schema-validated parameters";
  meta.param_schema.json_schema = R"({
    "$schema": "https://json-schema.org/draft/2020-12/schema",
    "type": "object",
    "properties": {
      "duration_s": { "type": "integer", "minimum": 1, "maximum": 3600 },
      "threshold": { "type": "number", "exclusiveMinimum": 0 },
      "strict": { "type": "boolean" },
      "mode": { "type": "string", "enum": ["cosmic", "baseline"] }
    },
    "required": ["duration_s", "mode"],
    "additionalProperties": false
  })";
  meta.param_schema.defaults_json = R"({"duration_s": 30, "mode": "cosmic", "strict": true})";

  reg.Register(meta, []() { return std::make_unique<SampleStep>(); });

  REQUIRE(reg.Has("sample_step"));
  auto inst = reg.Create("sample_step");
  REQUIRE(inst != nullptr);
  REQUIRE(inst->Name() == "sample");

  const auto metas = reg.ListMetadata();
  REQUIRE(metas.size() == 1U);
  REQUIRE(metas[0].kind == muon::component::ComponentKind::kRecipeStep);

  std::vector<muon::component::Diagnostic> diags;
  REQUIRE(reg.ValidateStringMapParams("sample_step",
                                      {{"duration_s", "45"},
                                       {"threshold", "3.5"},
                                       {"strict", "true"},
                                       {"mode", "cosmic"}},
                                      "step-1", diags));
  REQUIRE(diags.empty());

  diags.clear();
  REQUIRE_FALSE(reg.ValidateStringMapParams("sample_step",
                                            {{"duration_s", "0"},
                                             {"mode", "invalid_mode"},
                                             {"unknown_key", "123"}},
                                            "step-1", diags));
  REQUIRE_FALSE(diags.empty());
  CHECK(diags[0].code == "PARAM_SCHEMA_VIOLATION");
  CHECK(diags[0].subject_id == "step-1");

  diags.clear();
  REQUIRE(muon::component::ValidateTomlParams(meta.param_schema.json_schema,
                                            "duration_s = 120\nmode = \"baseline\"\nstrict = false\n",
                                            "toml-1", diags));
  REQUIRE(diags.empty());

  diags.clear();
  REQUIRE_FALSE(muon::component::ValidateTomlParams(meta.param_schema.json_schema,
                                                    "duration_s = \"oops\"\n",
                                                    "toml-bad", diags));
  REQUIRE_FALSE(diags.empty());
}

TEST_CASE("OpenVerifiedPlugin enforces MuonPluginInfo ABI handshake and kind checks",
          "[core:component]") {
  muon::component::ComponentRegistry<IDummyStep> reg(muon::component::ComponentKind::kRecipeStep);
  std::string greeted;
  muon::component::Diagnostic err{};

  REQUIRE(reg.LoadPlugin(
      MUON_GOOD_COMPONENT_PLUGIN_PATH,
      "MuonTestPluginGreeting",
      false,
      [&greeted](void* sym) {
        using Fn = const char* (*)();
        greeted = reinterpret_cast<Fn>(sym)();
      },
      err));
  CHECK(greeted == "good-plugin-v1");

  muon::component::Diagnostic bad_err{};
  REQUIRE_FALSE(reg.LoadPlugin(
      MUON_BAD_ABI_COMPONENT_PLUGIN_PATH, "MuonTestPluginGreeting", false, {}, bad_err));
  CHECK(bad_err.code == "PLUGIN_ABI_MISMATCH");

  muon::component::Diagnostic wrong_kind_err{};
  void* sym = nullptr;
  muon::component::LoadedPluginHandle handle{};
  REQUIRE_FALSE(muon::component::OpenVerifiedPlugin(
      MUON_GOOD_COMPONENT_PLUGIN_PATH,
      muon::component::ComponentKind::kPipelineStage,
      false,
      "MuonTestPluginGreeting",
      sym,
      handle,
      wrong_kind_err));
  CHECK(wrong_kind_err.code == "PLUGIN_KIND_MISMATCH");
}
