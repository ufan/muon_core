#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "muon/conditions/campaign_config.hh"
#include "muon/monitoring/dqm_analyzer.hh"
#include "muon/monitoring/metrics_registry.hh"
#include "muon/preprocess/decoded_board_frame.hh"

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

muon::preprocess::DecodedBoardFrame MakeSyntheticFrame(std::uint8_t adm,
                                                       std::uint64_t event_key,
                                                       std::uint64_t sec,
                                                       std::uint64_t sub_ns,
                                                       const std::vector<std::uint8_t>& chip0_channels_1based,
                                                       std::uint16_t temp_raw = 24000,
                                                       std::uint16_t vt_raw = 12000,
                                                       std::uint32_t cr0 = 0x123456U,
                                                       std::uint32_t cr1 = 0x654321U) {
  using namespace muon::preprocess;
  DecodedBoardFrame f{};
  f.run_id = "synth-run";
  f.stream_id = "synth-stream";
  f.source_index = adm;
  f.trigger_mode = 0x0BU;
  f.frame_index = static_cast<std::uint16_t>(event_key & 0xFFFFU);
  f.trigger_id = static_cast<std::uint32_t>(event_key);
  f.event_key = event_key;
  const std::uint64_t ns = sec * 1000000000ULL + sub_ns;
  f.unwrapped_device_ticks = ns / kFx3TickPeriodNs;
  f.device_timestamp_ticks = static_cast<std::uint32_t>(f.unwrapped_device_ticks & 0xFFFFFFFFULL);
  f.raw_byte_length = 256U;
  f.crc_ok = true;
  f.index_gap = false;
  f.validation_flags = DecodedValidationFlags::kValidOk;

  DecodedChipFrame chip{};
  chip.chip_id = 0U;
  chip.temp_raw = temp_raw;
  chip.vt_raw = vt_raw;
  chip.sr_raw = 0x01U;
  chip.cr0_raw = cr0;
  chip.cr1_raw = cr1;
  chip.has_temp = true;
  chip.has_vt = true;
  chip.has_cr0 = true;
  chip.has_cr1 = true;
  for (std::uint8_t ch1 : chip0_channels_1based) {
    DecodedHit h{};
    h.channel_id = ch1;
    h.adc_raw = 4000U;
    h.adc_signed = 4000;
    chip.hits.push_back(h);
  }
  f.chips.push_back(std::move(chip));
  return f;
}

std::size_t CountEventsOfType(const std::vector<muon::monitoring::DqmCloudEvent>& events,
                              const std::string& type) {
  std::size_t n = 0;
  for (const auto& ev : events) {
    if (ev.type == type) {
      ++n;
    }
  }
  return n;
}

void TestMetricsRegistryAndOpenMetrics() {
  using namespace muon::mon;

  MetricsRegistry reg;
  reg.SetMeta(RegistryMeta{"dqm-unit-0", "replay", "QUIET", "ok"});

  // Concurrent lock-free updates across 4 threads.
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&reg, t]() {
      for (int i = 0; i < 500; ++i) {
        reg.daq().frames.Inc();
        reg.daq().bytes.Add(100U);
        reg.event().triggers.Inc();
        reg.event().multiplicity_hist.Fill(static_cast<double>(t * 10 + (i % 10)));
        reg.layer(0, 0).hits.Inc();
        reg.layer(0, 0).strip_multiplicity.Add(2.0 + static_cast<double>(i % 3));
        reg.chip(0, 0).frames.Inc();
        reg.chip(0, 0).hits.Add(2U);
        reg.chip(0, 0).temp_raw.Add(24000.0 + static_cast<double>((i % 5) - 2));
        reg.chip(0, 0).vt_raw.Add(12000.0);
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }

  EXPECT(reg.daq().frames.Load() == 2000U);
  EXPECT(reg.daq().bytes.Load() == 200000U);
  EXPECT(reg.event().triggers.Load() == 2000U);
  EXPECT(reg.event().multiplicity_hist.Total() == 2000U);
  EXPECT(reg.layer(0, 0).hits.Load() == 2000U);
  EXPECT(reg.chip(0, 0).frames.Load() == 2000U);
  EXPECT(reg.chip(0, 0).hits.Load() == 4000U);

  const StatSnapshot temp_snap = reg.chip(0, 0).temp_raw.Snapshot();
  EXPECT(temp_snap.count == 2000U);
  EXPECT(std::fabs(temp_snap.mean - 24000.0) < 1e-6);
  EXPECT(temp_snap.stddev > 1.0 && temp_snap.stddev < 2.0);

  // PerWorkerSlot alignment check.
  PerWorkerSlot<AtomicCounter> slot{};
  static_assert(alignof(PerWorkerSlot<AtomicCounter>) == kCacheLineBytes);
  slot.value.Add(7U);
  EXPECT(slot.value.Load() == 7U);

  // Custom registration + strict OpenMetrics 1.0 rendering.
  auto& custom_c = reg.RegisterCounter(Scope::kDaq, "muon_mon_custom_events", "Custom counter.");
  custom_c.Add(42U);
  auto& custom_g = reg.RegisterGauge(Scope::kEvent, "muon_mon_custom_ratio", "Custom gauge.");
  custom_g.Set(0.75);

  const std::string om = reg.RenderOpenMetrics();
  EXPECT(om.find("# TYPE muon_dqm info\n") != std::string::npos);
  EXPECT(om.find("muon_dqm_info{instance=\"dqm-unit-0\",mode=\"replay\",regime=\"QUIET\",health=\"ok\"} 1\n") !=
         std::string::npos);
  EXPECT(om.find("muon_mon_daq_frames_total{scope=\"daq\"} 2000\n") != std::string::npos);
  EXPECT(om.find("muon_mon_event_triggers_total{scope=\"event\"} 2000\n") != std::string::npos);
  EXPECT(om.find("muon_mon_layer_hits_total{scope=\"layer\",layer=\"0\",axis=\"X\"} 2000\n") !=
         std::string::npos);
  EXPECT(om.find("muon_mon_chip_hits_total{scope=\"chip\",adm=\"0\",chip=\"0\"} 4000\n") !=
         std::string::npos);
  EXPECT(om.find("muon_mon_custom_events_total{scope=\"daq\"} 42\n") != std::string::npos);
  EXPECT(om.find("muon_mon_custom_ratio{scope=\"event\"} 0.75\n") != std::string::npos);
  EXPECT(om.size() >= 6U && om.substr(om.size() - 6U) == "# EOF\n");
}

void TestLocalizedCosmicMuonsQuiet() {
  using namespace muon::monitoring;

  DqmAnalyzerConfig cfg{};
  cfg.instance_id = "dqm-cosmic";
  cfg.mode = "replay";
  cfg.campaign = muon::conditions::MakeDefaultLab3SigmaConfig();
  cfg.campaign.rate_bands.abs_min_hz = 1.0;
  cfg.campaign.rate_bands.abs_max_hz = 100.0;
  cfg.hot_strip_hold_seconds = 10;

  DqmAnalyzer analyzer(cfg);

  std::uint64_t event_id = 1;
  for (std::uint64_t sec = 1; sec <= 15; ++sec) {
    for (int t = 0; t < 5; ++t) {
      const std::uint8_t base_ch = static_cast<std::uint8_t>(1 + ((event_id * 7U) % 120U));
      for (std::uint8_t adm = 0; adm < 3; ++adm) {
        analyzer.OnDecodedFrame(MakeSyntheticFrame(
            adm, event_id, sec, static_cast<std::uint64_t>(t) * 100000000ULL,
            {base_ch, static_cast<std::uint8_t>(base_ch + 1U)}));
      }
      ++event_id;
    }
  }
  analyzer.Flush();

  const auto st = analyzer.BuildStatusSnapshot();
  EXPECT(st.regime == MicrophonicsRegime::kQuiet);
  EXPECT(st.health == "ok");
  EXPECT(st.frames == 15U * 5U * 3U);
  EXPECT(st.triggers == 15U * 5U);
  EXPECT(st.coincidence_3p == 15U * 5U);
  EXPECT(st.hot_strips.empty());
  EXPECT(st.active_alerts.empty());
  EXPECT(analyzer.RecentEvents().empty());
}

void TestSingleStuckHotStrip() {
  using namespace muon::monitoring;

  DqmAnalyzerConfig cfg{};
  cfg.instance_id = "dqm-hotstrip";
  cfg.mode = "replay";
  cfg.campaign = muon::conditions::MakeDefaultLab3SigmaConfig();
  cfg.campaign.microphonics.coherent_strip_threshold = 48;
  cfg.hot_strip_occupancy_frac = 0.50;
  cfg.hot_strip_hold_seconds = 10;

  DqmAnalyzer analyzer(cfg);

  std::uint64_t event_id = 1;
  for (std::uint64_t sec = 1; sec <= 12; ++sec) {
    for (int t = 0; t < 6; ++t) {
      const std::uint8_t cosmic_ch = static_cast<std::uint8_t>(30 + ((event_id * 5U) % 80U));
      // Channel 18 (0-based ch=17) on adm=0, chip=0 fires on every trigger!
      analyzer.OnDecodedFrame(MakeSyntheticFrame(
          0, event_id, sec, static_cast<std::uint64_t>(t) * 100000000ULL, {18U, cosmic_ch}));
      analyzer.OnDecodedFrame(MakeSyntheticFrame(
          1, event_id, sec, static_cast<std::uint64_t>(t) * 100000000ULL, {cosmic_ch}));
      analyzer.OnDecodedFrame(MakeSyntheticFrame(
          2, event_id, sec, static_cast<std::uint64_t>(t) * 100000000ULL, {cosmic_ch}));
      ++event_id;
    }
  }
  analyzer.Flush();

  const auto st = analyzer.BuildStatusSnapshot();
  const auto events = analyzer.RecentEvents();
  EXPECT(st.regime == MicrophonicsRegime::kQuiet);
  EXPECT_MSG(st.hot_strips.size() == 1U, "expected exactly 1 hot strip");
  if (!st.hot_strips.empty()) {
    EXPECT(st.hot_strips[0].adm == 0U);
    EXPECT(st.hot_strips[0].chip == 0U);
    EXPECT(st.hot_strips[0].ch == 17U);
    EXPECT(st.hot_strips[0].occupancy > 0.90);
  }
  EXPECT(CountEventsOfType(events, "muon.dqm.hot_strip.detected") >= 1U);
}

void TestOneSecondTransientSparkIgnored() {
  using namespace muon::monitoring;

  DqmAnalyzerConfig cfg{};
  cfg.instance_id = "dqm-spark";
  cfg.mode = "replay";
  cfg.campaign = muon::conditions::MakeDefaultFieldTbm4SigmaConfig();
  cfg.campaign.microphonics.coherent_strip_threshold = 48;
  cfg.campaign.microphonics.excavating_burst_rate_hz = 5.0;
  cfg.campaign.microphonics.excavating_enter_seconds = 10;
  cfg.campaign.rate_bands.abs_min_hz = 1.0;
  cfg.campaign.rate_bands.abs_max_hz = 50.0;
  cfg.rate_anomaly_hold_seconds = 5;

  DqmAnalyzer analyzer(cfg);

  std::vector<std::uint8_t> spark_channels;
  for (std::uint8_t c = 1; c <= 64; ++c) {
    spark_channels.push_back(c);
  }

  std::uint64_t event_id = 1;
  for (std::uint64_t sec = 1; sec <= 21; ++sec) {
    if (sec == 11) {
      // Single 1-second transient spark: 80 Hz with 64 strips firing coherently.
      for (int t = 0; t < 80; ++t) {
        analyzer.OnDecodedFrame(MakeSyntheticFrame(
            0, event_id, sec, static_cast<std::uint64_t>(t) * 10000000ULL, spark_channels));
        ++event_id;
      }
    } else {
      // Normal 5 Hz localized cosmic muons.
      for (int t = 0; t < 5; ++t) {
        const std::uint8_t ch = static_cast<std::uint8_t>(1 + ((event_id * 3U) % 100U));
        analyzer.OnDecodedFrame(MakeSyntheticFrame(
            0, event_id, sec, static_cast<std::uint64_t>(t) * 100000000ULL, {ch}));
        ++event_id;
      }
    }
  }
  analyzer.Flush();

  const auto st = analyzer.BuildStatusSnapshot();
  const auto events = analyzer.RecentEvents();
  EXPECT(st.regime == MicrophonicsRegime::kQuiet);
  EXPECT(st.hot_strips.empty());
  EXPECT(CountEventsOfType(events, "muon.dqm.regime.changed") == 0U);
  EXPECT(CountEventsOfType(events, "muon.dqm.hot_strip.detected") == 0U);
  EXPECT(CountEventsOfType(events, "muon.dqm.rate.anomaly") == 0U);
}

void TestTbmMicrophonicsRegimeAndHysteresis() {
  using namespace muon::monitoring;

  DqmAnalyzerConfig cfg{};
  cfg.instance_id = "dqm-tbm";
  cfg.mode = "replay";
  cfg.campaign = muon::conditions::MakeDefaultFieldTbm4SigmaConfig();
  cfg.campaign.microphonics.coherent_strip_threshold = 48;
  cfg.campaign.microphonics.excavating_burst_rate_hz = 5.0;
  cfg.campaign.microphonics.excavating_enter_seconds = 5;
  cfg.campaign.microphonics.quiet_exit_seconds = 10;
  cfg.hot_strip_hold_seconds = 4;

  DqmAnalyzer analyzer(cfg);

  std::vector<std::uint8_t> coherent_channels;
  for (std::uint8_t c = 1; c <= 60; ++c) {
    coherent_channels.push_back(c);
  }

  std::uint64_t event_id = 1;
  std::uint64_t sec = 1;

  // Phase 1: 8 seconds of sustained coherent microphonics -> must enter EXCAVATING at sec=5.
  for (; sec <= 8; ++sec) {
    for (int t = 0; t < 6; ++t) {
      analyzer.OnDecodedFrame(MakeSyntheticFrame(
          0, event_id++, sec, static_cast<std::uint64_t>(t) * 100000000ULL, coherent_channels));
    }
  }
  // Phase 2: While EXCAVATING, inject 6 seconds where channel 10 fires on every trigger
  // (plus coherent bursts to keep EXCAVATING active) -> MUST NEVER flag hot strip!
  for (; sec <= 14; ++sec) {
    for (int t = 0; t < 6; ++t) {
      analyzer.OnDecodedFrame(MakeSyntheticFrame(
          0, event_id++, sec, static_cast<std::uint64_t>(t) * 100000000ULL, coherent_channels));
    }
    // Also inject non-coherent triggers with ch=10 firing 100% during EXCAVATING.
    for (int t = 0; t < 4; ++t) {
      analyzer.OnDecodedFrame(MakeSyntheticFrame(
          0, event_id++, sec, 650000000ULL + static_cast<std::uint64_t>(t) * 50000000ULL, {10U}));
    }
  }
  analyzer.Flush();

  {
    const auto st = analyzer.BuildStatusSnapshot();
    const auto events = analyzer.RecentEvents();
    EXPECT(st.regime == MicrophonicsRegime::kExcavating);
    EXPECT_MSG(st.hot_strips.empty(), "hot_strips must stay empty during EXCAVATING");
    EXPECT(CountEventsOfType(events, "muon.dqm.hot_strip.detected") == 0U);
    EXPECT(CountEventsOfType(events, "muon.dqm.regime.changed") == 1U);
  }

  // Phase 3: 5 quiet seconds (< quiet_exit_seconds=10) -> must STILL be EXCAVATING!
  for (int q = 0; q < 5; ++q, ++sec) {
    for (int t = 0; t < 3; ++t) {
      const std::uint8_t ch = static_cast<std::uint8_t>(20 + ((event_id * 3U) % 80U));
      analyzer.OnDecodedFrame(MakeSyntheticFrame(
          0, event_id++, sec, static_cast<std::uint64_t>(t) * 200000000ULL, {ch}));
    }
  }
  analyzer.Flush();
  EXPECT(analyzer.BuildStatusSnapshot().regime == MicrophonicsRegime::kExcavating);

  // Phase 4: 10 uninterrupted quiet seconds -> hysteresis completes, returns to QUIET!
  for (int q = 0; q < 10; ++q, ++sec) {
    for (int t = 0; t < 3; ++t) {
      const std::uint8_t ch = static_cast<std::uint8_t>(20 + ((event_id * 3U) % 80U));
      analyzer.OnDecodedFrame(MakeSyntheticFrame(
          0, event_id++, sec, static_cast<std::uint64_t>(t) * 200000000ULL, {ch}));
    }
  }
  analyzer.Flush();

  const auto final_st = analyzer.BuildStatusSnapshot();
  const auto final_events = analyzer.RecentEvents();
  EXPECT(final_st.regime == MicrophonicsRegime::kQuiet);
  EXPECT(final_st.hot_strips.empty());
  EXPECT(CountEventsOfType(final_events, "muon.dqm.hot_strip.detected") == 0U);
  EXPECT(CountEventsOfType(final_events, "muon.dqm.regime.changed") == 2U);
}

void TestSeuMismatchChipDriftAndRateAnomaly() {
  using namespace muon::monitoring;

  DqmAnalyzerConfig cfg{};
  cfg.instance_id = "dqm-seu-drift";
  cfg.mode = "replay";
  cfg.campaign = muon::conditions::MakeDefaultLab3SigmaConfig();
  cfg.campaign.rate_bands.abs_min_hz = 2.0;
  cfg.campaign.rate_bands.abs_max_hz = 20.0;
  cfg.campaign.rate_bands.relative_warn_ratio = 2.5;
  cfg.rate_anomaly_hold_seconds = 3;
  cfg.chip_baseline_samples = 5;
  cfg.temp_drift_threshold_raw = 400.0;
  cfg.chip_drift_min_samples = 3;

  DqmAnalyzer analyzer(cfg);

  std::uint64_t event_id = 1;
  // 6 seconds at normal 5 Hz with golden CR0/CR1 and stable TEMP=24000.
  for (std::uint64_t sec = 1; sec <= 6; ++sec) {
    for (int t = 0; t < 5; ++t) {
      analyzer.OnDecodedFrame(MakeSyntheticFrame(
          0, event_id++, sec, static_cast<std::uint64_t>(t) * 100000000ULL, {5U},
          /*temp_raw=*/24000, /*vt_raw=*/12000, /*cr0=*/0x112233U, /*cr1=*/0x445566U));
    }
  }

  // Next 4 seconds: spike rate to 30 Hz (> abs_max_hz=20), inject CR0 & CR1 SEU flips and TEMP drift!
  for (std::uint64_t sec = 7; sec <= 10; ++sec) {
    for (int t = 0; t < 30; ++t) {
      const std::uint32_t cr0 = (sec == 7 && t == 0) ? 0x112237U : 0x112233U;
      const std::uint32_t cr1 = (sec == 7 && t == 1) ? 0x445560U : 0x445566U;
      analyzer.OnDecodedFrame(MakeSyntheticFrame(
          0, event_id++, sec, static_cast<std::uint64_t>(t) * 20000000ULL, {5U},
          /*temp_raw=*/25000, /*vt_raw=*/12000, cr0, cr1));
    }
  }
  analyzer.Flush();

  const auto st = analyzer.BuildStatusSnapshot();
  const auto chips = analyzer.BuildChipSnapshots();
  const auto events = analyzer.RecentEvents();

  EXPECT(st.health == "fault");
  EXPECT(chips.size() == 1U);
  if (!chips.empty()) {
    EXPECT(chips[0].seu_cr0_mismatches == 1U);
    EXPECT(chips[0].seu_cr1_mismatches == 1U);
    EXPECT(chips[0].drift_flagged);
  }
  EXPECT(CountEventsOfType(events, "muon.dqm.seu.mismatch") == 2U);
  EXPECT(CountEventsOfType(events, "muon.dqm.chip.drift") >= 1U);
  EXPECT(CountEventsOfType(events, "muon.dqm.rate.anomaly") >= 1U);
}

}  // namespace

int main() {
  TestMetricsRegistryAndOpenMetrics();
  TestLocalizedCosmicMuonsQuiet();
  TestSingleStuckHotStrip();
  TestOneSecondTransientSparkIgnored();
  TestTbmMicrophonicsRegimeAndHysteresis();
  TestSeuMismatchChipDriftAndRateAnomaly();

  if (g_failures > 0) {
    std::cerr << "monitoring_dqm_test FAILED (" << g_failures << " failures)\n";
    return EXIT_FAILURE;
  }
  std::cout << "monitoring_dqm_test ok (4-scope muon::mon + OpenMetrics 1.0 + cosmic/hot-strip/spark/TBM-hysteresis/SEU/drift/rate)\n";
  return EXIT_SUCCESS;
}
