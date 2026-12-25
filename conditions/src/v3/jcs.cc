#include "muon/conditions/v3/document.hh"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>

#include "muon/edm/sha256.hh"

namespace muon::conditions::v3 {
namespace detail {

bool BuildCanonicalArrowTableHashInput(const ConditionDocument& doc,
                                       std::string& canonical_out,
                                       std::string& error_out);
bool FormatJcsDouble(double d, std::string& out, std::string& error_out);
bool SerializeJcsString(std::string_view s, std::string& out, std::string& error_out);

namespace {

bool DecodeUtf8Next(std::string_view s,
                    std::size_t& idx,
                    std::uint32_t& cp_out,
                    std::string& error_out) {
  const unsigned char b0 = static_cast<unsigned char>(s[idx]);
  if (b0 < 0x80U) {
    cp_out = b0;
    idx += 1U;
    return true;
  }
  if ((b0 & 0xE0U) == 0xC0U) {
    if (idx + 1U >= s.size()) {
      error_out = "truncated 2-byte UTF-8 sequence in JCS input";
      return false;
    }
    const unsigned char b1 = static_cast<unsigned char>(s[idx + 1U]);
    if ((b1 & 0xC0U) != 0x80U) {
      error_out = "invalid UTF-8 continuation byte in JCS input";
      return false;
    }
    const std::uint32_t cp =
        ((static_cast<std::uint32_t>(b0 & 0x1FU)) << 6U) | (b1 & 0x3FU);
    if (cp < 0x80U) {
      error_out = "overlong 2-byte UTF-8 sequence in JCS input";
      return false;
    }
    cp_out = cp;
    idx += 2U;
    return true;
  }
  if ((b0 & 0xF0U) == 0xE0U) {
    if (idx + 2U >= s.size()) {
      error_out = "truncated 3-byte UTF-8 sequence in JCS input";
      return false;
    }
    const unsigned char b1 = static_cast<unsigned char>(s[idx + 1U]);
    const unsigned char b2 = static_cast<unsigned char>(s[idx + 2U]);
    if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U) {
      error_out = "invalid UTF-8 continuation byte in JCS input";
      return false;
    }
    const std::uint32_t cp =
        ((static_cast<std::uint32_t>(b0 & 0x0FU)) << 12U) |
        ((static_cast<std::uint32_t>(b1 & 0x3FU)) << 6U) | (b2 & 0x3FU);
    if (cp < 0x800U || (cp >= 0xD800U && cp <= 0xDFFFU)) {
      error_out = "invalid or surrogate 3-byte UTF-8 codepoint in JCS input";
      return false;
    }
    cp_out = cp;
    idx += 3U;
    return true;
  }
  if ((b0 & 0xF8U) == 0xF0U) {
    if (idx + 3U >= s.size()) {
      error_out = "truncated 4-byte UTF-8 sequence in JCS input";
      return false;
    }
    const unsigned char b1 = static_cast<unsigned char>(s[idx + 1U]);
    const unsigned char b2 = static_cast<unsigned char>(s[idx + 2U]);
    const unsigned char b3 = static_cast<unsigned char>(s[idx + 3U]);
    if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U || (b3 & 0xC0U) != 0x80U) {
      error_out = "invalid UTF-8 continuation byte in JCS input";
      return false;
    }
    const std::uint32_t cp =
        ((static_cast<std::uint32_t>(b0 & 0x07U)) << 18U) |
        ((static_cast<std::uint32_t>(b1 & 0x3FU)) << 12U) |
        ((static_cast<std::uint32_t>(b2 & 0x3FU)) << 6U) | (b3 & 0x3FU);
    if (cp < 0x10000U || cp > 0x10FFFFU) {
      error_out = "out-of-range 4-byte UTF-8 codepoint in JCS input";
      return false;
    }
    cp_out = cp;
    idx += 4U;
    return true;
  }
  error_out = "invalid UTF-8 leading byte in JCS input";
  return false;
}

bool Utf8ToUtf16(std::string_view utf8, std::u16string& utf16_out, std::string& error_out) {
  utf16_out.clear();
  utf16_out.reserve(utf8.size());
  std::size_t idx = 0U;
  while (idx < utf8.size()) {
    std::uint32_t cp = 0U;
    if (!DecodeUtf8Next(utf8, idx, cp, error_out)) {
      return false;
    }
    if (cp <= 0xFFFFU) {
      utf16_out.push_back(static_cast<char16_t>(cp));
    } else {
      const std::uint32_t u = cp - 0x10000U;
      utf16_out.push_back(static_cast<char16_t>(0xD800U | (u >> 10U)));
      utf16_out.push_back(static_cast<char16_t>(0xDC00U | (u & 0x3FFU)));
    }
  }
  return true;
}

bool SerializeJcsValue(const jsoncons::ojson& val,
                       std::string& out,
                       std::string& error_out) {
  if (val.tag() == jsoncons::semantic_tag::bigint ||
      val.tag() == jsoncons::semantic_tag::bigdec ||
      val.tag() == jsoncons::semantic_tag::float128) {
    error_out = "RFC 8785 JCS rejects overflowing/bignum JSON numeric literals";
    return false;
  }
  if (val.is_null()) {
    error_out = "RFC 8785 JCS forbids null values in canonical condition payloads";
    return false;
  }
  if (val.is_bool()) {
    out += (val.as_bool() ? "true" : "false");
    return true;
  }
  if (val.is_int64()) {
    const std::int64_t iv = val.as_integer<std::int64_t>();
    constexpr std::int64_t kMaxSafe = 9007199254740991LL;
    if (iv < -kMaxSafe || iv > kMaxSafe) {
      error_out = "RFC 8785 JCS rejects unsafe integer outside IEEE-754 53-bit range";
      return false;
    }
    char buf[32]{};
    const auto res = std::to_chars(buf, buf + sizeof(buf), iv);
    if (res.ec != std::errc()) {
      error_out = "std::to_chars failed for int64";
      return false;
    }
    out.append(buf, static_cast<std::size_t>(res.ptr - buf));
    return true;
  }
  if (val.is_uint64()) {
    const std::uint64_t uv = val.as_integer<std::uint64_t>();
    constexpr std::uint64_t kMaxSafeU = 9007199254740991ULL;
    if (uv > kMaxSafeU) {
      error_out = "RFC 8785 JCS rejects unsafe integer outside IEEE-754 53-bit range";
      return false;
    }
    char buf[32]{};
    const auto res = std::to_chars(buf, buf + sizeof(buf), uv);
    if (res.ec != std::errc()) {
      error_out = "std::to_chars failed for uint64";
      return false;
    }
    out.append(buf, static_cast<std::size_t>(res.ptr - buf));
    return true;
  }
  if (val.is_double()) {
    return FormatJcsDouble(val.as_double(), out, error_out);
  }
  if (val.is_string()) {
    return SerializeJcsString(val.as_string_view(), out, error_out);
  }
  if (val.is_array()) {
    out.push_back('[');
    bool first = true;
    for (const auto& elem : val.array_range()) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      if (!SerializeJcsValue(elem, out, error_out)) {
        return false;
      }
    }
    out.push_back(']');
    return true;
  }
  if (val.is_object()) {
    struct KeyRef {
      std::u16string utf16_key;
      std::string_view utf8_key;
      const jsoncons::ojson* val;
    };
    std::vector<KeyRef> entries;
    entries.reserve(val.size());
    for (const auto& member : val.object_range()) {
      std::u16string k16;
      if (!Utf8ToUtf16(member.key(), k16, error_out)) {
        return false;
      }
      entries.push_back(KeyRef{std::move(k16), member.key(), &member.value()});
    }
    std::sort(entries.begin(), entries.end(), [](const KeyRef& a, const KeyRef& b) {
      return a.utf16_key < b.utf16_key;
    });
    out.push_back('{');
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (i > 0U) {
        out.push_back(',');
      }
      if (!SerializeJcsString(entries[i].utf8_key, out, error_out)) {
        return false;
      }
      out.push_back(':');
      if (!SerializeJcsValue(*entries[i].val, out, error_out)) {
        return false;
      }
    }
    out.push_back('}');
    return true;
  }

  error_out = "unsupported JSON value type in JCS serializer";
  return false;
}

}  // namespace

bool FormatJcsDouble(double d, std::string& out, std::string& error_out) {
  if (!std::isfinite(d)) {
    error_out = "RFC 8785 JCS forbids NaN and Infinity numbers";
    return false;
  }
  if (d == 0.0) {
    out.push_back('0');
    return true;
  }
  if (d < 0.0) {
    out.push_back('-');
    d = -d;
  }

  char buf[64]{};
  const auto res = std::to_chars(buf, buf + sizeof(buf), d, std::chars_format::scientific);
  if (res.ec != std::errc()) {
    error_out = "std::to_chars scientific formatting failed";
    return false;
  }
  const std::string_view sci(buf, static_cast<std::size_t>(res.ptr - buf));
  const std::size_t e_pos = sci.find_first_of("eE");
  if (e_pos == std::string_view::npos) {
    error_out = "unexpected std::to_chars scientific output without exponent";
    return false;
  }

  std::string digits;
  digits.reserve(e_pos);
  for (std::size_t i = 0; i < e_pos; ++i) {
    if (sci[i] != '.') {
      digits.push_back(sci[i]);
    }
  }
  while (digits.size() > 1U && digits.back() == '0') {
    digits.pop_back();
  }

  std::string_view exp_sv = sci.substr(e_pos + 1U);
  if (!exp_sv.empty() && exp_sv.front() == '+') {
    exp_sv.remove_prefix(1U);
  }
  int exp = 0;
  const auto exp_res = std::from_chars(exp_sv.data(), exp_sv.data() + exp_sv.size(), exp);
  if (exp_res.ec != std::errc()) {
    error_out = "failed parsing exponent from std::to_chars output";
    return false;
  }

  const int n = static_cast<int>(digits.size());
  const int k = exp + 1;

  // ECMA-262 Number::toString(10) / RFC 8785 §3.2.2.3 formatting rules:
  if (n <= k && k <= 21) {
    out.append(digits);
    out.append(static_cast<std::size_t>(k - n), '0');
  } else if (0 < k && k <= 21) {
    out.append(digits.data(), static_cast<std::size_t>(k));
    out.push_back('.');
    out.append(digits.data() + k, static_cast<std::size_t>(n - k));
  } else if (-6 < k && k <= 0) {
    out.append("0.");
    out.append(static_cast<std::size_t>(-k), '0');
    out.append(digits);
  } else {
    out.push_back(digits[0]);
    if (n > 1) {
      out.push_back('.');
      out.append(digits.data() + 1U, static_cast<std::size_t>(n - 1));
    }
    out.push_back('e');
    const int e_out = k - 1;
    out.push_back(e_out >= 0 ? '+' : '-');
    char exp_buf[16]{};
    const auto e_res = std::to_chars(exp_buf, exp_buf + sizeof(exp_buf), std::abs(e_out));
    if (e_res.ec != std::errc()) {
      error_out = "std::to_chars exponent formatting failed";
      return false;
    }
    out.append(exp_buf, static_cast<std::size_t>(e_res.ptr - exp_buf));
  }
  return true;
}

bool SerializeJcsString(std::string_view s, std::string& out, std::string& error_out) {
  out.push_back('"');
  std::size_t idx = 0U;
  while (idx < s.size()) {
    const std::size_t start = idx;
    std::uint32_t cp = 0U;
    if (!DecodeUtf8Next(s, idx, cp, error_out)) {
      return false;
    }
    if (cp == '"') {
      out.append("\\\"");
    } else if (cp == '\\') {
      out.append("\\\\");
    } else if (cp == '\b') {
      out.append("\\b");
    } else if (cp == '\f') {
      out.append("\\f");
    } else if (cp == '\n') {
      out.append("\\n");
    } else if (cp == '\r') {
      out.append("\\r");
    } else if (cp == '\t') {
      out.append("\\t");
    } else if (cp < 0x20U) {
      static constexpr char kHex[] = "0123456789abcdef";
      char esc[7] = {'\\', 'u', '0', '0', kHex[(cp >> 4U) & 0xFU], kHex[cp & 0xFU], '\0'};
      out.append(esc, 6U);
    } else {
      out.append(s.data() + start, idx - start);
    }
  }
  out.push_back('"');
  return true;
}

}  // namespace detail

bool CanonicalizeJcsJson(std::string_view json_text,
                         std::string& jcs_out,
                         std::string& error_out) {
  jcs_out.clear();
  error_out.clear();
  try {
    jsoncons::json_options opts;
    opts.lossless_bignum(true);
    const jsoncons::ojson parsed = jsoncons::ojson::parse(json_text, opts);
    if (!detail::SerializeJcsValue(parsed, jcs_out, error_out)) {
      jcs_out.clear();
      return false;
    }
    return true;
  } catch (const std::exception& ex) {
    jcs_out.clear();
    error_out = std::string("JSON parse error in CanonicalizeJcsJson: ") + ex.what();
    return false;
  }
}

bool Sha256Hex(std::string_view bytes, std::string& hex_out) {
  hex_out = muon::edm::ComputeSha256Hex(bytes);
  return hex_out.size() == 64U;
}

bool ComputeParamsCanonicalSha256(const ConditionDocument& doc,
                                  std::string& sha256_out,
                                  std::string& error_out) {
  sha256_out.clear();
  error_out.clear();
  if (!doc.IsValid()) {
    error_out = "cannot compute canonical SHA-256 of invalid ConditionDocument";
    return false;
  }

  if (doc.repr_kind() == ConditionReprKind::kJsonTree) {
    std::string params_json;
    if (!doc.ExportParamsJsonString(params_json, error_out)) {
      return false;
    }
    try {
      jsoncons::ojson root(jsoncons::json_object_arg);
      root.insert_or_assign("format", doc.format());
      root.insert_or_assign("condition_type", doc.condition_type());
      root.insert_or_assign("schema_id", doc.schema_id());
      root.insert_or_assign("params", jsoncons::ojson::parse(params_json));

      std::string jcs;
      if (!detail::SerializeJcsValue(root, jcs, error_out)) {
        return false;
      }
      if (!Sha256Hex(jcs, sha256_out)) {
        error_out = "Sha256Hex failed";
        return false;
      }
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("ComputeParamsCanonicalSha256 failed: ") + ex.what();
      return false;
    }
  }

  std::string canonical_ecsv;
  if (!detail::BuildCanonicalArrowTableHashInput(doc, canonical_ecsv, error_out)) {
    return false;
  }
  if (!Sha256Hex(canonical_ecsv, sha256_out)) {
    error_out = "Sha256Hex failed for arrow_table";
    return false;
  }
  return true;
}

}  // namespace muon::conditions::v3
