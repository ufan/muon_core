#include "muon/io/edm_io.hh"

#include <zstd.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <unordered_set>

#include "muon/edm/flat_table.hh"
#include "muon/edm/sha256.hh"
#include "muon/io/raw_stream_framer.hh"
#include "muon/pipeline/pipeline_compiler.hh"

namespace muon::io {

namespace {

using namespace muon::edm;

constexpr char kEdmMagic[8] = {'M', 'U', 'O', 'N', 'E', 'D', 'M', '1'};
constexpr char kFrameMagic[4] = {'M', 'F', 'R', 'M'};
constexpr char kProvMagic[4] = {'M', 'P', 'R', 'V'};
constexpr std::uint32_t kEdmFormatVersion = 1U;

template <typename T>
void AppendPod(std::vector<std::byte>& out, const T& val) {
  const std::size_t off = out.size();
  out.resize(off + sizeof(T));
  std::memcpy(out.data() + off, &val, sizeof(T));
}

void AppendStr(std::vector<std::byte>& out, const std::string& s) {
  const auto len = static_cast<std::uint32_t>(s.size());
  AppendPod(out, len);
  if (len > 0U) {
    const std::size_t off = out.size();
    out.resize(off + len);
    std::memcpy(out.data() + off, s.data(), len);
  }
}

template <typename T>
bool ReadPod(std::istream& is, T& val) {
  return static_cast<bool>(is.read(reinterpret_cast<char*>(&val), sizeof(T)));
}

bool ReadStr(std::istream& is, std::string& s) {
  std::uint32_t len = 0U;
  if (!ReadPod(is, len) || len > 16U * 1024U * 1024U) {
    return false;
  }
  s.resize(len);
  if (len > 0U && !is.read(s.data(), len)) {
    return false;
  }
  return true;
}

template <typename T>
bool UnpackPod(const std::byte* data, std::size_t size, std::size_t& pos, T& val) noexcept {
  if (pos + sizeof(T) > size) {
    return false;
  }
  std::memcpy(&val, data + pos, sizeof(T));
  pos += sizeof(T);
  return true;
}

bool UnpackStr(const std::byte* data, std::size_t size, std::size_t& pos, std::string& val) {
  std::uint32_t len = 0U;
  if (!UnpackPod(data, size, pos, len) || pos + len > size) {
    return false;
  }
  val.assign(reinterpret_cast<const char*>(data + pos), len);
  pos += len;
  return true;
}

bool CompressZstd(const std::vector<std::byte>& src, std::vector<std::byte>& dst) {
  const std::size_t bound = ZSTD_compressBound(src.size());
  dst.resize(bound);
  const std::size_t rc = ZSTD_compress(dst.data(), bound, src.data(), src.size(), 1);
  if (ZSTD_isError(rc)) {
    return false;
  }
  dst.resize(rc);
  return true;
}

bool DecompressZstd(const std::vector<std::byte>& src,
                    std::size_t raw_size,
                    std::vector<std::byte>& dst) {
  dst.resize(raw_size);
  if (raw_size == 0U) {
    return true;
  }
  const std::size_t rc = ZSTD_decompress(dst.data(), raw_size, src.data(), src.size());
  if (ZSTD_isError(rc) || rc != raw_size) {
    return false;
  }
  return true;
}

}  // namespace

struct EdmFileSource::Impl {
  std::ifstream ifs{};
  std::vector<ColumnSpec> file_columns{};
  std::vector<SlotId> file_to_batch_slot{};
  std::uint64_t batches_read{0};
  bool open{false};
  mutable bool prov_loaded{false};
  mutable std::string provenance_json{};
};

EdmFileSource::EdmFileSource(std::string edm_path)
    : edm_path_(std::move(edm_path)), impl_(std::make_unique<Impl>()) {}

EdmFileSource::~EdmFileSource() { Close(); }

bool EdmFileSource::DeclareOutputColumns(BatchSchema& schema,
                                         std::string_view owner_name,
                                         std::string& error_out) const {
  EdmInspectSummary info;
  if (!InspectEdmFile(edm_path_, info, error_out)) {
    return false;
  }
  for (const auto& cs : info.columns) {
    if (schema.FindSlot(cs.tag) == kInvalidSlotId) {
      if (schema.DeclareColumn(cs.tag, cs.type_name, owner_name, &error_out) == kInvalidSlotId) {
        return false;
      }
    }
  }
  return true;
}

bool EdmFileSource::Open(const BatchSchema& schema, std::string& error_out) {
  Close();
  impl_->ifs.open(edm_path_, std::ios::binary);
  if (!impl_->ifs.is_open()) {
    error_out = "EdmFileSource: failed to open '" + edm_path_ + "'";
    return false;
  }

  char magic[8]{};
  std::uint32_t ver = 0U;
  std::uint32_t ncols = 0U;
  if (!impl_->ifs.read(magic, 8) || std::memcmp(magic, kEdmMagic, 8U) != 0 ||
      !ReadPod(impl_->ifs, ver) || ver != kEdmFormatVersion || !ReadPod(impl_->ifs, ncols)) {
    error_out = "EdmFileSource: invalid .edm header in '" + edm_path_ + "'";
    return false;
  }

  impl_->file_columns.clear();
  impl_->file_to_batch_slot.clear();
  for (std::uint32_t i = 0; i < ncols; ++i) {
    ColumnSpec cs;
    cs.slot = i;
    if (!ReadStr(impl_->ifs, cs.tag) || !ReadStr(impl_->ifs, cs.type_name) ||
        !ReadStr(impl_->ifs, cs.owner_stage)) {
      error_out = "EdmFileSource: truncated schema header in '" + edm_path_ + "'";
      return false;
    }
    impl_->file_to_batch_slot.push_back(schema.FindSlot(cs.tag));
    impl_->file_columns.push_back(std::move(cs));
  }
  std::uint32_t header_crc = 0U;
  if (!ReadPod(impl_->ifs, header_crc)) {
    error_out = "EdmFileSource: missing header CRC";
    return false;
  }
  (void)header_crc;

  impl_->batches_read = 0U;
  impl_->open = true;
  return true;
}

bool EdmFileSource::NextBatch(BatchFrame& frame_out,
                              std::uint64_t& batch_id_out,
                              std::uint64_t& seq_no_out,
                              std::uint64_t& event_key_out,
                              bool& eof_out,
                              std::string& error_out) {
  if (!impl_->open) {
    error_out = "EdmFileSource not open";
    return false;
  }

  char fmagic[4]{};
  if (!impl_->ifs.read(fmagic, 4)) {
    if (impl_->ifs.eof()) {
      eof_out = true;
      return true;
    }
    error_out = "EdmFileSource read error";
    return false;
  }
  if (std::memcmp(fmagic, kProvMagic, 4U) == 0) {
    std::uint32_t plen = 0U;
    std::string pjson;
    std::uint32_t pcrc = 0U;
    if (ReadPod(impl_->ifs, plen) && plen <= 16U * 1024U * 1024U) {
      pjson.resize(plen);
      if ((plen == 0U || impl_->ifs.read(pjson.data(), plen)) && ReadPod(impl_->ifs, pcrc)) {
        impl_->provenance_json = std::move(pjson);
        impl_->prov_loaded = true;
      }
    }
    eof_out = true;
    return true;
  }
  if (std::memcmp(fmagic, kFrameMagic, 4U) != 0) {
    error_out = "EdmFileSource corrupt frame magic";
    return false;
  }

  std::uint64_t bid = 0U, seq = 0U, ekey = 0U, ts_ns = 0U;
  std::uint32_t stream_id = 0U, comp_len = 0U, raw_len = 0U, crc = 0U;
  std::string run_id;
  if (!ReadPod(impl_->ifs, bid) || !ReadPod(impl_->ifs, seq) || !ReadPod(impl_->ifs, ekey) ||
      !ReadPod(impl_->ifs, ts_ns) || !ReadPod(impl_->ifs, stream_id) ||
      !ReadStr(impl_->ifs, run_id) || !ReadPod(impl_->ifs, comp_len) ||
      !ReadPod(impl_->ifs, raw_len) || !ReadPod(impl_->ifs, crc)) {
    error_out = "EdmFileSource truncated frame header";
    return false;
  }

  std::vector<std::byte> comp_buf(comp_len);
  if (comp_len > 0U &&
      !impl_->ifs.read(reinterpret_cast<char*>(comp_buf.data()),
                       static_cast<std::streamsize>(comp_len))) {
    error_out = "EdmFileSource truncated compressed payload";
    return false;
  }

  std::vector<std::byte> raw_buf;
  if (!DecompressZstd(comp_buf, raw_len, raw_buf)) {
    error_out = "EdmFileSource Zstd decompression error";
    return false;
  }

  if (ComputeCrc32Mpeg2(raw_buf.data(), raw_buf.size()) != crc) {
    error_out = "EdmFileSource payload CRC-32/MPEG-2 mismatch (corrupt .edm frame)";
    return false;
  }

  frame_out.ResetForReuse();
  frame_out.set_batch_id(bid);
  frame_out.set_seq_no(seq);
  frame_out.set_event_key(ekey);
  frame_out.set_timestamp_ns(ts_ns);
  frame_out.set_source_stream_id(stream_id);
  frame_out.set_run_id(run_id);

  std::size_t pos = 0U;
  std::uint32_t n_written = 0U;
  if (!UnpackPod(raw_buf.data(), raw_buf.size(), pos, n_written)) {
    error_out = "EdmFileSource invalid payload table count";
    return false;
  }

  for (std::uint32_t k = 0U; k < n_written; ++k) {
    std::string tag;
    std::uint32_t col_bytes = 0U;
    if (!UnpackStr(raw_buf.data(), raw_buf.size(), pos, tag) ||
        !UnpackPod(raw_buf.data(), raw_buf.size(), pos, col_bytes) ||
        pos + col_bytes > raw_buf.size()) {
      error_out = "EdmFileSource invalid column slice";
      return false;
    }

    // Match by schema slot name into target BatchFrame.
    SlotId target_slot = kInvalidSlotId;
    for (std::size_t fi = 0U; fi < impl_->file_columns.size(); ++fi) {
      if (impl_->file_columns[fi].tag == tag) {
        target_slot = impl_->file_to_batch_slot[fi];
        break;
      }
    }
    if (target_slot != kInvalidSlotId) {
      auto* col = frame_out.RawMutableSlot(target_slot);
      if (col != nullptr) {
        std::size_t consumed = 0U;
        if (!col->DeserializeBinary(raw_buf.data() + pos, col_bytes, consumed)) {
          error_out = "EdmFileSource failed DeserializeBinary on '" + tag + "'";
          return false;
        }
        frame_out.CommitSlotWritten(target_slot);
      }
    }
    pos += col_bytes;
  }

  const std::uint64_t read_seq = impl_->batches_read++;
  batch_id_out = bid;
  seq_no_out = read_seq;
  event_key_out = ekey;
  eof_out = false;
  return true;
}

void EdmFileSource::Close() noexcept {
  if (impl_ && impl_->ifs.is_open()) {
    impl_->ifs.close();
  }
  if (impl_) {
    impl_->open = false;
  }
}

std::uint64_t EdmFileSource::TotalBatchesRead() const noexcept {
  return impl_ ? impl_->batches_read : 0U;
}

std::string EdmFileSource::SourceProvenanceJson() const {
  if (!impl_) {
    return {};
  }
  if (!impl_->prov_loaded) {
    EdmInspectSummary info;
    std::string ignore_err;
    if (InspectEdmFile(edm_path_, info, ignore_err) && info.has_provenance) {
      impl_->provenance_json = std::move(info.provenance_json);
    }
    impl_->prov_loaded = true;
  }
  return impl_->provenance_json;
}

std::optional<std::int64_t> EdmFileSource::InitialTimestampUtcNs() const noexcept {
  constexpr std::int64_t kMinValidUtcEpochNs = 946'684'800'000'000'000LL;
  try {
    const std::string prov = SourceProvenanceJson();
    if (!prov.empty()) {
      const auto pj = nlohmann::json::parse(prov, nullptr, false);
      if (!pj.is_discarded() && pj.is_object() && pj.contains("exposure_epochs") &&
          pj["exposure_epochs"].is_array()) {
        std::optional<std::int64_t> best_ep;
        for (const auto& ep : pj["exposure_epochs"]) {
          if (ep.is_object() && ep.contains("valid_from_utc_ns")) {
            const auto ts = ep["valid_from_utc_ns"].get<std::int64_t>();
            if (ts >= kMinValidUtcEpochNs && (!best_ep.has_value() || ts < *best_ep)) {
              best_ep = ts;
            }
          }
        }
        if (best_ep.has_value()) {
          return best_ep;
        }
      }
    }
    std::ifstream pfs(edm_path_, std::ios::binary);
    if (pfs.is_open()) {
      char magic[8]{};
      std::uint32_t ver = 0U, ncols = 0U, hcrc = 0U;
      if (pfs.read(magic, 8) && std::memcmp(magic, kEdmMagic, 8U) == 0 &&
          ReadPod(pfs, ver) && ver == kEdmFormatVersion && ReadPod(pfs, ncols)) {
        bool hdr_ok = true;
        for (std::uint32_t i = 0; i < ncols; ++i) {
          std::string s1, s2, s3;
          if (!ReadStr(pfs, s1) || !ReadStr(pfs, s2) || !ReadStr(pfs, s3)) {
            hdr_ok = false;
            break;
          }
        }
        if (hdr_ok && ReadPod(pfs, hcrc)) {
          char fmagic[4]{};
          std::uint64_t bid = 0U, seq = 0U, ekey = 0U, ts_ns = 0U;
          if (pfs.read(fmagic, 4) && std::memcmp(fmagic, kFrameMagic, 4U) == 0 &&
              ReadPod(pfs, bid) && ReadPod(pfs, seq) && ReadPod(pfs, ekey) &&
              ReadPod(pfs, ts_ns)) {
            if (ts_ns >= static_cast<std::uint64_t>(kMinValidUtcEpochNs)) {
              return static_cast<std::int64_t>(ts_ns);
            }
          }
        }
      }
    }
    const std::uint64_t path_ns = ParseRunStartUtcNsFromPath(edm_path_);
    if (path_ns >= static_cast<std::uint64_t>(kMinValidUtcEpochNs)) {
      return static_cast<std::int64_t>(path_ns);
    }
  } catch (...) {
  }
  return std::nullopt;
}

struct EdmBinarySink::Impl {
  std::ofstream ofs{};
  const BatchSchema* schema{nullptr};
  std::unordered_set<std::string> keep_set{};
  std::uint64_t frames_written{0};
  std::uint64_t next_expected_seq{0};
  std::map<std::uint64_t, std::vector<std::byte>> pending_encoded{};
  std::string provenance_json{};
  bool open{false};
};

void EdmBinarySink::SetProvenanceJson(std::string provenance_json) {
  if (impl_) {
    impl_->provenance_json = std::move(provenance_json);
  }
}

EdmBinarySink::EdmBinarySink(std::string edm_path, std::vector<std::string> filter_columns)
    : edm_path_(std::move(edm_path)),
      filter_columns_(std::move(filter_columns)),
      impl_(std::make_unique<Impl>()) {}

EdmBinarySink::~EdmBinarySink() {
  std::string err;
  (void)Close(err);
}

bool EdmBinarySink::Open(const BatchSchema& schema, std::string& error_out) {
  impl_->schema = &schema;
  impl_->keep_set.clear();
  for (const auto& c : filter_columns_) {
    impl_->keep_set.insert(c);
  }
  impl_->ofs.open(edm_path_, std::ios::binary | std::ios::trunc);
  if (!impl_->ofs.is_open()) {
    error_out = "EdmBinarySink: failed to open '" + edm_path_ + "'";
    return false;
  }

  std::vector<ColumnSpec> saved_specs;
  for (const auto& sp : schema.specs()) {
    if (impl_->keep_set.empty() || impl_->keep_set.count(sp.tag) > 0U) {
      saved_specs.push_back(sp);
    }
  }

  std::vector<std::byte> hdr;
  hdr.insert(hdr.end(), reinterpret_cast<const std::byte*>(kEdmMagic),
             reinterpret_cast<const std::byte*>(kEdmMagic) + 8U);
  AppendPod(hdr, kEdmFormatVersion);
  AppendPod(hdr, static_cast<std::uint32_t>(saved_specs.size()));
  for (const auto& sp : saved_specs) {
    AppendStr(hdr, sp.tag);
    AppendStr(hdr, sp.type_name);
    AppendStr(hdr, sp.owner_stage);
  }
  const std::uint32_t hcrc = ComputeCrc32Mpeg2(hdr.data(), hdr.size());
  AppendPod(hdr, hcrc);
  impl_->ofs.write(reinterpret_cast<const char*>(hdr.data()),
                   static_cast<std::streamsize>(hdr.size()));

  impl_->frames_written = 0U;
  impl_->next_expected_seq = 0U;
  impl_->pending_encoded.clear();
  impl_->open = impl_->ofs.good();
  return impl_->open;
}

bool EdmBinarySink::Consume(const BatchFrame& frame, std::string& error_out) {
  if (!impl_->open || impl_->schema == nullptr) {
    error_out = "EdmBinarySink not open";
    return false;
  }

  std::vector<std::pair<std::string, std::vector<std::byte>>> cols_data;
  for (const auto& sp : impl_->schema->specs()) {
    if (!impl_->keep_set.empty() && impl_->keep_set.count(sp.tag) == 0U) {
      continue;
    }
    if (!frame.SlotWritten(sp.slot)) {
      continue;
    }
    const auto* col = frame.RawConstSlot(sp.slot);
    if (col == nullptr) {
      continue;
    }
    std::vector<std::byte> bytes;
    if (!col->SerializeBinary(bytes)) {
      error_out = "EdmBinarySink SerializeBinary failed on '" + sp.tag + "'";
      return false;
    }
    cols_data.emplace_back(sp.tag, std::move(bytes));
  }

  std::vector<std::byte> raw_buf;
  AppendPod(raw_buf, static_cast<std::uint32_t>(cols_data.size()));
  for (const auto& [tag, bytes] : cols_data) {
    AppendStr(raw_buf, tag);
    AppendPod(raw_buf, static_cast<std::uint32_t>(bytes.size()));
    raw_buf.insert(raw_buf.end(), bytes.begin(), bytes.end());
  }

  std::vector<std::byte> comp_buf;
  if (!CompressZstd(raw_buf, comp_buf)) {
    error_out = "EdmBinarySink Zstd compression failed";
    return false;
  }
  const std::uint32_t crc = ComputeCrc32Mpeg2(raw_buf.data(), raw_buf.size());

  std::vector<std::byte> record;
  record.insert(record.end(), reinterpret_cast<const std::byte*>(kFrameMagic),
                reinterpret_cast<const std::byte*>(kFrameMagic) + 4U);
  AppendPod(record, frame.batch_id());
  AppendPod(record, frame.seq_no());
  AppendPod(record, frame.event_key());
  AppendPod(record, frame.timestamp_ns());
  AppendPod(record, frame.source_stream_id());
  AppendStr(record, frame.run_id());
  AppendPod(record, static_cast<std::uint32_t>(comp_buf.size()));
  AppendPod(record, static_cast<std::uint32_t>(raw_buf.size()));
  AppendPod(record, crc);
  record.insert(record.end(), comp_buf.begin(), comp_buf.end());

  impl_->pending_encoded[frame.seq_no()] = std::move(record);
  auto drain_contiguous = [&]() -> bool {
    while (true) {
      auto it = impl_->pending_encoded.find(impl_->next_expected_seq);
      if (it == impl_->pending_encoded.end()) {
        break;
      }
      impl_->ofs.write(reinterpret_cast<const char*>(it->second.data()),
                       static_cast<std::streamsize>(it->second.size()));
      if (!impl_->ofs.good()) {
        error_out = "EdmBinarySink write failure on '" + edm_path_ + "'";
        return false;
      }
      impl_->pending_encoded.erase(it);
      ++impl_->next_expected_seq;
      ++impl_->frames_written;
    }
    return true;
  };

  if (!drain_contiguous()) {
    return false;
  }

  // Bounded reorder window: if an upstream branch/filter drops seq_nos cleanly,
  // flush forward instead of stalling indefinitely in RAM.
  constexpr std::size_t kMaxReorderWindow = 64U;
  while (!impl_->pending_encoded.empty() &&
         (impl_->pending_encoded.size() > kMaxReorderWindow ||
          impl_->pending_encoded.rbegin()->first >= impl_->next_expected_seq + kMaxReorderWindow)) {
    impl_->next_expected_seq = impl_->pending_encoded.begin()->first;
    if (!drain_contiguous()) {
      return false;
    }
  }
  return true;
}

bool EdmBinarySink::Close(std::string& error_out) {
  if (impl_ && impl_->open) {
    for (const auto& [seq, rec] : impl_->pending_encoded) {
      (void)seq;
      impl_->ofs.write(reinterpret_cast<const char*>(rec.data()),
                       static_cast<std::streamsize>(rec.size()));
      if (!impl_->ofs.good()) {
        error_out = "EdmBinarySink write failure on close for '" + edm_path_ + "'";
        impl_->ofs.close();
        impl_->open = false;
        return false;
      }
      ++impl_->frames_written;
    }
    impl_->pending_encoded.clear();
    if (!impl_->provenance_json.empty()) {
      std::vector<std::byte> trailer;
      trailer.insert(trailer.end(), reinterpret_cast<const std::byte*>(kProvMagic),
                     reinterpret_cast<const std::byte*>(kProvMagic) + 4U);
      AppendPod(trailer, static_cast<std::uint32_t>(impl_->provenance_json.size()));
      trailer.insert(trailer.end(),
                     reinterpret_cast<const std::byte*>(impl_->provenance_json.data()),
                     reinterpret_cast<const std::byte*>(impl_->provenance_json.data()) +
                         impl_->provenance_json.size());
      const std::uint32_t tcrc = ComputeCrc32Mpeg2(trailer.data(), trailer.size());
      AppendPod(trailer, tcrc);
      impl_->ofs.write(reinterpret_cast<const char*>(trailer.data()),
                       static_cast<std::streamsize>(trailer.size()));
    }
    impl_->ofs.flush();
    const bool ok = impl_->ofs.good();
    impl_->ofs.close();
    impl_->open = false;
    if (!ok) {
      error_out = "EdmBinarySink flush error on '" + edm_path_ + "'";
      return false;
    }
  }
  return true;
}

std::uint64_t EdmBinarySink::frames_written() const noexcept {
  return impl_ ? impl_->frames_written : 0U;
}

bool InspectEdmFile(const std::string& edm_path,
                    EdmInspectSummary& out,
                    std::string& error_out) {
  std::error_code ec;
  out = EdmInspectSummary{};
  out.file_path = edm_path;
  out.byte_size = static_cast<std::uint64_t>(std::filesystem::file_size(edm_path, ec));

  std::ifstream ifs(edm_path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "InspectEdmFile failed to open '" + edm_path + "'";
    return false;
  }

  char magic[8]{};
  std::uint32_t ncols = 0U;
  if (!ifs.read(magic, 8) || std::memcmp(magic, kEdmMagic, 8U) != 0 ||
      !ReadPod(ifs, out.format_version) || !ReadPod(ifs, ncols)) {
    error_out = "InspectEdmFile invalid header in '" + edm_path + "'";
    return false;
  }
  for (std::uint32_t i = 0; i < ncols; ++i) {
    ColumnSpec cs;
    cs.slot = i;
    if (!ReadStr(ifs, cs.tag) || !ReadStr(ifs, cs.type_name) || !ReadStr(ifs, cs.owner_stage)) {
      error_out = "InspectEdmFile truncated schema";
      return false;
    }
    out.columns.push_back(std::move(cs));
  }
  std::uint32_t hcrc = 0U;
  (void)ReadPod(ifs, hcrc);

  while (true) {
    char fmagic[4]{};
    if (!ifs.read(fmagic, 4)) break;
    if (std::memcmp(fmagic, kProvMagic, 4U) == 0) {
      std::uint32_t plen = 0U, pcrc = 0U;
      if (!ReadPod(ifs, plen) || plen > 16U * 1024U * 1024U) break;
      std::string pjson(plen, '\0');
      if (plen > 0U && !ifs.read(pjson.data(), plen)) break;
      if (!ReadPod(ifs, pcrc)) break;
      std::vector<std::byte> check;
      check.insert(check.end(), reinterpret_cast<const std::byte*>(kProvMagic),
                   reinterpret_cast<const std::byte*>(kProvMagic) + 4U);
      AppendPod(check, plen);
      check.insert(check.end(), reinterpret_cast<const std::byte*>(pjson.data()),
                   reinterpret_cast<const std::byte*>(pjson.data()) + plen);
      if (ComputeCrc32Mpeg2(check.data(), check.size()) == pcrc) {
        out.has_provenance = true;
        out.provenance_json = std::move(pjson);
      }
      break;
    }
    if (std::memcmp(fmagic, kFrameMagic, 4U) != 0) break;
    std::uint64_t u64 = 0U;
    std::uint32_t stream_id = 0U, comp_len = 0U, raw_len = 0U, crc = 0U;
    std::string run_id;
    if (!ReadPod(ifs, u64) || !ReadPod(ifs, u64) || !ReadPod(ifs, u64) ||
        !ReadPod(ifs, u64) || !ReadPod(ifs, stream_id) || !ReadStr(ifs, run_id) ||
        !ReadPod(ifs, comp_len) || !ReadPod(ifs, raw_len) || !ReadPod(ifs, crc)) {
      break;
    }
    ifs.seekg(static_cast<std::streamoff>(comp_len), std::ios::cur);
    if (!ifs.good()) break;
    ++out.frame_count;
  }
  return true;
}

struct EdmSchemaReaderAutoReg {
  EdmSchemaReaderAutoReg() {
    muon::pipeline::PipelineCompiler::RegisterSourceSchemaReader(
        "edm", [](const muon::pipeline::SourceSpec& s, muon::edm::BatchSchema& schema,
                  std::string& error_out) {
          if (s.path.empty()) {
            return true;
          }
          EdmFileSource src(s.path);
          return src.DeclareOutputColumns(schema, s.id, error_out);
        });
  }
} g_edm_schema_reader_auto_reg;

}  // namespace muon::io
