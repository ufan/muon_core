#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "muon/component/types.hh"

namespace muon::component {

/// Validates a JSON object instance against a Draft 2020-12 JSON Schema string.
/// Empty `json_schema` is treated as unrestricted (returns true with no diagnostics).
[[nodiscard]] bool ValidateJsonParams(std::string_view json_schema,
                                      std::string_view instance_json,
                                      std::string_view subject_id,
                                      std::vector<Diagnostic>& diagnostics_out);

/// Converts flat string-encoded parameter maps (e.g., `StageParamMap` or proto `map<string, string>`)
/// using property types declared in `json_schema` and validates against the Draft 2020-12 schema.
[[nodiscard]] bool ValidateStringMapParams(
    std::string_view json_schema,
    const std::unordered_map<std::string, std::string>& raw_params,
    std::string_view subject_id,
    std::vector<Diagnostic>& diagnostics_out);

/// Parses a TOML snippet/document and validates its object representation against `json_schema`.
[[nodiscard]] bool ValidateTomlParams(std::string_view json_schema,
                                      std::string_view toml_text,
                                      std::string_view subject_id,
                                      std::vector<Diagnostic>& diagnostics_out);

}  // namespace muon::component
