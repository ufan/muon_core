#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/pedestal_fitter.hh"
#include "muon/calibration/threshold_builder.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/preprocess/decoded_board_frame.hh"
#include "muon/preprocess/raw_chunk_source.hh"
#include <muon/wire/fx3/codec.hh>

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

void TestPureGaussianAccuracy() {
  using namespace muon::calibration;

  constexpr double kTrueMean = 16400.0;
  constexpr double kTrueSigma = 615.0;
  constexpr std::size_t kSamples = 3000;
  constexpr int kTrials = 100;

  PedestalFitter fitter;
  std::mt19937 rng(42U);
  std::normal_distribution<double> dist(kTrueMean, kTrueSigma);

  double sum_mean = 0.0;
  double sum_sigma = 0.0;
  double sum_chi2 = 0.0;
  int false_positives = 0;

  std::vector<std::int32_t> samples(kSamples);
  for (int t = 0; t < kTrials; ++t) {
    for (std::size_t i = 0; i < kSamples; ++i) {
      samples[i] = static_cast<std::int32_t>(std::llround(dist(rng)));
    }
    const auto res = fitter.FitChannel(0, 0, static_cast<std::uint8_t>(t % 128), samples);
    EXPECT(res.estimator_used == PedestalEstimator::kGuoLm3x3);
    EXPECT(std::isfinite(res.fit_mean) && std::isfinite(res.fit_sigma) &&
           std::isfinite(res.fit_chi2_ndf));
    if (res.quality_flag != ChannelQualityFlag::kGood) {
      ++false_positives;
    }
    sum_mean += res.fit_mean;
    sum_sigma += res.fit_sigma;
    sum_chi2 += res.fit_chi2_ndf;
  }

  const double mean_avg = sum_mean / static_cast<double>(kTrials);
  const double sigma_avg = sum_sigma / static_cast<double>(kTrials);
  const double chi2_avg = sum_chi2 / static_cast<double>(kTrials);
  const double sigma_rel_bias = std::abs(sigma_avg - kTrueSigma) / kTrueSigma;
  const double mean_bias = std::abs(mean_avg - kTrueMean);

  std::cout << "[INFO] PureGaussian (100x3000): mean_bias=" << mean_bias
            << " sigma_rel_bias=" << (sigma_rel_bias * 100.0) << "% chi2_ndf=" << chi2_avg
            << " fp=" << false_positives << "\n";

  EXPECT_MSG(sigma_rel_bias < 0.002,
             "sigma_rel_bias=" + std::to_string(sigma_rel_bias * 100.0) + "%");
  EXPECT_MSG(mean_bias < 2.0, "mean_bias=" + std::to_string(mean_bias));
  EXPECT_MSG(chi2_avg > 0.7 && chi2_avg < 1.35, "chi2_avg=" + std::to_string(chi2_avg));
  EXPECT_MSG(false_positives == 0, "false_positives=" + std::to_string(false_positives));
}

void TestUnderflowImmunity() {
  using namespace muon::calibration;

  EXPECT(SignExtendAdc24(0x00FFFFFFU) == -1);
  EXPECT(SignExtendAdc24(0x00800000U) == -8388608);
  EXPECT(SignExtendAdc24(0x00004000U) == 16384);

  constexpr double kTrueMean = 16400.0;
  constexpr double kTrueSigma = 615.0;
  constexpr std::size_t kSamples = 3000;

  PedestalFitter fitter;
  std::mt19937 rng(1001U);
  std::normal_distribution<double> dist(kTrueMean, kTrueSigma);

  // 1% 0xFFFFFF (-1) underflows: completely immune, remains kGood.
  std::vector<std::uint32_t> raw_words(kSamples);
  for (std::size_t i = 0; i < kSamples; ++i) {
    if (i < 30U) {
      raw_words[i] = 0x00FFFFFFU;
    } else {
      const std::int32_t v = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::llround(dist(rng))));
      raw_words[i] = static_cast<std::uint32_t>(v) & kAdc24Mask;
    }
  }
  const auto res1 = fitter.FitChannelRaw24(0, 1, 5, raw_words.data(), raw_words.size());
  EXPECT(res1.underflow_count == 30U);
  EXPECT(res1.quality_flag == ChannelQualityFlag::kGood);
  EXPECT_MSG(std::abs(res1.fit_mean - kTrueMean) < 25.0,
             "fit_mean=" + std::to_string(res1.fit_mean));
  EXPECT_MSG(std::abs(res1.fit_sigma - kTrueSigma) / kTrueSigma < 0.04,
             "fit_sigma=" + std::to_string(res1.fit_sigma));

  // 8% 0xFFFFFF underflows: exceeds 5% guardrail -> kUnderflowExcess, still finite fit.
  for (std::size_t i = 0; i < 240U; ++i) {
    raw_words[i] = 0x00FFFFFFU;
  }
  const auto res2 = fitter.FitChannelRaw24(0, 1, 6, raw_words.data(), raw_words.size());
  EXPECT(res2.underflow_count == 240U);
  EXPECT(res2.quality_flag == ChannelQualityFlag::kUnderflowExcess);
  EXPECT(std::isfinite(res2.fit_mean) && std::isfinite(res2.fit_sigma));
}

void TestHvOnAsymmetricLeftTail() {
  using namespace muon::calibration;

  constexpr double kTrueMean = 16400.0;
  constexpr double kTrueSigma = 615.0;
  constexpr std::size_t kSamples = 3000;
  constexpr int kTrials = 50;

  PedestalFitter fitter;
  std::mt19937 rng(2026U);
  std::normal_distribution<double> gaus(kTrueMean, kTrueSigma);
  std::exponential_distribution<double> ionization_tail(1.0 / 2500.0);
  std::uniform_real_distribution<double> u01(0.0, 1.0);

  double sum_sigma = 0.0;
  int good_count = 0;
  std::vector<std::int32_t> samples(kSamples);

  for (int t = 0; t < kTrials; ++t) {
    for (std::size_t i = 0; i < kSamples; ++i) {
      double v = gaus(rng);
      if (u01(rng) < 0.05) {
        // Negative-going HV-ON ionization signal pulling ADC below pedestal.
        v -= (1000.0 + ionization_tail(rng));
      }
      samples[i] = static_cast<std::int32_t>(std::llround(v));
    }
    const auto res = fitter.FitChannel(0, 2, static_cast<std::uint8_t>(t), samples);
    sum_sigma += res.fit_sigma;
    if (res.quality_flag == ChannelQualityFlag::kGood) {
      ++good_count;
    }
  }

  const double sigma_avg = sum_sigma / static_cast<double>(kTrials);
  const double sigma_rel_bias = std::abs(sigma_avg - kTrueSigma) / kTrueSigma;
  std::cout << "[INFO] HV-ON 5% left tail (50x3000): sigma_avg=" << sigma_avg
            << " bias=" << (sigma_rel_bias * 100.0) << "% good=" << good_count << "/" << kTrials
            << "\n";

  EXPECT_MSG(sigma_rel_bias < 0.02,
             "HV-ON sigma bias=" + std::to_string(sigma_rel_bias * 100.0) + "%");
  EXPECT_MSG(good_count == kTrials, "good_count=" + std::to_string(good_count));
}

void TestBimodalEmiDetection() {
  using namespace muon::calibration;

  constexpr double kCenter = 16400.0;
  constexpr double kBaseSigma = 615.0;
  constexpr double kSplitOffset = 1.5 * kBaseSigma;  // +/- 1.5 sigma
  constexpr std::size_t kSamples = 3000;
  constexpr int kTrials = 20;

  PedestalFitterConfig cfg{};
  cfg.chi2_ndf_max = 3.0;
  PedestalFitter fitter(cfg);

  std::mt19937 rng(777U);
  std::normal_distribution<double> lobe_lo(kCenter - kSplitOffset, kBaseSigma);
  std::normal_distribution<double> lobe_hi(kCenter + kSplitOffset, kBaseSigma);

  int detected = 0;
  double min_chi2 = 1e9;
  std::vector<std::int32_t> samples(kSamples);

  for (int t = 0; t < kTrials; ++t) {
    for (std::size_t i = 0; i < kSamples; ++i) {
      const double v = ((i & 1U) == 0U) ? lobe_lo(rng) : lobe_hi(rng);
      samples[i] = static_cast<std::int32_t>(std::llround(v));
    }
    const auto res = fitter.FitChannel(1, 0, static_cast<std::uint8_t>(t), samples);
    EXPECT(std::isfinite(res.fit_chi2_ndf));
    min_chi2 = std::min(min_chi2, res.fit_chi2_ndf);
    if (res.fit_chi2_ndf > 3.0 && res.quality_flag == ChannelQualityFlag::kNonGaussian) {
      ++detected;
    }
  }

  std::cout << "[INFO] Bimodal EMI (+/-1.5 sigma, 20x3000): detected=" << detected << "/"
            << kTrials << " min_chi2_ndf=" << min_chi2 << "\n";
  EXPECT_MSG(detected == kTrials,
             "detected=" + std::to_string(detected) + " min_chi2=" + std::to_string(min_chi2));
}

void TestStuckRailAndLowNFallback() {
  using namespace muon::calibration;

  PedestalFitter fitter;

  // Stuck rail (sigma = 0) -> kDeadStuck, zero NaN/Inf.
  std::vector<std::int32_t> stuck(500, 16384);
  const auto res_stuck = fitter.FitChannel(0, 0, 0, stuck);
  EXPECT(res_stuck.quality_flag == ChannelQualityFlag::kDeadStuck);
  EXPECT(res_stuck.fit_mean == 16384.0);
  EXPECT(res_stuck.fit_sigma == 0.0);
  EXPECT(res_stuck.fit_chi2_ndf == 0.0);
  EXPECT(std::isfinite(res_stuck.fit_mean) && std::isfinite(res_stuck.fit_sigma) &&
         std::isfinite(res_stuck.fit_chi2_ndf));

  // Too few samples (N = 5 < 10) -> kDeadStuck, zero NaN/Inf.
  std::vector<std::int32_t> tiny{16300, 16400, 16500, 16200, 16600};
  const auto res_tiny = fitter.FitChannel(0, 0, 1, tiny);
  EXPECT(res_tiny.quality_flag == ChannelQualityFlag::kDeadStuck);
  EXPECT(res_tiny.fit_sigma == 0.0);
  EXPECT(std::isfinite(res_tiny.fit_mean));

  // Low-N (N = 120 < 200) -> P2 clipped 3-sigma corrected + 16-bin chi2_ndf.
  std::mt19937 rng(99U);
  std::normal_distribution<double> dist(16400.0, 615.0);
  std::vector<std::int32_t> low_n(120);
  for (auto& v : low_n) {
    v = static_cast<std::int32_t>(std::llround(dist(rng)));
  }
  const auto res_low = fitter.FitChannel(0, 0, 2, low_n);
  EXPECT(res_low.estimator_used == PedestalEstimator::kClipped3SigmaCorrected);
  EXPECT(res_low.quality_flag == ChannelQualityFlag::kGood);
  EXPECT(res_low.fit_chi2_ndf > 0.0 && std::isfinite(res_low.fit_chi2_ndf));
  EXPECT(std::abs(res_low.fit_sigma - 615.0) / 615.0 < 0.15);
}

void TestComputeWireThresholdModes() {
  using namespace muon::calibration;
  using namespace muon::conditions;

  // Field-relative legacy two-sided: floor(16400 + 4*600) - 16384 = 18800 - 16384 = 2416.
  ThresholdFormulaConfig cfg{};
  cfg.firmware_convention = FirmwareConvention::kFieldRelative;
  cfg.field_relative_mode = FieldRelativeMode::kLegacyTwoSided;
  cfg.k_sigma = 4.0;
  cfg.min_delta_adc = 256;
  cfg.max_delta_adc = 12288;
  cfg.field_relative_mask_wire = 0x00004000U;
  const auto e_legacy = ComputeWireThreshold(16400.0, 600.0, cfg);
  EXPECT(!e_legacy.exceeds_max_delta);
  EXPECT(e_legacy.wire_threshold == 2416U);
  EXPECT(e_legacy.abs_threshold == 18800U);

  // Field-relative negative-going exact: 16384 - floor(16400 - 4*600) = 16384 - 14000 = 2384.
  cfg.field_relative_mode = FieldRelativeMode::kNegativeGoingExact;
  const auto e_neg = ComputeWireThreshold(16400.0, 600.0, cfg);
  EXPECT(!e_neg.exceeds_max_delta);
  EXPECT(e_neg.wire_threshold == 2384U);

  // Exceeding max_delta_adc -> masked to field_relative_mask_wire (0x004000).
  const auto e_over = ComputeWireThreshold(16400.0, 4000.0, cfg);
  EXPECT(e_over.exceeds_max_delta);
  EXPECT(e_over.wire_threshold == 0x00004000U);

  // Lab-absolute: floor(16400 - 3*600) = 14600.
  ThresholdFormulaConfig lab_cfg{};
  lab_cfg.firmware_convention = FirmwareConvention::kLabAbsolute;
  lab_cfg.k_sigma = 3.0;
  lab_cfg.min_delta_adc = 128;
  lab_cfg.max_delta_adc = 8192;
  lab_cfg.lab_absolute_mask_wire = 0U;
  const auto e_lab = ComputeWireThreshold(16400.0, 600.0, lab_cfg);
  EXPECT(!e_lab.exceeds_max_delta);
  EXPECT(e_lab.wire_threshold == 14600U);
  EXPECT(e_lab.abs_threshold == 14600U);
}

void TestRealBaselineFixtureAndThresholdPipeline() {
  using namespace muon::calibration;
  using namespace muon::conditions::v3;

  RegisterBuiltinConditionTypes();

  const std::string shentie_map_path =
      std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie/planar.channel_map.cond.ecsv";
  const std::string baseline_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f1_baseline_t0.dat";
  const std::string cosmic_dat = std::string(MUON_CORE_FIXTURES_DIR) + "/f2_cosmic_t0.dat";

  ConditionDocument map_doc;
  std::string err;
  EXPECT_MSG(ParseCondEcsvFile(shentie_map_path, map_doc, err), err);
  const auto map_codec = ConditionTypeRegistry::Instance().FindCodec("planar.channel_map");
  EXPECT(map_codec != nullptr);
  std::shared_ptr<const void> map_opaque;
  EXPECT_MSG(map_codec != nullptr && map_codec->Compile(map_doc, map_opaque, err), err);
  const auto* cmap = static_cast<const PlanarChannelMap*>(map_opaque.get());
  EXPECT(cmap != nullptr);
  EXPECT(cmap->entries.size() == 2304U);
  std::size_t mapped_cnt = 0;
  std::size_t unconn_cnt = 0;
  for (const auto& e : cmap->entries) {
    if (e.connected) {
      ++mapped_cnt;
    } else {
      ++unconn_cnt;
    }
  }
  EXPECT(mapped_cnt == 1536U);
  EXPECT(unconn_cnt == 768U);
  std::string map_sha;
  EXPECT_MSG(map_doc.ComputeParamsCanonicalSha256(map_sha, err), err);

  // Stage-2 Input Dataset Qualification Gate: non-0x0F cosmic run must be rejected cleanly!
  {
    BaselineExtractorConfig bad_cfg{};
    bad_cfg.require_baseline_trigger_mode = true;
    muon::preprocess::RawDatChunkSource cosmic_src(cosmic_dat);
    const BaselineExtractor bad_ext(bad_cfg);
    const auto bad_res = bad_ext.Extract(cosmic_src, cmap, true, map_sha);
    EXPECT(!bad_res.ok);
    EXPECT(bad_res.error.find("0x0F") != std::string::npos ||
           bad_res.error.find("baseline") != std::string::npos);
  }

  // Extract with 1 thread and with 4 threads; verify deterministic SHA-256 parity.
  BaselineExtractorConfig ext_cfg{};
  ext_cfg.snapshot_id = "ped-shentie-test";
  ext_cfg.device_id = "shentie-device-3";
  ext_cfg.campaign_id = "shentie-campaign-test";
  ext_cfg.hv_state = HvState::kOnNominal;
  ext_cfg.regime = OperatingRegime::kQuiet;
  ext_cfg.num_threads = 1;

  muon::preprocess::RawDatChunkSource src1(baseline_dat);
  const BaselineExtractor extractor1(ext_cfg);
  const auto res1 = extractor1.Extract(src1, cmap, true, map_sha);
  EXPECT_MSG(res1.ok, res1.error);
  EXPECT(res1.snapshot.channels.size() == 2304U);
  EXPECT(res1.snapshot.meta.channel_count == 2304U);
  EXPECT(res1.snapshot.meta.unconnected_count == 768U);
  EXPECT(res1.snapshot.meta.good_count > 1400U);
  EXPECT(res1.snapshot.meta.frames_per_adm_min > 0U);

  ext_cfg.num_threads = 4;
  muon::preprocess::RawDatChunkSource src4(baseline_dat);
  const BaselineExtractor extractor4(ext_cfg);
  const auto res4 = extractor4.Extract(src4, cmap, true, map_sha);
  EXPECT_MSG(res4.ok, res4.error);
  EXPECT(res4.snapshot.meta.payload_sha256 == res1.snapshot.meta.payload_sha256);

  std::cout << "[INFO] f1_baseline_t0.dat: frames=" << res1.preprocess_summary.decoded_frames
            << " ch=" << res1.snapshot.meta.channel_count
            << " good=" << res1.snapshot.meta.good_count
            << " unconn=" << res1.snapshot.meta.unconnected_count
            << " masked_cand=" << res1.snapshot.meta.masked_candidate_count
            << " open_bond=" << res1.snapshot.meta.possible_open_bond_count
            << " unconn_noise=" << res1.snapshot.meta.unexpected_unconnected_noise_count << "\n";

  // Convert to v3 ConditionDocument (`planar.pedestal.v1`) with ADR-029 [calibration] certificate.
  ConditionDocument ped_doc;
  EXPECT_MSG(ToPlanarPedestalConditionDocument(
                 res1.snapshot, {baseline_dat}, {{"planar.channel_map", map_sha}}, "shentie",
                 "negative", ped_doc, err),
             err);
  EXPECT(ped_doc.calibration().has_value());
  if (ped_doc.calibration().has_value()) {
    EXPECT(ped_doc.calibration()->method.solver == "BaselineExtractor");
    EXPECT(ped_doc.calibration()->quality_grade == "PASS");
  }
  EXPECT(ped_doc.ArrowRowCount() == 2304U);

  std::string ped_meta_json;
  std::string ped_zst_payload;
  EXPECT_MSG(SerializePedestalCalibration(
                 res1.snapshot, /*compress_zstd=*/true, ped_meta_json, ped_zst_payload, err),
             err);
  PedestalCalibrationSnapshot ped_reloaded;
  EXPECT_MSG(LoadPedestalCalibrationFromCanonicalPayload(
                 ped_meta_json, ped_zst_payload, ped_reloaded, err),
             err);
  EXPECT(ped_reloaded.channels.size() == 2304U);

  // Build thresholds under field_tbm_4sigma preset.
  const ThresholdPolicyConfig tbm_policy = MakeDefaultFieldTbm4SigmaPolicy();
  const ThresholdBuilder builder;
  ThresholdBuilderOptions th_opts{};
  th_opts.snapshot_id = "th-shentie-tbm-test";
  th_opts.device_id = "shentie-device-3";

  const auto th_res = builder.Build(res1.snapshot, tbm_policy, cmap, th_opts);
  EXPECT_MSG(th_res.ok, th_res.error);
  EXPECT(th_res.snapshot.channels.size() == 2304U);
  EXPECT(th_res.snapshot.meta.masked_unconnected_count == 768U);
  EXPECT(th_res.snapshot.meta.budget_passed);
  EXPECT(th_res.healthy_x_planes == 3U);
  EXPECT(th_res.healthy_y_planes == 3U);
  EXPECT(th_res.plane_budgets.size() == 6U);

  // Verify every single unconnected channel in PlanarChannelMap is masked to 0x004000.
  std::size_t verified_unconn_masked = 0;
  for (const auto& entry : th_res.snapshot.channels) {
    const auto* m = cmap->Lookup(entry.adm, entry.chip, entry.ch);
    if (m != nullptr && !m->connected) {
      EXPECT(entry.masked);
      EXPECT(entry.reason == "unconnected");
      EXPECT(entry.wire_threshold == tbm_policy.field_relative_mask_wire);
      ++verified_unconn_masked;
    }
  }
  EXPECT(verified_unconn_masked == 768U);

  // Convert to board-independent `planar.trigger_threshold.v1` ConditionDocument.
  std::string ped_sha;
  EXPECT_MSG(ped_doc.ComputeParamsCanonicalSha256(ped_sha, err), err);
  ConditionDocument th_doc;
  EXPECT_MSG(ToPlanarTriggerThresholdConditionDocument(
                 th_res.snapshot, {baseline_dat},
                 {{"planar.channel_map", map_sha}, {"planar.pedestal", ped_sha}}, "shentie",
                 th_doc, err),
             err);
  EXPECT(th_doc.calibration().has_value());
  EXPECT(th_doc.ArrowRowCount() == 2304U);
  std::string th_ecsv_text;
  EXPECT_MSG(FormatCondEcsv(th_doc, th_ecsv_text, err), err);
  EXPECT(th_ecsv_text.find("adm,chip,ch,pedestal_mean_adc,threshold_delta_adc,masked,mask_reason") !=
         std::string::npos);

  std::string th_meta_json;
  std::string th_zst_payload;
  EXPECT_MSG(SerializeTriggerThresholdConfig(
                 th_res.snapshot, /*compress_zstd=*/true, th_meta_json, th_zst_payload, err),
             err);
  TriggerThresholdConfigSnapshot th_reloaded;
  EXPECT_MSG(LoadTriggerThresholdConfigFromCanonicalPayload(
                 th_meta_json, th_zst_payload, th_reloaded, err),
             err);
  EXPECT(th_reloaded.channels.size() == 2304U);
  EXPECT(th_reloaded.meta.budget_passed);

  // Verify budget failure when > plane_max_masked_frac (15%) strips on 1 plane are masked!
  ThresholdBuilderOptions fail_opts = th_opts;
  fail_opts.snapshot_id = "th-shentie-budget-fail";
  std::size_t masked_l0x = 0;
  for (const auto& m : cmap->entries) {
    if (m.connected && m.chamber == 0 && m.view == "X") {
      fail_opts.hot_strip_mask_overlay.push_back(ChannelAddress{m.adm, m.chip, m.ch});
      if (++masked_l0x >= 50U) {
        break;
      }
    }
  }
  const auto th_fail = builder.Build(res1.snapshot, tbm_policy, cmap, fail_opts);
  EXPECT_MSG(th_fail.ok, th_fail.error);
  EXPECT(!th_fail.snapshot.meta.budget_passed);
  EXPECT(th_fail.healthy_x_planes == 2U);
  EXPECT(th_fail.healthy_y_planes == 3U);
  EXPECT(!th_fail.budget_failures.empty());
  EXPECT(th_fail.snapshot.meta.masked_hot_overlay_count == 50U);

  // Stage pedestal + trigger_threshold into `--out-candidate` overlay SQLite DB and resolve via
  // ConditionsProvider (v3 overlay timeline).
  const std::string tmp_dir =
      "/tmp/muon_calib_test_" + std::to_string(static_cast<long>(::getpid()));
  RemoveRecursive(tmp_dir);
  ::mkdir(tmp_dir.c_str(), 0755);

  {
    const std::string candidate_db = tmp_dir + "/candidate_overlay.cond.db";
    const std::string ped_ecsv = tmp_dir + "/planar.pedestal.cond.ecsv";
    const std::string th_ecsv = tmp_dir + "/planar.trigger_threshold.cond.ecsv";
    const std::int64_t valid_from = 1781409600000000000LL;

    std::string written_ped;
    std::string written_ped_sha;
    EXPECT_MSG(WriteCandidatePedestalDocument(
                   ped_doc, ped_ecsv, candidate_db, valid_from, written_ped, written_ped_sha, err),
               err);
    EXPECT(written_ped == ped_ecsv);
    EXPECT(written_ped_sha == ped_sha);

    std::string written_th;
    std::string written_th_sha;
    EXPECT_MSG(WriteCandidateThresholdDocument(
                   th_doc, th_ecsv, candidate_db, valid_from, written_th, written_th_sha, err),
               err);
    EXPECT(written_th == th_ecsv);
    EXPECT(written_th_sha.size() == 64U);

    ConditionsBindingConfig bind{};
    bind.package_dir = std::string(MUON_CORE_CONDITIONS_DIR) + "/shentie";
    bind.candidate_overlay_paths.push_back(candidate_db);
    bind.spec.defaults.condition_set = kConditionSetLatestReconciled;
    bind.spec.defaults.eval_mode = ConditionsEvalMode::kStepHold;
    bind.spec.defaults.missing_policy = MissingPolicy::kAllowSyntheticDefaults;

    std::unique_ptr<ConditionsProvider> prov;
    EXPECT_MSG(ConditionsProvider::Open(bind, prov, err), err);
    EXPECT(prov != nullptr);
    if (prov != nullptr) {
      std::shared_ptr<const ConditionsSlice> slice;
      EXPECT_MSG(prov->AcquireSlice(valid_from + 1000000000LL, slice, err), err);
      EXPECT(slice != nullptr);
      if (slice != nullptr) {
        const auto ped_slot = prov->ResolveSlot("planar.pedestal");
        const auto resolved_ped = slice->Get<PlanarPedestal>(ped_slot);
        EXPECT(resolved_ped != nullptr);
        if (resolved_ped != nullptr) {
          EXPECT(resolved_ped->entries.size() == 2304U);
        }
        const auto th_slot = prov->ResolveSlot("planar.trigger_threshold");
        const auto resolved_th = slice->Get<PlanarTriggerThreshold>(th_slot);
        EXPECT(resolved_th != nullptr);
        if (resolved_th != nullptr) {
          EXPECT(resolved_th->entries.size() == 2304U);
        }
        bool saw_overlay = false;
        for (const auto& re : slice->receipt.entries) {
          if (re.condition_type == "planar.pedestal" &&
              re.authority_status == AuthorityStatus::kCandidateOverlay) {
            saw_overlay = true;
          }
        }
        EXPECT(saw_overlay);
      }
    }
  }

  // Export 4-column wire threshold CSV and verify parse + Muon::WireFx3 frame encode!
  {
    std::string daq_csv;
    EXPECT_MSG(ExportDaqWireThresholdCsv(th_res.snapshot, daq_csv, err), err);
    std::istringstream iss(daq_csv);
    std::string header;
    EXPECT(static_cast<bool>(std::getline(iss, header)));
    EXPECT(header == "adm,chip,ch,wire_threshold");
    std::array<std::uint32_t, 128> ch_vals{};
    std::size_t row_count = 0;
    std::string line;
    while (std::getline(iss, line)) {
      if (line.empty()) continue;
      const auto last_comma = line.rfind(',');
      EXPECT(last_comma != std::string::npos);
      if (row_count < 128U && last_comma != std::string::npos) {
        ch_vals[row_count] = static_cast<std::uint32_t>(std::stoul(line.substr(last_comma + 1U)));
      }
      ++row_count;
    }
    EXPECT(row_count == 2304U);
    std::vector<std::byte> wire_cmd;
    EXPECT(muon::wire::fx3::EncodeThresholdDataRawCommand(0x01U, 0U, ch_vals, wire_cmd));
    EXPECT(wire_cmd.size() == muon::wire::fx3::kThresholdDataFrameBytes);
  }

  // Also test LabAbsolute convention round-trip into 4-col CSV + WireFx3 encoder.
  {
    const ThresholdPolicyConfig lab_policy = MakeDefaultLab3SigmaPolicy();
    const auto lab_res = builder.Build(res1.snapshot, lab_policy, cmap, th_opts);
    EXPECT_MSG(lab_res.ok, lab_res.error);
    EXPECT(lab_res.snapshot.meta.budget_passed);
    EXPECT(lab_res.snapshot.meta.masked_unconnected_count == 768U);
    EXPECT(lab_res.snapshot.meta.mask_wire_value == 0U);

    std::string daq_csv;
    EXPECT_MSG(ExportDaqWireThresholdCsv(lab_res.snapshot, daq_csv, err), err);
    EXPECT(!daq_csv.empty());
  }

  RemoveRecursive(tmp_dir);
}

}  // namespace

int main() {
  TestPureGaussianAccuracy();
  TestUnderflowImmunity();
  TestHvOnAsymmetricLeftTail();
  TestBimodalEmiDetection();
  TestStuckRailAndLowNFallback();
  TestComputeWireThresholdModes();
  TestRealBaselineFixtureAndThresholdPipeline();

  if (g_failures != 0) {
    std::cerr << "[FAIL] calibration_test finished with " << g_failures << " failure(s)\n";
    return 1;
  }
  std::cout << "[PASS] all calibration_test checks passed\n";
  return 0;
}
