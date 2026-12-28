# V4: Install into relocated DESTDIR and build an external hardware-free app + external
# custom condition-type plugin (`libmock_tpc_plugin.so`) via find_package(MuonCore REQUIRED),
# hydrating `.cond.db.zst` in `:memory:` with zero build-dir leaks and zero ZMQ/Protobuf/libusb/libhv.

function(run)
  execute_process(COMMAND ${ARGV} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "${ARGV} failed (${rc}):\n${out}\n${err}")
  endif()
endfunction()

set(area "${CORE_BINARY_DIR}/package-test")
file(REMOVE_RECURSE "${area}")
run("${CMAKE_COMMAND}" --install "${CORE_BINARY_DIR}" --prefix "${area}/original")
file(RENAME "${area}/original" "${area}/relocated")
file(MAKE_DIRECTORY "${area}/consumer")

# External dynamic `.so` plugin registering a custom `tpc.drift_velocity` IConditionCodec
# WITHOUT modifying or rebuilding MuonCore.
file(WRITE "${area}/consumer/mock_tpc_plugin.cc" [=[
#include <memory>
#include <sstream>
#include <string>

#include "muon/component/types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/registry.hh"

namespace {
namespace v3 = muon::conditions::v3;

struct TpcDriftVelocity {
  double v_drift_mm_per_us{52.0};
};

class TpcDriftVelocityCodec final : public v3::IConditionCodec {
 public:
  TpcDriftVelocityCodec() {
    traits_.condition_type = "tpc.drift_velocity";
    traits_.schema_version = "v1";
    traits_.lifecycle_class = v3::ConditionLifecycleClass::kCalibratedEpoch;
    traits_.upgrade_class = v3::ConditionUpgradeClass::kHotOverlay;
    traits_.repr_kind = v3::ConditionReprKind::kJsonTree;
    traits_.supports_interp = true;
    traits_.interp_semantics = v3::InterpSemantics::kPiecewiseLinear;
    traits_.schema_json = "{}";
  }

  const v3::ConditionTypeTraits& Traits() const noexcept override { return traits_; }

  bool Validate(const v3::ConditionDocument& doc, std::string& error_out) const override {
    if (doc.condition_type() != "tpc.drift_velocity") {
      error_out = "condition_type mismatch";
      return false;
    }
    return true;
  }

  bool Compile(const v3::ConditionDocument& doc,
               v3::CompiledPayloadPtr& out,
               std::string& error_out) const override {
    std::string json_str;
    if (!doc.ExportParamsJsonString(json_str, error_out)) return false;
    auto val = std::make_shared<TpcDriftVelocity>();
    const auto pos = json_str.find("v_drift_mm_per_us");
    if (pos != std::string::npos) {
      const auto col = json_str.find(':', pos);
      if (col != std::string::npos) {
        val->v_drift_mm_per_us = std::stod(json_str.substr(col + 1U));
      }
    }
    out = std::move(val);
    return true;
  }

  bool Decompile(const void* compiled_payload,
                 const v3::ConditionMeta& meta,
                 v3::ConditionDocument& out,
                 std::string& error_out) const override {
    const auto* p = static_cast<const TpcDriftVelocity*>(compiled_payload);
    std::ostringstream oss;
    oss << "{\"v_drift_mm_per_us\":" << (p ? p->v_drift_mm_per_us : 52.0) << "}";
    return v3::ConditionDocument::FromJsonTreeString(
        "tpc.drift_velocity", "tpc.drift_velocity.v1", meta, std::nullopt, oss.str(), out,
        error_out);
  }

  bool Interpolate(const void* lhs,
                   const void* rhs,
                   double alpha,
                   v3::CompiledPayloadPtr& out,
                   std::string& error_out) const override {
    (void)error_out;
    const auto* a = static_cast<const TpcDriftVelocity*>(lhs);
    const auto* b = static_cast<const TpcDriftVelocity*>(rhs);
    auto res = std::make_shared<TpcDriftVelocity>();
    res->v_drift_mm_per_us =
        (1.0 - alpha) * a->v_drift_mm_per_us + alpha * b->v_drift_mm_per_us;
    out = std::move(res);
    return true;
  }

  bool SummarizePayload(const v3::ConditionDocument&,
                        v3::ConditionSummary& out,
                        std::string&) const override {
    out.condition_type = "tpc.drift_velocity";
    out.headline = "tpc drift velocity";
    return true;
  }

  bool DiffPayloads(const v3::ConditionDocument&,
                    const v3::ConditionDocument&,
                    const v3::DiffQueryOpts&,
                    v3::ConditionDiffResult&,
                    std::string&) const override {
    return true;
  }

 private:
  v3::ConditionTypeTraits traits_{};
};

}  // namespace

MUON_DEFINE_PLUGIN_INFO(::muon::component::ComponentKind::kConditionType, "mock_tpc_plugin")

extern "C" MUON_PLUGIN_EXPORT void MuonRegisterConditions(
    muon::conditions::v3::ConditionTypeRegistry* registry) {
  registry->RegisterCodec(std::make_shared<TpcDriftVelocityCodec>());
}
]=])

file(WRITE "${area}/consumer/main.cc" [=[
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "muon/component/component_registry.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/column_schema.hh"
#include "muon/observables/observables.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/preprocess_stages.hh"
#include "muon/recon/recon_stages.hh"
#include "muon/io/data_sources.hh"

#if defined(JSONCONS_JSON_HPP) || defined(TOML_HPP) || defined(NLOHMANN_JSON_VERSION_MAJOR)
#error "Public MuonCore headers leaked internal jsoncons/toml/nlohmann_json headers!"
#endif

struct TpcDriftVelocityMirror {
  double v_drift_mm_per_us{0.0};
};

int main(int argc, char** argv) {
  namespace v3 = muon::conditions::v3;
  muon::edm::RegisterBuiltinEdmColumns();
  v3::RegisterBuiltinConditionTypes();
  muon::observables::RegisterBuiltinObservables();
  if (!muon::observables::ObservableRegistry::Instance().Has("observables.directional_flux")) {
    std::cerr << "Missing observables.directional_flux\n";
    return 1;
  }
  muon::preprocess::RegisterPreprocessStages();
  muon::recon::RegisterReconStages();

  if (!muon::pipeline::StageRegistry::Instance().HasStage("LinearTrackFitter")) {
    std::cerr << "Missing LinearTrackFitter\n";
    return 1;
  }
  if (argc < 2) {
    std::cerr << "Usage: consumer <plugin.so>\n";
    return 1;
  }

  std::string err;
  if (!v3::ConditionTypeRegistry::Instance().LoadPlugin(argv[1], err)) {
    std::cerr << "LoadPlugin failed: " << err << "\n";
    return 1;
  }
  if (!v3::ConditionTypeRegistry::Instance().HasType("tpc.drift_velocity")) {
    std::cerr << "Custom condition type tpc.drift_velocity missing after LoadPlugin\n";
    return 1;
  }

  // Build in-memory store with custom plugin condition -> export `.cond.db.zst` ->
  // rehydrate `:memory:` -> acquire slice via ConditionsProvider!
  v3::StationMetaRecord sm{};
  sm.station_id = "consumer-tpc-01";
  sm.db_instance_uuid = "consumertpc0123456789abcdef0123";
  sm.created_utc_ns = 1000;
  std::unique_ptr<v3::SqliteConditionsStoreV3> writer;
  if (!v3::SqliteConditionsStoreV3::CreateInMemoryWriter(sm, writer, err)) {
    std::cerr << "CreateInMemoryWriter failed: " << err << "\n";
    return 1;
  }
  const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec("tpc.drift_velocity");
  if (!writer->EnsureTypeRegistered(codec->Traits(), "{}", 1000, err) ||
      !writer->EnsureTimeline(
          {"tpc.drift_velocity", v3::kTimelineOnline, std::nullopt, "since_stream", "", 1000},
          err)) {
    std::cerr << "type/timeline failed: " << err << "\n";
    return 1;
  }
  v3::ConditionMeta meta{};
  meta.author = "consumer";
  meta.created_utc = "2026-12-22T00:00:00Z";
  meta.detector_model = "tpc-mock";
  meta.pedigree = "CALIBRATED";
  v3::ConditionDocument doc;
  if (!v3::ConditionDocument::FromJsonTreeString(
          "tpc.drift_velocity", "tpc.drift_velocity.v1", meta, std::nullopt,
          "{\"v_drift_mm_per_us\":54.25}", doc, err)) {
    std::cerr << "FromJsonTreeString failed: " << err << "\n";
    return 1;
  }
  std::string sha;
  if (!writer->PutPayload(doc, v3::PayloadFormat::kJsonZst, 1000, sha, err)) {
    std::cerr << "PutPayload failed: " << err << "\n";
    return 1;
  }
  v3::WindowInsertSpec ws{};
  ws.condition_type = "tpc.drift_velocity";
  ws.timeline = v3::kTimelineOnline;
  ws.valid_from_ns = 0;
  ws.payload_sha256 = sha;
  ws.clock_quality = v3::ClockQuality::kOfflineAuthored;
  ws.committed_utc_ns = 1000;
  ws.author = "consumer";
  std::uint64_t oseq = 0, lseq = 0;
  if (!writer->InsertWindow(ws, oseq, lseq, err)) {
    std::cerr << "InsertWindow failed: " << err << "\n";
    return 1;
  }

  std::vector<std::uint8_t> zst;
  if (!writer->ExportZstdBundle(zst, err)) {
    std::cerr << "ExportZstdBundle failed: " << err << "\n";
    return 1;
  }
  std::unique_ptr<v3::SqliteConditionsStoreV3> mem_ro;
  if (!v3::SqliteConditionsStoreV3::OpenInMemoryFromZstd(
          std::string_view(reinterpret_cast<const char*>(zst.data()), zst.size()), mem_ro, err)) {
    std::cerr << "OpenInMemoryFromZstd failed: " << err << "\n";
    return 1;
  }
  v3::ConditionsBindingConfig bind{};
  bind.spec.defaults.condition_set = v3::kConditionSetLiveOnline;
  std::unique_ptr<v3::ConditionsProvider> prov;
  if (!v3::ConditionsProvider::OpenFromStores(
          bind, std::shared_ptr<const v3::IConditionsStore>(std::move(mem_ro)), nullptr, prov,
          err)) {
    std::cerr << "OpenFromStores failed: " << err << "\n";
    return 1;
  }
  std::shared_ptr<const v3::ConditionsSlice> slice;
  if (!prov->AcquireSlice(5000, slice, err)) {
    std::cerr << "AcquireSlice failed: " << err << "\n";
    return 1;
  }
  const auto slot = prov->ResolveSlot("tpc.drift_velocity");
  const auto payload = slice->Get<TpcDriftVelocityMirror>(slot);
  if (!payload || payload->v_drift_mm_per_us < 54.2 || payload->v_drift_mm_per_us > 54.3) {
    std::cerr << "Unexpected tpc.drift_velocity payload\n";
    return 1;
  }

  muon::edm::BatchSchema schema;
  auto s = schema.DeclareColumn("tracks", "muon.edm.Track", "consumer", &err);
  return (s == muon::edm::kInvalidSlotId) ? 1 : 0;
}
]=])

file(WRITE "${area}/consumer/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.20)
project(rnd_fusion_consumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(MuonCore REQUIRED COMPONENTS Component Edm Conditions Pipeline Preprocess Recon Observables Io Core)
if(NOT TARGET TBB::tbb)
  message(FATAL_ERROR "WS-004: TBB::tbb target missing after find_package(MuonCore)")
endif()
if(NOT TARGET Muon::WireFx3)
  message(FATAL_ERROR "WS-004: Muon::WireFx3 target missing after find_package(MuonCore)")
endif()
if(NOT TARGET SQLite3::SQLite3 AND NOT TARGET SQLite::SQLite3)
  message(FATAL_ERROR "WS-004: SQLite3 target missing after find_package(MuonCore)")
endif()
if(NOT TARGET zstd::libzstd_shared AND NOT TARGET zstd::libzstd_static AND NOT TARGET PkgConfig::MUON_ZSTD)
  message(FATAL_ERROR "WS-004: zstd target missing after find_package(MuonCore)")
endif()
add_library(mock_tpc_plugin SHARED mock_tpc_plugin.cc)
target_link_libraries(mock_tpc_plugin PRIVATE Muon::Conditions Muon::Component)

add_executable(rnd_fusion_consumer main.cc)
target_link_libraries(rnd_fusion_consumer PRIVATE Muon::Core)
enable_testing()
add_test(NAME run COMMAND rnd_fusion_consumer "$<TARGET_FILE:mock_tpc_plugin>")
]=])

set(_extra_prefix "${area}/relocated")
if(DEFINED MUON_CONTRACTS_ROOT AND NOT "${MUON_CONTRACTS_ROOT}" STREQUAL "")
  list(APPEND _extra_prefix "${MUON_CONTRACTS_ROOT}")
endif()
if(DEFINED EXTRA_PREFIX_PATHS_PIPE AND NOT "${EXTRA_PREFIX_PATHS_PIPE}" STREQUAL "")
  string(REPLACE "|" ";" _extra_pfx_list "${EXTRA_PREFIX_PATHS_PIPE}")
  foreach(_ep IN LISTS _extra_pfx_list)
    if(NOT "${_ep}" STREQUAL "")
      list(APPEND _extra_prefix "${_ep}")
    endif()
  endforeach()
endif()
if(NOT MUON_CONTRACTS_DIR_HINT AND UPSTREAM_CONTRACTS_BINARY_DIR AND EXISTS "${UPSTREAM_CONTRACTS_BINARY_DIR}")
  if(DEFINED TEST_CONFIG AND NOT "${TEST_CONFIG}" STREQUAL "")
    run("${CMAKE_COMMAND}" --install "${UPSTREAM_CONTRACTS_BINARY_DIR}" --prefix "${area}/upstream" --config "${TEST_CONFIG}")
  else()
    run("${CMAKE_COMMAND}" --install "${UPSTREAM_CONTRACTS_BINARY_DIR}" --prefix "${area}/upstream")
  endif()
  list(APPEND _extra_prefix "${area}/upstream")
endif()
string(REPLACE ";" "\\;" _prefix_arg "${_extra_prefix}")

set(_cfg_args
  -S "${area}/consumer"
  -B "${area}/build"
)
if(DEFINED MUON_CONTRACTS_DIR_HINT AND NOT "${MUON_CONTRACTS_DIR_HINT}" STREQUAL "")
  list(APPEND _cfg_args "-DMuonContracts_DIR=${MUON_CONTRACTS_DIR_HINT}")
endif()
if(DEFINED CONSUMER_CXX_FLAGS AND NOT "${CONSUMER_CXX_FLAGS}" STREQUAL "")
  list(APPEND _cfg_args "-DCMAKE_CXX_FLAGS=${CONSUMER_CXX_FLAGS}")
endif()

run("${CMAKE_COMMAND}" ${_cfg_args} "-DCMAKE_PREFIX_PATH=${_prefix_arg}")
run("${CMAKE_COMMAND}" --build "${area}/build")
run("${CMAKE_CTEST_COMMAND}" --test-dir "${area}/build" --output-on-failure --no-tests=error)

# Verify zero forbidden hardware/network shared library dependencies on installed consumer & libs!
execute_process(COMMAND ldd "${area}/build/rnd_fusion_consumer" OUTPUT_VARIABLE ldd_out ERROR_QUIET)
foreach(forbidden libzmq libprotobuf libusb libhv)
  if(ldd_out MATCHES "${forbidden}")
    message(FATAL_ERROR "WS-004 purity violation: '${forbidden}' linked into consumer:\n${ldd_out}")
  endif()
endforeach()

# Reject unknown component discovery cleanly.
file(WRITE "${area}/consumer/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.20)
project(unavailable LANGUAGES CXX)
find_package(MuonCore REQUIRED COMPONENTS UnknownDaqHardware)
]=])
set(_missing_args
  -S "${area}/consumer"
  -B "${area}/missing"
  "-DCMAKE_PREFIX_PATH=${_prefix_arg}"
)
if(DEFINED MUON_CONTRACTS_DIR_HINT AND NOT "${MUON_CONTRACTS_DIR_HINT}" STREQUAL "")
  list(APPEND _missing_args "-DMuonContracts_DIR=${MUON_CONTRACTS_DIR_HINT}")
endif()
execute_process(
  COMMAND "${CMAKE_COMMAND}" ${_missing_args}
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err
)
if(rc EQUAL 0 OR NOT "${out}${err}" MATCHES "Unavailable MuonCore component: UnknownDaqHardware")
  message(FATAL_ERROR "Missing component was not correctly rejected: ${out}${err}")
endif()

# Verify no build directory leaked into installed export files.
file(GLOB_RECURSE exports "${area}/relocated/*Targets*.cmake")
foreach(export IN LISTS exports)
  file(READ "${export}" content)
  string(FIND "${content}" "${CORE_BINARY_DIR}" leak)
  if(NOT leak EQUAL -1)
    message(FATAL_ERROR "Build directory leaked into ${export}")
  endif()
endforeach()
