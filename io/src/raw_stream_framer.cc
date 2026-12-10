#include "muon/io/raw_stream_framer.hh"

#include <array>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <unordered_map>

#include <muon/wire/fx3/common.hh>
#include <muon/wire/fx3/protocol.hh>
#include <muon/wire/fx3/stream_demuxer.hh>

namespace muon::io {
namespace {

bool ParseDigits(std::string_view sv, int& out) noexcept {
  if (sv.empty()) {
    return false;
  }
  int v = 0;
  for (char c : sv) {
    if (!std::isdigit(static_cast<unsigned char>(c))) {
      return false;
    }
    v = v * 10 + (c - '0');
  }
  out = v;
  return true;
}

std::uint64_t ParseYmdHmToken(std::string_view name) noexcept {
  // Scan for YYYYMMDD_HHMM or YYYYMMDD_HHMMSS anywhere inside `name`.
  for (std::size_t pos = 0U; pos + 13U <= name.size(); ++pos) {
    if (!std::isdigit(static_cast<unsigned char>(name[pos]))) {
      continue;
    }
    if (name[pos + 8U] != '_') {
      continue;
    }
    int yr = 0, mo = 0, dy = 0, hh = 0, mm = 0, ss = 0;
    if (!ParseDigits(name.substr(pos, 4U), yr) ||
        !ParseDigits(name.substr(pos + 4U, 2U), mo) ||
        !ParseDigits(name.substr(pos + 6U, 2U), dy) ||
        !ParseDigits(name.substr(pos + 9U, 2U), hh) ||
        !ParseDigits(name.substr(pos + 11U, 2U), mm)) {
      continue;
    }
    if (pos + 15U <= name.size() &&
        std::isdigit(static_cast<unsigned char>(name[pos + 13U])) &&
        std::isdigit(static_cast<unsigned char>(name[pos + 14U]))) {
      (void)ParseDigits(name.substr(pos + 13U, 2U), ss);
    }
    if (yr < 2000 || yr > 2099 || mo < 1 || mo > 12 || dy < 1 || dy > 31 ||
        hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59) {
      continue;
    }
    std::tm tm_val{};
    tm_val.tm_year = yr - 1900;
    tm_val.tm_mon = mo - 1;
    tm_val.tm_mday = dy;
    tm_val.tm_hour = hh;
    tm_val.tm_min = mm;
    tm_val.tm_sec = ss;
    const std::time_t epoch_s = ::timegm(&tm_val);
    if (epoch_s > 0) {
      return static_cast<std::uint64_t>(epoch_s) * 1000000000ULL;
    }
  }
  return 0U;
}

class Fx3RawStreamFramer final : public IRawStreamFramer {
 public:
  void Reset() override {
    demuxer_.Reset();
    for (auto& u : adm_unwrappers_) {
      u.Reset();
    }
    ext_unwrappers_.clear();
    current_ = FramedRawChunk{};
    byte_cursor_ = 0U;
    total_frames_ = 0U;
    status_skipped_ = 0U;
    has_first_ticks_ = false;
    first_ticks_ = 0U;
    last_timestamp_ns_ = base_utc_ns_;
  }

  void SetBaseTimestampUtcNs(std::uint64_t base_utc_ns) noexcept override {
    base_utc_ns_ = base_utc_ns;
    if (!has_first_ticks_) {
      last_timestamp_ns_ = base_utc_ns_;
    }
  }

  void SetMaxFramesPerBatch(std::size_t max_frames) noexcept override {
    max_frames_ = (max_frames == 0U) ? 32U : max_frames;
  }

  void SetEmitControlStatus(bool emit) noexcept override { emit_control_ = emit; }

  void IngestBytes(const std::byte* data,
                   std::size_t size,
                   std::uint64_t observed_mono_ns,
                   std::vector<FramedRawChunk>& out_chunks) override {
    if (data == nullptr || size == 0U) {
      return;
    }
    Sink sink(*this, out_chunks);
    demuxer_.IngestChunk(muon::wire::fx3::ByteSpan{data, size}, observed_mono_ns, sink);
  }

  void Finish(std::vector<FramedRawChunk>& out_chunks) override {
    demuxer_.FinishStream();
    FlushCurrent(out_chunks);
  }

  std::uint64_t total_frames_read() const noexcept override { return total_frames_; }
  std::uint64_t total_status_skipped() const noexcept override { return status_skipped_; }

 private:
  struct Sink final : muon::wire::fx3::IDemuxSink {
    Fx3RawStreamFramer& self;
    std::vector<FramedRawChunk>& out;

    Sink(Fx3RawStreamFramer& s, std::vector<FramedRawChunk>& o) : self(s), out(o) {}

    void OnControlStatusBytes(muon::wire::fx3::ByteSpan bytes,
                              std::uint64_t obs_ns) override {
      if (self.emit_control_ && bytes.data != nullptr && bytes.size > 0U) {
        FramedRawChunk ctl;
        ctl.bytes.assign(bytes.data, bytes.data + bytes.size);
        ctl.stream_offset_bytes = self.byte_cursor_;
        ctl.host_mono_ns = obs_ns;
        ctl.timestamp_ns = self.last_timestamp_ns_;
        ctl.is_control_status = true;
        out.push_back(std::move(ctl));
      } else {
        ++self.status_skipped_;
      }
      self.byte_cursor_ += bytes.size;
    }

    void OnAcquisitionFrame(muon::wire::fx3::ByteSpan bytes,
                            const muon::wire::fx3::DemuxFrameMeta& meta,
                            std::uint64_t obs_ns) override {
      std::uint64_t frame_ts_ns = self.last_timestamp_ns_;
      if (meta.crc_ok) {
        const std::uint8_t adm =
            (bytes.size >= 8U) ? static_cast<std::uint8_t>(bytes.data[7]) : 0U;
        auto& unwrapper = (adm < muon::wire::fx3::kMaxAdms)
                              ? self.adm_unwrappers_[adm]
                              : self.ext_unwrappers_[adm];
        const std::uint64_t unwrapped_ticks =
            unwrapper.UnwrapWithHostMono(meta.device_timestamp_ticks, obs_ns);
        if (!self.has_first_ticks_) {
          self.first_ticks_ = unwrapped_ticks;
          self.has_first_ticks_ = true;
        }
        frame_ts_ns =
            (self.base_utc_ns_ > 0U)
                ? (self.base_utc_ns_ +
                   ((unwrapped_ticks >= self.first_ticks_)
                        ? (unwrapped_ticks - self.first_ticks_) * 8ULL
                        : 0ULL))
                : (unwrapped_ticks * 8ULL);
        self.last_timestamp_ns_ = frame_ts_ns;
      }

      // Flush before buffering if host_mono_ns advanced by >= 1 s so low-rate multi-second
      // batches never stamp frames across a 32-bit wrap boundary with frame 0's host_mono_ns.
      if (self.current_.frame_count > 0U && obs_ns > 0U && self.current_.host_mono_ns > 0U &&
          obs_ns > self.current_.host_mono_ns &&
          (obs_ns - self.current_.host_mono_ns) >= 1'000'000'000ULL) {
        self.FlushCurrent(out);
      }

      if (self.current_.frame_count == 0U) {
        self.current_.first_frame_index = meta.frame_index;
        self.current_.stream_offset_bytes = self.byte_cursor_;
        self.current_.host_mono_ns = obs_ns;
        self.current_.timestamp_ns = frame_ts_ns;
        self.current_.is_control_status = false;
      }
      self.current_.bytes.insert(self.current_.bytes.end(), bytes.data,
                                 bytes.data + bytes.size);
      ++self.current_.frame_count;
      ++self.total_frames_;
      self.byte_cursor_ += bytes.size;
      if (self.current_.frame_count >= self.max_frames_) {
        self.FlushCurrent(out);
      }
    }
  };

  void FlushCurrent(std::vector<FramedRawChunk>& out_chunks) {
    if (current_.frame_count > 0U && !current_.bytes.empty()) {
      out_chunks.push_back(std::move(current_));
      current_ = FramedRawChunk{};
    }
  }

  muon::wire::fx3::Fx3StreamDemuxer demuxer_{};
  std::array<muon::wire::fx3::WrappingTickUnwrapper32, muon::wire::fx3::kMaxAdms>
      adm_unwrappers_{};
  std::unordered_map<std::uint8_t, muon::wire::fx3::WrappingTickUnwrapper32> ext_unwrappers_{};
  FramedRawChunk current_{};
  std::size_t max_frames_{64U};
  std::uint64_t base_utc_ns_{0U};
  std::uint64_t first_ticks_{0U};
  bool has_first_ticks_{false};
  std::uint64_t last_timestamp_ns_{0U};
  std::uint64_t byte_cursor_{0U};
  std::uint64_t total_frames_{0U};
  std::uint64_t status_skipped_{0U};
  bool emit_control_{false};
};

struct RegistryMapHolder {
  std::mutex mu{};
  std::unordered_map<std::string, RawStreamFramerRegistry::Factory> factories{};
};

RegistryMapHolder& FramerMap() {
  static RegistryMapHolder holder;
  return holder;
}

struct RawStreamFramerAutoReg {
  RawStreamFramerAutoReg() { RegisterBuiltinRawStreamFramers(); }
} g_auto_raw_framer_reg;

}  // namespace

RawStreamFramerRegistry& RawStreamFramerRegistry::Instance() {
  static RawStreamFramerRegistry instance;
  return instance;
}

void RawStreamFramerRegistry::Register(std::string format_name, Factory factory) {
  auto& h = FramerMap();
  std::lock_guard<std::mutex> lock(h.mu);
  h.factories[std::move(format_name)] = std::move(factory);
}

std::unique_ptr<IRawStreamFramer> RawStreamFramerRegistry::Create(
    std::string_view format_name) const {
  RegisterBuiltinRawStreamFramers();
  auto& h = FramerMap();
  std::lock_guard<std::mutex> lock(h.mu);
  const auto it = h.factories.find(std::string(format_name));
  if (it == h.factories.end() || !it->second) {
    return nullptr;
  }
  return it->second();
}

std::uint64_t ParseRunStartUtcNsFromPath(const std::string& path) noexcept {
  if (path.empty()) {
    return 0U;
  }
  std::error_code ec;
  const std::filesystem::path p(path);
  if (const auto ts = ParseYmdHmToken(p.filename().string()); ts > 0U) {
    return ts;
  }
  for (std::filesystem::path cur = p.parent_path(); !cur.empty() && cur != cur.root_path();
       cur = cur.parent_path()) {
    if (const auto ts = ParseYmdHmToken(cur.filename().string()); ts > 0U) {
      return ts;
    }
    if (ec) {
      break;
    }
  }
  return 0U;
}

void RegisterBuiltinRawStreamFramers() {
  static std::once_flag once;
  std::call_once(once, []() {
    RawStreamFramerRegistry::Instance().Register("fx3_raw", []() {
      return std::make_unique<Fx3RawStreamFramer>();
    });
  });
}

}  // namespace muon::io
