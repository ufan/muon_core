#pragma once

#include <CLI/CLI.hpp>

namespace muon::cli {

// Registers all 8 orthogonal `muon-pipe conditions` verbs:
//   init, inspect, diff, checkout, plan, apply-overlay, promote, pack
void RegisterConditionsSubcommands(CLI::App& parent_app);

// Registers `muon-pipe mcap pack-standalone`
void RegisterMcapSubcommands(CLI::App& parent_app);

}  // namespace muon::cli
