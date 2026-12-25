#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/monitoring/dqm_analyzer.hh"
#include "muon/monitoring/dqm_server.hh"
#include "muon/monitoring/dqm_store.hh"
#include "muon/monitoring/telemetry_harvester.hh"
#include "muon/preprocess/preprocess_runner.hh"
#include "muon/preprocess/raw_chunk_source.hh"

namespace {

int g_failures = 0;

void Expect(bool cond, const char* expr, const char* file, int line, const std::string& detail = {}) {
  if (!cond) {
    ++g_failures;
    std::cerr << "[FAIL] " << file << ":" << line << " (" << expr << ")";
    if (!detail.empty()) {
      std::cerr << " -- " << detail;
    }
    std::cerr << "\n";
  }
}

#define EXPECT(cond) Expect((cond), #cond, __FILE__, __LINE__)
#define EXPECT_MSG(cond, msg) Expect((cond), #cond, __FILE__, __LINE__, (msg))

void RemoveRecursive(const std::string& path) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0) {
    return;
  }
  if (S_ISDIR(st.st_mode)) {
    DIR* dir = ::opendir(path.c_str());
    if (dir != nullptr) {
      struct dirent* ent = nullptr;
      while ((ent = ::readdir(dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) {
          continue;
        }
        RemoveRecursive(path + "/" + ent->d_name);
      }
      ::closedir(dir);
    }
    ::rmdir(path.c_str());
  } else {
    ::unlink(path.c_str());
  }
}

std::vector<std::byte> ReadFileBytes(const std::string& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) return {};
  const auto sz = static_cast<std::size_t>(in.tellg());
  std::vector<std::byte> buf(sz);
  in.seekg(0, std::ios::beg);
  if (sz > 0U) {
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz));
  }
  return buf;
}

class MockDqmServer final : public muon::monitoring::IDqmServer {
 public:
  explicit MockDqmServer(muon::monitoring::DqmServerCallbacks cbs) : cbs_(std::move(cbs)) {}
  bool Start() override {
    started_ = true;
    return true;
  }
  void Stop() noexcept override { started_ = false; }
  void PublishEvent(const muon::monitoring::DqmCloudEvent& event) override {
    std::lock_guard<std::mutex> lock(mu_);
    events_.push_back(event);
  }
  int bound_port() const noexcept override { return started_ ? 18081 : 0; }

  std::vector<muon::monitoring::DqmCloudEvent> events() const {
    std::lock_guard<std::mutex> lock(mu_);
    return events_;
  }
  std::string RenderMetrics() const { return cbs_.render_openmetrics(); }

 private:
  muon::monitoring::DqmServerCallbacks cbs_;
  bool started_{false};
  mutable std::mutex mu_;
  std::vector<muon::monitoring::DqmCloudEvent> events_;
};

}  // namespace

int main() {
  namespace v3 = muon::conditions::v3;
  using namespace muon::monitoring;
  using namespace muon::preprocess;

  const std::string pid = std::to_string(static_cast<long>(::getpid()));
  const std::string db_dir = "/tmp/muon_dqm_e2e_db_" + pid;
  RemoveRecursive(db_dir);

  const std::string f2_path = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";
  const auto raw_bytes = ReadFileBytes(f2_path);
  EXPECT(!raw_bytes.empty());

  v3::RegisterBuiltinConditionTypes();
  std::string err;
  v3::ConditionsBindingConfig bind{};
  bind.package_dir = MUON_CORE_SHENTIE_CONDITIONS_DIR;
  std::unique_ptr<v3::ConditionsProvider> provider;
  EXPECT_MSG(v3::ConditionsProvider::Open(bind, provider, err), err);
  std::shared_ptr<const v3::ConditionsSlice> slice;
  EXPECT_MSG(provider->AcquireSlice(0, slice, err), err);
  const auto cmap = slice->Get<v3::PlanarChannelMap>(
      provider->ResolveSlot(v3::PlanarChannelMap::kTypeId));
  EXPECT(cmap != nullptr);

  DqmAnalyzerConfig cfg_a{};
  cfg_a.instance_id = "dqm-e2e-chunk";
  cfg_a.mode = "offline";
  cfg_a.channel_map = cmap;
  cfg_a.microphonics.coherent_strip_threshold = 48;
  cfg_a.microphonics.excavating_burst_rate_hz = 5.0;
  cfg_a.microphonics.excavating_enter_seconds = 2;
  DqmAnalyzer analyzer_a(cfg_a);

  DqmAnalyzerConfig cfg_b = cfg_a;
  cfg_b.instance_id = "dqm-e2e-dat";
  DqmAnalyzer analyzer_b(cfg_b);

  SqliteDqmStore store;
  EXPECT_MSG(store.Open(db_dir, err), err);
  SqliteDqmSinkConfig scfg{};
  scfg.source_id = "dqm-e2e-chunk";
  scfg.snapshot_interval_ticks = 1;
  scfg.metrics_batch_size = 1;
  auto sqlite_sink = std::make_shared<SqliteDqmSink>(&store, scfg);

  MockDqmServer server(analyzer_a.MakeServerCallbacks());
  EXPECT(server.Start());

  TelemetryHarvesterConfig hcfg{};
  hcfg.poll_interval = std::chrono::milliseconds(50);
  TelemetryHarvester harvester(analyzer_a, hcfg);
  harvester.AddSink(sqlite_sink);
  harvester.AddSink(std::make_shared<ServerEventSink>(&server));
  EXPECT(harvester.Start());

  // Path 1: small chunked memory source.
  std::vector<RawStreamChunk> chunks;
  for (std::size_t off = 0, seq = 0; off < raw_bytes.size(); off += 1024U, ++seq) {
    const std::size_t take = std::min<std::size_t>(1024U, raw_bytes.size() - off);
    RawStreamChunk ch;
    ch.sequence_no = seq;
    ch.bytes.assign(raw_bytes.begin() + static_cast<std::ptrdiff_t>(off),
                    raw_bytes.begin() + static_cast<std::ptrdiff_t>(off + take));
    chunks.push_back(std::move(ch));
  }
  MemoryChunkSource mem_src(RawSourceMetadata{"memory", "run-a", "mem",
                                              muon::edm::RawClockPolicy::kLiveEdge},
                            std::move(chunks));
  PreprocessRunner r_a;
  const PreprocessSummary sum_a = r_a.Run(mem_src, &analyzer_a);
  analyzer_a.Flush();
  EXPECT(!sum_a.had_source_error);
  EXPECT(sum_a.decoded_frames == 330U);

  // Path 2: RawDatChunkSource on full .dat file.
  RawDatChunkSource dat_src(f2_path);
  PreprocessRunner r_b;
  const PreprocessSummary sum_b = r_b.Run(dat_src, &analyzer_b);
  analyzer_b.Flush();
  EXPECT(sum_a.canonical_sha256 == sum_b.canonical_sha256);

  const auto st_a = analyzer_a.BuildStatusSnapshot();
  const auto st_b = analyzer_b.BuildStatusSnapshot();
  EXPECT(st_a.frames == 330U && st_a.frames == st_b.frames);
  EXPECT(st_a.triggers == 110U && st_a.triggers == st_b.triggers);
  EXPECT(st_a.coincidence_2p == 60U && st_a.coincidence_2p == st_b.coincidence_2p);
  EXPECT(st_a.coincidence_3p == 50U && st_a.coincidence_3p == st_b.coincidence_3p);

  // Coherent burst regime transition check across consecutive seconds -> EXCAVATING.
  std::uint32_t trig = 10000U;
  for (std::uint64_t sec = 500ULL; sec <= 502ULL; ++sec) {
    for (int t = 0; t < 6; ++t) {
      for (std::uint8_t adm = 0U; adm < 3U; ++adm) {
        DecodedBoardFrame bf{};
        bf.source_index = adm;
        bf.trigger_mode = 0x0BU;
        bf.trigger_id = trig;
        bf.event_key = trig;
        bf.unwrapped_device_ticks =
            sec * 125000000ULL + static_cast<std::uint64_t>(t) * 10000000ULL;
        bf.crc_ok = true;
        for (std::uint8_t chip = 0; chip < 6U; ++chip) {
          DecodedChipFrame cf{};
          cf.chip_id = chip;
          for (std::uint8_t ch_id = 1U; ch_id <= 64U; ++ch_id) {
            DecodedHit h{};
            h.channel_id = ch_id;
            h.adc_raw = 20000U;
            h.adc_signed = 20000;
            cf.hits.push_back(h);
          }
          bf.chips.push_back(std::move(cf));
        }
        analyzer_a.OnDecodedFrame(bf);
      }
      ++trig;
    }
  }
  analyzer_a.Flush();

  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  harvester.Stop();
  server.Stop();

  EXPECT(sqlite_sink->write_errors() == 0U);
  EXPECT(sqlite_sink->metrics_written() >= 1U);
  EXPECT(sqlite_sink->alerts_written() >= 1U);
  EXPECT(sqlite_sink->regime_intervals_written() >= 1U);

  const std::string om = server.RenderMetrics();
  EXPECT(om.find("muon_mon_daq_frames_total") != std::string::npos);

  bool saw_regime_event = false;
  for (const auto& ev : server.events()) {
    if (ev.type == "muon.dqm.regime.changed") {
      saw_regime_event = true;
    }
  }
  EXPECT(saw_regime_event);

  std::string integrity;
  EXPECT_MSG(store.VerifyIntegrity(integrity), integrity);
  store.Close();
  RemoveRecursive(db_dir);

  if (g_failures > 0) {
    std::cerr << "dqm_service_e2e_test FAILED (" << g_failures << " failures)\n";
    return 1;
  }
  std::cout << "dqm_service_e2e_test ok (SQLite DQM + TelemetryHarvester + parity + zero libhv)\n";
  return 0;
}
