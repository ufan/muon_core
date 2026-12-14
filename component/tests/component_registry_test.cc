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
  explicit SampleStep(std::string tag = "sample") : tag_(std::move(tag)) {}
  std::string Name() const override { return tag_; }

 private:
  std::string tag_;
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
      [&greeted, &reg](void* sym) {
        using Fn = const char* (*)();
        greeted = reinterpret_cast<Fn>(sym)();
        muon::component::ComponentMeta dyn_meta{};
        dyn_meta.type_id = "dyn_plugin_step";
        dyn_meta.display_name = "Dynamic Step";
        REQUIRE(reg.Register(dyn_meta, []() { return std::make_unique<SampleStep>("dyn"); }));
      },
      err));
  CHECK(greeted == "good-plugin-v1");
  const auto dyn_found = reg.FindMeta("dyn_plugin_step");
  REQUIRE(dyn_found.has_value());
  CHECK(dyn_found->is_dynamic_plugin);
  CHECK(dyn_found->plugin_id == "test.good_recipe_plugin");
  CHECK(dyn_found->abi_version == muon::component::kMuonPluginAbiVersion);

  // Built-in component cannot be hijacked by dynamic plugin registration, and parameterized
  // factories + non-object JSON validation work cleanly.
  {
    muon::component::ComponentRegistry<IDummyStep, int> arg_reg(
        muon::component::ComponentKind::kBoardAdapter);
    muon::component::ComponentMeta bm{};
    bm.type_id = "fx3_builtin";
    REQUIRE(arg_reg.Register(bm, [](int ch) {
      return std::make_unique<SampleStep>("fx3-" + std::to_string(ch));
    }));
    auto created = arg_reg.Create("fx3_builtin", 6);
    REQUIRE(created != nullptr);
    CHECK(created->Name() == "fx3-6");

    muon::component::ComponentMeta hijack = bm;
    hijack.is_dynamic_plugin = true;
    CHECK_FALSE(arg_reg.Register(hijack, [](int) {
      return std::make_unique<SampleStep>("hijacked");
    }));
    CHECK(arg_reg.Create("fx3_builtin", 6)->Name() == "fx3-6");

    std::vector<muon::component::Diagnostic> jdiags;
    CHECK_FALSE(muon::component::ValidateJsonParams("", "[1, 2, 3]", "arr", jdiags));
    REQUIRE_FALSE(jdiags.empty());
    CHECK(jdiags[0].code == "PARAM_JSON_NOT_OBJECT");
  }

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
