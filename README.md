# Muon core

Shared instrument software for online acquisition and offline processing. This migration contains the existing DAQ prototype and canonical contract documentation. Conditions loaders, preprocess, reconstruction and runners are planned, not implemented.

## Build without west

Requires CMake >=3.20 and a C++17 compiler on Linux.

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

DAQ also builds independently with `cmake -S daq -B build/daq`, followed by build and `ctest --test-dir build/daq --output-on-failure --no-tests=error`.

Install from a root build with `cmake --install build/dev --prefix <prefix>`. An external CMake consumer uses `find_package(MuonCore 0.1.0 EXACT REQUIRED COMPONENTS Daq)` and links `Muon::DaqCore`. This is an experimental source-level C++ interface, with no stable ABI promise. Unimplemented components fail discovery. No algorithm or hardware behavior is changed by this migration.

## Ownership

| Path | Responsibility | Status |
|---|---|---|
| `daq/` | Hardware-facing control, raw capture, persistence and fan-out | Existing prototype |
| `contracts/` | Canonical shared scientific/service contracts | Existing documentation |
| future `conditions/` | Payload schemas, validation, resolution and immutable snapshots | Planned |
| future `preprocess/`, `recon/` | Reusable algorithms consuming EDM and conditions | Planned |
| future runners/services | Online and offline composition, instrument integration | Planned |

External `config` stores detector channel mapping, topology, geometry and alignment parameters. It is not executable conditions logic. Test data and legacy references remain external. See [conditions design](docs/conditions.md) and [specification](SPEC.md).

Online and offline consumers share library targets from this repository. They select the modules they need; neither may require a live DAQ device to process recorded data. Avoid copying shared code or creating duplicate offline algorithms. Package-level build switches will be added as each module is implemented.

For workspace tooling use the pinned `west.yml`: core-rooted development or a full platform workspace importing core. West is optional for the build. After publication, create a workspace using `west init -m git@github.com:ufan/muon_core.git --mr <published-core-revision> ws`, then `cd ws`, `west update`, and `west agents-sync`. Fetch legacy references only through `west legacy sync`. Never update a checkout with uncommitted or unpushed work.
