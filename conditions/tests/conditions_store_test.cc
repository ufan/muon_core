#include <dirent.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/conditions/schema_validator.hh"
#include "muon/conditions/tabular_csv.hh"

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

std::size_t CountTempFilesRecursive(const std::string& dir_path) {
  DIR* dir = ::opendir(dir_path.c_str());
  if (dir == nullptr) {
    return 0;
  }
  std::size_t count = 0;
  struct dirent* ent = nullptr;
  while ((ent = ::readdir(dir)) != nullptr) {
    if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) {
      continue;
    }
    const std::string full = dir_path + "/" + ent->d_name;
    struct stat st {};
    if (::lstat(full.c_str(), &st) != 0) {
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      count += CountTempFilesRecursive(full);
    } else if (S_ISREG(st.st_mode) && std::strstr(ent->d_name, ".tmp.") != nullptr) {
      ++count;
    }
  }
  ::closedir(dir);
  return count;
}

void TestCampaignConfigAndSchemaValidator(const muon::conditions::SchemaValidator& validator) {
  using namespace muon::conditions;
  std::string err;

  // 1. Default factory presets must validate cleanly against Draft 2020-12 schema.
  const CampaignConfig lab_default = MakeDefaultLab3SigmaConfig();
  const CampaignConfig tbm_default = MakeDefaultFieldTbm4SigmaConfig();
  EXPECT_MSG(validator.ValidateJsonString(
                 "science/conditions/campaign_config.schema.json", lab_default.canonical_json, err),
             err);
  EXPECT_MSG(validator.ValidateJsonString(
                 "science/conditions/campaign_config.schema.json", tbm_default.canonical_json, err),
             err);
  EXPECT(lab_default.hardware_threshold_policy == HardwareThresholdPolicy::kFrozen);
  EXPECT(tbm_default.hardware_threshold_policy == HardwareThresholdPolicy::kFrozen);
  EXPECT(lab_default.content_sha256.size() == 64U);
  EXPECT(tbm_default.content_sha256.size() == 64U);
  EXPECT(lab_default.content_sha256 != tbm_default.content_sha256);

  // 2. TOML loading with named preset expansion (`field_tbm_4sigma`) omitting k_sigma/min/max.
  const std::string valid_toml = R"toml(
schema_version = 1
campaign_name = "shentie_tbm_campaign_01"
deployment_profile = "field_tbm"
firmware_convention = "field_relative"

[trigger]
fired_strips = 2
trigger_layers = 3

[thresholds]
preset = "field_tbm_4sigma"

[[thresholds.manual_mask_channels]]
adm = 0
chip = 1
ch = 12

[baseline_schedule]
startup_baseline = true
interval_seconds = 14400
duration_seconds = 15
min_frames_per_adm = 1000
cooldown_seconds = 600
max_deadtime_fraction = 0.01

[health_budgets]
plane_warn_masked_frac = 0.05
plane_max_masked_frac = 0.15
chi2_ndf_max = 10.0
sigma_inflation_max_ratio = 2.0

[rate_bands]
abs_min_hz = 0.05
abs_max_hz = 100.0
canary_duration_seconds = 30
relative_warn_ratio = 3.0
runaway_hz = 300.0
runaway_hold_seconds = 30

[microphonics]
policy = "record_and_tag"
coherent_strip_threshold = 48
excavating_enter_seconds = 10
quiet_exit_seconds = 120

[control_lease]
manual_auto_revert_enabled = true
manual_auto_revert_seconds = 1800
lease_ttl_seconds = 60
)toml";

  CampaignConfig from_toml{};
  EXPECT_MSG(LoadCampaignConfigFromTomlString(valid_toml, validator, from_toml, err), err);
  EXPECT(from_toml.campaign_name == "shentie_tbm_campaign_01");
  EXPECT(from_toml.deployment_profile == DeploymentProfile::kFieldTbm);
  EXPECT(from_toml.firmware_convention == FirmwareConvention::kFieldRelative);
  EXPECT(from_toml.thresholds.preset == ThresholdPreset::kFieldTbm4Sigma);
  EXPECT(std::fabs(from_toml.thresholds.k_sigma - 4.0) < 1e-9);
  EXPECT(from_toml.thresholds.min_delta_adc == 256U);
  EXPECT(from_toml.thresholds.max_delta_adc == 12288U);
  EXPECT(from_toml.thresholds.manual_mask_channels.size() == 1U);
  EXPECT(from_toml.thresholds.manual_mask_channels[0].adm == 0U);
  EXPECT(from_toml.thresholds.manual_mask_channels[0].chip == 1U);
  EXPECT(from_toml.thresholds.manual_mask_channels[0].ch == 12U);

  // Round-trip canonical JSON yields identical content_sha256.
  CampaignConfig from_json{};
  EXPECT_MSG(LoadCampaignConfigFromJsonString(from_toml.canonical_json, validator, from_json, err),
             err);
  EXPECT(from_json.content_sha256 == from_toml.content_sha256);

  // 3. Reject additionalProperties: false violation in TOML.
  const std::string bad_extra_prop_toml = valid_toml + "\nunknown_extra_flag = true\n";
  CampaignConfig rejected{};
  EXPECT(!LoadCampaignConfigFromTomlString(bad_extra_prop_toml, validator, rejected, err));
  EXPECT(!err.empty());

  // 4. Reject range violation (`k_sigma = 99.0` > maximum 12.0).
  nlohmann::json bad_range = nlohmann::json::parse(lab_default.canonical_json);
  bad_range["thresholds"]["k_sigma"] = 99.0;
  EXPECT(!LoadCampaignConfigFromJsonString(bad_range.dump(), validator, rejected, err));
  EXPECT(!err.empty());

  // 5. Reject cross-field violation (`min_delta_adc > max_delta_adc`).
  nlohmann::json bad_cross = nlohmann::json::parse(lab_default.canonical_json);
  bad_cross["thresholds"]["min_delta_adc"] = 4096;
  bad_cross["thresholds"]["max_delta_adc"] = 512;
  EXPECT(!LoadCampaignConfigFromJsonString(bad_cross.dump(), validator, rejected, err));

  // 6. Test local-only relative `$ref` resolution (`../../system/time/timestamp.schema.json`).
  const nlohmann::json valid_ped_meta = {
      {"schema_version", 1},
      {"snapshot_id", "ped-2026-001"},
      {"device_id", "shentie-device-3"},
      {"source_baseline_run_id", "run-001"},
      {"created_at",
       {
           {"utc_ns", 1733356800000000000ULL},
           {"mono_ns", 1234567890ULL},
           {"boot_id", "boot-uuid-1"},
           {"uncertainty_ns", 1000000ULL},
           {"sync_state", "synced_ntp"},
       }},
      {"hv_state", "on_nominal"},
      {"regime", "QUIET"},
      {"estimator", "guo_lm_3x3"},
      {"channel_count", 2304},
      {"good_count", 1536},
      {"unconnected_count", 768},
      {"masked_candidate_count", 0},
      {"payload_format", "csv.zst.v1"},
      {"payload_sha256",
       "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"},
  };
  EXPECT_MSG(validator.ValidateJsonString(
                 "science/conditions/pedestal_calibration_meta.schema.json", valid_ped_meta.dump(),
                 err),
             err);

  nlohmann::json invalid_ped_meta = valid_ped_meta;
  invalid_ped_meta["created_at"]["sync_state"] = "bogus_clock_state";
  EXPECT(!validator.ValidateJsonString(
      "science/conditions/pedestal_calibration_meta.schema.json", invalid_ped_meta.dump(), err));
}

void TestTabularCsvAndZstdRoundTrip() {
  using namespace muon::conditions;
  std::string err;

  TabularCsvDocument doc;
  doc.headers = {"adm", "chip", "ch", "mean_adc", "sigma_adc", "chi2_ndf"};
  doc.rows.reserve(2304U);
  for (std::size_t i = 0; i < 2304U; ++i) {
    const std::size_t adm = i / (6U * 128U);
    const std::size_t rem = i % (6U * 128U);
    const std::size_t chip = rem / 128U;
    const std::size_t ch = rem % 128U;
    const double mean = 18400.25 + static_cast<double>(i % 37U) * 0.125;
    const double sigma = 12.5 + static_cast<double>(i % 11U) * 0.0625;
    const double chi2 = 1.05 + static_cast<double>(i % 5U) * 0.02;
    doc.rows.push_back({
        std::to_string(adm),
        std::to_string(chip),
        std::to_string(ch),
        FormatDoubleClassic(mean, 4),
        FormatDoubleClassic(sigma, 4),
        FormatDoubleClassic(chi2, 4),
    });
  }

  std::string csv_a;
  std::string csv_b;
  std::string fmt_a;
  std::string sha_a;
  std::string sha_b;
  EXPECT_MSG(EncodeCanonicalCsvPayload(doc, false, csv_a, fmt_a, sha_a, err), err);
  EXPECT_MSG(EncodeCanonicalCsvPayload(doc, false, csv_b, fmt_a, sha_b, err), err);
  EXPECT(fmt_a == kPayloadFormatCsvV1);
  EXPECT(sha_a == sha_b);
  EXPECT(csv_a == csv_b);
  EXPECT(csv_a.find('\r') == std::string::npos);  // Canonical LF-only

  // Prepend '#' comments and empty lines and verify rapidcsv parses cleanly.
  const std::string commented_csv = "# generated test fixture\n\n# second comment\n" + csv_a;
  TabularCsvDocument parsed_plain;
  EXPECT_MSG(ParseTabularCsv(commented_csv, doc.headers, parsed_plain, err), err);
  EXPECT(parsed_plain.rows.size() == 2304U);
  EXPECT(parsed_plain.rows == doc.rows);

  // Strict header mismatch must fail cleanly (no uncaught exception).
  TabularCsvDocument bad_header_doc;
  EXPECT(!ParseTabularCsv(csv_a, {"wrong", "headers"}, bad_header_doc, err));
  EXPECT(!err.empty());

  // Zstd round-trip on 2,304 rows.
  std::string zst_payload;
  std::string zst_fmt;
  std::string zst_sha;
  EXPECT_MSG(EncodeCanonicalCsvPayload(doc, true, zst_payload, zst_fmt, zst_sha, err), err);
  EXPECT(zst_fmt == kPayloadFormatCsvZstV1);
  EXPECT(zst_sha == ComputeSha256Hex(zst_payload));
  EXPECT(zst_payload.size() < csv_a.size());

  TabularCsvDocument parsed_zst;
  EXPECT_MSG(DecodeCanonicalCsvPayload(zst_payload, zst_fmt, doc.headers, parsed_zst, err), err);
  EXPECT(parsed_zst.rows.size() == 2304U);
  EXPECT(parsed_zst.rows == doc.rows);
}

void TestLegacyShentieChannelMap(const muon::conditions::SchemaValidator& validator,
                                 const std::string& scratch_dir) {
  using namespace muon::conditions;
  std::string err;

  ChannelMap map;
  EXPECT_MSG(LoadChannelMapFromLegacySiteDir(MUON_LEGACY_SHENTIE_DIR, map, err), err);

  EXPECT(map.adm_count() == 3U);
  EXPECT(map.chips_per_adm() == 6U);
  EXPECT(map.channels_per_chip() == 128U);
  EXPECT(map.layer_count() == 3U);
  EXPECT(map.total_count() == 2304U);
  EXPECT(map.mapped_count() == 1536U);
  EXPECT(map.unconnected_count() == 768U);

  // Verify 6 planes (3 layers x {X, Y}), 256 unique strips 0..255 each.
  const auto planes = map.Planes();
  EXPECT(planes.size() == 6U);
  for (std::int8_t layer = 0; layer < 3; ++layer) {
    for (char axis : {'X', 'Y'}) {
      const auto& chans = map.PlaneChannels(layer, axis);
      EXPECT(chans.size() == 256U);
      std::set<std::int16_t> strips;
      for (const auto& c : chans) {
        EXPECT(c.connected);
        EXPECT(c.layer == layer);
        EXPECT(c.axis == axis);
        strips.insert(c.strip);
      }
      EXPECT(strips.size() == 256U);
      EXPECT(*strips.begin() == 0);
      EXPECT(*strips.rbegin() == 255);
    }
  }

  // Spot-check exact O(1) lookups against legacy/config/shentie/{link_mapping.csv,channel_mapping/0.csv}.
  const auto* e0 = map.Lookup(0, 0, 0);
  EXPECT(e0 != nullptr && e0->connected && e0->layer == 0 && e0->axis == 'Y' && e0->strip == 231);

  const auto* e_unconn = map.Lookup(0, 1, 0);
  EXPECT(e_unconn != nullptr && !e_unconn->connected && e_unconn->layer == -1 &&
         e_unconn->axis == '-' && e_unconn->strip == -1);

  const auto* e_chip2 = map.Lookup(0, 2, 0);
  EXPECT(e_chip2 != nullptr && e_chip2->connected && e_chip2->layer == 0 && e_chip2->axis == 'Y' &&
         e_chip2->strip == 103);

  const auto* e_chip3 = map.Lookup(0, 3, 0);
  EXPECT(e_chip3 != nullptr && e_chip3->connected && e_chip3->layer == 0 && e_chip3->axis == 'X' &&
         e_chip3->strip == 231);

  const auto* e_chip4 = map.Lookup(1, 4, 127);
  EXPECT(e_chip4 != nullptr && !e_chip4->connected);

  const auto* e_last = map.Lookup(2, 5, 127);
  EXPECT(e_last != nullptr && e_last->connected && e_last->layer == 2 && e_last->axis == 'X' &&
         e_last->strip == 23);

  EXPECT(map.Lookup(3, 0, 0) == nullptr);

  // Canonical meta.json + CSV.zst save/load round-trip with Draft 2020-12 schema check.
  const std::string out_dir = scratch_dir + "/channel_map_export";
  EXPECT_MSG(map.SaveToDirectory(out_dir, true, err), err);

  ChannelMap reloaded;
  EXPECT_MSG(ChannelMap::LoadFromDirectory(out_dir, &validator, reloaded, err), err);
  EXPECT(reloaded.mapped_count() == 1536U);
  EXPECT(reloaded.unconnected_count() == 768U);
  EXPECT(reloaded.meta().payload_format == kPayloadFormatCsvZstV1);
  EXPECT(reloaded.Lookup(0, 0, 0)->strip == 231);
  EXPECT(reloaded.Lookup(2, 5, 127)->strip == 23);

  // Verify DetectorGeometry loading for both shentie (3 layers) and nankeda (4 layers).
  DetectorGeometry shentie_geom;
  EXPECT_MSG(DetectorGeometry::LoadFromLegacySiteDir(MUON_LEGACY_SHENTIE_DIR, shentie_geom, err),
             err);
  EXPECT(shentie_geom.layer_count() == 3U);
  EXPECT(std::abs(shentie_geom.Layer(2)->z_mm - (-147.0)) < 1e-6);
  EXPECT(!shentie_geom.Plane(2, 'X')->is_pos);
  EXPECT(std::abs(shentie_geom.StripToLocalMm(0, 'X', 0.0) - (-204.0)) < 1e-6);
  EXPECT(std::abs(shentie_geom.StripToLocalMm(2, 'X', 0.0) - 204.0) < 1e-6);

  DetectorGeometry nankeda_geom;
  EXPECT_MSG(DetectorGeometry::LoadFromLegacySiteDir(MUON_LEGACY_NANKEDA_DIR, nankeda_geom, err),
             err);
  EXPECT(nankeda_geom.layer_count() == 4U);
  EXPECT(std::abs(nankeda_geom.Layer(1)->z_mm - 89.0) < 1e-6);
  ChannelMap nankeda_map;
  EXPECT_MSG(nankeda_geom.LoadChannelMapFromLegacySiteDir(MUON_LEGACY_NANKEDA_DIR, nankeda_map, err),
             err);
  EXPECT(nankeda_map.adm_count() == 4U);
  EXPECT(nankeda_map.mapped_count() == 3072U);
}

void TestIovAndDqmLifecycle(const std::string& scratch_dir) {
  using namespace muon::conditions;
  std::string err;

  const std::string store_dir = scratch_dir + "/iov_dqm_store";
  SqliteConditionsStore store;
  EXPECT_MSG(store.Open(store_dir, err), err);
  EXPECT(store.IsOpen());

  // Foreign-key enforcement: publishing an IOV referencing a missing blob must fail.
  IovRecord bad_iov{};
  bad_iov.subsystem = "pedestal";
  bad_iov.tag = "prod";
  bad_iov.valid_from_ns = 1000;
  bad_iov.blob_sha256 = "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
  std::int64_t bad_id = 0;
  EXPECT(!store.PublishIov(bad_iov, bad_id, err));
  EXPECT(!err.empty());

  // Put blobs and verify GetBlob round-trip.
  std::string sha_v1;
  std::string sha_v2;
  std::string sha_v2_override;
  EXPECT_MSG(store.PutBlob("pedestal", "pedestal-payload-v1", R"({"v":1})", sha_v1, err,
                           "csv.zst.v1", 1000),
             err);
  EXPECT_MSG(store.PutBlob("pedestal", "pedestal-payload-v2", R"({"v":2})", sha_v2, err,
                           "csv.zst.v1", 2000),
             err);
  EXPECT_MSG(store.PutBlob("pedestal", "pedestal-payload-v2b", R"({"v":2.1})", sha_v2_override, err,
                           "csv.zst.v1", 2100),
             err);

  BlobRecord blob_read;
  EXPECT_MSG(store.GetBlob(sha_v1, blob_read, err), err);
  EXPECT(blob_read.bytes == "pedestal-payload-v1");
  EXPECT(blob_read.kind == "pedestal");
  EXPECT(blob_read.payload_format == "csv.zst.v1");
  EXPECT(CountTempFilesRecursive(store_dir + "/blobs") == 0U);
  {
    // Verify small inline blobs create zero files inside blobs/pedestal/.
    DIR* pdir = ::opendir((store_dir + "/blobs/pedestal").c_str());
    EXPECT(pdir == nullptr);
    if (pdir != nullptr) ::closedir(pdir);
  }

  // Publish IOV intervals: [1000, 2000) -> v1, [2000, +inf) -> v2, then supersede [2000, +inf) -> v2b.
  IovRecord iov1{};
  iov1.subsystem = "pedestal";
  iov1.tag = "prod";
  iov1.valid_from_ns = 1000;
  iov1.valid_to_ns = 2000;
  iov1.blob_sha256 = sha_v1;
  iov1.run_id = "run-1";
  iov1.campaign_id = "camp-1";
  std::int64_t id1 = 0;
  EXPECT_MSG(store.PublishIov(iov1, id1, err), err);
  EXPECT(id1 > 0);

  IovRecord iov2{};
  iov2.subsystem = "pedestal";
  iov2.tag = "prod";
  iov2.valid_from_ns = 2000;
  iov2.valid_to_ns = std::nullopt;
  iov2.blob_sha256 = sha_v2;
  iov2.run_id = "run-2";
  iov2.campaign_id = "camp-1";
  std::int64_t id2 = 0;
  EXPECT_MSG(store.PublishIov(iov2, id2, err), err);

  std::optional<IovRecord> resolved;
  EXPECT_MSG(store.ResolveIovAt("pedestal", "prod", 999, resolved, err), err);
  EXPECT(!resolved.has_value());

  EXPECT_MSG(store.ResolveIovAt("pedestal", "prod", 1000, resolved, err), err);
  EXPECT(resolved.has_value() && resolved->blob_sha256 == sha_v1);

  EXPECT_MSG(store.ResolveIovAt("pedestal", "prod", 1999, resolved, err), err);
  EXPECT(resolved.has_value() && resolved->blob_sha256 == sha_v1);

  EXPECT_MSG(store.ResolveIovAt("pedestal", "prod", 2000, resolved, err), err);
  EXPECT(resolved.has_value() && resolved->blob_sha256 == sha_v2);

  // Publish higher revision (rev=2 reconciled backfill) over [1000, 2000).
  // kOnlineCausal must still return rev=1 (sha_v1), while kReconciledHighestRevision returns rev=2!
  IovRecord iov1_rev2 = iov1;
  iov1_rev2.blob_sha256 = sha_v2_override;
  iov1_rev2.revision = 2;
  iov1_rev2.origin_tier = "official_log";
  std::int64_t id1_rev2 = 0;
  EXPECT_MSG(store.PublishIov(iov1_rev2, id1_rev2, err), err);

  std::optional<IovRecord> causal_res;
  std::optional<IovRecord> recon_res;
  EXPECT_MSG(store.ResolveIovAt(
                 "pedestal", "prod", 1500, causal_res, err, IovResolutionMode::kOnlineCausal),
             err);
  EXPECT(causal_res.has_value() && causal_res->blob_sha256 == sha_v1 && causal_res->revision == 1);
  EXPECT_MSG(store.ResolveIovAt("pedestal", "prod", 1500, recon_res, err,
                                IovResolutionMode::kReconciledHighestRevision),
             err);
  EXPECT(recon_res.has_value() && recon_res->blob_sha256 == sha_v2_override &&
         recon_res->revision == 2);

  // Verify ResolveBracketedIovsAt & OpenReadOnly (ADR-018).
  std::optional<IovRecord> br_before;
  std::optional<IovRecord> br_after;
  EXPECT_MSG(
      store.ResolveBracketedIovsAt("pedestal", "prod", 1500, br_before, br_after, err), err);
  EXPECT(br_before.has_value() && br_before->valid_from_ns == 1000);
  EXPECT(br_after.has_value() && br_after->valid_from_ns == 2000);

  SqliteConditionsStore ro_store;
  EXPECT_MSG(ro_store.OpenReadOnly(store_dir, err), err);
  EXPECT(ro_store.is_read_only());
  std::string ro_sha;
  EXPECT(!ro_store.PutBlob("pedestal", "denied", "{}", ro_sha, err));
  ro_store.Close();

  // Publish newer revision starting at 2000; ResolveIovAt must prefer latest id.
  IovRecord iov2b = iov2;
  iov2b.blob_sha256 = sha_v2_override;
  iov2b.run_id = "run-2b";
  std::int64_t id2b = 0;
  EXPECT_MSG(store.PublishIov(iov2b, id2b, err), err);
  EXPECT_MSG(store.ResolveIovAt("pedestal", "prod", 50000, resolved, err), err);
  EXPECT(resolved.has_value() && resolved->blob_sha256 == sha_v2_override &&
         resolved->id == id2b);

  // ADR-018 3-DB split: rolling DQM tables live in dedicated SqliteDqmStore (`dqm.db`).
  SqliteDqmStore dqm_store;
  EXPECT_MSG(dqm_store.Open(store_dir, err), err);

  std::int64_t reg_id = 0;
  EXPECT_MSG(dqm_store.RecordRegimeInterval(
                 RegimeIntervalRecord{0, "camp-1", "QUIET", 1000, 5000, "dqm"}, reg_id, err),
             err);
  EXPECT(reg_id > 0);
  EXPECT_MSG(dqm_store.RecordRegimeInterval(
                 RegimeIntervalRecord{0, "camp-1", "EXCAVATING", 5000, std::nullopt, "dqm"}, reg_id,
                 err),
             err);

  // Batch insert 100 DQM 10s metrics + 10 alerts into dqm.db, then prune older half.
  std::vector<DqmMetric10sRecord> batch;
  batch.reserve(100U);
  for (int i = 0; i < 100; ++i) {
    DqmMetric10sRecord m{};
    m.source_id = "shentie-dev-3";
    m.ts_utc_ns = static_cast<std::int64_t>(10000 + i * 10);
    m.trigger_rate_hz = 12.5 + static_cast<double>(i) * 0.1;
    m.burst_count = static_cast<std::int64_t>(i % 4);
    m.temp_mean_max = 32.1;
    m.vt_mean_min = 3.29;
    m.regime = (i % 10 == 0) ? "EXCAVATING" : "QUIET";
    m.summary_json = R"({"ok":true})";
    batch.push_back(std::move(m));
  }
  EXPECT_MSG(dqm_store.InsertDqmMetricsBatch(batch, err), err);

  for (int i = 0; i < 10; ++i) {
    std::int64_t alert_id = 0;
    DqmAlertRecord a{};
    a.ts_utc_ns = static_cast<std::int64_t>(10000 + i * 100);
    a.severity = (i % 2 == 0) ? "WARN" : "CRITICAL";
    a.alarm_type = "HOT_STRIP";
    a.detail_json = R"({"strip":42})";
    EXPECT_MSG(dqm_store.InsertDqmAlert(a, alert_id, err), err);
    EXPECT(alert_id > 0);
  }

  std::vector<DqmMetric10sRecord> queried_metrics;
  EXPECT_MSG(dqm_store.QueryDqmMetrics("shentie-dev-3", 0, 999999, queried_metrics, err), err);
  EXPECT(queried_metrics.size() == 100U);

  std::size_t del_metrics = 0;
  std::size_t del_alerts = 0;
  EXPECT_MSG(dqm_store.PruneDqmOlderThan(10500, del_metrics, del_alerts, err), err);
  EXPECT(del_metrics == 50U);
  EXPECT(del_alerts == 5U);

  EXPECT_MSG(dqm_store.QueryDqmMetrics("shentie-dev-3", 0, 999999, queried_metrics, err), err);
  EXPECT(queried_metrics.size() == 50U);

  std::vector<DqmAlertRecord> queried_alerts;
  EXPECT_MSG(dqm_store.QueryDqmAlerts(0, 999999, queried_alerts, err), err);
  EXPECT(queried_alerts.size() == 5U);

  std::string dqm_integrity;
  EXPECT_MSG(dqm_store.VerifyIntegrity(dqm_integrity), dqm_integrity);
  dqm_store.Close();

  std::string integrity;
  EXPECT_MSG(store.VerifyIntegrity(integrity), integrity);
  EXPECT(integrity.rfind("ok", 0) == 0);
}

void TestForkSigkillCrashRecovery(const std::string& scratch_dir) {
  using namespace muon::conditions;
  std::string err;

  const std::string store_dir = scratch_dir + "/sigkill_store";

  // Seed initial store & blob before crash cycles.
  {
    SqliteConditionsStore init_store;
    EXPECT_MSG(init_store.Open(store_dir, err), err);
    std::string seed_sha;
    EXPECT_MSG(init_store.PutBlob("pedestal", "seed-blob-data", R"({"seed":true})", seed_sha, err,
                                  "csv.v1", 100),
               err);
    IovRecord seed_iov{};
    seed_iov.subsystem = "pedestal";
    seed_iov.tag = "crash_test";
    seed_iov.valid_from_ns = 100;
    seed_iov.blob_sha256 = seed_sha;
    seed_iov.run_id = "seed";
    seed_iov.campaign_id = "crash-camp";
    std::int64_t iov_id = 0;
    EXPECT_MSG(init_store.PublishIov(seed_iov, iov_id, err), err);
    init_store.Close();
  }

  // Run 4 real fork() + SIGKILL crash cycles with concurrent reader & writer.
  constexpr int kCycles = 4;
  for (int cycle = 0; cycle < kCycles; ++cycle) {
    // Signal pipe so parent knows writer has started committing before SIGKILL.
    int ready_pipe[2] = {-1, -1};
    EXPECT(::pipe(ready_pipe) == 0);

    const pid_t writer_pid = ::fork();
    EXPECT(writer_pid >= 0);
    if (writer_pid == 0) {
      ::close(ready_pipe[0]);
      SqliteConditionsStore writer_store;
      std::string child_err;
      if (!writer_store.Open(store_dir, child_err)) {
        ::_exit(2);
      }
      bool signaled = false;
      std::int64_t iter = 0;
      while (true) {
        std::string payload(4096U, static_cast<char>('A' + ((cycle + iter) % 26)));
        payload += "-cycle-" + std::to_string(cycle) + "-iter-" + std::to_string(iter);
        std::string sha;
        const std::int64_t ts = static_cast<std::int64_t>((cycle + 1) * 1000000LL + iter);
        if (writer_store.PutBlob("pedestal", payload, R"({"stress":true})", sha, child_err,
                                 "csv.v1", ts)) {
          IovRecord iov{};
          iov.subsystem = "pedestal";
          iov.tag = "crash_test";
          iov.valid_from_ns = ts;
          iov.blob_sha256 = sha;
          iov.run_id = "run-" + std::to_string(cycle);
          iov.campaign_id = "crash-camp";
          std::int64_t iov_id = 0;
          (void)writer_store.PublishIov(iov, iov_id, child_err);

          if (!signaled && iter >= 3) {
            const char byte = 1;
            const ssize_t ignored = ::write(ready_pipe[1], &byte, 1);
            (void)ignored;
            signaled = true;
          }
        }
        ++iter;
      }
    }

    ::close(ready_pipe[1]);

    // Fork a concurrent reader process while the writer is hammering WAL + blobs.
    const pid_t reader_pid = ::fork();
    EXPECT(reader_pid >= 0);
    if (reader_pid == 0) {
      ::close(ready_pipe[0]);
      SqliteConditionsStore reader_store;
      std::string child_err;
      if (!reader_store.Open(store_dir, child_err)) {
        ::_exit(3);
      }
      while (true) {
        std::optional<IovRecord> iov;
        if (reader_store.ResolveIovAt("pedestal", "crash_test", 999999999999LL, iov, child_err) &&
            iov.has_value()) {
          BlobRecord blob;
          if (!reader_store.GetBlob(iov->blob_sha256, blob, child_err)) {
            // Committed blob must NEVER be torn or missing under blob-first atomic commit!
            ::_exit(4);
          }
        }
      }
    }

    // Wait for writer to complete initial commits, then let concurrent load run briefly.
    char ready_byte = 0;
    const ssize_t r = ::read(ready_pipe[0], &ready_byte, 1);
    ::close(ready_pipe[0]);
    EXPECT(r == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    // Hard crash both writer and reader with SIGKILL!
    ::kill(writer_pid, SIGKILL);
    ::kill(reader_pid, SIGKILL);

    int writer_status = 0;
    int reader_status = 0;
    EXPECT(::waitpid(writer_pid, &writer_status, 0) == writer_pid);
    EXPECT(::waitpid(reader_pid, &reader_status, 0) == reader_pid);
    // Reader must not have exited with code 4 (torn/missing blob detection).
    if (WIFEXITED(reader_status)) {
      EXPECT_MSG(WEXITSTATUS(reader_status) != 4, "concurrent reader observed torn/missing blob!");
    }

    // Re-open in parent, sweep any orphans (also plant a dead-PID orphan on cycle 0
    // after the crash to verify deterministic orphan sweep), and verify full integrity!
    if (cycle == 0) {
      ::mkdir((store_dir + "/blobs/pedestal").c_str(), 0755);
      const std::string orphan_path =
          store_dir + "/blobs/pedestal/deadbeef.tmp." +
          std::to_string(static_cast<long>(writer_pid)) + ".999";
      std::ofstream ofs(orphan_path, std::ios::binary);
      ofs << "partial-uncommitted-bytes";
    }
    SqliteConditionsStore recovery_store;
    EXPECT_MSG(recovery_store.Open(store_dir, err), err);
    if (cycle == 0) {
      EXPECT(recovery_store.last_swept_orphan_count() >= 1U);
    }
    EXPECT(CountTempFilesRecursive(store_dir + "/blobs") == 0U);

    std::string integrity_detail;
    EXPECT_MSG(recovery_store.VerifyIntegrity(integrity_detail), integrity_detail);
    EXPECT(integrity_detail.rfind("ok", 0) == 0);

    std::optional<IovRecord> latest;
    EXPECT_MSG(recovery_store.ResolveIovAt("pedestal", "crash_test", 999999999999LL, latest, err),
               err);
    EXPECT(latest.has_value());
    if (latest.has_value()) {
      BlobRecord blob;
      EXPECT_MSG(recovery_store.GetBlob(latest->blob_sha256, blob, err), err);
    }
    recovery_store.Close();
  }
}

void TestDeadLinkZeroLegacySiteDir(const std::string& scratch_dir) {
  const std::string site_dir = scratch_dir + "/dead_link0_site";
  const std::string cm_dir = site_dir + "/channel_mapping";
  ::mkdir(site_dir.c_str(), 0755);
  ::mkdir(cm_dir.c_str(), 0755);

  {
    std::ofstream zfs(site_dir + "/z_position.csv");
    zfs << "150,0,-147\n";
  }
  {
    std::ofstream lfs(site_dir + "/link_mapping.csv");
    lfs << "link,idx,layer,is_x,is_pos,lsb,width,offset\n"
        << "0,0,-1,-1,-1,-1,-1,-1\n"
        << "0,1,-1,-1,-1,-1,-1,-1\n"
        << "1,0,0,0,1,15,1.6,-204\n"
        << "1,1,0,1,1,15,1.6,-204\n"
        << "2,0,1,0,1,15,1.6,-204\n"
        << "2,1,1,1,1,15,1.6,-204\n"
        << "3,0,2,0,1,15,1.6,-204\n"
        << "3,1,2,1,0,15,1.6,-204\n";
  }
  for (int link = 1; link <= 3; ++link) {
    std::ofstream cfs(cm_dir + "/" + std::to_string(link) + ".csv");
    for (int ch = 0; ch < 256; ++ch) {
      cfs << ch << "," << ch << "\n";
    }
  }

  muon::conditions::DetectorGeometry geom;
  std::string err;
  EXPECT_MSG(muon::conditions::DetectorGeometry::LoadFromLegacySiteDir(site_dir, geom, err), err);
  EXPECT(geom.layer_count() == 3U);

  muon::conditions::ChannelMap cmap;
  EXPECT_MSG(geom.LoadChannelMapFromLegacySiteDir(site_dir, cmap, err), err);
  EXPECT(cmap.meta().adm_count == 4U);
  EXPECT(cmap.meta().chips_per_adm == 6U);
  EXPECT(cmap.Lookup(0, 0, 0) != nullptr && !cmap.Lookup(0, 0, 0)->connected);
  EXPECT(cmap.Lookup(1, 0, 0) != nullptr && cmap.Lookup(1, 0, 0)->connected &&
         cmap.Lookup(1, 0, 0)->layer == 0 && cmap.Lookup(1, 0, 0)->axis == 'Y');
  EXPECT(cmap.Lookup(3, 3, 10) != nullptr && cmap.Lookup(3, 3, 10)->connected &&
         cmap.Lookup(3, 3, 10)->layer == 2 && cmap.Lookup(3, 3, 10)->axis == 'X');
}

void TestLegacyAlignmentBaseIgnored(const std::string& scratch_dir) {
  const std::string site_dir = scratch_dir + "/legacy_alignbase_ignored";
  ::mkdir(site_dir.c_str(), 0755);
  {
    std::ofstream zfs(site_dir + "/z_position.csv");
    zfs << "150,0,-150\n";
  }
  {
    std::ofstream lfs(site_dir + "/link_mapping.csv");
    lfs << "link,idx,layer,is_x,is_pos,lsb,width,offset\n"
        << "0,0,0,0,1,15,1.6,-204\n"
        << "0,1,0,1,1,15,1.6,-204\n"
        << "1,0,1,0,1,15,1.6,-204\n"
        << "1,1,1,1,1,15,1.6,-204\n"
        << "2,0,2,0,1,15,1.6,-204\n"
        << "2,1,2,1,0,15,1.6,-204\n";
  }
  {
    std::ofstream afs(site_dir + "/alignmentbase.csv");
    afs << "1.5 -2.5 0.5 0 0 0 0 0\n"
        << "-3.2 4.1 0.0 0 0 0 0 0\n"
        << "2.0 -1.0 0.2 0 0 0 0 0\n";
  }
  {
    std::ofstream rfs(site_dir + "/rotatebase.csv");
    rfs << "0 1 0\n-1 0 0\n0 0 1\n"
        << "0 1 0\n-1 0 0\n0 0 1\n"
        << "0 1 0\n-1 0 0\n0 0 1\n";
  }
  muon::conditions::DetectorGeometry geom;
  std::string err;
  EXPECT_MSG(muon::conditions::DetectorGeometry::LoadFromLegacySiteDir(site_dir, geom, err), err);
  EXPECT(geom.layer_count() == 3U);
  for (std::size_t l = 0U; l < geom.layer_count(); ++l) {
    const auto* lg = geom.Layer(static_cast<std::int8_t>(l));
    EXPECT(lg != nullptr);
    for (double v : lg->alignment_params) {
      EXPECT(std::abs(v) < 1e-12);
    }
    EXPECT(std::abs(lg->rotation_3x3[0] - 1.0) < 1e-12 &&
           std::abs(lg->rotation_3x3[4] - 1.0) < 1e-12 &&
           std::abs(lg->rotation_3x3[8] - 1.0) < 1e-12 &&
           std::abs(lg->rotation_3x3[1]) < 1e-12);
  }
}

}  // namespace

int main() {
  const std::string scratch_dir =
      "/tmp/muon_conditions_store_test_" + std::to_string(static_cast<long>(::getpid()));
  RemoveRecursive(scratch_dir);
  ::mkdir(scratch_dir.c_str(), 0755);

  muon::conditions::SchemaValidator validator(MUON_CONTRACTS_DIR);

  TestCampaignConfigAndSchemaValidator(validator);
  TestTabularCsvAndZstdRoundTrip();
  TestLegacyShentieChannelMap(validator, scratch_dir);
  TestIovAndDqmLifecycle(scratch_dir);
  TestForkSigkillCrashRecovery(scratch_dir);
  TestDeadLinkZeroLegacySiteDir(scratch_dir);
  TestLegacyAlignmentBaseIgnored(scratch_dir);

  RemoveRecursive(scratch_dir);

  if (g_failures > 0) {
    std::cerr << "conditions_store_test FAILED with " << g_failures << " failure(s).\n";
    return 1;
  }
  std::cout << "conditions_store_test PASSED (all 5 suites).\n";
  return 0;
}
