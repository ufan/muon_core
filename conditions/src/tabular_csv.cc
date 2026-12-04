#include "muon/conditions/tabular_csv.hh"

#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string>

#include <rapidcsv.h>
#include <zstd.h>

#include "muon/daq/persistence/sha256.hh"

namespace muon::conditions {
namespace {

rapidcsv::ConverterParams ClassicConverterParams() {
  return rapidcsv::ConverterParams(
      false, std::numeric_limits<long double>::signaling_NaN(), 0, false);
}

std::string_view TrimAsciiWhitespace(std::string_view s) {
  while (!s.empty() &&
         (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

}  // namespace

std::string ComputeSha256Hex(std::string_view data) {
  return muon::daq::ComputeSha256Hex(data);
}

std::string FormatDoubleClassic(double value, int precision) {
  std::ostringstream oss;
  oss.imbue(std::locale::classic());
  oss << std::fixed << std::setprecision(precision) << value;
  return oss.str();
}

bool ParseDoubleClassic(std::string_view text, double& value_out) {
  const std::string_view trimmed = TrimAsciiWhitespace(text);
  if (trimmed.empty()) {
    return false;
  }
  std::istringstream iss{std::string(trimmed)};
  iss.imbue(std::locale::classic());
  double val = 0.0;
  iss >> val;
  if (iss.fail() || !iss.eof() || !std::isfinite(val)) {
    return false;
  }
  value_out = val;
  return true;
}

bool ParseInt64Classic(std::string_view text, std::int64_t& value_out) {
  const std::string_view trimmed = TrimAsciiWhitespace(text);
  if (trimmed.empty()) {
    return false;
  }
  std::istringstream iss{std::string(trimmed)};
  iss.imbue(std::locale::classic());
  std::int64_t val = 0;
  iss >> val;
  if (iss.fail() || !iss.eof()) {
    return false;
  }
  value_out = val;
  return true;
}

bool ParseTabularCsv(std::string_view csv_text,
                     const std::vector<std::string>& expected_headers,
                     TabularCsvDocument& doc_out,
                     std::string& error_out,
                     bool trim_cells) {
  error_out.clear();
  doc_out = TabularCsvDocument{};

  try {
    std::istringstream iss{std::string(csv_text)};
    iss.imbue(std::locale::classic());
    rapidcsv::Document csv(
        iss,
        rapidcsv::LabelParams(0, -1),
        rapidcsv::SeparatorParams(',', trim_cells, false, false, true, '"'),
        ClassicConverterParams(),
        rapidcsv::LineReaderParams(true, '#', true));

    std::vector<std::string> headers = csv.GetColumnNames();
    if (headers.empty()) {
      error_out = "CSV document has no header columns";
      return false;
    }

    if (!expected_headers.empty() && headers != expected_headers) {
      std::ostringstream oss;
      oss << "CSV header mismatch: expected [";
      for (std::size_t i = 0; i < expected_headers.size(); ++i) {
        if (i > 0) oss << ',';
        oss << expected_headers[i];
      }
      oss << "], got [";
      for (std::size_t i = 0; i < headers.size(); ++i) {
        if (i > 0) oss << ',';
        oss << headers[i];
      }
      oss << ']';
      error_out = oss.str();
      return false;
    }

    const std::size_t col_count = headers.size();
    const std::size_t row_count = csv.GetRowCount();
    doc_out.headers = std::move(headers);
    doc_out.rows.reserve(row_count);

    for (std::size_t r = 0; r < row_count; ++r) {
      std::vector<std::string> row = csv.GetRow<std::string>(r);
      if (row.size() != col_count) {
        error_out = "CSV row " + std::to_string(r) + " has " + std::to_string(row.size()) +
                    " columns, expected " + std::to_string(col_count);
        return false;
      }
      doc_out.rows.push_back(std::move(row));
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("CSV parse error: ") + ex.what();
    return false;
  }
}

bool ParseTabularCsvNoHeader(std::string_view csv_text,
                             std::size_t expected_cols,
                             std::vector<std::vector<std::string>>& rows_out,
                             std::string& error_out,
                             bool trim_cells) {
  error_out.clear();
  rows_out.clear();

  try {
    std::istringstream iss{std::string(csv_text)};
    iss.imbue(std::locale::classic());
    rapidcsv::Document csv(
        iss,
        rapidcsv::LabelParams(-1, -1),
        rapidcsv::SeparatorParams(',', trim_cells, false, false, true, '"'),
        ClassicConverterParams(),
        rapidcsv::LineReaderParams(true, '#', true));

    const std::size_t row_count = csv.GetRowCount();
    rows_out.reserve(row_count);
    for (std::size_t r = 0; r < row_count; ++r) {
      std::vector<std::string> row = csv.GetRow<std::string>(r);
      if (expected_cols > 0 && row.size() != expected_cols) {
        error_out = "headerless CSV row " + std::to_string(r) + " has " +
                    std::to_string(row.size()) + " columns, expected " +
                    std::to_string(expected_cols);
        return false;
      }
      rows_out.push_back(std::move(row));
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("headerless CSV parse error: ") + ex.what();
    return false;
  }
}

bool SerializeTabularCsv(const TabularCsvDocument& doc,
                         std::string& csv_out,
                         std::string& error_out) {
  error_out.clear();
  csv_out.clear();

  if (doc.headers.empty()) {
    error_out = "cannot serialize CSV with empty headers";
    return false;
  }

  try {
    rapidcsv::Document csv(
        "",
        rapidcsv::LabelParams(0, -1),
        rapidcsv::SeparatorParams(',', false, false, false, true, '"'),
        ClassicConverterParams(),
        rapidcsv::LineReaderParams(true, '#', true));

    const std::size_t col_count = doc.headers.size();
    for (std::size_t c = 0; c < col_count; ++c) {
      csv.SetColumnName(c, doc.headers[c]);
    }
    for (std::size_t r = 0; r < doc.rows.size(); ++r) {
      if (doc.rows[r].size() != col_count) {
        error_out = "cannot serialize CSV row " + std::to_string(r) + ": column count " +
                    std::to_string(doc.rows[r].size()) + " != header count " +
                    std::to_string(col_count);
        return false;
      }
      csv.SetRow<std::string>(r, doc.rows[r]);
    }

    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    csv.Save(oss);
    csv_out = oss.str();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("CSV serialize error: ") + ex.what();
    return false;
  }
}

bool CompressZstd(std::string_view input,
                  std::string& compressed_out,
                  std::string& error_out,
                  int compression_level) {
  error_out.clear();
  compressed_out.clear();

  const std::size_t bound = ZSTD_compressBound(input.size());
  if (ZSTD_isError(bound) != 0U) {
    error_out = std::string("ZSTD_compressBound failed: ") + ZSTD_getErrorName(bound);
    return false;
  }

  compressed_out.resize(bound);
  const std::size_t written = ZSTD_compress(
      compressed_out.data(), bound, input.data(), input.size(), compression_level);
  if (ZSTD_isError(written) != 0U) {
    compressed_out.clear();
    error_out = std::string("ZSTD_compress failed: ") + ZSTD_getErrorName(written);
    return false;
  }
  compressed_out.resize(written);
  return true;
}

bool DecompressZstd(std::string_view compressed,
                    std::string& output_out,
                    std::string& error_out,
                    std::size_t max_output_bytes) {
  error_out.clear();
  output_out.clear();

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
      error_out = "Zstd decompressed size exceeds safety limit";
      return false;
    }
    output_out.resize(static_cast<std::size_t>(content_size));
    const std::size_t rc = ZSTD_decompress(
        output_out.data(), output_out.size(), compressed.data(), compressed.size());
    if (ZSTD_isError(rc) != 0U) {
      output_out.clear();
      error_out = std::string("ZSTD_decompress failed: ") + ZSTD_getErrorName(rc);
      return false;
    }
    output_out.resize(rc);
    return true;
  }

  // Streaming fallback when frame content size is not encoded in header.
  ZSTD_DStream* dstream = ZSTD_createDStream();
  if (dstream == nullptr) {
    error_out = "ZSTD_createDStream failed";
    return false;
  }

  const std::size_t init_rc = ZSTD_initDStream(dstream);
  if (ZSTD_isError(init_rc) != 0U) {
    ZSTD_freeDStream(dstream);
    error_out = std::string("ZSTD_initDStream failed: ") + ZSTD_getErrorName(init_rc);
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
      output_out.clear();
      error_out = std::string("ZSTD_decompressStream failed: ") + ZSTD_getErrorName(last_rc);
      return false;
    }
    if (output_out.size() + out_buf.pos > max_output_bytes) {
      ZSTD_freeDStream(dstream);
      output_out.clear();
      error_out = "Zstd streaming output exceeds safety limit";
      return false;
    }
    output_out.append(chunk.data(), out_buf.pos);
    if (out_buf.pos == 0 && in_buf.pos == in_buf.size && last_rc != 0) {
      ZSTD_freeDStream(dstream);
      output_out.clear();
      error_out = "truncated Zstd frame";
      return false;
    }
  }

  ZSTD_freeDStream(dstream);
  return true;
}

bool EncodeCanonicalCsvPayload(const TabularCsvDocument& doc,
                               bool compress_zstd,
                               std::string& payload_out,
                               std::string& payload_format_out,
                               std::string& payload_sha256_out,
                               std::string& error_out,
                               int zstd_level) {
  error_out.clear();
  payload_out.clear();
  payload_format_out.clear();
  payload_sha256_out.clear();

  std::string csv_text;
  if (!SerializeTabularCsv(doc, csv_text, error_out)) {
    return false;
  }

  if (compress_zstd) {
    if (!CompressZstd(csv_text, payload_out, error_out, zstd_level)) {
      return false;
    }
    payload_format_out = std::string(kPayloadFormatCsvZstV1);
  } else {
    payload_out = std::move(csv_text);
    payload_format_out = std::string(kPayloadFormatCsvV1);
  }

  payload_sha256_out = ComputeSha256Hex(payload_out);
  return true;
}

bool DecodeCanonicalCsvPayload(std::string_view payload,
                               std::string_view payload_format,
                               const std::vector<std::string>& expected_headers,
                               TabularCsvDocument& doc_out,
                               std::string& error_out) {
  error_out.clear();
  if (payload_format == kPayloadFormatCsvV1) {
    return ParseTabularCsv(payload, expected_headers, doc_out, error_out, false);
  }
  if (payload_format == kPayloadFormatCsvZstV1) {
    std::string csv_text;
    if (!DecompressZstd(payload, csv_text, error_out)) {
      return false;
    }
    return ParseTabularCsv(csv_text, expected_headers, doc_out, error_out, false);
  }
  error_out = "unsupported tabular CSV payload_format: " + std::string(payload_format);
  return false;
}

}  // namespace muon::conditions
