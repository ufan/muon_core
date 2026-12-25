#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "muon/conditions/schema_validator.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/conditions/v3/types.hh"

namespace {

int g_failures = 0;

void Expect(bool cond, const char* expr, const char* file, int line, const std::string& detail = {}) {
  if (!cond) {
    ++g_failures;
    std::cerr << "[FAIL] " << file << ":" << line << " (" << expr << ")";
    if (!detail.empty()) {
      std::cerr << " -- " << detail;
    }
    std::cerr << "\n";
  }
}

#define EXPECT(cond) Expect((cond), #cond, __FILE__, __LINE__)
#define EXPECT_MSG(cond, msg) Expect((cond), #cond, __FILE__, __LINE__, (msg))

}  // namespace

int main() {
  using namespace muon::conditions;
  using namespace muon::conditions::v3;
  namespace fs = std::filesystem;

  RegisterBuiltinConditionTypes();

  const std::string scratch =
      "/tmp/muon_v3_store_test_" + std::to_string(static_cast<long>(::getpid()));
  std::error_code ec;
  fs::remove_all(scratch, ec);
  fs::create_directories(scratch, ec);

  std::string err;

  // 1. Embedded Draft 2020-12 schema lookup & SchemaValidator embedded fallback (no disk dir).
  {
    const auto ddl = EmbeddedConditionsDbV3SchemaSql();
    EXPECT(ddl.find("CREATE TABLE IF NOT EXISTS cond_validity_windows") != std::string_view::npos);
    EXPECT(LookupEmbeddedSchema("conditions_provenance.schema.json").has_value());
    EXPECT(LookupEmbeddedSchema("v1/planar.pedestal.v1.schema.json").has_value());

    SchemaValidator emb_validator("");
    const std::string sample_env = R"json({
      "format": "muon.condition.v1",
      "condition_type": "planar.trigger_logic",
      "schema_id": "planar.trigger_logic.v1",
      "meta": {
        "author": "unit-test",
        "created_utc": "2026-12-22T00:00:00Z",
        "detector_model": "shentie",
        "pedigree": "COMMISSIONED"
      },
      "params": {
        "trigger_chambers_min": 3,
        "fired_strips_min": 1,
        "window_ticks": 16,
        "deadtime_ticks": 0
      }
    })json";
    EXPECT_MSG(emb_validator.ValidateJsonString("condition_envelope.schema.json", sample_env, err),
               err);
    EXPECT_MSG(ValidateEnvelopeAgainstEmbeddedSchema(sample_env, err), err);
  }

  // 2. ConditionsEditor::InitStore + SqliteConditionsStoreV3 OpenReadOnly + ConditionsProvider.
  {
    const std::string pkg_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
    const std::string db_path = scratch + "/station.cond.db";
    EXPECT_MSG(ConditionsEditor::InitStore(db_path, pkg_dir, "shentie-unit-01", "unit-test", err),
               err);

    std::unique_ptr<SqliteConditionsStoreV3> ro;
    EXPECT_MSG(SqliteConditionsStoreV3::OpenReadOnly(db_path, ro, err), err);
    EXPECT(ro != nullptr && ro->IsOpen() && ro->IsReadOnly());
    EXPECT_MSG(ro->VerifyIntegrity(err), err);

    StationMetaRecord sm{};
    EXPECT_MSG(ro->ReadStationMeta(sm, err), err);
    EXPECT(sm.station_id == "shentie-unit-01");
    EXPECT(sm.schema_version == 3);

    std::vector<ConditionTypeTraits> types;
    EXPECT_MSG(ro->ListRegisteredTypes(types, err), err);
    EXPECT(types.size() >= 12U);

    ConditionsBindingConfig bind{};
    bind.db_path = db_path;
    bind.spec.defaults.condition_set = kConditionSetLatestReconciled;
    std::unique_ptr<ConditionsProvider> prov;
    EXPECT_MSG(ConditionsProvider::Open(bind, prov, err), err);
    std::shared_ptr<const ConditionsSlice> slice;
    EXPECT_MSG(prov->AcquireSlice(1000000000LL, slice, err), err);
    EXPECT(slice != nullptr);
    if (slice != nullptr) {
      const auto* eg = slice->GetDerived<PlanarEffectiveGeometry>().get();
      EXPECT(eg != nullptr && eg->chambers.size() == 3U);
    }

    // 3. Zstd standalone bundle export + :memory: hydration.
    const std::string zst_path = scratch + "/station.cond.db.zst";
    EXPECT_MSG(ro->ExportZstdBundleToFile(zst_path, err), err);
    EXPECT(fs::exists(zst_path));
    std::vector<std::uint8_t> zst_bytes;
    EXPECT_MSG(ro->ExportZstdBundle(zst_bytes, err), err);
    std::unique_ptr<SqliteConditionsStoreV3> mem;
    EXPECT_MSG(
        SqliteConditionsStoreV3::OpenInMemoryFromZstd(
            std::string_view(reinterpret_cast<const char*>(zst_bytes.data()), zst_bytes.size()),
            mem, err),
        err);
    EXPECT(mem != nullptr && mem->IsOpen());
    StationMetaRecord mem_sm{};
    EXPECT_MSG(mem->ReadStationMeta(mem_sm, err), err);
    EXPECT(mem_sm.station_id == "shentie-unit-01");
  }

  fs::remove_all(scratch, ec);
  if (g_failures != 0) {
    std::cerr << "conditions_store_test FAILED with " << g_failures << " failure(s).\n";
    return 1;
  }
  std::cout << "conditions_store_test (v3) PASSED.\n";
  return 0;
}
