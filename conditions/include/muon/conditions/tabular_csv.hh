#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace muon::conditions {

inline constexpr std::string_view kPayloadFormatCsvV1 = "csv.v1";
inline constexpr std::string_view kPayloadFormatCsvZstV1 = "csv.zst.v1";

struct TabularCsvDocument {
  std::vector<std::string> headers{};
  std::vector<std::vector<std::string>> rows{};
};

// Computes lowercase 64-char SHA-256 hex digest using muon::edm::Sha256Hasher.
[[nodiscard]] std::string ComputeSha256Hex(std::string_view data);

// Classic ("C") locale numeric formatting/parsing helpers for deterministic CSV I/O.
[[nodiscard]] std::string FormatDoubleClassic(double value, int precision = 6);
[[nodiscard]] bool ParseDoubleClassic(std::string_view text, double& value_out);
[[nodiscard]] bool ParseInt64Classic(std::string_view text, std::int64_t& value_out);

// Parses RFC 4180 CSV with '#' comment skipping, empty-line skipping, and classic "C" locale.
// If `expected_headers` is non-empty, verifies exact header names and column order.
// Every data row must match the header column count.
[[nodiscard]] bool ParseTabularCsv(std::string_view csv_text,
                                   const std::vector<std::string>& expected_headers,
                                   TabularCsvDocument& doc_out,
                                   std::string& error_out,
                                   bool trim_cells = false);

// Parses a headerless CSV (such as legacy channel_mapping/*.csv) with '#' comment and empty
// line skipping. If `expected_cols > 0`, enforces exact column count on every row.
[[nodiscard]] bool ParseTabularCsvNoHeader(std::string_view csv_text,
                                           std::size_t expected_cols,
                                           std::vector<std::vector<std::string>>& rows_out,
                                           std::string& error_out,
                                           bool trim_cells = true);

// Serializes `doc` into canonical LF-only ('\n') RFC 4180 CSV using rapidcsv for
// deterministic cross-platform SHA-256 hashing.
[[nodiscard]] bool SerializeTabularCsv(const TabularCsvDocument& doc,
                                       std::string& csv_out,
                                       std::string& error_out);

// Compresses/decompresses bytes using libzstd (`zstd::libzstd_shared`).
[[nodiscard]] bool CompressZstd(std::string_view input,
                                std::string& compressed_out,
                                std::string& error_out,
                                int compression_level = 3);

[[nodiscard]] bool DecompressZstd(std::string_view compressed,
                                  std::string& output_out,
                                  std::string& error_out,
                                  std::size_t max_output_bytes = 64U * 1024U * 1024U);

// Encodes `doc` as canonical LF-only CSV (`csv.v1`) or Zstd-compressed CSV (`csv.zst.v1`),
// returning the encoded payload bytes, `payload_format`, and SHA-256 of the encoded payload.
[[nodiscard]] bool EncodeCanonicalCsvPayload(const TabularCsvDocument& doc,
                                             bool compress_zstd,
                                             std::string& payload_out,
                                             std::string& payload_format_out,
                                             std::string& payload_sha256_out,
                                             std::string& error_out,
                                             int zstd_level = 3);

// Decodes a `csv.v1` or `csv.zst.v1` payload into `TabularCsvDocument` with strict header check.
[[nodiscard]] bool DecodeCanonicalCsvPayload(std::string_view payload,
                                             std::string_view payload_format,
                                             const std::vector<std::string>& expected_headers,
                                             TabularCsvDocument& doc_out,
                                             std::string& error_out);

}  // namespace muon::conditions
