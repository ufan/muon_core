#include "muon/conditions/v3/document.hh"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <nanoarrow/nanoarrow.hpp>
#include <nanoarrow/nanoarrow_ipc.hpp>
#include <zstd.h>

namespace muon::conditions::v3 {
namespace detail {

bool FormatJcsDouble(double d, std::string& out, std::string& error_out);
bool SerializeJcsString(std::string_view s, std::string& out, std::string& error_out);

struct ArrowTableHolder {
  nanoarrow::UniqueSchema schema;
  nanoarrow::UniqueArray array;
};

namespace {

bool IsValidUtf8(std::string_view s) noexcept {
  std::size_t i = 0U;
  while (i < s.size()) {
    const unsigned char b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80U) {
      i += 1U;
    } else if ((b0 & 0xE0U) == 0xC0U) {
      if (i + 1U >= s.size() || (static_cast<unsigned char>(s[i + 1U]) & 0xC0U) != 0x80U) {
        return false;
      }
      const std::uint32_t cp =
          ((static_cast<std::uint32_t>(b0 & 0x1FU)) << 6U) |
          (static_cast<unsigned char>(s[i + 1U]) & 0x3FU);
      if (cp < 0x80U) return false;
      i += 2U;
    } else if ((b0 & 0xF0U) == 0xE0U) {
      if (i + 2U >= s.size() ||
          (static_cast<unsigned char>(s[i + 1U]) & 0xC0U) != 0x80U ||
          (static_cast<unsigned char>(s[i + 2U]) & 0xC0U) != 0x80U) {
        return false;
      }
      const std::uint32_t cp =
          ((static_cast<std::uint32_t>(b0 & 0x0FU)) << 12U) |
          ((static_cast<std::uint32_t>(static_cast<unsigned char>(s[i + 1U]) & 0x3FU)) << 6U) |
          (static_cast<unsigned char>(s[i + 2U]) & 0x3FU);
      if (cp < 0x800U || (cp >= 0xD800U && cp <= 0xDFFFU)) return false;
      i += 3U;
    } else if ((b0 & 0xF8U) == 0xF0U) {
      if (i + 3U >= s.size() ||
          (static_cast<unsigned char>(s[i + 1U]) & 0xC0U) != 0x80U ||
          (static_cast<unsigned char>(s[i + 2U]) & 0xC0U) != 0x80U ||
          (static_cast<unsigned char>(s[i + 3U]) & 0xC0U) != 0x80U) {
        return false;
      }
      const std::uint32_t cp =
          ((static_cast<std::uint32_t>(b0 & 0x07U)) << 18U) |
          ((static_cast<std::uint32_t>(static_cast<unsigned char>(s[i + 1U]) & 0x3FU)) << 12U) |
          ((static_cast<std::uint32_t>(static_cast<unsigned char>(s[i + 2U]) & 0x3FU)) << 6U) |
          (static_cast<unsigned char>(s[i + 3U]) & 0x3FU);
      if (cp < 0x10000U || cp > 0x10FFFFU) return false;
      i += 4U;
    } else {
      return false;
    }
  }
  return true;
}

bool EcsvTypeToArrowType(std::string_view ecsv_type, ArrowType& arrow_type_out) noexcept {
  if (ecsv_type == "uint8") {
    arrow_type_out = NANOARROW_TYPE_UINT8;
    return true;
  }
  if (ecsv_type == "int8") {
    arrow_type_out = NANOARROW_TYPE_INT8;
    return true;
  }
  if (ecsv_type == "uint16") {
    arrow_type_out = NANOARROW_TYPE_UINT16;
    return true;
  }
  if (ecsv_type == "int16") {
    arrow_type_out = NANOARROW_TYPE_INT16;
    return true;
  }
  if (ecsv_type == "uint32") {
    arrow_type_out = NANOARROW_TYPE_UINT32;
    return true;
  }
  if (ecsv_type == "int32") {
    arrow_type_out = NANOARROW_TYPE_INT32;
    return true;
  }
  if (ecsv_type == "uint64") {
    arrow_type_out = NANOARROW_TYPE_UINT64;
    return true;
  }
  if (ecsv_type == "int64") {
    arrow_type_out = NANOARROW_TYPE_INT64;
    return true;
  }
  if (ecsv_type == "float32" || ecsv_type == "float") {
    arrow_type_out = NANOARROW_TYPE_FLOAT;
    return true;
  }
  if (ecsv_type == "float64" || ecsv_type == "double") {
    arrow_type_out = NANOARROW_TYPE_DOUBLE;
    return true;
  }
  if (ecsv_type == "bool") {
    arrow_type_out = NANOARROW_TYPE_BOOL;
    return true;
  }
  if (ecsv_type == "string") {
    arrow_type_out = NANOARROW_TYPE_STRING;
    return true;
  }
  return false;
}

const char* ArrowTypeToEcsvType(ArrowType arrow_type) noexcept {
  switch (arrow_type) {
    case NANOARROW_TYPE_UINT8:
      return "uint8";
    case NANOARROW_TYPE_INT8:
      return "int8";
    case NANOARROW_TYPE_UINT16:
      return "uint16";
    case NANOARROW_TYPE_INT16:
      return "int16";
    case NANOARROW_TYPE_UINT32:
      return "uint32";
    case NANOARROW_TYPE_INT32:
      return "int32";
    case NANOARROW_TYPE_UINT64:
      return "uint64";
    case NANOARROW_TYPE_INT64:
      return "int64";
    case NANOARROW_TYPE_FLOAT:
      return "float32";
    case NANOARROW_TYPE_DOUBLE:
      return "float64";
    case NANOARROW_TYPE_BOOL:
      return "bool";
    case NANOARROW_TYPE_STRING:
    case NANOARROW_TYPE_LARGE_STRING:
      return "string";
    default:
      return nullptr;
  }
}

struct ChildArrayCapsule {
  std::shared_ptr<const ArrowTableHolder> owner;
};

struct RootArrayCapsule {
  std::shared_ptr<const ArrowTableHolder> owner;
  std::vector<ArrowArray> children;
  std::vector<ArrowArray*> child_ptrs;
};

void ReleaseChildArrayCapsule(ArrowArray* array) {
  if (array == nullptr || array->release == nullptr) {
    return;
  }
  auto* capsule = static_cast<ChildArrayCapsule*>(array->private_data);
  array->release = nullptr;
  array->private_data = nullptr;
  delete capsule;
}

void ReleaseRootArrayCapsule(ArrowArray* array) {
  if (array == nullptr || array->release == nullptr) {
    return;
  }
  auto* capsule = static_cast<RootArrayCapsule*>(array->private_data);
  array->release = nullptr;
  array->private_data = nullptr;
  if (capsule != nullptr) {
    for (auto& child : capsule->children) {
      if (child.release != nullptr) {
        child.release(&child);
      }
    }
    delete capsule;
  }
}

std::string_view TrimCr(std::string_view sv) noexcept {
  if (!sv.empty() && sv.back() == '\r') {
    sv.remove_suffix(1U);
  }
  return sv;
}

std::string_view TrimAsciiSpace(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
    sv.remove_prefix(1U);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
    sv.remove_suffix(1U);
  }
  return sv;
}

bool SplitCsvRow(std::string_view line,
                 std::vector<std::string>& fields_out,
                 std::string& error_out) {
  fields_out.clear();
  std::size_t i = 0U;
  while (true) {
    if (i < line.size() && line[i] == '"') {
      ++i;
      std::string val;
      bool closed = false;
      while (i < line.size()) {
        if (line[i] == '"') {
          if (i + 1U < line.size() && line[i + 1U] == '"') {
            val.push_back('"');
            i += 2U;
          } else {
            ++i;
            closed = true;
            break;
          }
        } else {
          val.push_back(line[i]);
          ++i;
        }
      }
      if (!closed) {
        error_out = "unterminated quoted CSV field in ECSV row";
        return false;
      }
      fields_out.push_back(std::move(val));
      if (i == line.size()) {
        break;
      }
      if (line[i] != ',') {
        error_out = "expected ',' after closing quote in ECSV row";
        return false;
      }
      ++i;
    } else {
      const std::size_t comma = line.find(',', i);
      if (comma == std::string_view::npos) {
        fields_out.emplace_back(line.substr(i));
        break;
      }
      fields_out.emplace_back(line.substr(i, comma - i));
      i = comma + 1U;
    }
  }
  return true;
}

void AppendCsvEscapedField(std::string_view sv, std::string& out) {
  const bool needs_quote = sv.find_first_of(",\"\n\r") != std::string_view::npos;
  if (!needs_quote) {
    out.append(sv);
    return;
  }
  out.push_back('"');
  for (char c : sv) {
    if (c == '"') {
      out.push_back('"');
    }
    out.push_back(c);
  }
  out.push_back('"');
}

template <typename IntT>
bool ParseExactInt(std::string_view sv, IntT& out) noexcept {
  sv = TrimAsciiSpace(sv);
  if (sv.empty()) {
    return false;
  }
  IntT val{};
  const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), val);
  if (res.ec != std::errc() || res.ptr != sv.data() + sv.size()) {
    return false;
  }
  out = val;
  return true;
}

bool ParseExactDouble(std::string_view sv, double& out) noexcept {
  sv = TrimAsciiSpace(sv);
  if (sv.empty()) {
    return false;
  }
  double val = 0.0;
  const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), val);
  if (res.ec != std::errc() || res.ptr != sv.data() + sv.size() || !std::isfinite(val)) {
    return false;
  }
  out = val;
  return true;
}

bool ParseExactBool(std::string_view sv, bool& out) noexcept {
  sv = TrimAsciiSpace(sv);
  if (sv == "true" || sv == "True" || sv == "TRUE" || sv == "1") {
    out = true;
    return true;
  }
  if (sv == "false" || sv == "False" || sv == "FALSE" || sv == "0") {
    out = false;
    return true;
  }
  return false;
}

bool CompressZstdBytes(std::string_view input,
                       std::string& out,
                       std::string& error_out,
                       int level = ZSTD_CLEVEL_DEFAULT) {
  out.clear();
  const std::size_t bound = ZSTD_compressBound(input.size());
  if (ZSTD_isError(bound) != 0U) {
    error_out = std::string("ZSTD_compressBound failed: ") + ZSTD_getErrorName(bound);
    return false;
  }
  out.resize(bound);
  const std::size_t written =
      ZSTD_compress(out.data(), out.size(), input.data(), input.size(), level);
  if (ZSTD_isError(written) != 0U) {
    out.clear();
    error_out = std::string("ZSTD_compress failed: ") + ZSTD_getErrorName(written);
    return false;
  }
  out.resize(written);
  return true;
}

bool DecompressZstdBytes(std::string_view compressed,
                         std::string& out,
                         std::string& error_out,
                         std::size_t max_output_bytes = 64U * 1024U * 1024U) {
  out.clear();
  if (compressed.empty()) {
    error_out = "empty Zstd payload";
    return false;
  }
  const unsigned long long content_size =
      ZSTD_getFrameContentSize(compressed.data(), compressed.size());
  if (content_size == ZSTD_CONTENTSIZE_ERROR) {
    error_out = "invalid Zstd frame header";
    return false;
  }
  if (content_size != ZSTD_CONTENTSIZE_UNKNOWN) {
    if (content_size > static_cast<unsigned long long>(max_output_bytes)) {
      error_out = "Zstd decompressed size exceeds limit";
      return false;
    }
    out.resize(static_cast<std::size_t>(content_size));
    const std::size_t rc =
        ZSTD_decompress(out.data(), out.size(), compressed.data(), compressed.size());
    if (ZSTD_isError(rc) != 0U) {
      out.clear();
      error_out = std::string("ZSTD_decompress failed: ") + ZSTD_getErrorName(rc);
      return false;
    }
    out.resize(rc);
    return true;
  }

  ZSTD_DStream* dstream = ZSTD_createDStream();
  if (dstream == nullptr) {
    error_out = "ZSTD_createDStream failed";
    return false;
  }
  if (ZSTD_isError(ZSTD_initDStream(dstream)) != 0U) {
    ZSTD_freeDStream(dstream);
    error_out = "ZSTD_initDStream failed";
    return false;
  }
  std::vector<char> chunk(ZSTD_DStreamOutSize());
  ZSTD_inBuffer in_buf{compressed.data(), compressed.size(), 0};
  std::size_t last_rc = 1;
  while (in_buf.pos < in_buf.size || last_rc != 0) {
    ZSTD_outBuffer out_buf{chunk.data(), chunk.size(), 0};
    last_rc = ZSTD_decompressStream(dstream, &out_buf, &in_buf);
    if (ZSTD_isError(last_rc) != 0U) {
      ZSTD_freeDStream(dstream);
      out.clear();
      error_out = std::string("ZSTD_decompressStream failed: ") + ZSTD_getErrorName(last_rc);
      return false;
    }
    if (out.size() + out_buf.pos > max_output_bytes) {
      ZSTD_freeDStream(dstream);
      out.clear();
      error_out = "Zstd streaming output exceeds limit";
      return false;
    }
    out.append(chunk.data(), out_buf.pos);
    if (out_buf.pos == 0 && in_buf.pos == in_buf.size && last_rc != 0) {
      ZSTD_freeDStream(dstream);
      out.clear();
      error_out = "truncated Zstd frame";
      return false;
    }
  }
  ZSTD_freeDStream(dstream);
  return true;
}

bool FormatScalarJcsOrCsv(const ArrowArrayView* col_view,
                          ArrowType arrow_type,
                          std::int64_t row_idx,
                          bool json_quote_strings,
                          std::string& out,
                          std::string& error_out) {
  if (ArrowArrayViewIsNull(col_view, row_idx) != 0) {
    error_out = "arrow_table contains forbidden null cell";
    return false;
  }
  switch (arrow_type) {
    case NANOARROW_TYPE_UINT8:
    case NANOARROW_TYPE_UINT16:
    case NANOARROW_TYPE_UINT32:
    case NANOARROW_TYPE_UINT64: {
      const std::uint64_t uv = ArrowArrayViewGetUIntUnsafe(col_view, row_idx);
      char buf[32]{};
      const auto res = std::to_chars(buf, buf + sizeof(buf), uv);
      out.append(buf, static_cast<std::size_t>(res.ptr - buf));
      return true;
    }
    case NANOARROW_TYPE_INT8:
    case NANOARROW_TYPE_INT16:
    case NANOARROW_TYPE_INT32:
    case NANOARROW_TYPE_INT64: {
      const std::int64_t iv = ArrowArrayViewGetIntUnsafe(col_view, row_idx);
      char buf[32]{};
      const auto res = std::to_chars(buf, buf + sizeof(buf), iv);
      out.append(buf, static_cast<std::size_t>(res.ptr - buf));
      return true;
    }
    case NANOARROW_TYPE_FLOAT:
    case NANOARROW_TYPE_DOUBLE: {
      const double dv = ArrowArrayViewGetDoubleUnsafe(col_view, row_idx);
      return FormatJcsDouble(dv, out, error_out);
    }
    case NANOARROW_TYPE_BOOL: {
      const std::int64_t bv = ArrowArrayViewGetIntUnsafe(col_view, row_idx);
      out += (bv != 0 ? "true" : "false");
      return true;
    }
    case NANOARROW_TYPE_STRING:
    case NANOARROW_TYPE_LARGE_STRING: {
      const ArrowStringView sv = ArrowArrayViewGetStringUnsafe(col_view, row_idx);
      const std::string_view text(sv.data != nullptr ? sv.data : "",
                                  static_cast<std::size_t>(std::max<int64_t>(0, sv.size_bytes)));
      if (!IsValidUtf8(text)) {
        error_out = "invalid UTF-8 in arrow_table string cell";
        return false;
      }
      if (json_quote_strings) {
        return SerializeJcsString(text, out, error_out);
      }
      AppendCsvEscapedField(text, out);
      return true;
    }
    default:
      error_out = "unsupported Arrow column type in ECSV codec";
      return false;
  }
}

int CompareArrowCell(const ArrowArrayView* col_view,
                     ArrowType arrow_type,
                     std::int64_t lhs_row,
                     std::int64_t rhs_row) noexcept {
  switch (arrow_type) {
    case NANOARROW_TYPE_UINT8:
    case NANOARROW_TYPE_UINT16:
    case NANOARROW_TYPE_UINT32:
    case NANOARROW_TYPE_UINT64: {
      const auto a = ArrowArrayViewGetUIntUnsafe(col_view, lhs_row);
      const auto b = ArrowArrayViewGetUIntUnsafe(col_view, rhs_row);
      return (a < b) ? -1 : ((a > b) ? 1 : 0);
    }
    case NANOARROW_TYPE_INT8:
    case NANOARROW_TYPE_INT16:
    case NANOARROW_TYPE_INT32:
    case NANOARROW_TYPE_INT64:
    case NANOARROW_TYPE_BOOL: {
      const auto a = ArrowArrayViewGetIntUnsafe(col_view, lhs_row);
      const auto b = ArrowArrayViewGetIntUnsafe(col_view, rhs_row);
      return (a < b) ? -1 : ((a > b) ? 1 : 0);
    }
    case NANOARROW_TYPE_FLOAT:
    case NANOARROW_TYPE_DOUBLE: {
      const double a = ArrowArrayViewGetDoubleUnsafe(col_view, lhs_row);
      const double b = ArrowArrayViewGetDoubleUnsafe(col_view, rhs_row);
      return (a < b) ? -1 : ((a > b) ? 1 : 0);
    }
    case NANOARROW_TYPE_STRING:
    case NANOARROW_TYPE_LARGE_STRING: {
      const ArrowStringView a = ArrowArrayViewGetStringUnsafe(col_view, lhs_row);
      const ArrowStringView b = ArrowArrayViewGetStringUnsafe(col_view, rhs_row);
      const std::string_view sa(a.data != nullptr ? a.data : "",
                                static_cast<std::size_t>(std::max<int64_t>(0, a.size_bytes)));
      const std::string_view sb(b.data != nullptr ? b.data : "",
                                static_cast<std::size_t>(std::max<int64_t>(0, b.size_bytes)));
      if (sa < sb) return -1;
      if (sa > sb) return 1;
      return 0;
    }
    default:
      return 0;
  }
}

bool ExtractSchemaColumns(const ArrowSchema* schema,
                          std::vector<std::string>& col_names_out,
                          std::vector<ArrowType>& col_types_out,
                          std::string& error_out) {
  col_names_out.clear();
  col_types_out.clear();
  if (schema == nullptr || schema->release == nullptr) {
    error_out = "null or released ArrowSchema";
    return false;
  }
  ArrowSchemaView root_view{};
  ArrowError err{};
  if (ArrowSchemaViewInit(&root_view, schema, &err) != NANOARROW_OK ||
      root_view.type != NANOARROW_TYPE_STRUCT) {
    error_out = std::string("expected Arrow STRUCT schema: ") + ArrowErrorMessage(&err);
    return false;
  }
  const int64_t ncols = schema->n_children;
  col_names_out.reserve(static_cast<std::size_t>(ncols));
  col_types_out.reserve(static_cast<std::size_t>(ncols));
  for (int64_t c = 0; c < ncols; ++c) {
    const ArrowSchema* child = schema->children[c];
    if (child == nullptr || child->name == nullptr || *child->name == '\0') {
      error_out = "ArrowSchema column missing name";
      return false;
    }
    ArrowSchemaView cview{};
    if (ArrowSchemaViewInit(&cview, child, &err) != NANOARROW_OK) {
      error_out = std::string("ArrowSchemaViewInit failed: ") + ArrowErrorMessage(&err);
      return false;
    }
    if (ArrowTypeToEcsvType(cview.type) == nullptr) {
      error_out = std::string("unsupported Arrow column type for column ") + child->name;
      return false;
    }
    col_names_out.emplace_back(child->name);
    col_types_out.push_back(cview.type);
  }
  return true;
}

bool ParseJsonMetaAndCalib(const jsoncons::ojson& env_obj,
                           ConditionMeta& meta_out,
                           std::optional<CalibrationCertificate>& calib_out,
                           std::string& error_out) {
  if (!env_obj.contains("meta") || !env_obj["meta"].is_object()) {
    error_out = "ECSV header missing envelope [meta] object";
    return false;
  }
  const auto& m = env_obj["meta"];
  auto get_str = [](const jsoncons::ojson& obj, const char* key) -> std::string {
    if (obj.contains(key) && obj[key].is_string()) {
      return obj[key].as_string();
    }
    return {};
  };
  meta_out.author = get_str(m, "author");
  meta_out.created_utc = get_str(m, "created_utc");
  meta_out.detector_model = get_str(m, "detector_model");
  meta_out.pedigree = m.contains("pedigree") && m["pedigree"].is_string()
                          ? m["pedigree"].as_string()
                          : std::string("CALIBRATED");
  meta_out.label = get_str(m, "label");
  meta_out.description = get_str(m, "description");
  meta_out.notes = get_str(m, "notes");

  calib_out.reset();
  if (env_obj.contains("calibration")) {
    const auto& c = env_obj["calibration"];
    if (!c.is_object()) {
      error_out = "ECSV header [calibration] must be an object";
      return false;
    }
    CalibrationCertificate cert{};
    if (c.contains("inputs") && c["inputs"].is_object()) {
      const auto& inp = c["inputs"];
      if (inp.contains("source_runs") && inp["source_runs"].is_array()) {
        for (const auto& sr : inp["source_runs"].array_range()) {
          CalibrationSourceRun r{};
          r.run_id = get_str(sr, "run_id");
          r.sha256 = get_str(sr, "sha256");
          if (sr.contains("segment_files") && sr["segment_files"].is_array()) {
            for (const auto& sf : sr["segment_files"].array_range()) {
              if (sf.is_string()) {
                r.segment_files.push_back(sf.as_string());
              }
            }
          }
          cert.inputs.source_runs.push_back(std::move(r));
        }
      }
      if (inp.contains("upstream_conditions") && inp["upstream_conditions"].is_object()) {
        for (const auto& kv : inp["upstream_conditions"].object_range()) {
          if (kv.value().is_string()) {
            cert.inputs.upstream_conditions[kv.key()] = kv.value().as_string();
          }
        }
      }
    }
    if (c.contains("method") && c["method"].is_object()) {
      const auto& meth = c["method"];
      cert.method.solver = get_str(meth, "solver");
      cert.method.core_git_sha = get_str(meth, "core_git_sha");
      if (meth.contains("solver_params")) {
        std::string sp_json;
        meth["solver_params"].dump(sp_json);
        cert.method.solver_params_json = std::move(sp_json);
      }
    }
    if (c.contains("diagnostics") && c["diagnostics"].is_object()) {
      const auto& diag = c["diagnostics"];
      cert.quality_grade = get_str(diag, "quality_grade");
      if (diag.contains("residual_warnings") && diag["residual_warnings"].is_array()) {
        for (const auto& w : diag["residual_warnings"].array_range()) {
          if (w.is_string()) {
            cert.residual_warnings.push_back(w.as_string());
          }
        }
      }
      std::string diag_json;
      diag.dump(diag_json);
      cert.diagnostics_json = std::move(diag_json);
    }
    calib_out = std::move(cert);
  }
  return true;
}

}  // namespace

bool CreateArrowTableHolder(ArrowSchema* in_schema,
                            ArrowArray* in_array,
                            std::shared_ptr<const ArrowTableHolder>& out,
                            std::string& error_out) {
  out.reset();
  if (in_schema == nullptr || in_array == nullptr || in_schema->release == nullptr ||
      in_array->release == nullptr) {
    if (in_schema != nullptr && in_schema->release != nullptr) {
      in_schema->release(in_schema);
    }
    if (in_array != nullptr && in_array->release != nullptr) {
      in_array->release(in_array);
    }
    error_out = "FromArrowCData requires non-null valid ArrowSchema and ArrowArray";
    return false;
  }

  auto holder = std::make_shared<ArrowTableHolder>();
  ArrowSchemaMove(in_schema, holder->schema.get());
  ArrowArrayMove(in_array, holder->array.get());

  std::vector<std::string> col_names;
  std::vector<ArrowType> col_types;
  if (!ExtractSchemaColumns(holder->schema.get(), col_names, col_types, error_out)) {
    return false;
  }

  nanoarrow::UniqueArrayView view;
  ArrowError err{};
  if (ArrowArrayViewInitFromSchema(view.get(), holder->schema.get(), &err) != NANOARROW_OK ||
      ArrowArrayViewSetArray(view.get(), holder->array.get(), &err) != NANOARROW_OK) {
    error_out = std::string("ArrowArray validation failed: ") + ArrowErrorMessage(&err);
    return false;
  }
  if (ArrowArrayViewValidate(view.get(), NANOARROW_VALIDATION_LEVEL_DEFAULT, &err) !=
      NANOARROW_OK) {
    error_out = std::string("ArrowArrayViewValidate failed: ") + ArrowErrorMessage(&err);
    return false;
  }

  out = std::move(holder);
  return true;
}

bool ExportArrowTableHolderCData(const std::shared_ptr<const ArrowTableHolder>& holder,
                                 ArrowSchema* out_schema,
                                 ArrowArray* out_array,
                                 std::string& error_out) {
  if (!holder || out_schema == nullptr || out_array == nullptr) {
    error_out = "ExportArrowCData invalid argument or non-arrow document";
    return false;
  }
  std::memset(out_schema, 0, sizeof(ArrowSchema));
  std::memset(out_array, 0, sizeof(ArrowArray));

  if (ArrowSchemaDeepCopy(holder->schema.get(), out_schema) != NANOARROW_OK) {
    error_out = "ArrowSchemaDeepCopy failed";
    return false;
  }

  const ArrowArray* src = holder->array.get();
  auto* capsule = new RootArrayCapsule();
  capsule->owner = holder;
  capsule->children.resize(static_cast<std::size_t>(src->n_children));
  capsule->child_ptrs.resize(static_cast<std::size_t>(src->n_children), nullptr);

  for (int64_t i = 0; i < src->n_children; ++i) {
    const ArrowArray* sc = src->children[i];
    ArrowArray& dst_c = capsule->children[static_cast<std::size_t>(i)];
    dst_c = *sc;
    dst_c.private_data = new ChildArrayCapsule{holder};
    dst_c.release = &ReleaseChildArrayCapsule;
    capsule->child_ptrs[static_cast<std::size_t>(i)] = &dst_c;
  }

  *out_array = *src;
  out_array->children =
      capsule->child_ptrs.empty() ? nullptr : capsule->child_ptrs.data();
  out_array->private_data = capsule;
  out_array->release = &ReleaseRootArrayCapsule;
  return true;
}

std::size_t ArrowTableHolderRowCount(const std::shared_ptr<const ArrowTableHolder>& holder) noexcept {
  if (!holder || holder->array->release == nullptr || holder->array->length < 0) {
    return 0U;
  }
  return static_cast<std::size_t>(holder->array->length);
}

bool BuildCanonicalArrowTableHashInput(const ConditionDocument& doc,
                                       std::string& canonical_out,
                                       std::string& error_out) {
  canonical_out.clear();
  ArrowSchema raw_schema{};
  ArrowArray raw_array{};
  if (!doc.ExportArrowCData(&raw_schema, &raw_array, error_out)) {
    return false;
  }
  nanoarrow::UniqueSchema schema;
  nanoarrow::UniqueArray array;
  ArrowSchemaMove(&raw_schema, schema.get());
  ArrowArrayMove(&raw_array, array.get());

  std::vector<std::string> col_names;
  std::vector<ArrowType> col_types;
  if (!ExtractSchemaColumns(schema.get(), col_names, col_types, error_out)) {
    return false;
  }

  nanoarrow::UniqueArrayView view;
  ArrowError err{};
  if (ArrowArrayViewInitFromSchema(view.get(), schema.get(), &err) != NANOARROW_OK ||
      ArrowArrayViewSetArray(view.get(), array.get(), &err) != NANOARROW_OK) {
    error_out = std::string("ArrowArrayView init failed: ") + ArrowErrorMessage(&err);
    return false;
  }

  std::string params_json;
  if (!doc.ExportParamsJsonString(params_json, error_out)) {
    return false;
  }

  try {
    jsoncons::ojson datatype_arr(jsoncons::json_array_arg);
    for (std::size_t c = 0; c < col_names.size(); ++c) {
      jsoncons::ojson col_obj(jsoncons::json_object_arg);
      col_obj.insert_or_assign("name", col_names[c]);
      col_obj.insert_or_assign("datatype", ArrowTypeToEcsvType(col_types[c]));
      datatype_arr.push_back(std::move(col_obj));
    }

    jsoncons::ojson hdr_obj(jsoncons::json_object_arg);
    hdr_obj.insert_or_assign("format", doc.format());
    hdr_obj.insert_or_assign("condition_type", doc.condition_type());
    hdr_obj.insert_or_assign("schema_id", doc.schema_id());
    hdr_obj.insert_or_assign("datatype", std::move(datatype_arr));
    hdr_obj.insert_or_assign("params", jsoncons::ojson::parse(params_json));

    std::string hdr_raw;
    hdr_obj.dump(hdr_raw);
    std::string hdr_jcs;
    if (!CanonicalizeJcsJson(hdr_raw, hdr_jcs, error_out)) {
      return false;
    }

    canonical_out.reserve(hdr_jcs.size() + 64U + static_cast<std::size_t>(array->length) * 32U);
    canonical_out += "# %ECSV 1.0\n# ---\n# ";
    canonical_out += hdr_jcs;
    canonical_out.push_back('\n');

    // Determine primary key columns for deterministic row sorting.
    std::vector<std::size_t> pk_cols;
    auto find_col = [&](std::string_view name) -> std::optional<std::size_t> {
      for (std::size_t c = 0; c < col_names.size(); ++c) {
        if (col_names[c] == name) return c;
      }
      return std::nullopt;
    };
    if (doc.condition_type() == "planar.channel_map") {
      for (const char* k : {"adm", "chip", "ch", "mux_idx"}) {
        if (auto idx = find_col(k)) pk_cols.push_back(*idx);
      }
    } else if (doc.condition_type() == "planar.pedestal" ||
               doc.condition_type() == "planar.trigger_threshold") {
      for (const char* k : {"adm", "chip", "ch"}) {
        if (auto idx = find_col(k)) pk_cols.push_back(*idx);
      }
    }
    if (pk_cols.empty()) {
      for (std::size_t c = 0; c < col_names.size(); ++c) {
        pk_cols.push_back(c);
      }
    }

    const int64_t nrows = array->length;
    std::vector<int64_t> order(static_cast<std::size_t>(nrows));
    for (int64_t r = 0; r < nrows; ++r) {
      order[static_cast<std::size_t>(r)] = r;
    }
    std::stable_sort(order.begin(), order.end(), [&](int64_t a, int64_t b) {
      for (const std::size_t c : pk_cols) {
        const int cmp = CompareArrowCell(view.get()->children[c], col_types[c], a, b);
        if (cmp != 0) {
          return cmp < 0;
        }
      }
      return false;
    });

    const std::size_t ncols = col_names.size();
    for (const int64_t r : order) {
      for (std::size_t c = 0; c < ncols; ++c) {
        if (c > 0U) {
          canonical_out.push_back(',');
        }
        if (!FormatScalarJcsOrCsv(view.get()->children[c], col_types[c], r, true, canonical_out,
                                  error_out)) {
          return false;
        }
      }
      canonical_out.push_back('\n');
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("BuildCanonicalArrowTableHashInput failed: ") + ex.what();
    return false;
  }
}

bool CheckArrowTableColumnAndRowValues(const ConditionDocument& doc,
                                       std::string_view schema_json_text,
                                       std::string& error_out) {
  ArrowSchema raw_schema{};
  ArrowArray raw_array{};
  if (!doc.ExportArrowCData(&raw_schema, &raw_array, error_out)) {
    return false;
  }
  nanoarrow::UniqueSchema schema;
  nanoarrow::UniqueArray array;
  ArrowSchemaMove(&raw_schema, schema.get());
  ArrowArrayMove(&raw_array, array.get());

  std::vector<std::string> col_names;
  std::vector<ArrowType> col_types;
  if (!ExtractSchemaColumns(schema.get(), col_names, col_types, error_out)) {
    return false;
  }

  nanoarrow::UniqueArrayView view;
  ArrowError err{};
  if (ArrowArrayViewInitFromSchema(view.get(), schema.get(), &err) != NANOARROW_OK ||
      ArrowArrayViewSetArray(view.get(), array.get(), &err) != NANOARROW_OK) {
    error_out = std::string("ArrowArrayView init failed: ") + ArrowErrorMessage(&err);
    return false;
  }

  try {
    const jsoncons::ojson sdoc = jsoncons::ojson::parse(schema_json_text);
    if (sdoc.contains("$defs") && sdoc["$defs"].contains("Row")) {
      const auto& row_def = sdoc["$defs"]["Row"];
      if (row_def.contains("required") && row_def["required"].is_array()) {
        for (const auto& req : row_def["required"].array_range()) {
          const std::string req_name = req.as_string();
          if (std::find(col_names.begin(), col_names.end(), req_name) == col_names.end()) {
            error_out = "arrow_table missing required column '" + req_name + "'";
            return false;
          }
        }
      }
      if (row_def.contains("properties") && row_def["properties"].is_object()) {
        const auto& props = row_def["properties"];
        for (std::size_t c = 0; c < col_names.size(); ++c) {
          if (!props.contains(col_names[c])) {
            error_out = "arrow_table has unexpected column '" + col_names[c] + "'";
            return false;
          }
          const auto& p = props[col_names[c]];
          const auto* cv = view.get()->children[c];
          for (int64_t r = 0; r < array->length; ++r) {
            if (ArrowArrayViewIsNull(cv, r) != 0) {
              error_out = "arrow_table cell (" + col_names[c] + ", row " + std::to_string(r) +
                          ") is null";
              return false;
            }
            if (col_types[c] == NANOARROW_TYPE_UINT8 || col_types[c] == NANOARROW_TYPE_UINT16 ||
                col_types[c] == NANOARROW_TYPE_UINT32 || col_types[c] == NANOARROW_TYPE_UINT64) {
              const auto uv = ArrowArrayViewGetUIntUnsafe(cv, r);
              if (p.contains("minimum") &&
                  static_cast<double>(uv) < p["minimum"].as_double()) {
                error_out = "arrow_table column '" + col_names[c] + "' below minimum";
                return false;
              }
              if (p.contains("maximum") &&
                  static_cast<double>(uv) > p["maximum"].as_double()) {
                error_out = "arrow_table column '" + col_names[c] + "' exceeds maximum";
                return false;
              }
            } else if (col_types[c] == NANOARROW_TYPE_INT8 ||
                       col_types[c] == NANOARROW_TYPE_INT16 ||
                       col_types[c] == NANOARROW_TYPE_INT32 ||
                       col_types[c] == NANOARROW_TYPE_INT64) {
              const auto iv = ArrowArrayViewGetIntUnsafe(cv, r);
              if (p.contains("minimum") &&
                  static_cast<double>(iv) < p["minimum"].as_double()) {
                error_out = "arrow_table column '" + col_names[c] + "' below minimum";
                return false;
              }
              if (p.contains("maximum") &&
                  static_cast<double>(iv) > p["maximum"].as_double()) {
                error_out = "arrow_table column '" + col_names[c] + "' exceeds maximum";
                return false;
              }
            } else if (col_types[c] == NANOARROW_TYPE_FLOAT ||
                       col_types[c] == NANOARROW_TYPE_DOUBLE) {
              const double dv = ArrowArrayViewGetDoubleUnsafe(cv, r);
              if (!std::isfinite(dv)) {
                error_out = "arrow_table column '" + col_names[c] + "' contains NaN/Inf";
                return false;
              }
              if (p.contains("minimum") && dv < p["minimum"].as_double()) {
                error_out = "arrow_table column '" + col_names[c] + "' below minimum";
                return false;
              }
              if (p.contains("maximum") && dv > p["maximum"].as_double()) {
                error_out = "arrow_table column '" + col_names[c] + "' exceeds maximum";
                return false;
              }
            } else if (col_types[c] == NANOARROW_TYPE_STRING ||
                       col_types[c] == NANOARROW_TYPE_LARGE_STRING) {
              const ArrowStringView sv = ArrowArrayViewGetStringUnsafe(cv, r);
              if (p.contains("minLength") &&
                  sv.size_bytes < p["minLength"].as<int64_t>()) {
                error_out = "arrow_table string column '" + col_names[c] + "' too short";
                return false;
              }
            }
          }
        }
      }
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("CheckArrowTableColumnAndRowValues failed: ") + ex.what();
    return false;
  }
}

}  // namespace detail

bool ParseCondEcsv(std::string_view ecsv_text,
                   ConditionDocument& out,
                   std::string& error_out) {
  error_out.clear();
  out = ConditionDocument();

  std::vector<std::string_view> lines;
  std::size_t pos = 0U;
  while (pos < ecsv_text.size()) {
    const std::size_t nl = ecsv_text.find('\n', pos);
    const std::size_t end = (nl == std::string_view::npos) ? ecsv_text.size() : nl;
    lines.push_back(detail::TrimCr(ecsv_text.substr(pos, end - pos)));
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }

  std::size_t line_idx = 0U;
  while (line_idx < lines.size() && detail::TrimAsciiSpace(lines[line_idx]).empty()) {
    ++line_idx;
  }
  if (line_idx >= lines.size() || lines[line_idx].empty() || lines[line_idx][0] != '#') {
    error_out = "ECSV document missing '# %ECSV 1.0' header";
    return false;
  }
  {
    std::string_view first = lines[line_idx].substr(1U);
    first = detail::TrimAsciiSpace(first);
    if (first != "%ECSV 1.0") {
      error_out = "ECSV document must start with '# %ECSV 1.0'";
      return false;
    }
    ++line_idx;
  }

  std::string hdr_json_text;
  bool saw_yaml_sep = false;
  while (line_idx < lines.size() && !lines[line_idx].empty() && lines[line_idx][0] == '#') {
    std::string_view content = lines[line_idx].substr(1U);
    if (!content.empty() && content[0] == ' ') {
      content.remove_prefix(1U);
    }
    if (!saw_yaml_sep && detail::TrimAsciiSpace(content) == "---") {
      saw_yaml_sep = true;
      ++line_idx;
      continue;
    }
    hdr_json_text.append(content);
    hdr_json_text.push_back('\n');
    ++line_idx;
  }

  if (hdr_json_text.empty()) {
    error_out = "ECSV header JSON metadata block is empty";
    return false;
  }

  try {
    const jsoncons::ojson hdr = jsoncons::ojson::parse(hdr_json_text);
    if (!hdr.is_object() || !hdr.contains("datatype") || !hdr["datatype"].is_array() ||
        !hdr.contains("meta") || !hdr["meta"].is_object()) {
      error_out = "ECSV header must contain 'datatype' array and 'meta' envelope object";
      return false;
    }

    const auto& dt = hdr["datatype"];
    const std::size_t ncols = dt.size();
    if (ncols == 0U) {
      error_out = "ECSV 'datatype' must define at least one column";
      return false;
    }

    std::vector<std::string> col_names;
    std::vector<ArrowType> col_types;
    col_names.reserve(ncols);
    col_types.reserve(ncols);
    for (const auto& col_def : dt.array_range()) {
      if (!col_def.is_object() || !col_def.contains("name") || !col_def.contains("datatype") ||
          !col_def["name"].is_string() || !col_def["datatype"].is_string()) {
        error_out = "invalid ECSV datatype entry";
        return false;
      }
      ArrowType at = NANOARROW_TYPE_UNINITIALIZED;
      if (!detail::EcsvTypeToArrowType(col_def["datatype"].as_string_view(), at)) {
        error_out = "unsupported ECSV datatype: " + col_def["datatype"].as_string();
        return false;
      }
      col_names.push_back(col_def["name"].as_string());
      col_types.push_back(at);
    }

    const auto& env = hdr["meta"];
    if (!env.contains("format") || env["format"].as_string_view() != kConditionFormatV1) {
      error_out = "ECSV envelope format must be 'muon.condition.v1'";
      return false;
    }
    if (!env.contains("condition_type") || !env["condition_type"].is_string() ||
        !env.contains("schema_id") || !env["schema_id"].is_string()) {
      error_out = "ECSV envelope missing condition_type or schema_id";
      return false;
    }
    const std::string ctype = env["condition_type"].as_string();
    const std::string schema_id = env["schema_id"].as_string();

    ConditionMeta meta{};
    std::optional<CalibrationCertificate> calib{};
    if (!detail::ParseJsonMetaAndCalib(env, meta, calib, error_out)) {
      return false;
    }

    std::string params_json = "{}";
    if (env.contains("params")) {
      if (!env["params"].is_object()) {
        error_out = "ECSV envelope 'params' must be an object";
        return false;
      }
      std::string raw_p;
      env["params"].dump(raw_p);
      if (!CanonicalizeJcsJson(raw_p, params_json, error_out)) {
        return false;
      }
    }

    while (line_idx < lines.size() && detail::TrimAsciiSpace(lines[line_idx]).empty()) {
      ++line_idx;
    }
    if (line_idx >= lines.size()) {
      error_out = "ECSV document missing CSV column header line";
      return false;
    }

    std::vector<std::string> csv_headers;
    if (!detail::SplitCsvRow(lines[line_idx], csv_headers, error_out)) {
      return false;
    }
    if (csv_headers != col_names) {
      error_out = "ECSV CSV column header line does not match datatype column order";
      return false;
    }
    ++line_idx;

    nanoarrow::UniqueSchema schema;
    ArrowSchemaInit(schema.get());
    if (ArrowSchemaSetTypeStruct(schema.get(), static_cast<int64_t>(ncols)) != NANOARROW_OK) {
      error_out = "ArrowSchemaSetTypeStruct failed";
      return false;
    }
    for (std::size_t c = 0; c < ncols; ++c) {
      ArrowSchema* child = schema->children[c];
      if (ArrowSchemaSetType(child, col_types[c]) != NANOARROW_OK ||
          ArrowSchemaSetName(child, col_names[c].c_str()) != NANOARROW_OK) {
        error_out = "failed initializing ArrowSchema column " + col_names[c];
        return false;
      }
      child->flags &= ~ARROW_FLAG_NULLABLE;
    }

    nanoarrow::UniqueArray array;
    ArrowError err{};
    if (ArrowArrayInitFromSchema(array.get(), schema.get(), &err) != NANOARROW_OK ||
        ArrowArrayStartAppending(array.get()) != NANOARROW_OK) {
      error_out = std::string("ArrowArrayInitFromSchema failed: ") + ArrowErrorMessage(&err);
      return false;
    }

    std::vector<std::string> row_fields;
    for (; line_idx < lines.size(); ++line_idx) {
      if (detail::TrimAsciiSpace(lines[line_idx]).empty()) {
        continue;
      }
      if (!detail::SplitCsvRow(lines[line_idx], row_fields, error_out)) {
        return false;
      }
      if (row_fields.size() != ncols) {
        error_out = "ECSV row column count mismatch: expected " + std::to_string(ncols) +
                    ", got " + std::to_string(row_fields.size());
        return false;
      }
      for (std::size_t c = 0; c < ncols; ++c) {
        ArrowArray* col_arr = array->children[c];
        const std::string_view cell = row_fields[c];
        ArrowErrorCode rc = NANOARROW_OK;
        switch (col_types[c]) {
          case NANOARROW_TYPE_UINT8: {
            std::uint8_t v = 0;
            if (!detail::ParseExactInt(cell, v)) {
              error_out = "invalid uint8 in column " + col_names[c];
              return false;
            }
            rc = ArrowArrayAppendUInt(col_arr, v);
            break;
          }
          case NANOARROW_TYPE_INT8: {
            std::int8_t v = 0;
            if (!detail::ParseExactInt(cell, v)) {
              error_out = "invalid int8 in column " + col_names[c];
              return false;
            }
            rc = ArrowArrayAppendInt(col_arr, v);
            break;
          }
          case NANOARROW_TYPE_UINT16: {
            std::uint16_t v = 0;
            if (!detail::ParseExactInt(cell, v)) {
              error_out = "invalid uint16 in column " + col_names[c];
              return false;
            }
            rc = ArrowArrayAppendUInt(col_arr, v);
            break;
          }
          case NANOARROW_TYPE_INT16: {
            std::int16_t v = 0;
            if (!detail::ParseExactInt(cell, v)) {
              error_out = "invalid int16 in column " + col_names[c];
              return false;
            }
            rc = ArrowArrayAppendInt(col_arr, v);
            break;
          }
          case NANOARROW_TYPE_UINT32: {
            std::uint32_t v = 0;
            if (!detail::ParseExactInt(cell, v)) {
              error_out = "invalid uint32 in column " + col_names[c];
              return false;
            }
            rc = ArrowArrayAppendUInt(col_arr, v);
            break;
          }
          case NANOARROW_TYPE_INT32: {
            std::int32_t v = 0;
            if (!detail::ParseExactInt(cell, v)) {
              error_out = "invalid int32 in column " + col_names[c];
              return false;
            }
            rc = ArrowArrayAppendInt(col_arr, v);
            break;
          }
          case NANOARROW_TYPE_UINT64: {
            std::uint64_t v = 0;
            if (!detail::ParseExactInt(cell, v)) {
              error_out = "invalid uint64 in column " + col_names[c];
              return false;
            }
            rc = ArrowArrayAppendUInt(col_arr, v);
            break;
          }
          case NANOARROW_TYPE_INT64: {
            std::int64_t v = 0;
            if (!detail::ParseExactInt(cell, v)) {
              error_out = "invalid int64 in column " + col_names[c];
              return false;
            }
            rc = ArrowArrayAppendInt(col_arr, v);
            break;
          }
          case NANOARROW_TYPE_FLOAT:
          case NANOARROW_TYPE_DOUBLE: {
            double v = 0.0;
            if (!detail::ParseExactDouble(cell, v)) {
              error_out = "invalid float in column " + col_names[c];
              return false;
            }
            rc = ArrowArrayAppendDouble(col_arr, v);
            break;
          }
          case NANOARROW_TYPE_BOOL: {
            bool b = false;
            if (!detail::ParseExactBool(cell, b)) {
              error_out = "invalid bool in column " + col_names[c];
              return false;
            }
            rc = ArrowArrayAppendInt(col_arr, b ? 1 : 0);
            break;
          }
          case NANOARROW_TYPE_STRING: {
            if (!detail::IsValidUtf8(cell)) {
              error_out = "invalid UTF-8 string in column " + col_names[c];
              return false;
            }
            const ArrowStringView sv{cell.data(), static_cast<int64_t>(cell.size())};
            rc = ArrowArrayAppendString(col_arr, sv);
            break;
          }
          default:
            error_out = "unsupported Arrow column type";
            return false;
        }
        if (rc != NANOARROW_OK) {
          error_out = "ArrowArrayAppend failed on column " + col_names[c];
          return false;
        }
      }
      if (ArrowArrayFinishElement(array.get()) != NANOARROW_OK) {
        error_out = "ArrowArrayFinishElement failed";
        return false;
      }
    }

    if (ArrowArrayFinishBuildingDefault(array.get(), &err) != NANOARROW_OK) {
      error_out = std::string("ArrowArrayFinishBuildingDefault failed: ") + ArrowErrorMessage(&err);
      return false;
    }

    if (!ConditionDocument::FromArrowCData(
            ctype, schema_id, std::move(meta), std::move(calib), params_json,
            schema.get(), array.get(), out, error_out)) {
      return false;
    }

    if (env.contains("canonical_sha256") && env["canonical_sha256"].is_string()) {
      std::string actual_sha;
      if (!out.ComputeParamsCanonicalSha256(actual_sha, error_out)) {
        return false;
      }
      if (actual_sha != env["canonical_sha256"].as_string_view()) {
        error_out = "ECSV canonical_sha256 mismatch: expected " +
                    env["canonical_sha256"].as_string() + ", computed " + actual_sha;
        out = ConditionDocument();
        return false;
      }
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("ParseCondEcsv error: ") + ex.what();
    return false;
  }
}

bool ParseCondEcsvFile(const std::string& file_path,
                       ConditionDocument& out,
                       std::string& error_out) {
  std::ifstream ifs(file_path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open ECSV file: " + file_path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (!ifs.good() && !ifs.eof()) {
    error_out = "failed reading ECSV file: " + file_path;
    return false;
  }
  return ParseCondEcsv(oss.str(), out, error_out);
}

bool FormatCondEcsv(const ConditionDocument& doc,
                    std::string& ecsv_out,
                    std::string& error_out) {
  ecsv_out.clear();
  error_out.clear();
  if (!doc.IsValid() || doc.repr_kind() != ConditionReprKind::kArrowTable) {
    error_out = "FormatCondEcsv requires a valid arrow_table ConditionDocument";
    return false;
  }

  ArrowSchema raw_schema{};
  ArrowArray raw_array{};
  if (!doc.ExportArrowCData(&raw_schema, &raw_array, error_out)) {
    return false;
  }
  nanoarrow::UniqueSchema schema;
  nanoarrow::UniqueArray array;
  ArrowSchemaMove(&raw_schema, schema.get());
  ArrowArrayMove(&raw_array, array.get());

  std::vector<std::string> col_names;
  std::vector<ArrowType> col_types;
  if (!detail::ExtractSchemaColumns(schema.get(), col_names, col_types, error_out)) {
    return false;
  }

  nanoarrow::UniqueArrayView view;
  ArrowError err{};
  if (ArrowArrayViewInitFromSchema(view.get(), schema.get(), &err) != NANOARROW_OK ||
      ArrowArrayViewSetArray(view.get(), array.get(), &err) != NANOARROW_OK) {
    error_out = std::string("ArrowArrayView init failed: ") + ArrowErrorMessage(&err);
    return false;
  }

  std::string env_json;
  if (!doc.ExportJsonTreeString(env_json, error_out)) {
    return false;
  }

  try {
    jsoncons::ojson hdr(jsoncons::json_object_arg);
    jsoncons::ojson datatype_arr(jsoncons::json_array_arg);
    for (std::size_t c = 0; c < col_names.size(); ++c) {
      jsoncons::ojson col_obj(jsoncons::json_object_arg);
      col_obj.insert_or_assign("name", col_names[c]);
      col_obj.insert_or_assign("datatype", detail::ArrowTypeToEcsvType(col_types[c]));
      datatype_arr.push_back(std::move(col_obj));
    }
    hdr.insert_or_assign("datatype", std::move(datatype_arr));
    hdr.insert_or_assign("meta", jsoncons::ojson::parse(env_json));

    jsoncons::json_options dump_opts;
    dump_opts.indent_size(2);
    std::string pretty_hdr;
    hdr.dump(pretty_hdr, dump_opts);

    std::ostringstream oss;
    oss << "# %ECSV 1.0\n# ---\n";
    std::size_t pos = 0U;
    while (pos < pretty_hdr.size()) {
      const std::size_t nl = pretty_hdr.find('\n', pos);
      const std::size_t end = (nl == std::string::npos) ? pretty_hdr.size() : nl;
      oss << "# " << pretty_hdr.substr(pos, end - pos) << '\n';
      if (nl == std::string::npos) break;
      pos = nl + 1U;
    }

    for (std::size_t c = 0; c < col_names.size(); ++c) {
      if (c > 0U) oss << ',';
      oss << col_names[c];
    }
    oss << '\n';
    ecsv_out = oss.str();

    for (int64_t r = 0; r < array->length; ++r) {
      for (std::size_t c = 0; c < col_names.size(); ++c) {
        if (c > 0U) ecsv_out.push_back(',');
        if (!detail::FormatScalarJcsOrCsv(view.get()->children[c], col_types[c], r, false,
                                          ecsv_out, error_out)) {
          return false;
        }
      }
      ecsv_out.push_back('\n');
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("FormatCondEcsv error: ") + ex.what();
    return false;
  }
}

bool EncodeDbPayload(const ConditionDocument& doc,
                     PayloadFormat format,
                     std::string& encoded_blob_out,
                     std::size_t& uncompressed_bytes_out,
                     std::string& error_out) {
  encoded_blob_out.clear();
  uncompressed_bytes_out = 0U;
  error_out.clear();

  if (!doc.IsValid()) {
    error_out = "EncodeDbPayload called on invalid ConditionDocument";
    return false;
  }

  if (doc.repr_kind() == ConditionReprKind::kJsonTree) {
    if (format == PayloadFormat::kArrowZst) {
      error_out = "json_tree document cannot be encoded as arrow.zst";
      return false;
    }
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) {
      return false;
    }
    std::string canonical_json;
    try {
      jsoncons::ojson root(jsoncons::json_object_arg);
      root.insert_or_assign("format", doc.format());
      root.insert_or_assign("condition_type", doc.condition_type());
      root.insert_or_assign("schema_id", doc.schema_id());
      root.insert_or_assign("params", jsoncons::ojson::parse(params_json));
      std::string raw;
      root.dump(raw);
      if (!CanonicalizeJcsJson(raw, canonical_json, error_out)) {
        return false;
      }
    } catch (const std::exception& ex) {
      error_out = std::string("EncodeDbPayload JSON error: ") + ex.what();
      return false;
    }

    uncompressed_bytes_out = canonical_json.size();
    if (format == PayloadFormat::kJson) {
      encoded_blob_out = std::move(canonical_json);
    } else {
      if (!detail::CompressZstdBytes(canonical_json, encoded_blob_out, error_out)) {
        return false;
      }
    }
    if (encoded_blob_out.size() > kMaxPayloadBytes) {
      encoded_blob_out.clear();
      error_out = "encoded DB payload exceeds 16 MiB limit";
      return false;
    }
    return true;
  }

  // kArrowTable -> arrow.zst
  if (format != PayloadFormat::kArrowZst) {
    error_out = "arrow_table document must be encoded as arrow.zst";
    return false;
  }

  ArrowSchema raw_schema{};
  ArrowArray raw_array{};
  if (!doc.ExportArrowCData(&raw_schema, &raw_array, error_out)) {
    return false;
  }
  nanoarrow::UniqueSchema schema;
  nanoarrow::UniqueArray array;
  ArrowSchemaMove(&raw_schema, schema.get());
  ArrowArrayMove(&raw_array, array.get());

  std::string params_json;
  if (!doc.ExportParamsJsonString(params_json, error_out)) {
    return false;
  }

  nanoarrow::UniqueBuffer meta_buf;
  if (ArrowMetadataBuilderInit(meta_buf.get(), schema->metadata) != NANOARROW_OK ||
      ArrowMetadataBuilderSet(
          meta_buf.get(), ArrowCharView("muon.params_jcs"),
          ArrowStringView{params_json.data(), static_cast<int64_t>(params_json.size())}) !=
          NANOARROW_OK ||
      ArrowSchemaSetMetadata(schema.get(), reinterpret_cast<const char*>(meta_buf->data)) !=
          NANOARROW_OK) {
    error_out = "failed attaching muon.params_jcs metadata to ArrowSchema";
    return false;
  }

  nanoarrow::UniqueArrayView view;
  ArrowError err{};
  if (ArrowArrayViewInitFromSchema(view.get(), schema.get(), &err) != NANOARROW_OK ||
      ArrowArrayViewSetArray(view.get(), array.get(), &err) != NANOARROW_OK) {
    error_out = std::string("ArrowArrayView init failed: ") + ArrowErrorMessage(&err);
    return false;
  }

  nanoarrow::UniqueBuffer ipc_buf;
  nanoarrow::ipc::UniqueOutputStream out_stream;
  nanoarrow::ipc::UniqueWriter writer;
  if (ArrowIpcOutputStreamInitBuffer(out_stream.get(), ipc_buf.get()) != NANOARROW_OK ||
      ArrowIpcWriterInit(writer.get(), out_stream.get()) != NANOARROW_OK) {
    error_out = "failed initializing ArrowIpcWriter";
    return false;
  }
  if (ArrowIpcWriterWriteSchema(writer.get(), schema.get(), &err) != NANOARROW_OK ||
      ArrowIpcWriterWriteArrayView(writer.get(), view.get(), &err) != NANOARROW_OK ||
      ArrowIpcWriterWriteArrayView(writer.get(), nullptr, &err) != NANOARROW_OK) {
    error_out = std::string("ArrowIpcWriter failed: ") + ArrowErrorMessage(&err);
    return false;
  }

  const std::string_view ipc_bytes(
      reinterpret_cast<const char*>(ipc_buf->data),
      static_cast<std::size_t>(ipc_buf->size_bytes));
  uncompressed_bytes_out = ipc_bytes.size();
  if (!detail::CompressZstdBytes(ipc_bytes, encoded_blob_out, error_out)) {
    return false;
  }
  if (encoded_blob_out.size() > kMaxPayloadBytes) {
    encoded_blob_out.clear();
    error_out = "encoded arrow.zst payload exceeds 16 MiB limit";
    return false;
  }
  return true;
}

bool DecodeDbPayload(std::string_view condition_type,
                     std::string_view schema_id,
                     PayloadFormat format,
                     std::string_view encoded_blob,
                     std::string_view meta_json,
                     std::string_view calibration_json,
                     ConditionDocument& doc_out,
                     std::string& error_out) {
  error_out.clear();
  doc_out = ConditionDocument();

  ConditionMeta meta{};
  std::optional<CalibrationCertificate> calib{};
  try {
    jsoncons::ojson wrapper(jsoncons::json_object_arg);
    if (!meta_json.empty() && meta_json != "{}") {
      wrapper.insert_or_assign("meta", jsoncons::ojson::parse(meta_json));
    } else {
      jsoncons::ojson m(jsoncons::json_object_arg);
      m.insert_or_assign("author", "unknown");
      m.insert_or_assign("created_utc", "1970-01-01T00:00:00Z");
      m.insert_or_assign("detector_model", "unknown");
      m.insert_or_assign("pedigree", "CALIBRATED");
      wrapper.insert_or_assign("meta", std::move(m));
    }
    if (!calibration_json.empty() && calibration_json != "{}") {
      wrapper.insert_or_assign("calibration", jsoncons::ojson::parse(calibration_json));
    }
    if (!detail::ParseJsonMetaAndCalib(wrapper, meta, calib, error_out)) {
      return false;
    }
  } catch (const std::exception& ex) {
    error_out = std::string("DecodeDbPayload meta/calibration JSON parse error: ") + ex.what();
    return false;
  }

  if (format == PayloadFormat::kJson || format == PayloadFormat::kJsonZst) {
    std::string raw_json;
    if (format == PayloadFormat::kJsonZst) {
      if (!detail::DecompressZstdBytes(encoded_blob, raw_json, error_out)) {
        return false;
      }
    } else {
      raw_json.assign(encoded_blob);
    }

    try {
      const jsoncons::ojson parsed = jsoncons::ojson::parse(raw_json);
      std::string params_json;
      if (parsed.is_object() && parsed.contains("params") && parsed.contains("format")) {
        parsed["params"].dump(params_json);
      } else {
        params_json = std::move(raw_json);
      }
      return ConditionDocument::FromJsonTreeString(
          condition_type, schema_id, std::move(meta), std::move(calib), params_json,
          doc_out, error_out);
    } catch (const std::exception& ex) {
      error_out = std::string("DecodeDbPayload JSON error: ") + ex.what();
      return false;
    }
  }

  // kArrowZst
  std::string ipc_bytes;
  if (!detail::DecompressZstdBytes(encoded_blob, ipc_bytes, error_out)) {
    return false;
  }

  nanoarrow::UniqueBuffer buf;
  if (ArrowBufferAppend(buf.get(), ipc_bytes.data(), static_cast<int64_t>(ipc_bytes.size())) !=
      NANOARROW_OK) {
    error_out = "ArrowBufferAppend failed";
    return false;
  }

  nanoarrow::ipc::UniqueInputStream in_stream;
  nanoarrow::UniqueArrayStream array_stream;
  if (ArrowIpcInputStreamInitBuffer(in_stream.get(), buf.get()) != NANOARROW_OK ||
      ArrowIpcArrayStreamReaderInit(array_stream.get(), in_stream.get(), nullptr) !=
          NANOARROW_OK) {
    error_out = "ArrowIpcArrayStreamReaderInit failed";
    return false;
  }

  nanoarrow::UniqueSchema schema;
  if (array_stream->get_schema(array_stream.get(), schema.get()) != NANOARROW_OK) {
    const char* msg = array_stream->get_last_error(array_stream.get());
    error_out = std::string("Arrow IPC get_schema failed: ") + (msg != nullptr ? msg : "");
    return false;
  }

  std::string params_json = "{}";
  if (schema->metadata != nullptr &&
      ArrowMetadataHasKey(schema->metadata, ArrowCharView("muon.params_jcs")) != 0) {
    ArrowStringView pv{};
    if (ArrowMetadataGetValue(schema->metadata, ArrowCharView("muon.params_jcs"), &pv) ==
        NANOARROW_OK) {
      params_json.assign(pv.data != nullptr ? pv.data : "",
                         static_cast<std::size_t>(std::max<int64_t>(0, pv.size_bytes)));
    }
    nanoarrow::UniqueBuffer clean_meta;
    if (ArrowMetadataBuilderInit(clean_meta.get(), schema->metadata) == NANOARROW_OK &&
        ArrowMetadataBuilderRemove(clean_meta.get(), ArrowCharView("muon.params_jcs")) ==
            NANOARROW_OK) {
      (void)ArrowSchemaSetMetadata(
          schema.get(), reinterpret_cast<const char*>(clean_meta->data));
    }
  }

  nanoarrow::UniqueArray array;
  if (array_stream->get_next(array_stream.get(), array.get()) != NANOARROW_OK) {
    const char* msg = array_stream->get_last_error(array_stream.get());
    error_out = std::string("Arrow IPC get_next failed: ") + (msg != nullptr ? msg : "");
    return false;
  }
  if (array->release == nullptr) {
    ArrowError err{};
    if (ArrowArrayInitFromSchema(array.get(), schema.get(), &err) != NANOARROW_OK ||
        ArrowArrayStartAppending(array.get()) != NANOARROW_OK ||
        ArrowArrayFinishBuildingDefault(array.get(), &err) != NANOARROW_OK) {
      error_out = std::string("failed initializing empty ArrowArray: ") + ArrowErrorMessage(&err);
      return false;
    }
  }

  return ConditionDocument::FromArrowCData(
      condition_type, schema_id, std::move(meta), std::move(calib), params_json,
      schema.get(), array.get(), doc_out, error_out);
}

}  // namespace muon::conditions::v3
