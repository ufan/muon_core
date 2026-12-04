#pragma once

#include <memory>
#include <string>
#include <string_view>

namespace muon::conditions {

// Draft 2020-12 JSON Schema validator backed by vendored jsoncons::jsonschema.
// All jsoncons headers are strictly isolated behind pImpl in schema_validator.cc so the
// template compilation cost is paid once and zero third_party headers leak publicly.
class SchemaValidator {
 public:
  // `contracts_root` is the local directory corresponding to `https://muon.local/contracts/`.
  explicit SchemaValidator(std::string contracts_root);
  ~SchemaValidator();

  SchemaValidator(SchemaValidator&&) noexcept;
  SchemaValidator& operator=(SchemaValidator&&) noexcept;
  SchemaValidator(const SchemaValidator&) = delete;
  SchemaValidator& operator=(const SchemaValidator&) = delete;

  [[nodiscard]] const std::string& contracts_root() const noexcept;

  // Validates `json_text` against `<contracts_root>/<schema_rel_path>` (Draft 2020-12).
  // Only local URIs under `https://muon.local/contracts/` are resolved; external/network
  // fetches are unconditionally rejected.
  [[nodiscard]] bool ValidateJsonString(std::string_view schema_rel_path,
                                        std::string_view json_text,
                                        std::string& error_out) const;

  // Reads a JSON file from disk and validates it against `<contracts_root>/<schema_rel_path>`.
  [[nodiscard]] bool ValidateJsonFile(std::string_view schema_rel_path,
                                      const std::string& json_file_path,
                                      std::string& error_out) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::conditions
