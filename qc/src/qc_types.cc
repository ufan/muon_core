#include "muon/qc/qc_types.hh"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <toml.hpp>
#include <unistd.h>

namespace muon::qc {

namespace {

QcProfile MakePreset(std::string_view name) {
  QcProfile p{};
  p.profile_id = std::string(name);
  if (name == "field_target" || name == "universal_field" ||
      name == "telescope_6plane_default") {
    p.profile_id = (name == "field_target" || name == "universal_field")
                       ? std::string("field_target")
                       : std::string(name);
    p.description =
        "Universal field-deployment QC profile with target object in view (target-invariant gates; open-sky cos^2 TVD disabled)";
    p.min_events_qc = 200U;
    p.min_tracks_qc = 80U;
    p.min_tags_efficiency = 25U;
    p.enable_angular_tvd_check = false;
    p.max_angular_tvd_vs_cos2 = 1.0;
    p.reject_angular_tvd_vs_cos2 = 1.0;
  } else if (name == "tunnel_quiet" || name == "underground_science_6p") {
    p.profile_id = std::string(name);
    p.description = "Underground tunnel quiet-operations QC profile (overburden angular spectrum)";
    p.min_events_qc = 100U;
    p.min_tracks_qc = 40U;
    p.min_tags_efficiency = 15U;
    p.enable_angular_tvd_check = false;
    p.max_angular_tvd_vs_cos2 = 1.0;
    p.reject_angular_tvd_vs_cos2 = 1.0;
  } else if (name == "tunnel_excavating") {
    p.description = "Underground tunnel active-excavation QC profile (vibration/microphonics tolerant)";
    p.min_events_qc = 100U;
    p.min_tracks_qc = 40U;
    p.min_tags_efficiency = 15U;
    p.min_full_plane_fraction = 0.55;
    p.max_rmse_p90_mm = 3.2;
    p.max_abs_align_residual_mm = 0.30;
    p.enable_angular_tvd_check = false;
    p.max_angular_tvd_vs_cos2 = 1.0;
    p.reject_angular_tvd_vs_cos2 = 1.0;
  } else if (name == "canary_fast") {
    p.description = "Fast online/post-calibration canary QC profile (low-latency window)";
    p.min_events_qc = 50U;
    p.min_tracks_qc = 20U;
    p.min_tags_efficiency = 10U;
    p.enable_angular_tvd_check = false;
  } else if (name == "mixed_testbench") {
    p.description = "Mixed-variant detector testbench QC profile (area-normalized balance, custom pitch)";
    p.min_events_qc = 150U;
    p.min_tracks_qc = 60U;
    p.min_tags_efficiency = 20U;
    p.area_normalize_plane_balance = true;
    p.min_plane_balance_ratio = 0.45;
    p.reject_plane_balance_ratio = 0.20;
    p.enable_angular_tvd_check = false;
  } else if (name == "dut_calibration_bench") {
    p.description = "Reference-telescope + DUT single-layer calibration bench QC profile";
    p.min_events_qc = 150U;
    p.min_tracks_qc = 60U;
    p.min_tags_efficiency = 20U;
    p.area_normalize_plane_balance = true;
    p.min_plane_balance_ratio = 0.50;
    p.reject_plane_balance_ratio = 0.25;
    p.enable_angular_tvd_check = false;
    p.enable_dut_calibration_qc = true;
    p.dut_min_eff_2d = 0.80;
    p.dut_degraded_eff_2d = 0.50;
    p.dut_max_abs_res_mean_mm = 0.50;
  } else {
    p.profile_id = "open_sky_bench";
    p.description = "Default open-sky / lab bench QC profile";
  }
  return p;
}

void ApplyTomlTable(const toml::table& tbl, QcProfile& out) {
  if (const auto* s = tbl["profile_id"].as_string()) out.profile_id = s->get();
  if (const auto* s = tbl["description"].as_string()) out.description = s->get();

  auto read_u64 = [&](const toml::table& t, std::string_view k, std::uint64_t& dst) {
    if (const auto* v = t[k].as_integer()) {
      if (v->get() >= 0) dst = static_cast<std::uint64_t>(v->get());
    }
  };
  auto read_dbl = [&](const toml::table& t, std::string_view k, double& dst) {
    if (const auto* v = t[k].as_floating_point()) {
      dst = v->get();
    } else if (const auto* iv = t[k].as_integer()) {
      dst = static_cast<double>(iv->get());
    }
  };
  auto read_bool = [&](const toml::table& t, std::string_view k, bool& dst) {
    if (const auto* v = t[k].as_boolean()) dst = v->get();
  };

  auto apply_section = [&](const toml::table& t) {
    read_u64(t, "min_events_qc", out.min_events_qc);
    read_u64(t, "min_tracks_qc", out.min_tracks_qc);
    read_u64(t, "min_tags_efficiency", out.min_tags_efficiency);
    read_dbl(t, "min_plane_balance_ratio", out.min_plane_balance_ratio);
    read_dbl(t, "reject_plane_balance_ratio", out.reject_plane_balance_ratio);
    read_bool(t, "area_normalize_plane_balance", out.area_normalize_plane_balance);
    read_dbl(t, "max_top_strip_occupancy", out.max_top_strip_occupancy);
    read_dbl(t, "max_ped_fallback_fraction", out.max_ped_fallback_fraction);
    read_dbl(t, "min_full_plane_fraction", out.min_full_plane_fraction);
    read_dbl(t, "reject_full_plane_fraction", out.reject_full_plane_fraction);
    read_dbl(t, "max_rmse_p90_mm", out.max_rmse_p90_mm);
    read_dbl(t, "min_ontrack_charge_mpv_fc", out.min_ontrack_charge_mpv_fc);
    read_dbl(t, "max_ontrack_charge_mpv_fc", out.max_ontrack_charge_mpv_fc);
    read_bool(t, "enable_tag_and_probe", out.enable_tag_and_probe);
    read_dbl(t, "min_eff_2d_science", out.min_eff_2d_science);
    read_dbl(t, "min_eff_2d_degraded", out.min_eff_2d_degraded);
    read_dbl(t, "min_eff_2d_active_layer", out.min_eff_2d_active_layer);
    read_dbl(t, "min_eff_single_axis_science", out.min_eff_single_axis_science);
    read_bool(t, "enable_pull_and_alignment_qc", out.enable_pull_and_alignment_qc);
    read_dbl(t, "max_abs_pull_mean", out.max_abs_pull_mean);
    read_dbl(t, "min_pull_mad_sigma", out.min_pull_mad_sigma);
    read_dbl(t, "max_pull_mad_sigma", out.max_pull_mad_sigma);
    read_dbl(t, "max_abs_align_residual_mm", out.max_abs_align_residual_mm);
    read_bool(t, "enable_angular_tvd_check", out.enable_angular_tvd_check);
    read_dbl(t, "max_angular_tvd_vs_cos2", out.max_angular_tvd_vs_cos2);
    read_dbl(t, "reject_angular_tvd_vs_cos2", out.reject_angular_tvd_vs_cos2);
    read_bool(t, "enable_dut_calibration_qc", out.enable_dut_calibration_qc);
    read_dbl(t, "dut_match_radius_mm", out.dut_match_radius_mm);
    read_dbl(t, "dut_min_eff_2d", out.dut_min_eff_2d);
    read_dbl(t, "dut_degraded_eff_2d", out.dut_degraded_eff_2d);
    read_dbl(t, "dut_max_abs_res_mean_mm", out.dut_max_abs_res_mean_mm);
  };

  apply_section(tbl);
  for (const char* sec : {"profile", "thresholds", "stats", "efficiency", "alignment", "angular", "dut"}) {
    if (const auto* sub = tbl[sec].as_table()) {
      if (const auto* s = (*sub)["profile_id"].as_string()) out.profile_id = s->get();
      if (const auto* s = (*sub)["description"].as_string()) out.description = s->get();
      apply_section(*sub);
    }
  }

  const toml::array* comps = tbl["enabled_components"].as_array();
  if (comps == nullptr) {
    if (const auto* sub = tbl["components"].as_table()) {
      comps = (*sub)["enabled"].as_array();
    }
  }
  if (comps != nullptr) {
    out.enabled_components.clear();
    for (const auto& elem : *comps) {
      if (const auto* s = elem.as_string()) {
        out.enabled_components.push_back(s->get());
      }
    }
  }
}

nlohmann::json AxisToJson(const muon::pipeline::HistogramAxisDto& a) {
  return nlohmann::json{
      {"name", a.name},
      {"unit", a.unit},
      {"n_bins", a.n_bins},
      {"min_val", a.min_val},
      {"max_val", a.max_val},
      {"circular", a.circular},
      {"log_scale", a.log_scale},
  };
}

}  // namespace

bool LoadQcProfile(std::string_view name_or_path,
                   QcProfile& out,
                   std::string& error_out,
                   std::string_view configs_root) {
  if (name_or_path.empty()) {
    out = MakePreset("open_sky_bench");
    return true;
  }

  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path candidate(name_or_path);
  bool found_file = fs::exists(candidate, ec) && fs::is_regular_file(candidate, ec);
  auto try_root = [&](std::string_view root) {
    if (found_file || root.empty()) return;
    const fs::path p1 = fs::path(root) / (std::string(name_or_path) + ".toml");
    const fs::path p2 = fs::path(root) / std::string(name_or_path);
    if (fs::exists(p1, ec) && fs::is_regular_file(p1, ec)) {
      candidate = p1;
      found_file = true;
    } else if (fs::exists(p2, ec) && fs::is_regular_file(p2, ec)) {
      candidate = p2;
      found_file = true;
    }
  };
  try_root(configs_root);
  if (!found_file) {
    if (const char* env_qc = std::getenv("MUON_CORE_QC_DIR");
        env_qc != nullptr && env_qc[0] != '\0') {
      try_root(env_qc);
    }
  }
  if (!found_file) {
    char buf[4096]{};
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
      buf[n] = '\0';
      const fs::path prefix = fs::path(buf).parent_path().parent_path();
      const fs::path reloc_qc = prefix / "share" / "muon_core" / "qc";
      if (fs::is_directory(reloc_qc, ec)) {
        try_root(reloc_qc.string());
      }
    }
  }

  if (found_file) {
    out = MakePreset(candidate.stem().string());
    try {
      const toml::table tbl = toml::parse_file(candidate.string());
      ApplyTomlTable(tbl, out);
      return true;
    } catch (const std::exception& ex) {
      error_out = std::string("failed to parse QC profile '") + candidate.string() +
                  "': " + ex.what();
      return false;
    }
  }

  if (name_or_path == "field_target" || name_or_path == "universal_field" ||
      name_or_path == "open_sky_bench" || name_or_path == "lab_3sigma_default" ||
      name_or_path == "telescope_6plane_default" || name_or_path == "underground_science_6p" ||
      name_or_path == "tunnel_quiet" || name_or_path == "tunnel_excavating" ||
      name_or_path == "canary_fast" || name_or_path == "mixed_testbench" ||
      name_or_path == "dut_calibration_bench") {
    out = MakePreset(name_or_path);
    if (name_or_path == "lab_3sigma_default") {
      out.profile_id = "lab_3sigma_default";
    }
    return true;
  }

  error_out = "unknown QC profile or missing file: '" + std::string(name_or_path) + "'";
  return false;
}

std::string QcReportToJsonString(const QcReport& report, bool include_histograms) {
  nlohmann::json plane_j = nlohmann::json::object();
  for (const auto& [k, v] : report.plane_clusters) {
    plane_j[k] = v;
  }

  nlohmann::json eff_arr = nlohmann::json::array();
  for (const auto& e : report.plane_efficiencies) {
    eff_arr.push_back({
        {"layer", e.layer},
        {"axis", std::string(1U, e.axis)},
        {"plane_name", e.plane_name},
        {"tags_2d", e.tags_2d},
        {"raw_eff_2d", e.raw_eff_2d},
        {"acc_prob_2d", e.acc_prob_2d},
        {"net_eff_2d", e.net_eff_2d},
        {"stat_err_2d", e.stat_err_2d},
        {"tags_single_axis", e.tags_single_axis},
        {"raw_eff_single_axis", e.raw_eff_single_axis},
        {"acc_prob_single_axis", e.acc_prob_single_axis},
        {"net_eff_single_axis", e.net_eff_single_axis},
        {"stat_err_single_axis", e.stat_err_single_axis},
    });
  }

  nlohmann::json pull_arr = nlohmann::json::array();
  for (const auto& lp : report.layer_pulls) {
    pull_arr.push_back({
        {"layer", lp.layer},
        {"entries_x", lp.entries_x},
        {"entries_y", lp.entries_y},
        {"pull_mean_x", lp.pull_mean_x},
        {"pull_mean_y", lp.pull_mean_y},
        {"pull_mad_sigma_x", lp.pull_mad_sigma_x},
        {"pull_mad_sigma_y", lp.pull_mad_sigma_y},
        {"res_mean_x_mm", lp.res_mean_x_mm},
        {"res_mean_y_mm", lp.res_mean_y_mm},
        {"rot_shear_x_per_m", lp.rot_shear_x_per_m},
    });
  }

  nlohmann::json findings_arr = nlohmann::json::array();
  for (const auto& f : report.findings) {
    findings_arr.push_back({
        {"component_id", f.component_id},
        {"check_id", f.check_id},
        {"severity", QcSeverityName(f.severity)},
        {"observed_value", f.observed_value},
        {"threshold_expr", f.threshold_expr},
        {"message", f.message},
    });
  }

  // Preserves all 21 legacy `muon-pipe qc` top-level JSON keys verbatim plus modular QC fields.
  nlohmann::json j{
      {"ok", report.overall_pass},
      {"overall_pass", report.overall_pass},
      {"usability_status", UsabilityStatusName(report.usability_status)},
      {"profile_id", report.profile_id},
      {"geometry_epoch_id", report.geometry_epoch_id},
      {"run_dir", report.run_dir},
      {"manifest_run_id", report.run_id},
      {"segments_checked", report.segments_checked},
      {"events", report.events_evaluated},
      {"clusters", report.clusters_evaluated},
      {"tracks_total", report.tracks_total},
      {"tracks_6p", report.tracks_full_planes},
      {"tracks_5p", report.tracks_missing_plane},
      {"tracks_tier1_tight", report.tracks_tier1_tight},
      {"tracks_tier2_mva", report.tracks_tier2_mva},
      {"tracks_tier2_guarded", report.tracks_tier2_guarded},
      {"six_plane_fraction", report.full_plane_fraction},
      {"plane_clusters", std::move(plane_j)},
      {"plane_min_max_ratio", report.plane_min_max_ratio},
      {"top_strip_occupancy", report.top_strip_occupancy},
      {"rmse_p50_mm", report.rmse_p50_mm},
      {"rmse_p90_mm", report.rmse_p90_mm},
      {"rmse_p99_mm", report.rmse_p99_mm},
      {"theta_p50_deg", report.theta_p50_deg},
      {"angular_tvd_vs_cos2", report.angular_tvd_vs_cos2},
      {"chi2_median", report.chi2_median},
      {"chi2_pvalue_tvd", report.chi2_pvalue_tvd},
      {"on_track_adc_clip_fraction", report.on_track_adc_clip_fraction},
      {"on_track_charge_mpv_fc", report.on_track_charge_mpv_fc},
      {"adc_clip_charge_fc", report.adc_clip_charge_fc},
      {"observed_adc_gain_code_f", report.observed_adc_gain_code_f},
      {"reg0_gain_mismatch_digis", report.reg0_gain_mismatch_digis},
      {"checks",
       {{"plane_balance_ok", report.plane_balance_ok},
        {"six_plane_fraction_ok", report.six_plane_fraction_ok},
        {"hot_strip_ok", report.hot_strip_ok},
        {"angular_tvd_ok", report.angular_tvd_ok}}},
      {"tag_and_probe_efficiency", std::move(eff_arr)},
      {"pull_statistics", std::move(pull_arr)},
      {"findings", std::move(findings_arr)},
  };

  if (!report.dut_calibrations.empty()) {
    nlohmann::json dut_arr = nlohmann::json::array();
    for (const auto& dc : report.dut_calibrations) {
      dut_arr.push_back({
          {"layer", dc.layer},
          {"variant_id", dc.variant_id},
          {"fiducial_tracks", dc.fiducial_tracks},
          {"matched_2d", dc.matched_2d},
          {"sideband_2d", dc.sideband_2d},
          {"raw_eff_2d", dc.raw_eff_2d},
          {"acc_prob_2d", dc.acc_prob_2d},
          {"eff_2d", dc.eff_2d},
          {"eff_2d_err", dc.eff_2d_err},
          {"matched_x", dc.matched_x},
          {"sideband_x", dc.sideband_x},
          {"eff_x", dc.eff_x},
          {"eff_x_err", dc.eff_x_err},
          {"matched_y", dc.matched_y},
          {"sideband_y", dc.sideband_y},
          {"eff_y", dc.eff_y},
          {"eff_y_err", dc.eff_y_err},
          {"res_mean_x_mm", dc.res_mean_x_mm},
          {"res_mean_y_mm", dc.res_mean_y_mm},
          {"sigma_res_x_mm", dc.sigma_res_x_mm},
          {"sigma_res_y_mm", dc.sigma_res_y_mm},
          {"sigma_tele_x_mm", dc.sigma_tele_x_mm},
          {"sigma_tele_y_mm", dc.sigma_tele_y_mm},
          {"sigma_dut_x_mm", dc.sigma_dut_x_mm},
          {"sigma_dut_y_mm", dc.sigma_dut_y_mm},
          {"mean_cluster_width_x", dc.mean_cluster_width_x},
          {"mean_cluster_width_y", dc.mean_cluster_width_y},
          {"mpv_charge_x_fc", dc.mpv_charge_x_fc},
          {"mpv_charge_y_fc", dc.mpv_charge_y_fc},
          {"uniformity_2d_cv", dc.uniformity_2d_cv},
          {"uniformity_2d_min_cell_eff", dc.uniformity_2d_min_cell_eff},
          {"dead_strips_x", dc.dead_strips_x},
          {"dead_strips_y", dc.dead_strips_y},
          {"hot_strips_x", dc.hot_strips_x},
          {"hot_strips_y", dc.hot_strips_y},
      });
    }
    j["dut_calibrations"] = std::move(dut_arr);
  }

  if (!report.hot_strips.empty()) {
    nlohmann::json hs_arr = nlohmann::json::array();
    for (const auto& hs : report.hot_strips) {
      nlohmann::json item{
          {"layer", hs.layer},
          {"axis", std::string(1U, hs.axis)},
          {"strip", hs.strip},
          {"count", hs.count},
          {"occupancy", hs.occupancy},
      };
      if (hs.adm >= 0 && hs.chip >= 0 && hs.ch >= 0) {
        item["adm"] = hs.adm;
        item["chip"] = hs.chip;
        item["ch"] = hs.ch;
      }
      hs_arr.push_back(std::move(item));
    }
    j["hot_strips"] = std::move(hs_arr);
  }

  if (include_histograms) {
    nlohmann::json h1_arr = nlohmann::json::array();
    for (const auto& h : report.histograms_1d) {
      h1_arr.push_back({
          {"id", h.id},
          {"axis", AxisToJson(h.axis)},
          {"counts", h.counts},
          {"underflow", h.underflow},
          {"overflow", h.overflow},
          {"entries", h.entries},
      });
    }
    nlohmann::json h2_arr = nlohmann::json::array();
    for (const auto& h : report.histograms_2d) {
      h2_arr.push_back({
          {"id", h.id},
          {"x_axis", AxisToJson(h.x_axis)},
          {"y_axis", AxisToJson(h.y_axis)},
          {"counts", h.counts},
          {"entries", h.entries},
      });
    }
    j["histograms_1d"] = std::move(h1_arr);
    j["histograms_2d"] = std::move(h2_arr);
  }

  return j.dump(2) + "\n";
}

}  // namespace muon::qc
