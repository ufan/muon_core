#include "muon/preprocess/raw_chunk_source.hh"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <utility>

namespace muon::preprocess {

struct RawDatChunkSource::Impl {
  std::ifstream ifs{};
  std::uint64_t seq{0};
  std::uint64_t offset{0};
  std::string last_error{};
  bool open{false};
};

RawDatChunkSource::RawDatChunkSource(std::string file_path,
                                     std::size_t chunk_bytes,
                                     std::string run_id)
    : file_path_(std::move(file_path)),
      chunk_bytes_(chunk_bytes == 0U ? 262144U : chunk_bytes),
      run_id_(std::move(run_id)),
      impl_(std::make_unique<Impl>()) {}

RawDatChunkSource::~RawDatChunkSource() { Close(); }

bool RawDatChunkSource::Open() {
  Close();
  auto has_mcap_ext = [&]() {
    if (file_path_.size() < 5U) return false;
    const std::string ext = file_path_.substr(file_path_.size() - 5U);
    return ext == ".mcap" || ext == ".MCAP";
  };
  impl_->ifs.open(file_path_, std::ios::binary);
  if (!impl_->ifs.is_open()) {
    impl_->last_error = "Failed to open raw .dat file: " + file_path_;
    return false;
  }
  char magic[8]{};
  impl_->ifs.read(magic, sizeof(magic));
  const auto got_magic = impl_->ifs.gcount();
  static constexpr char kMcapMagic[8] = {'\x89', 'M', 'C', 'A', 'P', '0', '\r', '\n'};
  if ((got_magic == 8 && std::equal(std::begin(kMcapMagic), std::end(kMcapMagic), magic)) ||
      has_mcap_ext()) {
    impl_->ifs.close();
    impl_->last_error =
        "Input '" + file_path_ + "' is an MCAP container, not raw .dat (use McapChunkSource)";
    return false;
  }
  impl_->ifs.clear();
  impl_->ifs.seekg(0, std::ios::beg);
  impl_->seq = 0U;
  impl_->offset = 0U;
  impl_->last_error.clear();
  impl_->open = true;
  return true;
}

void RawDatChunkSource::Close() noexcept {
  if (impl_ && impl_->ifs.is_open()) {
    impl_->ifs.close();
  }
  if (impl_) {
    impl_->open = false;
  }
}

RawReadStatus RawDatChunkSource::Read(RawStreamChunk& chunk_out, int /*timeout_ms*/) {
  if (!impl_->open || !impl_->ifs.is_open()) {
    impl_->last_error = "RawDatChunkSource is not open";
    return RawReadStatus::kError;
  }

  chunk_out.bytes.resize(chunk_bytes_);
  impl_->ifs.read(reinterpret_cast<char*>(chunk_out.bytes.data()),
                  static_cast<std::streamsize>(chunk_bytes_));
  const auto got = static_cast<std::size_t>(impl_->ifs.gcount());
  if (got == 0U) {
    chunk_out.bytes.clear();
    if (impl_->ifs.eof()) {
      return RawReadStatus::kEndOfStream;
    }
    impl_->last_error = "Read error on " + file_path_;
    return RawReadStatus::kError;
  }

  chunk_out.bytes.resize(got);
  chunk_out.sequence_no = impl_->seq++;
  chunk_out.dropped_chunks_before = 0U;
  chunk_out.stream_offset_bytes = impl_->offset;
  impl_->offset += got;
  const auto mono_now = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  chunk_out.observed_mono_ns = mono_now;
  chunk_out.recorded_mono_ns = mono_now;
  chunk_out.clock_policy = muon::edm::RawClockPolicy::kReplayRecordedTime;
  chunk_out.flags = (chunk_out.sequence_no == 0U) ? kRawChunkFlagRunStart : 0U;
  chunk_out.run_id = run_id_;
  chunk_out.source_id = file_path_;
  return RawReadStatus::kOk;
}

RawSourceMetadata RawDatChunkSource::metadata() const {
  RawSourceMetadata m;
  m.mode = "raw_dat";
  m.run_id = run_id_;
  m.source_id = file_path_;
  m.clock_policy = muon::edm::RawClockPolicy::kReplayRecordedTime;
  return m;
}

std::string RawDatChunkSource::last_error() const {
  return impl_ ? impl_->last_error : std::string{};
}

MemoryChunkSource::MemoryChunkSource(RawSourceMetadata meta, std::vector<RawStreamChunk> chunks)
    : meta_(std::move(meta)), chunks_(std::move(chunks)) {}

bool MemoryChunkSource::Open() {
  cursor_ = 0U;
  return true;
}

void MemoryChunkSource::Close() noexcept {}

RawReadStatus MemoryChunkSource::Read(RawStreamChunk& chunk_out, int /*timeout_ms*/) {
  if (cursor_ >= chunks_.size()) {
    return RawReadStatus::kEndOfStream;
  }
  chunk_out = chunks_[cursor_++];
  return RawReadStatus::kOk;
}

}  // namespace muon::preprocess
