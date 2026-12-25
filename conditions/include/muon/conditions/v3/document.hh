#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/v3/types.hh"

// Forward-declare Apache Arrow C Data Interface structs so public headers stay free of nanoarrow.
struct ArrowSchema;
struct ArrowArray;

namespace muon::conditions::v3 {

struct ConditionMeta {
  std::string author{};
  std::string created_utc{};  // RFC 3339 trailing 'Z'
  std::string detector_model{};
  std::string pedigree{"CALIBRATED"};
  std::string label{};
  std::string description{};
  std::string notes{};
};

struct CalibrationSourceRun {
  std::string run_id{};
  std::vector<std::string> segment_files{};
  std::string sha256{};
};

struct CalibrationInputs {
  std::vector<CalibrationSourceRun> source_runs{};
  std::map<std::string, std::string> upstream_conditions{};  // condition_type -> sha256
};

struct CalibrationMethod {
  std::string solver{};
  std::string core_git_sha{};
  std::string solver_params_json{"{}"};
};

struct CalibrationCertificate {
  CalibrationInputs inputs{};
  CalibrationMethod method{};
  std::string diagnostics_json{"{}"};
  std::string quality_grade{};  // "", "PASS", "DEGRADED", "FAIL"
  std::vector<std::string> residual_warnings{};
};

// Canonical R1 in-memory condition document IR ([meta] + optional [calibration] + [params]).
// Holds either a JSON tree (jsoncons::ojson) or an Arrow table (nanoarrow) behind pImpl so zero
// third-party parser headers leak into public headers.
class ConditionDocument {
 public:
  ConditionDocument();
  ~ConditionDocument();

  ConditionDocument(const ConditionDocument& other);
  ConditionDocument& operator=(const ConditionDocument& other);
  ConditionDocument(ConditionDocument&& other) noexcept;
  ConditionDocument& operator=(ConditionDocument&& other) noexcept;

  [[nodiscard]] static bool FromJsonTreeString(
      std::string_view condition_type,
      std::string_view schema_id,
      ConditionMeta meta,
      std::optional<CalibrationCertificate> calibration,
      std::string_view params_json,
      ConditionDocument& out,
      std::string& error_out);

  [[nodiscard]] static bool FromEnvelopeJsonString(std::string_view envelope_json,
                                                   ConditionDocument& out,
                                                   std::string& error_out);

  // Takes ownership of `*in_schema` and `*in_array` via Arrow C Data move semantics.
  [[nodiscard]] static bool FromArrowCData(
      std::string_view condition_type,
      std::string_view schema_id,
      ConditionMeta meta,
      std::optional<CalibrationCertificate> calibration,
      std::string_view params_json,
      ArrowSchema* in_schema,
      ArrowArray* in_array,
      ConditionDocument& out,
      std::string& error_out);

  [[nodiscard]] bool IsValid() const noexcept;
  [[nodiscard]] const std::string& format() const noexcept;
  [[nodiscard]] const std::string& condition_type() const noexcept;
  [[nodiscard]] const std::string& schema_id() const noexcept;
  [[nodiscard]] ConditionReprKind repr_kind() const noexcept;

  [[nodiscard]] const ConditionMeta& meta() const noexcept;
  void set_meta(ConditionMeta meta);

  [[nodiscard]] const std::optional<CalibrationCertificate>& calibration() const noexcept;
  void set_calibration(std::optional<CalibrationCertificate> calibration);

  [[nodiscard]] bool ComputeParamsCanonicalSha256(std::string& sha256_out,
                                                  std::string& error_out) const;

  [[nodiscard]] bool ExportJsonTreeString(std::string& json_out, std::string& error_out) const;
  [[nodiscard]] bool ExportParamsJsonString(std::string& params_json_out,
                                            std::string& error_out) const;
  [[nodiscard]] bool ExportMetaJsonString(std::string& meta_json_out,
                                          std::string& error_out) const;
  [[nodiscard]] bool ExportCalibrationJsonString(std::string& calib_json_out,
                                                 std::string& error_out) const;

  // Exports an independent Arrow C Data view whose `ArrowArray::release` holds a heap-allocated
  // refcounted owner capsule so consumers outliving `this` remain memory-safe.
  [[nodiscard]] bool ExportArrowCData(ArrowSchema* out_schema,
                                      ArrowArray* out_array,
                                      std::string& error_out) const;

  [[nodiscard]] std::size_t ArrowRowCount() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// RFC 8785 (JCS) canonical JSON serializer & SHA-256 helpers (<charconv>, locale-free).
[[nodiscard]] bool CanonicalizeJcsJson(std::string_view json_text,
                                       std::string& jcs_out,
                                       std::string& error_out);

[[nodiscard]] bool Sha256Hex(std::string_view bytes, std::string& hex_out);

[[nodiscard]] bool ComputeParamsCanonicalSha256(const ConditionDocument& doc,
                                                std::string& sha256_out,
                                                std::string& error_out);

// Layer R0 formatters: `.cond.toml` (json_tree) and ECSV 1.0 `.cond.ecsv` (arrow_table).
[[nodiscard]] bool ParseCondToml(std::string_view toml_text,
                                 ConditionDocument& out,
                                 std::string& error_out);
[[nodiscard]] bool ParseCondTomlFile(const std::string& file_path,
                                     ConditionDocument& out,
                                     std::string& error_out);
[[nodiscard]] bool FormatCondToml(const ConditionDocument& doc,
                                  std::string& toml_out,
                                  std::string& error_out);

[[nodiscard]] bool ParseCondEcsv(std::string_view ecsv_text,
                                 ConditionDocument& out,
                                 std::string& error_out);
[[nodiscard]] bool ParseCondEcsvFile(const std::string& file_path,
                                     ConditionDocument& out,
                                     std::string& error_out);
[[nodiscard]] bool FormatCondEcsv(const ConditionDocument& doc,
                                  std::string& ecsv_out,
                                  std::string& error_out);

[[nodiscard]] bool ParseConditionFile(const std::string& file_path,
                                      ConditionDocument& out,
                                      std::string& error_out);

// Inline SQLite `cond_payloads` BLOB codecs (`json` / `json.zst` / `arrow.zst`).
[[nodiscard]] bool EncodeDbPayload(const ConditionDocument& doc,
                                   PayloadFormat format,
                                   std::string& encoded_blob_out,
                                   std::size_t& uncompressed_bytes_out,
                                   std::string& error_out);

[[nodiscard]] bool DecodeDbPayload(std::string_view condition_type,
                                   std::string_view schema_id,
                                   PayloadFormat format,
                                   std::string_view encoded_blob,
                                   std::string_view meta_json,
                                   std::string_view calibration_json,
                                   ConditionDocument& doc_out,
                                   std::string& error_out);

// Embedded Draft 2020-12 JSON Schema & SQLite v3 DDL accessors.
[[nodiscard]] std::optional<std::string_view> LookupEmbeddedSchema(
    std::string_view rel_path) noexcept;
[[nodiscard]] std::string_view EmbeddedConditionsDbV3SchemaSql() noexcept;

[[nodiscard]] bool ValidateEnvelopeAgainstEmbeddedSchema(std::string_view envelope_json,
                                                         std::string& error_out);
[[nodiscard]] bool ValidateDocumentAgainstEmbeddedSchema(const ConditionDocument& doc,
                                                         std::string& error_out);

}  // namespace muon::conditions::v3
