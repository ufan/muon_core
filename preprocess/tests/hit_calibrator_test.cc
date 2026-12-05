#include "muon/preprocess/hit_calibrator.hh"

#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/tabular_csv.hh"

namespace {

int g_failures = 0;

#define EXPECT(cond)                                                            \
  do {                                                                          \
    if (!(cond)) {                                                              \
      std::cerr << "FAIL [" << __FILE__ << ":" << __LINE__ << "]: " #cond "\n"; \
      ++g_failures;                                                             \
    }                                                                           \
  } while (false)

std::string BuildPedestalCsv(double mean_adc, double sigma_adc) {
  using namespace muon::conditions;
  TabularCsvDocument doc{};
  doc.headers = {"adm", "chip", "ch", "fit_mean", "fit_sigma"};
  for (int ch = 0; ch < 8; ++ch) {
    doc.rows.push_back({
        "0",
        "0",
        std::to_string(ch),
        FormatDoubleClassic(mean_adc, 2),
        FormatDoubleClassic(sigma_adc, 2),
    });
  }
  std::string csv;
  std::string err;
  EXPECT(SerializeTabularCsv(doc, csv, err));
  return csv;
}

}  // namespace

int main() {
  using namespace muon::conditions;
  using namespace muon::preprocess;

  const std::string store_dir =
      "/tmp/muon_hit_calibrator_test_" + std::to_string(static_cast<long>(::getpid()));
  ::mkdir(store_dir.c_str(), 0755);

  SqliteConditionsStore store;
  std::string err;
  EXPECT(store.Open(store_dir, err));

  // Baseline t0 = 1000: pedestal mean = 16000, sigma = 20
  // Baseline t1 = 2000: pedestal mean = 16200 (+200 ADC thermal drift!), sigma = 20
  std::string sha_t0;
  std::string sha_t1;
  EXPECT(store.PutBlob("pedestal", BuildPedestalCsv(16000.0, 20.0), "{}", sha_t0, err, "csv.v1"));
  EXPECT(store.PutBlob("pedestal", BuildPedestalCsv(16200.0, 20.0), "{}", sha_t1, err, "csv.v1"));

  std::int64_t id = 0;
  IovRecord iov0{};
  iov0.subsystem = "pedestal";
  iov0.tag = "default";
  iov0.valid_from_ns = 1000;
  iov0.blob_sha256 = sha_t0;
  EXPECT(store.PublishIov(iov0, id, err));

  IovRecord iov1{};
  iov1.subsystem = "pedestal";
  iov1.tag = "default";
  iov1.valid_from_ns = 2000;
  iov1.blob_sha256 = sha_t1;
  EXPECT(store.PublishIov(iov1, id, err));

  // Publish a GasGainEnv IOV with box_temperature_c = 42.0 C (hot box -> higher gain than 25 C!)
  const double expected_gain = ComputeTownsendGainScaleFactor(42.0, 0.08, 101.325, 880.0);
  EXPECT(expected_gain > 1.25);  // hotter gas -> lower density -> higher Townsend gain!
  std::string sha_gain;
  const std::string gain_json =
      R"({"schema_version":1,"box_temperature_c":42.0,"box_pressure_gauge_kpa":0.08,"ambient_baro_kpa":101.325,"mesh_voltages_v":[880.0,880.0,880.0]})";
  EXPECT(store.PutBlob("gas_gain_env", gain_json, "{}", sha_gain, err, "json"));
  IovRecord gain_iov{};
  gain_iov.subsystem = "gas_gain_env";
  gain_iov.tag = "default";
  gain_iov.valid_from_ns = 500;
  gain_iov.blob_sha256 = sha_gain;
  EXPECT(store.PublishIov(gain_iov, id, err));

  // Construct a cosmic 0x0B frame at t = 1500 (halfway between t0=1000 and t1=2000, true mean=16100):
  // - strip 2 (ch_id=3): adc = 16240 -> at true mean 16100: delta=140 (7.0 sigma SEED!)
  // - strip 3 (ch_id=4): adc = 16170 -> at true mean 16100: delta=70  (3.5 sigma ADJACENT NEIGHBOR!)
  // - strip 6 (ch_id=7): adc = 16170 -> at true mean 16100: delta=70  (3.5 sigma ISOLATED -> dropped!)
  // - strip 0 (ch_id=1): adc = 16130 -> at true mean 16100: delta=30  (1.5 sigma noise -> dropped!)
  DecodedBoardFrame frame{};
  frame.run_id = "run-cal-01";
  frame.source_index = 0;
  frame.trigger_mode = 0x0BU;
  frame.event_key = 42;
  frame.crc_ok = true;
  DecodedChipFrame cf{};
  cf.chip_id = 0;
  cf.hits.push_back(DecodedHit{1, 16130, 16130, false});
  cf.hits.push_back(DecodedHit{3, 16240, 16240, false});
  cf.hits.push_back(DecodedHit{4, 16170, 16170, false});
  cf.hits.push_back(DecodedHit{7, 16170, 16170, false});
  frame.chips.push_back(cf);

  // 1. Online causal mode (uses t0=16000) vs Offline bracketed mode (interpolates to 16100!):
  HitCalibratorOptions causal_opts{};
  causal_opts.thresholds.conditions_mode = ConditionsMode::kOnlineCausal;
  causal_opts.thresholds.seed_sn_sigma = 5.0;
  causal_opts.thresholds.neighbor_sn_sigma = 3.0;
  causal_opts.thresholds.min_seed_charge_adc = 50.0;
  HitCalibrator causal_cal(causal_opts, &store);

  CalibratedBoardFrame causal_out{};
  EXPECT(causal_cal.CalibrateFrame(frame, 1500, causal_out, err));
  EXPECT(causal_out.pedestal_before_sha256 == sha_t0);
  EXPECT(causal_out.pedestal_after_sha256.empty());

  HitCalibratorOptions bracket_opts = causal_opts;
  bracket_opts.thresholds.conditions_mode = ConditionsMode::kOfflineBracketed;
  HitCalibrator bracket_cal(bracket_opts, &store);

  CalibratedBoardFrame bracket_out{};
  EXPECT(bracket_cal.CalibrateFrame(frame, 1500, bracket_out, err));
  EXPECT(bracket_out.pedestal_before_sha256 == sha_t0);
  EXPECT(bracket_out.pedestal_after_sha256 == sha_t1);
  EXPECT(std::fabs(bracket_out.gain_scale_factor - expected_gain) < 1e-6);

  // In offline_bracketed (true mean = 16100.0): ONLY seed strip 2 + neighbor strip 3 survive!
  // Isolated strip 6 (3.5 sigma, no adjacent seed) and sub-threshold strip 0 are rejected!
  EXPECT(bracket_out.raw_hit_count == 4U);
  EXPECT(bracket_out.selected_hits.size() == 2U);
  if (bracket_out.selected_hits.size() == 2U) {
    EXPECT(bracket_out.selected_hits[0].strip == 2 && bracket_out.selected_hits[0].is_seed);
    EXPECT(std::fabs(bracket_out.selected_hits[0].pedestal_mean_adc - 16100.0) < 1e-6);
    EXPECT(std::fabs(bracket_out.selected_hits[0].raw_delta_adc - 140.0) < 1e-6);
    EXPECT(bracket_out.selected_hits[1].strip == 3 && !bracket_out.selected_hits[1].is_seed);
    EXPECT(std::fabs(bracket_out.selected_hits[1].raw_delta_adc - 70.0) < 1e-6);
  }
  // Upstream DecodedBoardFrame must remain 100% lossless (all 4 raw hits untouched)!
  EXPECT(frame.chips[0].hits.size() == 4U);

  store.Close();
  if (g_failures > 0) {
    std::cerr << "hit_calibrator_test FAILED (" << g_failures << " failures)\n";
    return 1;
  }
  std::cout << "hit_calibrator_test PASSED\n";
  return 0;
}
