#include <iostream>
#include <string>

#include <CLI/CLI.hpp>

#include "legacy_converter.hh"

int main(int argc, char** argv) {
  CLI::App app{"Convert legacy/config/<site> directories into canonical v3 condition packages"};

  muon::tools::legacy_convert::LegacyConvertOptions opts;
  app.add_option("--from", opts.legacy_dir, "Source legacy site config directory")
      ->required();
  app.add_option("--out", opts.out_dir, "Destination canonical condition package directory")
      ->required();
  app.add_option("--package-id", opts.package_id, "Override package_id");
  app.add_option("--detector-model", opts.detector_model, "Override detector_model");
  app.add_option("--author", opts.author, "Metadata author");
  app.add_option("--created-utc", opts.created_utc, "RFC 3339 Z timestamp");
  app.add_option("--pedigree", opts.pedigree, "Metadata pedigree (default CONVERTED_LEGACY)");

  std::string ped_csv;
  std::string thr_csv;
  app.add_option("--pedestal-csv", ped_csv, "Optional pedestal CSV (adm,chip,ch,mean,sigma,status)");
  app.add_option("--threshold-csv", thr_csv,
                 "Optional threshold CSV (adm,chip,ch,ped_mean,delta,masked,reason)");

  CLI11_PARSE(app, argc, argv);

  if (!ped_csv.empty()) {
    opts.pedestal_csv_path = ped_csv;
  }
  if (!thr_csv.empty()) {
    opts.threshold_csv_path = thr_csv;
  }

  muon::tools::legacy_convert::LegacyConvertReport report;
  if (!muon::tools::legacy_convert::ConvertLegacySiteDir(opts, report)) {
    std::cerr << "muon-legacy-convert failed: " << report.error << "\n";
    return 1;
  }

  std::cout << "Converted '" << opts.legacy_dir << "' -> '" << opts.out_dir
            << "' (package_id=" << report.package_id
            << ", model=" << report.detector_model
            << ", chambers=" << report.chamber_count
            << ", adms=" << report.adm_count
            << ", mapped=" << report.mapped_channels
            << ", unconnected=" << report.unconnected_channels << ")\n";
  return 0;
}
