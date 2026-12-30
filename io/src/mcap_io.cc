#include "muon/io/mcap_io.hh"

#define MCAP_IMPLEMENTATION
#include <mcap/mcap.hpp>

#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "muon/conditions/v3/store.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/io/data_sinks.hh"
#include "muon/io/raw_stream_framer.hh"

namespace muon::io {

namespace {

using namespace muon::edm;
using namespace muon::preprocess;

constexpr const char* kMcapConditionsAttachmentName = "muon.conditions_bundle";
constexpr const char* kMcapProvenanceAttachmentName = "muon.provenance.v1";

bool IsRawFramesTopic(std::string_view topic, std::string_view schema_name) noexcept {
  return topic == "/daq/raw_frames" || topic == "/raw_frames" || topic == "raw_frames" ||
         schema_name == "muon.daq.raw_bytes.v1" || schema_name == "muon.fx3.raw_frame";
}

bool IsControlStatusTopic(std::string_view topic) noexcept {
  return topic == "/daq/control_status" || topic == "/control_status";
}

bool IsClockCorrTopic(std::string_view topic, std::string_view schema_name) noexcept {
  return topic == "/daq/clock_corr" || topic == "/clock_corr" || topic == "clock_corr" ||
         schema_name == "muon.daq.clock_corr.v1" ||
         schema_name == "muon.system.ClockCorrelation.v1";
}

struct McapClockAnchor {
  std::int64_t dev_ns{0};
  std::int64_t utc_ns{0};
  std::int64_t offset_ns{0};
  bool has_utc_pair{false};
  double slope{1.0};
};

bool TryParseJsonInt64(const nlohmann::json& j, std::int64_t& out) noexcept {
  try {
    if (j.is_number_integer()) {
      out = j.get<std::int64_t>();
      return true;
    }
    if (j.is_number_unsigned()) {
      out = static_cast<std::int64_t>(j.get<std::uint64_t>());
      return true;
    }
    if (j.is_string()) {
      const auto s = j.get<std::string>();
      if (!s.empty()) {
        out = std::stoll(s);
        return true;
      }
    }
  } catch (...) {
  }
  return false;
}

bool TryParseClockCorrAnchor(const nlohmann::json& j,
                             std::uint64_t msg_log_time_ns,
                             McapClockAnchor& out) noexcept {
  out = McapClockAnchor{};
  try {
    if (j.contains("slope") && j["slope"].is_number()) {
      out.slope = j["slope"].get<double>();
    }
    // Canonical schema: muon.system.ClockCorrelation.v1
    if (j.contains("host_timestamp") && j["host_timestamp"].is_object()) {
      const auto& ht = j["host_timestamp"];
      std::int64_t utc = 0;
      if (ht.contains("utc_ns") && TryParseJsonInt64(ht["utc_ns"], utc) && utc > 0) {
        out.utc_ns = utc;
        out.has_utc_pair = true;
        std::int64_t mono = 0;
        if (ht.contains("mono_ns") && TryParseJsonInt64(ht["mono_ns"], mono) && mono > 0) {
          out.dev_ns = mono;
        } else if (msg_log_time_ns > 0U) {
          out.dev_ns = static_cast<std::int64_t>(msg_log_time_ns);
        } else {
          std::int64_t ticks = 0;
          std::int64_t period_ns = 8;
          if (j.contains("source_ticks") && TryParseJsonInt64(j["source_ticks"], ticks)) {
            if (j.contains("tick_period_ns") && j["tick_period_ns"].is_number()) {
              period_ns = static_cast<std::int64_t>(std::llround(j["tick_period_ns"].get<double>()));
            }
            out.dev_ns = ticks * std::max<std::int64_t>(1, period_ns);
          }
        }
        return true;
      }
    }
    // Legacy flat schema: {"utc_ns": ..., "device_ns"|"mono_ns"|"unwrapped_ticks": ...}
    if (j.contains("utc_ns")) {
      std::int64_t utc = 0;
      if (!TryParseJsonInt64(j["utc_ns"], utc)) {
        return false;
      }
      out.utc_ns = utc;
      out.has_utc_pair = true;
      std::int64_t dev = 0;
      if (j.contains("device_ns") && TryParseJsonInt64(j["device_ns"], dev)) {
        out.dev_ns = dev;
      } else if (j.contains("mono_ns") && TryParseJsonInt64(j["mono_ns"], dev)) {
        out.dev_ns = dev;
      } else if (j.contains("unwrapped_ticks") && TryParseJsonInt64(j["unwrapped_ticks"], dev)) {
        out.dev_ns = dev * 8LL;
      } else {
        out.dev_ns = static_cast<std::int64_t>(msg_log_time_ns);
      }
      return true;
    }
    if (j.contains("offset_ns")) {
      std::int64_t off = 0;
      if (!TryParseJsonInt64(j["offset_ns"], off)) {
        return false;
      }
      out.offset_ns = off;
      out.dev_ns = static_cast<std::int64_t>(msg_log_time_ns);
      return true;
    }
  } catch (...) {
  }
  return false;
}

void CollectMcapClockAnchorsAndProvenanceUtc(
    mcap::McapReader& reader,
    const std::unordered_set<std::string>& clock_topics,
    bool has_channel_summary,
    std::vector<McapClockAnchor>& anchors_out,
    std::optional<std::int64_t>& provenance_utc_ns_out,
    std::optional<std::int64_t>& provenance_mono_ns_out) {
  constexpr std::int64_t kMinValidUtcEpochNs = 946'684'800'000'000'000LL;
  anchors_out.clear();
  provenance_utc_ns_out.reset();
  provenance_mono_ns_out.reset();

  // 1. Read `muon.run_provenance` metadata (`started_utc_ns` / `start_utc_ns` and `started_mono_ns` / `start_mono_ns`).
  if (reader.dataSource() != nullptr) {
    const auto md_range = reader.metadataIndexes().equal_range("muon.run_provenance");
    for (auto it = md_range.first; it != md_range.second; ++it) {
      mcap::Record rec;
      mcap::Metadata md;
      if (mcap::McapReader::ReadRecord(*reader.dataSource(), it->second.offset, &rec).ok() &&
          mcap::McapReader::ParseMetadata(rec, &md).ok()) {
        for (const char* k : {"started_utc_ns", "start_utc_ns"}) {
          const auto sit = md.metadata.find(k);
          if (sit != md.metadata.end() && !sit->second.empty()) {
            try {
              const std::int64_t v = std::stoll(sit->second);
              if (v >= kMinValidUtcEpochNs &&
                  (!provenance_utc_ns_out.has_value() || v < *provenance_utc_ns_out)) {
                provenance_utc_ns_out = v;
              }
            } catch (...) {
            }
          }
        }
        for (const char* k : {"started_mono_ns", "start_mono_ns"}) {
          const auto mit = md.metadata.find(k);
          if (mit != md.metadata.end() && !mit->second.empty()) {
            try {
              const std::int64_t v = std::stoll(mit->second);
              if (v > 0 && !provenance_mono_ns_out.has_value()) {
                provenance_mono_ns_out = v;
              }
            } catch (...) {
            }
          }
        }
      }
    }
  }

  // 2. Read `/daq/clock_corr` anchors (supporting both ClockCorrelation.v1 and legacy flat JSON).
  if (!has_channel_summary || !clock_topics.empty()) {
    mcap::ReadMessageOptions clock_opts{};
    clock_opts.readOrder = mcap::ReadMessageOptions::ReadOrder::FileOrder;
    if (has_channel_summary) {
      clock_opts.topicFilter = [clock_topics](std::string_view topic) {
        return clock_topics.find(std::string(topic)) != clock_topics.end();
      };
    } else {
      clock_opts.topicFilter = [](std::string_view topic) {
        return IsClockCorrTopic(topic, {});
      };
    }
    auto clock_view = reader.readMessages([](const mcap::Status&) {}, clock_opts);
    for (const auto& msg_view : clock_view) {
      const auto& ch = *msg_view.channel;
      const std::string_view sch_name =
          msg_view.schema ? std::string_view(msg_view.schema->name) : std::string_view{};
      if (!IsClockCorrTopic(ch.topic, sch_name)) continue;
      try {
        const std::string payload(reinterpret_cast<const char*>(msg_view.message.data),
                                  msg_view.message.dataSize);
        const auto j = nlohmann::json::parse(payload);
        McapClockAnchor a{};
        if (TryParseClockCorrAnchor(j, msg_view.message.logTime, a)) {
          anchors_out.push_back(a);
        }
      } catch (...) {
      }
    }
  }

  // 3. Fallback anchor from `muon.run_provenance` (started_mono_ns -> started_utc_ns) if no clock_corr anchors exist.
  if (anchors_out.empty() && provenance_utc_ns_out.has_value() &&
      provenance_mono_ns_out.has_value()) {
    McapClockAnchor a{};
    a.dev_ns = *provenance_mono_ns_out;
    a.utc_ns = *provenance_utc_ns_out;
    a.has_utc_pair = true;
    a.slope = 1.0;
    anchors_out.push_back(a);
  }

  if (!anchors_out.empty()) {
    std::sort(anchors_out.begin(), anchors_out.end(),
              [](const McapClockAnchor& a, const McapClockAnchor& b) noexcept {
                return a.dev_ns < b.dev_ns;
              });
  }
}

std::uint64_t ApplyClockAnchors(std::uint64_t raw_ts_ns,
                                const std::vector<McapClockAnchor>& anchors) noexcept {
  if (anchors.empty()) {
    return raw_ts_ns;
  }
  const McapClockAnchor* best = &anchors.front();
  const auto r_signed = static_cast<std::int64_t>(raw_ts_ns);
  for (const auto& a : anchors) {
    if (a.dev_ns <= r_signed) {
      best = &a;
    } else {
      break;
    }
  }
  if (best->has_utc_pair) {
    const double dt = static_cast<double>(r_signed - best->dev_ns) * best->slope;
    const std::int64_t res = best->utc_ns + static_cast<std::int64_t>(std::llround(dt));
    return (res > 0) ? static_cast<std::uint64_t>(res) : 0U;
  }
  const std::int64_t res = r_signed + best->offset_ns;
  return (res > 0) ? static_cast<std::uint64_t>(res) : 0U;
}

bool ReadAttachmentByName(mcap::McapReader& reader,
                          std::string_view name,
                          std::string& bytes_out) {
  bytes_out.clear();
  if (reader.dataSource() == nullptr) {
    return false;
  }
  const auto range = reader.attachmentIndexes().equal_range(std::string(name));
  for (auto it = range.first; it != range.second; ++it) {
    mcap::Record rec;
    mcap::Attachment att;
    if (mcap::McapReader::ReadRecord(*reader.dataSource(), it->second.offset, &rec).ok() &&
        mcap::McapReader::ParseAttachment(rec, &att).ok()) {
      bytes_out.assign(reinterpret_cast<const char*>(att.data), att.dataSize);
      return true;
    }
  }
  return false;
}

}  // namespace

struct McapChunkSource::Impl {
  std::unique_ptr<mcap::McapReader> reader{};
  std::optional<mcap::LinearMessageView> view{};
  std::optional<mcap::LinearMessageView::Iterator> it{};
  std::optional<mcap::LinearMessageView::Iterator> end_it{};
  std::unordered_set<std::string> raw_topics{};
  bool filter_by_topic{false};
  std::uint64_t seq{0};
  std::uint64_t offset{0};
  RawSourceMetadata meta{};
  std::string last_error{};
  bool open{false};
};

McapChunkSource::McapChunkSource(std::string mcap_path, std::string run_id_override)
    : mcap_path_(std::move(mcap_path)),
      run_id_override_(std::move(run_id_override)),
      impl_(std::make_unique<Impl>()) {}

McapChunkSource::~McapChunkSource() { Close(); }

bool McapChunkSource::Open() {
  Close();
  impl_->reader = std::make_unique<mcap::McapReader>();
  const auto st = impl_->reader->open(mcap_path_);
  if (!st.ok()) {
    impl_->last_error = "Failed to open MCAP '" + mcap_path_ + "': " + st.message;
    impl_->reader.reset();
    return false;
  }
  (void)impl_->reader->readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);

  impl_->meta = RawSourceMetadata{};
  impl_->meta.mode = "mcap";
  impl_->meta.source_id = mcap_path_;
  impl_->meta.clock_policy = RawClockPolicy::kReplayRecordedTime;
  impl_->meta.run_id = run_id_override_;

  if (impl_->meta.run_id.empty()) {
    const auto md_range = impl_->reader->metadataIndexes().equal_range("muon.run_provenance");
    for (auto it = md_range.first; it != md_range.second; ++it) {
      mcap::Record rec;
      mcap::Metadata md;
      if (impl_->reader->dataSource() != nullptr &&
          mcap::McapReader::ReadRecord(*impl_->reader->dataSource(), it->second.offset, &rec)
              .ok() &&
          mcap::McapReader::ParseMetadata(rec, &md).ok()) {
        auto r_it = md.metadata.find("run_id");
        if (r_it != md.metadata.end()) {
          impl_->meta.run_id = r_it->second;
          break;
        }
      }
    }
  }

  impl_->raw_topics.clear();
  for (const auto& [cid, ch_ptr] : impl_->reader->channels()) {
    (void)cid;
    if (!ch_ptr) continue;
    std::string_view sch_name{};
    if (ch_ptr->schemaId != 0U) {
      const auto sch_ptr = impl_->reader->schema(ch_ptr->schemaId);
      if (sch_ptr) sch_name = sch_ptr->name;
    }
    if (IsRawFramesTopic(ch_ptr->topic, sch_name)) {
      impl_->raw_topics.insert(ch_ptr->topic);
    }
  }

  mcap::ReadMessageOptions opts{};
  opts.readOrder = mcap::ReadMessageOptions::ReadOrder::FileOrder;
  impl_->filter_by_topic = !impl_->reader->channels().empty();
  if (impl_->filter_by_topic) {
    const auto allowed = impl_->raw_topics;
    opts.topicFilter = [allowed](std::string_view topic) {
      return allowed.find(std::string(topic)) != allowed.end();
    };
  }

  impl_->view.emplace(impl_->reader->readMessages(
      [this](const mcap::Status& s) {
        if (!s.ok() && impl_->last_error.empty()) {
          impl_->last_error = s.message;
        }
      },
      opts));
  impl_->it.emplace(impl_->view->begin());
  impl_->end_it.emplace(impl_->view->end());
  impl_->seq = 0U;
  impl_->offset = 0U;
  impl_->open = true;
  return true;
}

void McapChunkSource::Close() noexcept {
  if (impl_) {
    impl_->it.reset();
    impl_->end_it.reset();
    impl_->view.reset();
    if (impl_->reader) {
      impl_->reader->close();
      impl_->reader.reset();
    }
    impl_->raw_topics.clear();
    impl_->open = false;
  }
}

RawReadStatus McapChunkSource::Read(RawStreamChunk& chunk_out, int /*timeout_ms*/) {
  if (!impl_->open || !impl_->view.has_value() || !impl_->it.has_value() ||
      !impl_->end_it.has_value()) {
    impl_->last_error = "McapChunkSource not open";
    return RawReadStatus::kError;
  }
  while (*impl_->it != *impl_->end_it) {
    const auto& msg_view = **impl_->it;
    const auto& ch = *msg_view.channel;
    const std::string_view sch_name =
        msg_view.schema ? std::string_view(msg_view.schema->name) : std::string_view{};
    if (!IsRawFramesTopic(ch.topic, sch_name) || IsControlStatusTopic(ch.topic)) {
      ++(*impl_->it);
      continue;
    }
    chunk_out = RawStreamChunk{};
    chunk_out.bytes.assign(msg_view.message.data,
                           msg_view.message.data + msg_view.message.dataSize);
    const std::uint64_t log_time_ns = msg_view.message.logTime;
    ++(*impl_->it);

    chunk_out.sequence_no = impl_->seq++;
    chunk_out.stream_offset_bytes = impl_->offset;
    impl_->offset += chunk_out.bytes.size();
    chunk_out.observed_mono_ns = log_time_ns;
    chunk_out.recorded_mono_ns = log_time_ns;
    chunk_out.clock_policy = RawClockPolicy::kReplayRecordedTime;
    chunk_out.flags = (chunk_out.sequence_no == 0U) ? kRawChunkFlagRunStart : 0U;
    chunk_out.run_id = impl_->meta.run_id;
    chunk_out.source_id = mcap_path_;
    return RawReadStatus::kOk;
  }
  return RawReadStatus::kEndOfStream;
}

RawSourceMetadata McapChunkSource::metadata() const {
  return impl_ ? impl_->meta : RawSourceMetadata{};
}

std::string McapChunkSource::last_error() const {
  return impl_ ? impl_->last_error : std::string{};
}

namespace {

bool IsMcapFileHeaderOrExt(const std::string& file_path) {
  std::ifstream ifs(file_path, std::ios::binary);
  if (ifs.is_open()) {
    char magic[8]{};
    ifs.read(magic, sizeof(magic));
    static constexpr char kMcapMagic[8] = {'\x89', 'M', 'C', 'A', 'P', '0', '\r', '\n'};
    if (ifs.gcount() == 8 && std::equal(std::begin(kMcapMagic), std::end(kMcapMagic), magic)) {
      return true;
    }
  }
  const auto ext = std::filesystem::path(file_path).extension().string();
  return ext == ".mcap" || ext == ".MCAP";
}

std::string TryReadRunManifestId(const std::string& seg_path) {
  std::error_code ec;
  const auto parent = std::filesystem::path(seg_path).parent_path();
  if (parent.empty()) return {};
  for (const auto& cand : {parent / "run_manifest.json", parent.parent_path() / "run_manifest.json"}) {
    if (!cand.empty() && std::filesystem::is_regular_file(cand, ec)) {
      std::ifstream mfs(cand);
      if (mfs.is_open()) {
        try {
          const auto j = nlohmann::json::parse(mfs);
          if (j.is_object() && j.contains("run_id") && j["run_id"].is_string()) {
            const auto rid = j["run_id"].get<std::string>();
            if (!rid.empty()) return rid;
          }
        } catch (...) {
        }
      }
    }
  }
  return {};
}

}  // namespace

struct MultiSegmentChunkSource::Impl {
  std::unique_ptr<IRawChunkSource> current{};
  std::size_t seg_idx{0U};
  std::uint64_t global_seq{0U};
  std::uint64_t global_offset{0U};
  bool seg_first_chunk{true};
  RawSourceMetadata meta{};
  std::string last_error{};
  bool open{false};

  bool OpenSegmentAt(std::size_t idx,
                     const std::vector<std::string>& paths,
                     const std::string& run_id,
                     std::size_t dat_chunk_bytes) {
    current.reset();
    if (idx >= paths.size()) return false;
    const std::string& p = paths[idx];
    if (IsMcapFileHeaderOrExt(p)) {
      current = std::make_unique<McapChunkSource>(p, run_id);
    } else {
      current = std::make_unique<RawDatChunkSource>(p, dat_chunk_bytes, run_id);
    }
    if (!current->Open()) {
      last_error = current->last_error();
      if (last_error.empty()) {
        last_error = "Failed opening segment '" + p + "'";
      }
      current.reset();
      return false;
    }
    seg_idx = idx;
    seg_first_chunk = true;
    return true;
  }
};

MultiSegmentChunkSource::MultiSegmentChunkSource(std::vector<std::string> segment_paths,
                                                 std::string run_id_override,
                                                 std::size_t dat_chunk_bytes)
    : segment_paths_(std::move(segment_paths)),
      run_id_override_(std::move(run_id_override)),
      dat_chunk_bytes_(dat_chunk_bytes == 0U ? 262144U : dat_chunk_bytes),
      impl_(std::make_unique<Impl>()) {}

MultiSegmentChunkSource::~MultiSegmentChunkSource() { Close(); }

bool MultiSegmentChunkSource::Open() {
  Close();
  if (segment_paths_.empty()) {
    impl_->last_error = "MultiSegmentChunkSource requires at least one segment file";
    return false;
  }
  std::string eff_run_id = run_id_override_;
  if (eff_run_id.empty()) {
    eff_run_id = TryReadRunManifestId(segment_paths_.front());
  }
  if (!impl_->OpenSegmentAt(0U, segment_paths_, eff_run_id, dat_chunk_bytes_)) {
    return false;
  }
  impl_->meta = impl_->current->metadata();
  if (!eff_run_id.empty()) {
    impl_->meta.run_id = eff_run_id;
  }
  if (segment_paths_.size() > 1U) {
    impl_->meta.source_id = segment_paths_.front();
  }
  impl_->global_seq = 0U;
  impl_->global_offset = 0U;
  impl_->open = true;
  return true;
}

void MultiSegmentChunkSource::Close() noexcept {
  if (impl_) {
    if (impl_->current) {
      impl_->current->Close();
      impl_->current.reset();
    }
    impl_->open = false;
  }
}

RawReadStatus MultiSegmentChunkSource::Read(RawStreamChunk& chunk_out, int timeout_ms) {
  if (!impl_ || !impl_->open) {
    if (impl_) impl_->last_error = "MultiSegmentChunkSource is not open";
    return RawReadStatus::kError;
  }
  while (impl_->current) {
    const auto st = impl_->current->Read(chunk_out, timeout_ms);
    if (st == RawReadStatus::kOk) {
      chunk_out.sequence_no = impl_->global_seq++;
      chunk_out.stream_offset_bytes = impl_->global_offset;
      impl_->global_offset += chunk_out.bytes.size();
      if (impl_->seg_first_chunk) {
        chunk_out.flags |= kRawChunkFlagRunStart;
        impl_->seg_first_chunk = false;
      } else {
        chunk_out.flags &= ~kRawChunkFlagRunStart;
      }
      if (!impl_->meta.run_id.empty()) {
        chunk_out.run_id = impl_->meta.run_id;
      }
      return RawReadStatus::kOk;
    }
    if (st == RawReadStatus::kEndOfStream) {
      impl_->current->Close();
      impl_->current.reset();
      const std::size_t next_idx = impl_->seg_idx + 1U;
      if (next_idx >= segment_paths_.size()) {
        return RawReadStatus::kEndOfStream;
      }
      if (!impl_->OpenSegmentAt(next_idx, segment_paths_, impl_->meta.run_id, dat_chunk_bytes_)) {
        return RawReadStatus::kError;
      }
      continue;
    }
    impl_->last_error = impl_->current->last_error();
    return st;
  }
  return RawReadStatus::kEndOfStream;
}

RawSourceMetadata MultiSegmentChunkSource::metadata() const {
  return impl_ ? impl_->meta : RawSourceMetadata{};
}

std::string MultiSegmentChunkSource::last_error() const {
  return impl_ ? impl_->last_error : std::string{};
}

struct McapFileSource::Impl {
  SlotId slot{kInvalidSlotId};
  std::unique_ptr<mcap::McapReader> reader{};
  std::optional<mcap::LinearMessageView> view{};
  std::optional<mcap::LinearMessageView::Iterator> it{};
  std::optional<mcap::LinearMessageView::Iterator> end_it{};
  std::unique_ptr<IRawStreamFramer> framer{};
  std::vector<McapClockAnchor> clock_anchors{};
  std::uint64_t base_utc{0U};
  bool framer_flushed{false};
  std::string stream_error{};
  std::deque<FramedRawChunk> ready_batches{};
  std::uint64_t batches_emitted{0};
  bool open{false};
  mutable bool meta_loaded{false};
  mutable std::optional<std::string> cond_bundle_zstd{};
  mutable std::string provenance_json{};
  mutable bool ts_probed{false};
  mutable std::optional<std::int64_t> initial_utc_ns{};

  void EnsureMetaLoaded(const std::string& path) const {
    if (meta_loaded) {
      return;
    }
    meta_loaded = true;
    std::string bundle;
    std::string ignore_err;
    if (ExtractMcapConditionsBundleZstd(path, bundle, ignore_err) && !bundle.empty()) {
      cond_bundle_zstd = std::move(bundle);
    }
    mcap::McapReader meta_reader;
    if (meta_reader.open(path).ok()) {
      (void)meta_reader.readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);
      (void)ReadAttachmentByName(meta_reader, kMcapProvenanceAttachmentName, provenance_json);
      meta_reader.close();
    }
  }
};

McapFileSource::McapFileSource(std::string mcap_path,
                               std::size_t frames_per_batch,
                               std::string run_id_override,
                               std::string column_tag)
    : mcap_path_(std::move(mcap_path)),
      frames_per_batch_(frames_per_batch == 0U ? 64U : frames_per_batch),
      run_id_override_(std::move(run_id_override)),
      column_tag_(std::move(column_tag)),
      impl_(std::make_unique<Impl>()) {}

McapFileSource::~McapFileSource() { Close(); }

bool McapFileSource::DeclareOutputColumns(BatchSchema& schema,
                                          std::string_view owner_name,
                                          std::string& error_out) const {
  return schema.DeclareColumn(column_tag_, RawBytesSlice::kTypeName, owner_name, &error_out) !=
         kInvalidSlotId;
}

bool McapFileSource::Open(const BatchSchema& schema, std::string& error_out) {
  Close();
  impl_->slot = schema.FindSlot(column_tag_);
  if (impl_->slot == kInvalidSlotId) {
    error_out = "McapFileSource: schema missing '" + column_tag_ + "'";
    return false;
  }

  impl_->reader = std::make_unique<mcap::McapReader>();
  const auto st = impl_->reader->open(mcap_path_);
  if (!st.ok()) {
    error_out = "McapFileSource: failed to open '" + mcap_path_ + "': " + st.message;
    impl_->reader.reset();
    return false;
  }
  (void)impl_->reader->readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);

  impl_->framer = RawStreamFramerRegistry::Instance().Create("fx3_raw");
  if (!impl_->framer) {
    error_out = "McapFileSource: missing 'fx3_raw' stream framer";
    Close();
    return false;
  }
  impl_->base_utc = ParseRunStartUtcNsFromPath(mcap_path_);
  impl_->framer->Reset();
  impl_->framer->SetMaxFramesPerBatch(frames_per_batch_);
  impl_->framer->SetBaseTimestampUtcNs(impl_->base_utc);

  // Discover clock-correlation vs raw-frame topics from MCAP channel table.
  std::unordered_set<std::string> clock_topics;
  std::unordered_set<std::string> raw_topics;
  const bool has_channel_summary = !impl_->reader->channels().empty();
  for (const auto& [cid, ch_ptr] : impl_->reader->channels()) {
    (void)cid;
    if (!ch_ptr) continue;
    std::string_view sch_name{};
    if (ch_ptr->schemaId != 0U) {
      const auto sch_ptr = impl_->reader->schema(ch_ptr->schemaId);
      if (sch_ptr) sch_name = sch_ptr->name;
    }
    if (IsClockCorrTopic(ch_ptr->topic, sch_name)) {
      clock_topics.insert(ch_ptr->topic);
    }
    if (IsRawFramesTopic(ch_ptr->topic, sch_name)) {
      raw_topics.insert(ch_ptr->topic);
    }
  }

  // Lightweight pre-pass strictly over `/daq/clock_corr` anchors and `muon.run_provenance`
  // metadata (skipping raw-frame chunks whenever channel/chunk summary indexes exist).
  std::optional<std::int64_t> prov_utc_ns;
  std::optional<std::int64_t> prov_mono_ns;
  CollectMcapClockAnchorsAndProvenanceUtc(*impl_->reader, clock_topics, has_channel_summary,
                                          impl_->clock_anchors, prov_utc_ns, prov_mono_ns);

  if (!impl_->clock_anchors.empty()) {
    impl_->base_utc = 0U;
    impl_->framer->SetBaseTimestampUtcNs(0U);
  } else if (impl_->base_utc == 0U && prov_utc_ns.has_value()) {
    impl_->base_utc = static_cast<std::uint64_t>(*prov_utc_ns);
    impl_->framer->SetBaseTimestampUtcNs(impl_->base_utc);
  }

  // Open lazy raw-frame iterator: `Open()` retains ZERO raw-frame payloads in RAM!
  mcap::ReadMessageOptions raw_opts{};
  raw_opts.readOrder = mcap::ReadMessageOptions::ReadOrder::FileOrder;
  if (has_channel_summary) {
    raw_opts.topicFilter = [raw_topics](std::string_view topic) {
      return raw_topics.find(std::string(topic)) != raw_topics.end();
    };
  }
  impl_->stream_error.clear();
  impl_->view.emplace(impl_->reader->readMessages(
      [this](const mcap::Status& s) {
        if (!s.ok() && impl_->stream_error.empty()) {
          impl_->stream_error = s.message;
        }
      },
      raw_opts));
  impl_->it.emplace(impl_->view->begin());
  impl_->end_it.emplace(impl_->view->end());
  impl_->framer_flushed = false;
  impl_->ready_batches.clear();
  impl_->batches_emitted = 0U;
  impl_->open = true;
  return true;
}

bool McapFileSource::NextBatch(BatchFrame& frame_out,
                               std::uint64_t& batch_id_out,
                               std::uint64_t& seq_no_out,
                               std::uint64_t& event_key_out,
                               bool& eof_out,
                               std::string& error_out) {
  if (!impl_->open || !impl_->view.has_value() || !impl_->it.has_value() ||
      !impl_->end_it.has_value() || !impl_->framer) {
    error_out = "McapFileSource::NextBatch called while closed";
    return false;
  }

  auto push_framed = [this](std::vector<FramedRawChunk>& chunks) {
    for (auto& ck : chunks) {
      if (!ck.is_control_status) {
        if (!impl_->clock_anchors.empty()) {
          ck.timestamp_ns = (ck.host_mono_ns > 0U)
                                ? ck.host_mono_ns
                                : ApplyClockAnchors(ck.timestamp_ns, impl_->clock_anchors);
        }
        impl_->ready_batches.push_back(std::move(ck));
      }
    }
  };

  while (impl_->ready_batches.empty()) {
    if (*impl_->it != *impl_->end_it) {
      const auto& msg_view = **impl_->it;
      const auto& ch = *msg_view.channel;
      const std::string_view sch_name =
          msg_view.schema ? std::string_view(msg_view.schema->name) : std::string_view{};
      if (!IsRawFramesTopic(ch.topic, sch_name)) {
        ++(*impl_->it);
        continue;
      }
      const std::uint64_t log_time_ns = msg_view.message.logTime;
      if (impl_->clock_anchors.empty() && impl_->base_utc == 0U &&
          log_time_ns > 1000000000000000000ULL) {
        impl_->base_utc = log_time_ns;
        impl_->framer->SetBaseTimestampUtcNs(impl_->base_utc);
      }
      const std::uint64_t obs_ts =
          (log_time_ns == 0U || impl_->clock_anchors.empty())
              ? log_time_ns
              : ApplyClockAnchors(log_time_ns, impl_->clock_anchors);
      std::vector<FramedRawChunk> chunks;
      impl_->framer->IngestBytes(msg_view.message.data, msg_view.message.dataSize, obs_ts, chunks);
      ++(*impl_->it);
      push_framed(chunks);
    } else if (!impl_->framer_flushed) {
      impl_->framer_flushed = true;
      std::vector<FramedRawChunk> tail;
      impl_->framer->Finish(tail);
      push_framed(tail);
    } else {
      break;
    }
  }

  if (impl_->ready_batches.empty()) {
    eof_out = true;
    return true;
  }

  auto batch = std::move(impl_->ready_batches.front());
  impl_->ready_batches.pop_front();

  auto& raw_col = frame_out.MutableColumn<RawBytesSlice>(impl_->slot);
  raw_col.clear_keep_capacity();
  const auto [off, len] = raw_col.append_bytes(batch.bytes.data(), batch.bytes.size());

  RawBytesSlice slice;
  slice.byte_offset = off;
  slice.byte_length = len;
  slice.source_index = 0U;
  slice.flags = 0U;
  slice.stream_offset_bytes = batch.stream_offset_bytes;
  slice.host_mono_ns = batch.host_mono_ns;
  slice.recorded_mono_ns = batch.timestamp_ns > 0U ? batch.timestamp_ns : batch.host_mono_ns;
  slice.first_frame_index = batch.first_frame_index;
  slice.frame_count = batch.frame_count;
  raw_col.push_back(slice);
  if (batch.timestamp_ns > 0U) {
    frame_out.set_timestamp_ns(batch.timestamp_ns);
  }

  const std::uint64_t id = impl_->batches_emitted++;
  batch_id_out = id;
  seq_no_out = id;
  event_key_out = id;
  eof_out = false;
  return true;
}

void McapFileSource::Close() noexcept {
  if (impl_) {
    impl_->ready_batches.clear();
    impl_->it.reset();
    impl_->end_it.reset();
    impl_->view.reset();
    if (impl_->reader) {
      impl_->reader->close();
      impl_->reader.reset();
    }
    impl_->framer.reset();
    impl_->clock_anchors.clear();
    impl_->open = false;
  }
}

std::uint64_t McapFileSource::TotalBatchesRead() const noexcept {
  return impl_ ? impl_->batches_emitted : 0U;
}

std::size_t McapFileSource::BufferedBatchesCount() const noexcept {
  return impl_ ? impl_->ready_batches.size() : 0U;
}

std::optional<std::string> McapFileSource::EmbeddedConditionsBundleZstd() const {
  if (!impl_) {
    return std::nullopt;
  }
  impl_->EnsureMetaLoaded(mcap_path_);
  return impl_->cond_bundle_zstd;
}

std::string McapFileSource::SourceProvenanceJson() const {
  if (!impl_) {
    return {};
  }
  impl_->EnsureMetaLoaded(mcap_path_);
  return impl_->provenance_json;
}

std::optional<std::int64_t> McapFileSource::InitialTimestampUtcNs() const noexcept {
  constexpr std::int64_t kMinValidUtcEpochNs = 946'684'800'000'000'000LL;
  if (!impl_) {
    return std::nullopt;
  }
  if (impl_->ts_probed) {
    return impl_->initial_utc_ns;
  }
  impl_->ts_probed = true;
  try {
    std::optional<std::int64_t> best_ts;
    auto consider_ts = [&](std::int64_t cand) {
      if (cand >= kMinValidUtcEpochNs && (!best_ts.has_value() || cand < *best_ts)) {
        best_ts = cand;
      }
    };

    mcap::McapReader probe;
    if (probe.open(mcap_path_).ok()) {
      (void)probe.readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);

      // 1 & 2. Check `muon.run_provenance` metadata and `/daq/clock_corr` anchors,
      // plus earliest raw-frame message `logTime`.
      std::unordered_set<std::string> clock_topics;
      std::unordered_set<std::string> raw_topics;
      const bool has_ch = !probe.channels().empty();
      for (const auto& [cid, ch_ptr] : probe.channels()) {
        (void)cid;
        if (!ch_ptr) continue;
        std::string_view sch_name{};
        if (ch_ptr->schemaId != 0U) {
          if (const auto sch_ptr = probe.schema(ch_ptr->schemaId)) sch_name = sch_ptr->name;
        }
        if (IsClockCorrTopic(ch_ptr->topic, sch_name)) clock_topics.insert(ch_ptr->topic);
        if (IsRawFramesTopic(ch_ptr->topic, sch_name)) raw_topics.insert(ch_ptr->topic);
      }

      std::vector<McapClockAnchor> anchors;
      std::optional<std::int64_t> prov_utc_ns;
      std::optional<std::int64_t> prov_mono_ns;
      CollectMcapClockAnchorsAndProvenanceUtc(probe, clock_topics, has_ch, anchors, prov_utc_ns,
                                              prov_mono_ns);
      if (prov_utc_ns.has_value()) {
        consider_ts(*prov_utc_ns);
      }

      if (!has_ch || !raw_topics.empty()) {
        mcap::ReadMessageOptions ropts{};
        ropts.readOrder = mcap::ReadMessageOptions::ReadOrder::FileOrder;
        if (has_ch) {
          ropts.topicFilter = [raw_topics](std::string_view t) {
            return raw_topics.find(std::string(t)) != raw_topics.end();
          };
        }
        for (const auto& mv : probe.readMessages([](const mcap::Status&) {}, ropts)) {
          const std::string_view sch_name =
              mv.schema ? std::string_view(mv.schema->name) : std::string_view{};
          if (!IsRawFramesTopic(mv.channel->topic, sch_name) ||
              IsControlStatusTopic(mv.channel->topic)) {
            continue;
          }
          const std::uint64_t raw_log = mv.message.logTime;
          const std::uint64_t mapped =
              anchors.empty() ? raw_log : ApplyClockAnchors(raw_log, anchors);
          consider_ts(static_cast<std::int64_t>(mapped));
          break;
        }
      }
      if (!best_ts.has_value() && !anchors.empty()) {
        for (const auto& a : anchors) {
          if (a.has_utc_pair) consider_ts(a.utc_ns);
        }
      }

      // 3. Check `muon.provenance.v1` attachment `exposure_epochs`.
      if (!best_ts.has_value()) {
        std::string prov_json;
        if (ReadAttachmentByName(probe, kMcapProvenanceAttachmentName, prov_json) &&
            !prov_json.empty()) {
          const auto pj = nlohmann::json::parse(prov_json, nullptr, false);
          if (!pj.is_discarded() && pj.is_object() && pj.contains("exposure_epochs") &&
              pj["exposure_epochs"].is_array()) {
            for (const auto& ep : pj["exposure_epochs"]) {
              if (ep.is_object() && ep.contains("valid_from_utc_ns")) {
                consider_ts(ep["valid_from_utc_ns"].get<std::int64_t>());
              }
            }
          }
        }
      }
      probe.close();
    }

    // 4. Fallback to path-encoded UTC timestamp if >= 2000-01-01Z.
    if (!best_ts.has_value()) {
      const std::uint64_t path_ns = ParseRunStartUtcNsFromPath(mcap_path_);
      if (path_ns >= static_cast<std::uint64_t>(kMinValidUtcEpochNs)) {
        consider_ts(static_cast<std::int64_t>(path_ns));
      }
    }
    impl_->initial_utc_ns = best_ts;
  } catch (...) {
    impl_->initial_utc_ns = std::nullopt;
  }
  return impl_->initial_utc_ns;
}

struct McapFileSink::Impl {
  struct EdmColTopic {
    ColumnSpec spec{};
    mcap::ChannelId channel_id{0};
  };
  mcap::McapWriter writer{};
  const BatchSchema* schema{nullptr};
  std::unordered_set<std::string> filter_set{};
  bool emit_raw{true};
  mcap::ChannelId raw_channel_id{0};
  mcap::ChannelId summary_channel_id{0};
  std::vector<EdmColTopic> edm_channels{};
  std::uint32_t seq{0};
  std::string provenance_json{};
  bool open{false};
};

void McapFileSink::SetProvenanceJson(std::string provenance_json) {
  if (impl_) {
    impl_->provenance_json = std::move(provenance_json);
  }
}

McapFileSink::McapFileSink(std::string mcap_path,
                           std::string run_id,
                           std::vector<std::string> columns_filter)
    : mcap_path_(std::move(mcap_path)),
      run_id_(std::move(run_id)),
      columns_filter_(std::move(columns_filter)),
      impl_(std::make_unique<Impl>()) {}

McapFileSink::~McapFileSink() {
  std::string err;
  (void)Close(err);
}

bool McapFileSink::Open(const BatchSchema& schema, std::string& error_out) {
  impl_->schema = &schema;
  impl_->filter_set.clear();
  for (const auto& c : columns_filter_) {
    impl_->filter_set.insert(c);
  }
  const bool has_filter = !impl_->filter_set.empty();
  impl_->emit_raw = !has_filter || impl_->filter_set.count("raw.bytes") > 0U;

  mcap::McapWriterOptions opts("mcap.v1");
  opts.compression = mcap::Compression::Zstd;
  opts.chunkSize = 262144U;
  const auto st = impl_->writer.open(mcap_path_, opts);
  if (!st.ok()) {
    error_out = "McapFileSink: failed to open '" + mcap_path_ + "': " + st.message;
    return false;
  }

  mcap::Schema raw_schema("muon.daq.raw_bytes.v1", "", "");
  impl_->writer.addSchema(raw_schema);
  mcap::Channel raw_ch("/daq/raw_frames", "raw", raw_schema.id);
  impl_->writer.addChannel(raw_ch);
  impl_->raw_channel_id = raw_ch.id;

  mcap::Schema sum_schema("muon.core.BatchSummary.v1", "jsonschema", "{}");
  impl_->writer.addSchema(sum_schema);
  mcap::Channel sum_ch("/core/summary", "json", sum_schema.id);
  impl_->writer.addChannel(sum_ch);
  impl_->summary_channel_id = sum_ch.id;

  mcap::Schema col_schema("muon.edm.ReflectiveJson.v1", "jsonschema", "{}");
  impl_->writer.addSchema(col_schema);
  impl_->edm_channels.clear();
  for (const auto& sp : schema.specs()) {
    if (has_filter && impl_->filter_set.count(sp.tag) == 0U) {
      continue;
    }
    if (sp.tag == "raw.bytes") {
      continue;
    }
    mcap::Channel col_ch("/edm/" + sp.tag, "json", col_schema.id);
    impl_->writer.addChannel(col_ch);
    impl_->edm_channels.push_back(Impl::EdmColTopic{sp, col_ch.id});
  }

  mcap::Metadata prov;
  prov.name = "muon.run_provenance";
  prov.metadata["format_id"] = "mcap.v1";
  prov.metadata["run_id"] = run_id_;
  prov.metadata["target_id"] = "fx3/gen1";
  (void)impl_->writer.write(prov);

  impl_->seq = 0U;
  impl_->open = true;
  return true;
}

bool McapFileSink::Consume(const BatchFrame& frame, std::string& error_out) {
  if (!impl_->open || impl_->schema == nullptr) {
    error_out = "McapFileSink not open";
    return false;
  }
  const auto now_ns = frame.timestamp_ns() > 0U
                            ? frame.timestamp_ns()
                            : static_cast<std::uint64_t>(
                                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count());

  // Write raw frame slices if present and selected.
  if (impl_->emit_raw) {
    const auto raw_slot = impl_->schema->FindSlot("raw.bytes");
    if (raw_slot != kInvalidSlotId && frame.SlotWritten(raw_slot)) {
      const auto& raw_col = frame.ConstColumn<RawBytesSlice>(raw_slot);
      for (const auto& sl : raw_col.rows()) {
        const std::byte* ptr = raw_col.bytes_at(sl.byte_offset, sl.byte_length);
        if (ptr != nullptr && sl.byte_length > 0U) {
          mcap::Message msg;
          msg.channelId = impl_->raw_channel_id;
          msg.sequence = impl_->seq++;
          msg.logTime = sl.host_mono_ns > 0U ? sl.host_mono_ns : now_ns;
          msg.publishTime = msg.logTime;
          msg.data = ptr;
          msg.dataSize = sl.byte_length;
          const auto wst = impl_->writer.write(msg);
          if (!wst.ok()) {
            error_out = "McapFileSink raw write failed: " + wst.message;
            return false;
          }
        }
      }
    }
  }

  for (const auto& ec : impl_->edm_channels) {
    if (!frame.SlotWritten(ec.spec.slot)) {
      continue;
    }
    const std::string col_json = FormatBatchColumnJson(frame, ec.spec, 0U);
    mcap::Message cmsg;
    cmsg.channelId = ec.channel_id;
    cmsg.sequence = impl_->seq++;
    cmsg.logTime = now_ns;
    cmsg.publishTime = now_ns;
    cmsg.data = reinterpret_cast<const std::byte*>(col_json.data());
    cmsg.dataSize = col_json.size();
    const auto cst = impl_->writer.write(cmsg);
    if (!cst.ok()) {
      error_out = "McapFileSink edm column write failed on '" + ec.spec.tag + "': " + cst.message;
      return false;
    }
  }

  const std::string line =
      FormatBatchFrameSummaryJson(frame, *impl_->schema, false, columns_filter_);
  mcap::Message smsg;
  smsg.channelId = impl_->summary_channel_id;
  smsg.sequence = impl_->seq++;
  smsg.logTime = now_ns;
  smsg.publishTime = now_ns;
  smsg.data = reinterpret_cast<const std::byte*>(line.data());
  smsg.dataSize = line.size();
  const auto sst = impl_->writer.write(smsg);
  if (!sst.ok()) {
    error_out = "McapFileSink summary write failed: " + sst.message;
    return false;
  }
  return true;
}

bool McapFileSink::Close(std::string& error_out) {
  if (impl_ && impl_->open) {
    if (!impl_->provenance_json.empty()) {
      mcap::Attachment att;
      att.name = kMcapProvenanceAttachmentName;
      att.mediaType = "application/json";
      const auto now_ns = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count());
      att.logTime = now_ns;
      att.createTime = now_ns;
      att.data = reinterpret_cast<const std::byte*>(impl_->provenance_json.data());
      att.dataSize = impl_->provenance_json.size();
      const auto ast = impl_->writer.write(att);
      if (!ast.ok()) {
        error_out = "McapFileSink failed writing provenance attachment: " + ast.message;
        impl_->writer.close();
        impl_->open = false;
        return false;
      }
    }
    impl_->writer.close();
    impl_->open = false;
  }
  return true;
}

bool ConvertDatToMcap(const std::string& dat_path,
                      const std::string& mcap_path,
                      const std::string& run_id,
                      std::size_t frames_per_message,
                      std::string& error_out,
                      std::uint64_t start_utc_ns) {
  std::ifstream ifs(dat_path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "ConvertDatToMcap: failed to open '" + dat_path + "'";
    return false;
  }

  auto framer = RawStreamFramerRegistry::Instance().Create("fx3_raw");
  if (!framer) {
    error_out = "ConvertDatToMcap: missing 'fx3_raw' stream framer";
    return false;
  }
  const std::uint64_t base_utc_ns =
      (start_utc_ns > 0U) ? start_utc_ns : ParseRunStartUtcNsFromPath(dat_path);
  framer->Reset();
  framer->SetMaxFramesPerBatch(frames_per_message == 0U ? 32U : frames_per_message);
  framer->SetBaseTimestampUtcNs(base_utc_ns);
  framer->SetEmitControlStatus(true);

  mcap::McapWriterOptions opts("mcap.v1");
  opts.compression = mcap::Compression::Zstd;
  opts.chunkSize = 262144U;
  mcap::McapWriter writer;
  const auto ost = writer.open(mcap_path, opts);
  if (!ost.ok()) {
    error_out = "ConvertDatToMcap: failed to open '" + mcap_path + "': " + ost.message;
    return false;
  }

  mcap::Schema raw_schema("muon.daq.raw_bytes.v1", "", "");
  writer.addSchema(raw_schema);
  mcap::Channel raw_ch("/daq/raw_frames", "raw", raw_schema.id);
  writer.addChannel(raw_ch);

  mcap::Schema ctl_schema("muon.daq.control_status.v1", "", "");
  writer.addSchema(ctl_schema);
  mcap::Channel ctl_ch("/daq/control_status", "raw", ctl_schema.id);
  writer.addChannel(ctl_ch);

  mcap::Metadata prov;
  prov.name = "muon.run_provenance";
  prov.metadata["format_id"] = "mcap.v1";
  prov.metadata["run_id"] = run_id.empty() ? std::filesystem::path(dat_path).stem().string() : run_id;
  prov.metadata["target_id"] = "fx3/gen1";
  prov.metadata["source_file"] = dat_path;
  prov.metadata["framer"] = "fx3_raw";
  if (base_utc_ns > 0U) {
    prov.metadata["start_utc_ns"] = std::to_string(base_utc_ns);
  }
  (void)writer.write(prov);

  std::uint32_t seq = 0U;
  auto write_chunks = [&](const std::vector<FramedRawChunk>& chunks) -> bool {
    for (const auto& ck : chunks) {
      if (ck.bytes.empty()) continue;
      mcap::Message msg;
      msg.channelId = ck.is_control_status ? ctl_ch.id : raw_ch.id;
      msg.sequence = seq++;
      msg.logTime = ck.timestamp_ns;
      msg.publishTime = ck.timestamp_ns;
      msg.data = ck.bytes.data();
      msg.dataSize = ck.bytes.size();
      const auto st = writer.write(msg);
      if (!st.ok()) {
        error_out = "ConvertDatToMcap write error: " + st.message;
        return false;
      }
    }
    return true;
  };

  std::vector<std::byte> io_buf(262144U);
  while (ifs.good()) {
    ifs.read(reinterpret_cast<char*>(io_buf.data()),
             static_cast<std::streamsize>(io_buf.size()));
    const auto got = static_cast<std::size_t>(ifs.gcount());
    if (got == 0U) break;
    std::vector<FramedRawChunk> chunks;
    framer->IngestBytes(io_buf.data(), got, 0U, chunks);
    if (!write_chunks(chunks)) {
      writer.close();
      return false;
    }
  }
  {
    std::vector<FramedRawChunk> tail;
    framer->Finish(tail);
    if (!write_chunks(tail)) {
      writer.close();
      return false;
    }
  }
  writer.close();
  return true;
}

bool InspectMcapFile(const std::string& mcap_path,
                     McapInspectSummary& out,
                     std::string& error_out) {
  std::error_code ec;
  out = McapInspectSummary{};
  out.file_path = mcap_path;
  out.byte_size = static_cast<std::uint64_t>(std::filesystem::file_size(mcap_path, ec));

  mcap::McapReader reader;
  const auto st = reader.open(mcap_path);
  if (!st.ok()) {
    error_out = "InspectMcapFile failed to open '" + mcap_path + "': " + st.message;
    return false;
  }
  (void)reader.readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);
  if (reader.header().has_value()) {
    out.format_id = reader.header()->profile;
  }
  const auto md_range = reader.metadataIndexes().equal_range("muon.run_provenance");
  for (auto it = md_range.first; it != md_range.second; ++it) {
    mcap::Record rec;
    mcap::Metadata md;
    if (reader.dataSource() != nullptr &&
        mcap::McapReader::ReadRecord(*reader.dataSource(), it->second.offset, &rec).ok() &&
        mcap::McapReader::ParseMetadata(rec, &md).ok()) {
      if (auto rit = md.metadata.find("run_id"); rit != md.metadata.end()) {
        out.run_id = rit->second;
      }
    }
  }
  {
    std::string bundle;
    if (ReadAttachmentByName(reader, kMcapConditionsAttachmentName, bundle)) {
      out.has_conditions_bundle = true;
      out.conditions_bundle_bytes = bundle.size();
    }
    (void)ReadAttachmentByName(reader, kMcapProvenanceAttachmentName, out.provenance_json);
  }

  std::set<std::string> topic_set;
  auto framer = RawStreamFramerRegistry::Instance().Create("fx3_raw");
  if (framer) {
    framer->Reset();
    framer->SetMaxFramesPerBatch(1U);
  }

  auto view = reader.readMessages([](const mcap::Status&) {});
  for (const auto& mv : view) {
    ++out.total_messages;
    topic_set.insert(mv.channel->topic);
    const std::string_view sch_name =
        mv.schema ? std::string_view(mv.schema->name) : std::string_view{};
    if (IsClockCorrTopic(mv.channel->topic, sch_name)) {
      ++out.clock_corr_messages;
    }
    if (IsRawFramesTopic(mv.channel->topic, sch_name)) {
      ++out.raw_frame_messages;
      out.raw_bytes_total += mv.message.dataSize;
      if (framer) {
        std::vector<FramedRawChunk> ignored;
        framer->IngestBytes(mv.message.data, mv.message.dataSize, 0U, ignored);
      }
    }
  }
  if (framer) {
    std::vector<FramedRawChunk> tail;
    framer->Finish(tail);
    out.fx3_frames = framer->total_frames_read();
  }
  reader.close();
  out.topics.assign(topic_set.begin(), topic_set.end());
  return true;
}

bool ExtractMcapConditionsBundleZstd(const std::string& mcap_path,
                                     std::string& zstd_bytes_out,
                                     std::string& error_out) {
  error_out.clear();
  zstd_bytes_out.clear();
  mcap::McapReader reader;
  const auto st = reader.open(mcap_path);
  if (st.ok()) {
    (void)reader.readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);
    if (ReadAttachmentByName(reader, kMcapConditionsAttachmentName, zstd_bytes_out)) {
      reader.close();
      return !zstd_bytes_out.empty();
    }
    reader.close();
  }
  std::error_code ec;
  const std::filesystem::path sib =
      std::filesystem::path(mcap_path).parent_path() / "conditions.cond.db.zst";
  if (std::filesystem::is_regular_file(sib, ec)) {
    std::ifstream ifs(sib, std::ios::binary);
    if (ifs.is_open()) {
      zstd_bytes_out.assign((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
      if (!zstd_bytes_out.empty()) {
        return true;
      }
    }
  }
  error_out = "No embedded '" + std::string(kMcapConditionsAttachmentName) +
              "' attachment or sibling conditions.cond.db.zst found for '" + mcap_path + "'";
  return false;
}

bool PackStandaloneMcap(const std::string& in_mcap_path,
                        const std::string& cond_db_or_zst_path,
                        const std::string& out_mcap_path,
                        std::string& error_out) {
  error_out.clear();
  const std::string resolved_bundle_path =
      muon::conditions::v3::ResolveConditionsDbFilePath(cond_db_or_zst_path, false);
  std::ifstream bifs(resolved_bundle_path, std::ios::binary);
  if (!bifs.is_open()) {
    error_out = "PackStandaloneMcap: failed to open bundle '" + resolved_bundle_path + "'";
    return false;
  }
  std::string raw_or_zst((std::istreambuf_iterator<char>(bifs)), std::istreambuf_iterator<char>());
  if (raw_or_zst.empty()) {
    error_out = "PackStandaloneMcap: bundle file is empty: " + resolved_bundle_path;
    return false;
  }

  std::string zstd_bytes;
  const bool is_zstd =
      raw_or_zst.size() >= 4U &&
      static_cast<unsigned char>(raw_or_zst[0]) == 0x28U &&
      static_cast<unsigned char>(raw_or_zst[1]) == 0xB5U &&
      static_cast<unsigned char>(raw_or_zst[2]) == 0x2FU &&
      static_cast<unsigned char>(raw_or_zst[3]) == 0xFDU;
  const bool is_sqlite =
      raw_or_zst.size() >= 16U &&
      std::memcmp(raw_or_zst.data(), "SQLite format 3\0", 16U) == 0;
  if (is_zstd) {
    zstd_bytes = std::move(raw_or_zst);
  } else if (is_sqlite) {
    std::unique_ptr<muon::conditions::v3::SqliteConditionsStoreV3> store;
    if (!muon::conditions::v3::SqliteConditionsStoreV3::OpenReadOnly(
            resolved_bundle_path, store, error_out)) {
      error_out = "PackStandaloneMcap failed opening SQLite conditions DB '" +
                  resolved_bundle_path + "': " + error_out;
      return false;
    }
    std::vector<std::uint8_t> exported_zst;
    if (!store->ExportZstdBundle(exported_zst, error_out)) {
      error_out = "PackStandaloneMcap failed exporting SQLite conditions DB '" +
                  cond_db_or_zst_path + "': " + error_out;
      return false;
    }
    zstd_bytes.assign(reinterpret_cast<const char*>(exported_zst.data()), exported_zst.size());
  } else {
    error_out = "PackStandaloneMcap: bundle '" + cond_db_or_zst_path +
                "' is neither Zstd-compressed nor a SQLite3 database";
    return false;
  }

  mcap::McapReader reader;
  const auto rst = reader.open(in_mcap_path);
  if (!rst.ok()) {
    error_out = "PackStandaloneMcap: failed to open '" + in_mcap_path + "': " + rst.message;
    return false;
  }
  (void)reader.readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);

  const std::string profile =
      reader.header().has_value() && !reader.header()->profile.empty() ? reader.header()->profile
                                                                       : "mcap.v1";
  const std::filesystem::path out_p(out_mcap_path);
  std::error_code ec;
  if (!out_p.parent_path().empty()) {
    std::filesystem::create_directories(out_p.parent_path(), ec);
  }
  const std::string tmp_path = out_mcap_path + ".tmp." + std::to_string(::getpid());

  mcap::McapWriterOptions opts(profile);
  opts.compression = mcap::Compression::Zstd;
  opts.chunkSize = 262144U;
  mcap::McapWriter writer;
  const auto wst = writer.open(tmp_path, opts);
  if (!wst.ok()) {
    reader.close();
    error_out = "PackStandaloneMcap: failed to open output '" + tmp_path + "': " + wst.message;
    return false;
  }

  std::unordered_map<mcap::SchemaId, mcap::SchemaId> schema_remap;
  for (const auto& [sid, sptr] : reader.schemas()) {
    if (!sptr) continue;
    mcap::Schema sc = *sptr;
    sc.id = 0;
    writer.addSchema(sc);
    schema_remap[sid] = sc.id;
  }

  std::unordered_map<mcap::ChannelId, mcap::ChannelId> chan_remap;
  for (const auto& [cid, cptr] : reader.channels()) {
    if (!cptr) continue;
    mcap::Channel ch = *cptr;
    ch.id = 0;
    const auto sit = schema_remap.find(cptr->schemaId);
    if (sit != schema_remap.end()) {
      ch.schemaId = sit->second;
    }
    writer.addChannel(ch);
    chan_remap[cid] = ch.id;
  }

  auto view = reader.readMessages([](const mcap::Status&) {});
  for (const auto& mv : view) {
    mcap::Message msg = mv.message;
    const auto cit = chan_remap.find(mv.channel->id);
    if (cit != chan_remap.end()) {
      msg.channelId = cit->second;
    }
    const auto mst = writer.write(msg);
    if (!mst.ok()) {
      writer.close();
      std::filesystem::remove(tmp_path, ec);
      reader.close();
      error_out = "PackStandaloneMcap message write error: " + mst.message;
      return false;
    }
  }

  if (reader.dataSource() != nullptr) {
    for (const auto& [mname, midx] : reader.metadataIndexes()) {
      mcap::Record rec;
      mcap::Metadata md;
      if (mcap::McapReader::ReadRecord(*reader.dataSource(), midx.offset, &rec).ok() &&
          mcap::McapReader::ParseMetadata(rec, &md).ok()) {
        (void)writer.write(md);
      }
    }
    for (const auto& [aname, aidx] : reader.attachmentIndexes()) {
      if (aname == kMcapConditionsAttachmentName) {
        continue;
      }
      mcap::Record rec;
      mcap::Attachment att;
      if (mcap::McapReader::ReadRecord(*reader.dataSource(), aidx.offset, &rec).ok() &&
          mcap::McapReader::ParseAttachment(rec, &att).ok()) {
        (void)writer.write(att);
      }
    }
  }

  mcap::Attachment cond_att;
  cond_att.name = kMcapConditionsAttachmentName;
  cond_att.mediaType = "application/zstd";
  const auto now_ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  cond_att.logTime = now_ns;
  cond_att.createTime = now_ns;
  cond_att.data = reinterpret_cast<const std::byte*>(zstd_bytes.data());
  cond_att.dataSize = zstd_bytes.size();
  const auto ast = writer.write(cond_att);
  if (!ast.ok()) {
    writer.close();
    std::filesystem::remove(tmp_path, ec);
    reader.close();
    error_out = "PackStandaloneMcap attachment write failed: " + ast.message;
    return false;
  }

  writer.close();
  reader.close();
  std::filesystem::rename(tmp_path, out_mcap_path, ec);
  if (ec) {
    std::filesystem::remove(tmp_path, ec);
    error_out = "PackStandaloneMcap failed renaming output: " + ec.message();
    return false;
  }
  return true;
}

}  // namespace muon::io
