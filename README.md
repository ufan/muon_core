# Muon core

The scientific domain of the muon platform: one source tree for online acquisition and offline processing (platform ADR-012). It currently contains the DAQ prototype and the contract placeholders. Conditions loaders, preprocess, reconstruction and runners are planned, not implemented.

## Build

Requires CMake >=3.20 and a C++17 compiler on Linux.

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

DAQ also builds independently with `cmake -S daq -B build/daq`, followed by build and `ctest --test-dir build/daq --output-on-failure --no-tests=error`.

Install from a root build with `cmake --install build/dev --prefix <prefix>`. An external CMake consumer uses `find_package(MuonCore 0.1.0 EXACT REQUIRED COMPONENTS Daq)` and links `Muon::DaqCore`. This is an experimental source-level C++ interface, with no stable ABI promise. Unimplemented components fail discovery. 

## Ownership

| Path | Responsibility | Status |
|---|---|---|
| `daq/` | Hardware-facing control, raw capture, persistence and fan-out | Existing prototype |
| `contracts/science/` | Scientific contracts (raw capture, EDM, pipeline, DAQ API/FSM) | Placeholders |
| `contracts/system/` | System contracts staged until a second domain needs them | Placeholders |
| future `conditions/` | Payload schemas, validation, resolution and immutable snapshots | Planned |
| future `preprocess/`, `recon/` | Reusable algorithms consuming EDM and conditions | Planned |
| future runners | Online and offline composition | Planned |

Detector channel mapping, topology, geometry and alignment parameters live outside core: today in the read-only `legacy/config`, later in a conditions payload repository. It is not executable conditions logic. Test data and legacy references remain external. See [conditions design](docs/conditions.md) and [specification](SPEC.md).

Online and offline consumers share library targets from this repository. They select the modules they need; neither may require a live DAQ device to process recorded data. Avoid copying shared code or creating duplicate offline algorithms. Package-level build switches will be added as each module is implemented.

## Workspace

Core builds and tests from a plain clone. In the platform workspace (`muon ws init`, see
`platform/docs/workflow/DEVELOPER_GUIDE.md`), `muon verify core` runs the same checks, and
legacy references and golden data appear as read-only siblings. Rules for agents: [AGENTS.md](AGENTS.md).
