#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/registry.hh"

// Standard Apache Arrow C Data Interface ABI (header-pure test consumer without nanoarrow).
struct ArrowSchema {
  const char* format;
  const char* name;
  const char* metadata;
  int64_t flags;
  int64_t n_children;
  struct ArrowSchema** children;
  struct ArrowSchema* dictionary;
  void (*release)(struct ArrowSchema*);
  void* private_data;
};

struct ArrowArray {
  int64_t length;
  int64_t null_count;
  int64_t offset;
  int64_t n_buffers;
  int64_t n_children;
  const void** buffers;
  struct ArrowArray** children;
  struct ArrowArray* dictionary;
  void (*release)(struct ArrowArray*);
  void* private_data;
};

using namespace muon::conditions::v3;

namespace {

ConditionMeta MakeTestMeta(std::string author = "Tester",
                           std::string label = "rev1") {
  ConditionMeta m{};
  m.author = std::move(author);
  m.created_utc = "2026-12-22T08:00:00Z";
  m.detector_model = "mm-planar-3c6v-400";
  m.pedigree = "COMMISSIONED";
  m.label = std::move(label);
  return m;
}

ConditionDocument MakeSamplePedestalEcsvDoc(bool reversed_rows,
                                            std::string author = "CalibBot",
                                            bool with_calib = false) {
  std::string ecsv =
      "# %ECSV 1.0\n"
      "# ---\n"
      "# {\n"
      "#   \"datatype\": [\n"
      "#     {\"name\": \"adm\", \"datatype\": \"uint8\"},\n"
      "#     {\"name\": \"chip\", \"datatype\": \"uint8\"},\n"
      "#     {\"name\": \"ch\", \"datatype\": \"uint8\"},\n"
      "#     {\"name\": \"mean_adc\", \"datatype\": \"float64\"},\n"
      "#     {\"name\": \"sigma_adc\", \"datatype\": \"float64\"},\n"
      "#     {\"name\": \"status\", \"datatype\": \"string\"}\n"
      "#   ],\n"
      "#   \"meta\": {\n"
      "#     \"format\": \"muon.condition.v1\",\n"
      "#     \"condition_type\": \"planar.pedestal\",\n"
      "#     \"schema_id\": \"planar.pedestal.v1\",\n"
      "#     \"meta\": {\n"
      "#       \"author\": \"" +
      author +
      "\",\n"
      "#       \"created_utc\": \"2026-12-22T08:00:00Z\",\n"
      "#       \"detector_model\": \"mm-planar-3c6v-400\",\n"
      "#       \"pedigree\": \"CALIBRATED\"\n"
      "#     },\n";
  if (with_calib) {
    ecsv +=
        "#     \"calibration\": {\n"
        "#       \"inputs\": {\"source_runs\": [], \"upstream_conditions\": {\"planar.channel_map\": \"" +
        std::string(64, 'a') +
        "\"}},\n"
        "#       \"method\": {\"solver\": \"BaselineExtractor\", \"core_git_sha\": \"abc123\", \"solver_params\": {\"k_sigma\": 3.5}},\n"
        "#       \"diagnostics\": {\"quality_grade\": \"PASS\", \"residual_warnings\": []}\n"
        "#     },\n";
  }
  ecsv +=
      "#     \"params\": {\"polarity\": \"negative\"}\n"
      "#   }\n"
      "# }\n"
      "adm,chip,ch,mean_adc,sigma_adc,status\n";

  const std::string r0 = "0,0,0,512.5,3.25,ok\n";
  const std::string r1 = "0,0,1,530.0,4.125,noisy\n";
  const std::string r2 = "0,1,0,500.0,2.5,dead\n";
  if (reversed_rows) {
    ecsv += r2 + r1 + r0;
  } else {
    ecsv += r0 + r1 + r2;
  }

  ConditionDocument doc;
  std::string err;
  REQUIRE(ParseCondEcsv(ecsv, doc, err));
  return doc;
}

}  // namespace

TEST_CASE("RFC 8785 JCS serializer edge cases and key sorting", "[v3][jcs]") {
  std::string jcs;
  std::string err;

  // -0.0 -> "0", integer-valued floats -> no ".0", ECMA-262 1e-6 / 1e21 thresholds
  REQUIRE(CanonicalizeJcsJson(
      R"({"neg_zero":-0.0,"int_float":530.0,"small":1e-6,"smaller":1e-7,"big20":1e20,"big21":1e21,"frac":1.23e-7})",
      jcs, err));
  CHECK(jcs ==
        R"({"big20":100000000000000000000,"big21":1e+21,"frac":1.23e-7,"int_float":530,"neg_zero":0,"small":0.000001,"smaller":1e-7})");

  // UTF-16 code-unit sort: U+1F600 (0xD83D 0xDE00) must sort BEFORE U+E000 (0xE000).
  const std::string utf16_json =
      std::string("{\"") + "\xEE\x80\x80" + "\":1,\"" + "\xF0\x9F\x98\x80" + "\":2}";
  REQUIRE(CanonicalizeJcsJson(utf16_json, jcs, err));
  const std::string expected_utf16 =
      std::string("{\"") + "\xF0\x9F\x98\x80" + "\":2,\"" + "\xEE\x80\x80" + "\":1}";
  CHECK(jcs == expected_utf16);

  // Control character lowercase \u00xx escaping
  REQUIRE(CanonicalizeJcsJson(R"({"ctrl":"\u0001\b\f\n\r\t\"\\"})", jcs, err));
  CHECK(jcs == R"({"ctrl":"\u0001\b\f\n\r\t\"\\"})");

  // Reject null, NaN, Inf
  CHECK_FALSE(CanonicalizeJcsJson(R"({"a":null})", jcs, err));
  CHECK_FALSE(CanonicalizeJcsJson(R"({"a":NaN})", jcs, err));
  CHECK_FALSE(CanonicalizeJcsJson(R"({"a":Infinity})", jcs, err));
}

TEST_CASE("JSON-tree .cond.toml, json.zst, and [meta]/[calibration] SHA-256 bijection",
          "[v3][codec][bijection]") {
  RegisterBuiltinConditionTypes();

  const std::string toml_a = R"toml(
format = "muon.condition.v1"
condition_type = "planar.alignment"
schema_id = "planar.alignment.v1"

[meta]
author = "Alice"
created_utc = "2026-12-22T08:00:00Z"
detector_model = "mm-planar-3c6v-400"
pedigree = "CALIBRATED"
label = "pass-1"

[calibration.inputs]
source_runs = [{ run_id = "run_001", segment_files = ["seg_000.mcap"], sha256 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" }]
upstream_conditions = { "planar.geometry" = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "planar.channel_map" = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc" }

[calibration.method]
solver = "CosmicTrackAligner"
core_git_sha = "0123456"
solver_params = { estimator = "huber", max_iter = 20 }

[calibration.diagnostics]
quality_grade = "PASS"
residual_warnings = []
rms_um = 42.5

[[params.chambers]]
chamber_id = 0
dx_mm = 0.0
dy_mm = 0.0
dz_mm = 0.0
dtheta_x_rad = 0.0
dtheta_y_rad = 0.0
dphi_z_rad = 0.00125
)toml";

  const std::string toml_b = R"toml(
format = "muon.condition.v1"
condition_type = "planar.alignment"
schema_id = "planar.alignment.v1"

[meta]
author = "Bob"
created_utc = "2026-12-23T09:30:00Z"
detector_model = "mm-planar-3c6v-400"
pedigree = "CALIBRATED"
label = "pass-2-different-meta"
notes = "Added notes"

[calibration.inputs]
source_runs = []
upstream_conditions = {}

[calibration.method]
solver = "DifferentSolver"
core_git_sha = "9999999"
solver_params = { estimator = "ols" }

[calibration.diagnostics]
quality_grade = "DEGRADED"
residual_warnings = ["test"]

[[params.chambers]]
dphi_z_rad = 0.00125
dtheta_y_rad = -0.0
dtheta_x_rad = 0.0
dz_mm = 0.0
dy_mm = 0.0
dx_mm = -0.0
chamber_id = 0
)toml";

  ConditionDocument doc_a, doc_b;
  std::string err;
  REQUIRE(ParseCondToml(toml_a, doc_a, err));
  REQUIRE(ParseCondToml(toml_b, doc_b, err));
  const bool valid_a = ValidateDocumentAgainstEmbeddedSchema(doc_a, err);
  INFO("schema validation error: " << err);
  REQUIRE(valid_a);
  REQUIRE(ValidateDocumentAgainstEmbeddedSchema(doc_b, err));

  std::string sha_a, sha_b;
  REQUIRE(doc_a.ComputeParamsCanonicalSha256(sha_a, err));
  REQUIRE(doc_b.ComputeParamsCanonicalSha256(sha_b, err));
  CHECK(sha_a == sha_b);

  // FormatCondToml -> ParseCondToml bijection
  std::string formatted_toml;
  REQUIRE(FormatCondToml(doc_a, formatted_toml, err));
  ConditionDocument doc_rt;
  REQUIRE(ParseCondToml(formatted_toml, doc_rt, err));
  std::string sha_rt;
  REQUIRE(doc_rt.ComputeParamsCanonicalSha256(sha_rt, err));
  CHECK(sha_rt == sha_a);

  // EncodeDbPayload(json.zst) -> DecodeDbPayload bijection
  std::string blob;
  std::size_t uncomp = 0U;
  REQUIRE(EncodeDbPayload(doc_a, PayloadFormat::kJsonZst, blob, uncomp, err));
  std::string meta_json, calib_json;
  REQUIRE(doc_a.ExportMetaJsonString(meta_json, err));
  REQUIRE(doc_a.ExportCalibrationJsonString(calib_json, err));

  ConditionDocument doc_db;
  REQUIRE(DecodeDbPayload("planar.alignment", "planar.alignment.v1", PayloadFormat::kJsonZst, blob,
                          meta_json, calib_json, doc_db, err));
  std::string sha_db;
  REQUIRE(doc_db.ComputeParamsCanonicalSha256(sha_db, err));
  CHECK(sha_db == sha_a);
  REQUIRE(doc_db.calibration().has_value());
  CHECK(doc_db.calibration()->method.solver == "CosmicTrackAligner");

  // Compile <-> Decompile bijection
  const auto codec = ConditionTypeRegistry::Instance().FindCodec("planar.alignment");
  REQUIRE(codec != nullptr);
  CompiledPayloadPtr compiled;
  REQUIRE(codec->Compile(doc_a, compiled, err));
  ConditionDocument doc_decompiled;
  REQUIRE(codec->Decompile(compiled.get(), doc_a.meta(), doc_decompiled, err));
  std::string sha_dec;
  REQUIRE(doc_decompiled.ComputeParamsCanonicalSha256(sha_dec, err));
  CHECK(sha_dec == sha_a);
}

TEST_CASE("ECSV 1.0 <-> nanoarrow arrow.zst bijection, capsule lifetime, and ArrowArrayView diff",
          "[v3][ecsv][arrow]") {
  RegisterBuiltinConditionTypes();

  ConditionDocument doc1 = MakeSamplePedestalEcsvDoc(false, "Alice", false);
  ConditionDocument doc2 = MakeSamplePedestalEcsvDoc(true, "Bob", true);

  std::string err;
  REQUIRE(ValidateDocumentAgainstEmbeddedSchema(doc1, err));
  REQUIRE(ValidateDocumentAgainstEmbeddedSchema(doc2, err));

  std::string sha1, sha2;
  REQUIRE(doc1.ComputeParamsCanonicalSha256(sha1, err));
  REQUIRE(doc2.ComputeParamsCanonicalSha256(sha2, err));
  // PK-sorted canonical hash is invariant to input row permutation, [meta], and [calibration]!
  CHECK(sha1 == sha2);

  // FormatCondEcsv -> ParseCondEcsv round-trip
  std::string ecsv_text;
  REQUIRE(FormatCondEcsv(doc1, ecsv_text, err));
  ConditionDocument doc_ecsv_rt;
  REQUIRE(ParseCondEcsv(ecsv_text, doc_ecsv_rt, err));
  std::string sha_ecsv_rt;
  REQUIRE(doc_ecsv_rt.ComputeParamsCanonicalSha256(sha_ecsv_rt, err));
  CHECK(sha_ecsv_rt == sha1);

  // EncodeDbPayload(arrow.zst) -> DecodeDbPayload(arrow.zst)
  std::string blob;
  std::size_t uncomp = 0U;
  REQUIRE(EncodeDbPayload(doc2, PayloadFormat::kArrowZst, blob, uncomp, err));
  std::string meta_json, calib_json;
  REQUIRE(doc2.ExportMetaJsonString(meta_json, err));
  REQUIRE(doc2.ExportCalibrationJsonString(calib_json, err));

  ConditionDocument doc_arrow_rt;
  REQUIRE(DecodeDbPayload("planar.pedestal", "planar.pedestal.v1", PayloadFormat::kArrowZst, blob,
                          meta_json, calib_json, doc_arrow_rt, err));
  std::string sha_arrow_rt;
  REQUIRE(doc_arrow_rt.ComputeParamsCanonicalSha256(sha_arrow_rt, err));
  CHECK(sha_arrow_rt == sha1);
  CHECK(doc_arrow_rt.ArrowRowCount() == 3U);

  // Heap-owned refcounted Arrow C Data capsule survives ConditionDocument destruction (ASan check)
  ArrowSchema exported_schema{};
  ArrowArray exported_array{};
  {
    ConditionDocument ephemeral = doc_arrow_rt;
    REQUIRE(ephemeral.ExportArrowCData(&exported_schema, &exported_array, err));
  }
  // `ephemeral` is destroyed; exported_array must still remain 100% valid.
  REQUIRE(exported_schema.release != nullptr);
  REQUIRE(exported_array.release != nullptr);
  CHECK(exported_schema.n_children == 6);
  CHECK(exported_array.length == 3);
  CHECK(exported_array.n_children == 6);
  auto* mean_adc_col = exported_array.children[3];
  REQUIRE(mean_adc_col != nullptr);
  REQUIRE(mean_adc_col->n_buffers >= 2);
  const auto* mean_adc_vals = static_cast<const double*>(mean_adc_col->buffers[1]);
  // `doc2` was authored with reversed rows: r2 (500.0), r1 (530.0), r0 (512.5).
  CHECK(mean_adc_vals[0] == 500.0);
  CHECK(mean_adc_vals[1] == 530.0);
  CHECK(mean_adc_vals[2] == 512.5);

  // Move child[3] out independently, release parent first, then verify child buffer survives!
  ArrowArray moved_child = *mean_adc_col;
  mean_adc_col->release = nullptr;
  exported_array.release(&exported_array);
  exported_schema.release(&exported_schema);
  CHECK(static_cast<const double*>(moved_child.buffers[1])[0] == 500.0);
  moved_child.release(&moved_child);

  // ArrowArrayView DiffPayloads <= 500 cap check
  const auto ped_codec = ConditionTypeRegistry::Instance().FindCodec("planar.pedestal");
  REQUIRE(ped_codec != nullptr);
  PlanarPedestal p_lhs, p_rhs;
  for (std::uint16_t idx = 0; idx < 600U; ++idx) {
    const auto adm = static_cast<std::uint8_t>(idx / 256U);
    const auto chip = static_cast<std::uint8_t>((idx % 256U) / 128U);
    const auto ch = static_cast<std::uint8_t>(idx % 128U);
    p_lhs.entries.push_back(PlanarPedestalEntry{adm, chip, ch, 500.0, 3.0, "ok"});
    p_rhs.entries.push_back(PlanarPedestalEntry{adm, chip, ch, 505.0, 3.0, "ok"});
  }
  ConditionDocument d_lhs, d_rhs;
  REQUIRE(ped_codec->Decompile(&p_lhs, MakeTestMeta(), d_lhs, err));
  REQUIRE(ped_codec->Decompile(&p_rhs, MakeTestMeta(), d_rhs, err));
  ConditionDiffResult diff_res;
  DiffQueryOpts opts{};
  opts.limit = 500U;
  REQUIRE(ped_codec->DiffPayloads(d_lhs, d_rhs, opts, diff_res, err));
  CHECK(diff_res.total_changes == 600U);
  CHECK(diff_res.rows.size() == 500U);
  CHECK(diff_res.truncated);
}

TEST_CASE("Embedded schema rejects blacklisted keys, invalid timestamps, and FX3 wire fields",
          "[v3][schema][negative]") {
  RegisterBuiltinConditionTypes();
  std::string err;

  // Blacklisted metadata key inside [params]
  ConditionDocument bad_id;
  REQUIRE(ConditionDocument::FromJsonTreeString(
      "custom.test", "custom.test.v1", MakeTestMeta(), std::nullopt,
      R"({"geometry_epoch_id":1})", bad_id, err));
  CHECK_FALSE(ValidateDocumentAgainstEmbeddedSchema(bad_id, err));

  // Non-Z timestamp in [meta]
  ConditionMeta bad_meta = MakeTestMeta();
  bad_meta.created_utc = "2026-12-22T08:00:00+08:00";
  ConditionDocument bad_ts;
  REQUIRE(ConditionDocument::FromJsonTreeString(
      "planar.trigger_logic", "planar.trigger_logic.v1", bad_meta, std::nullopt,
      R"({"trigger_chambers_min":3,"fired_strips_min":1,"window_ticks":16,"deadtime_ticks":0})",
      bad_ts, err));
  CHECK_FALSE(ValidateDocumentAgainstEmbeddedSchema(bad_ts, err));

  // Integer > 2^53 - 1
  ConditionDocument bad_int;
  CHECK_FALSE(ConditionDocument::FromJsonTreeString(
      "planar.trigger_logic", "planar.trigger_logic.v1", MakeTestMeta(), std::nullopt,
      R"({"trigger_chambers_min":3,"fired_strips_min":1,"window_ticks":9007199254740992,"deadtime_ticks":0})",
      bad_int, err));
  CHECK_FALSE(ValidateEnvelopeAgainstEmbeddedSchema(
      R"({"format":"muon.condition.v1","condition_type":"planar.trigger_logic","schema_id":"planar.trigger_logic.v1","meta":{"author":"Tester","created_utc":"2026-12-22T08:00:00Z","detector_model":"mm-planar-3c6v-400","pedigree":"COMMISSIONED"},"params":{"trigger_chambers_min":3,"fired_strips_min":1,"window_ticks":9007199254740992,"deadtime_ticks":0}})",
      err));

  // CheckEpochDependencies check
  const auto& reg = ConditionTypeRegistry::Instance();
  CHECK(reg.ListTypes().size() >= 12U);
  CHECK(reg.CheckEpochDependencies(
      "planar.trigger_threshold",
      {{"planar.channel_map", std::string(64, 'a')}, {"planar.pedestal", std::string(64, 'b')}},
      {{"planar.channel_map", std::string(64, 'a')}, {"planar.pedestal", std::string(64, 'b')}},
      err));
  CHECK_FALSE(reg.CheckEpochDependencies(
      "planar.trigger_threshold",
      {{"planar.channel_map", std::string(64, 'a')}, {"planar.pedestal", std::string(64, 'c')}},
      {{"planar.channel_map", std::string(64, 'a')}, {"planar.pedestal", std::string(64, 'b')}},
      err));
}

TEST_CASE("P2-1: CanonicalizeJcsJson and ConditionDocument reject overflowing JSON numbers",
          "[v3][jcs][negative][s4_round3]") {
  RegisterBuiltinConditionTypes();
  std::string jcs_out;
  std::string err;
  CHECK_FALSE(CanonicalizeJcsJson(R"({"x":1e999})", jcs_out, err));
  CHECK_FALSE(CanonicalizeJcsJson(R"({"x":-1e999})", jcs_out, err));
  CHECK_FALSE(CanonicalizeJcsJson(R"({"x":1e400})", jcs_out, err));
  CHECK_FALSE(CanonicalizeJcsJson(
      R"({"x":9999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999})",
      jcs_out, err));

  ConditionDocument bad_num;
  CHECK_FALSE(ConditionDocument::FromJsonTreeString(
      "custom.test", "custom.test.v1", MakeTestMeta(), std::nullopt, R"({"x":1e999})", bad_num,
      err));
}

TEST_CASE("S4 Round 8 F-04: Consistent rejection of unsafe/oversized integers in JCS, [params], and [calibration]",
          "[v3][jcs][schema][s4_round8]") {
  RegisterBuiltinConditionTypes();
  std::string jcs_out;
  std::string err;

  // Normal safe integers and IEEE-754 floats keep working
  REQUIRE(CanonicalizeJcsJson(
      R"({"max_safe":9007199254740991,"min_safe":-9007199254740991,"f20":1e20,"fsmall":1e-7})",
      jcs_out, err));

  // Unsafe 64-bit integers outside [-(2^53-1), 2^53-1] MUST be rejected by CanonicalizeJcsJson!
  CHECK_FALSE(CanonicalizeJcsJson(R"({"x":9007199254740992})", jcs_out, err));
  CHECK_FALSE(CanonicalizeJcsJson(R"({"x":-9007199254740992})", jcs_out, err));
  CHECK_FALSE(CanonicalizeJcsJson(R"({"x":999999999999999999999999999999})", jcs_out, err));

  // Oversized integer in [calibration].method.solver_params & diagnostics MUST fail consistently
  // with [params], both via ConditionDocument and via ValidateEnvelopeAgainstEmbeddedSchema!
  CalibrationCertificate bad_calib{};
  bad_calib.method.solver = "TestSolver";
  bad_calib.method.core_git_sha = "abcdef1";
  bad_calib.method.solver_params_json = R"({"big":999999999999999999999999999999})";
  bad_calib.quality_grade = "PASS";
  ConditionDocument doc_calib_big;
  const bool ok_doc = ConditionDocument::FromJsonTreeString(
      "planar.trigger_logic", "planar.trigger_logic.v1", MakeTestMeta(), bad_calib,
      R"({"trigger_chambers_min":3,"fired_strips_min":1,"window_ticks":16,"deadtime_ticks":0})",
      doc_calib_big, err);
  if (ok_doc) {
    CHECK_FALSE(ValidateDocumentAgainstEmbeddedSchema(doc_calib_big, err));
  }

  // Raw envelope JSON with oversized integer in solver_params MUST also fail envelope/document load+validate
  const std::string env_calib_big = R"json({
    "format": "muon.condition.v1",
    "condition_type": "planar.trigger_logic",
    "schema_id": "planar.trigger_logic.v1",
    "meta": {
      "author": "Tester",
      "created_utc": "2026-12-22T08:00:00Z",
      "detector_model": "mm-planar-3c6v-400",
      "pedigree": "CALIBRATED"
    },
    "calibration": {
      "inputs": { "source_runs": [], "upstream_conditions": {} },
      "method": {
        "solver": "TestSolver",
        "core_git_sha": "abcdef1",
        "solver_params": { "big": 999999999999999999999999999999 }
      },
      "diagnostics": { "quality_grade": "PASS", "residual_warnings": [] }
    },
    "params": {
      "trigger_chambers_min": 3,
      "fired_strips_min": 1,
      "window_ticks": 16,
      "deadtime_ticks": 0
    }
  })json";
  CHECK_FALSE(ValidateEnvelopeAgainstEmbeddedSchema(env_calib_big, err));
  ConditionDocument doc_from_env;
  if (ConditionDocument::FromEnvelopeJsonString(env_calib_big, doc_from_env, err)) {
    CHECK_FALSE(ValidateDocumentAgainstEmbeddedSchema(doc_from_env, err));
  }
}

TEST_CASE("S4 Round 9 F-02: CanonicalizeJcsJson clears out on failure and Document rejects oversized [calibration] eagerly",
          "[v3][jcs][schema][s4_round9]") {
  RegisterBuiltinConditionTypes();
  std::string err;

  // CanonicalizeJcsJson MUST clear stale/partial jcs_out on any failure!
  std::string jcs_out = "stale_garbage";
  CHECK_FALSE(CanonicalizeJcsJson(R"({"x":9007199254740992})", jcs_out, err));
  CHECK(jcs_out.empty());

  jcs_out = "stale_garbage_2";
  CHECK_FALSE(CanonicalizeJcsJson(R"({"a":1,"x":null})", jcs_out, err));
  CHECK(jcs_out.empty());

  // FromJsonTreeString, FromEnvelopeJsonString, and ParseCondToml MUST reject oversized integers in
  // [calibration] eagerly on construction (matching [params])!
  CalibrationCertificate bad_calib{};
  bad_calib.method.solver = "TestSolver";
  bad_calib.method.core_git_sha = "abcdef1";
  bad_calib.method.solver_params_json = R"({"big":9007199254740992})";
  bad_calib.quality_grade = "PASS";
  ConditionDocument doc_tree;
  CHECK_FALSE(ConditionDocument::FromJsonTreeString(
      "planar.trigger_logic", "planar.trigger_logic.v1", MakeTestMeta(), bad_calib,
      R"({"trigger_chambers_min":3,"fired_strips_min":1,"window_ticks":16,"deadtime_ticks":0})",
      doc_tree, err));

  CalibrationCertificate bad_diag{};
  bad_diag.method.solver = "TestSolver";
  bad_diag.method.core_git_sha = "abcdef1";
  bad_diag.diagnostics_json = R"({"quality_grade":"PASS","huge":999999999999999999999999999999})";
  ConditionDocument doc_diag;
  CHECK_FALSE(ConditionDocument::FromJsonTreeString(
      "planar.trigger_logic", "planar.trigger_logic.v1", MakeTestMeta(), bad_diag,
      R"({"trigger_chambers_min":3,"fired_strips_min":1,"window_ticks":16,"deadtime_ticks":0})",
      doc_diag, err));

  const std::string env_calib_big = R"json({
    "format": "muon.condition.v1",
    "condition_type": "planar.trigger_logic",
    "schema_id": "planar.trigger_logic.v1",
    "meta": {
      "author": "Tester",
      "created_utc": "2026-12-22T08:00:00Z",
      "detector_model": "mm-planar-3c6v-400",
      "pedigree": "CALIBRATED"
    },
    "calibration": {
      "inputs": { "source_runs": [], "upstream_conditions": {} },
      "method": {
        "solver": "TestSolver",
        "core_git_sha": "abcdef1",
        "solver_params": { "big": 999999999999999999999999999999 }
      },
      "diagnostics": { "quality_grade": "PASS", "residual_warnings": [] }
    },
    "params": {
      "trigger_chambers_min": 3,
      "fired_strips_min": 1,
      "window_ticks": 16,
      "deadtime_ticks": 0
    }
  })json";
  ConditionDocument doc_env;
  CHECK_FALSE(ConditionDocument::FromEnvelopeJsonString(env_calib_big, doc_env, err));

  const std::string toml_calib_big = R"toml(
format = "muon.condition.v1"
condition_type = "planar.trigger_logic"
schema_id = "planar.trigger_logic.v1"
[meta]
author = "Tester"
created_utc = "2026-12-22T08:00:00Z"
detector_model = "mm-planar-3c6v-400"
pedigree = "CALIBRATED"
[calibration.inputs]
source_runs = []
upstream_conditions = {}
[calibration.method]
solver = "TestSolver"
core_git_sha = "abcdef1"
solver_params = { big = 9007199254740992 }
[calibration.diagnostics]
quality_grade = "PASS"
residual_warnings = []
[params]
trigger_chambers_min = 3
fired_strips_min = 1
window_ticks = 16
deadtime_ticks = 0
)toml";
  ConditionDocument doc_toml;
  CHECK_FALSE(ParseCondToml(toml_calib_big, doc_toml, err));
}
