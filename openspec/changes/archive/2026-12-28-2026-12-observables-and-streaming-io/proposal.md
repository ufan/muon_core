# Proposal

## Why

`core/` currently computes multi-epoch `ExposureEpochSummary` in `Muon::Conditions`, yet lacks an open-set pre-inversion observables module (`Muon::Observables`) in `MuonCore`, leaving directional exposure/flux/transmission math and detector observable summaries scattered across ad-hoc tests and UI code (`system_architecture.md` §5). In parallel, `McapFileSource::Open()` and `McapChunkSource::Open()` buffer every raw frame message of an `.mcap` capture in RAM before streaming batches, and `Muon::Io` lacks unified lab/publication summary exports and optional native CERN ROOT / Apache Parquet hooks (`ADR-016` §3). This change serves `../platform/iterations/2026-12-system-stabilization-iteration-1/proposal.md` (`Phase 3B`, `TD-ARCH-3B`, `SS-3`).

## What Changes

- Add **`Muon::Observables`** (`core/observables/`, exported in `MuonCoreTargets`): an open-set, qualitative pre-inversion physical & detector observables layer built on `Muon::Component` (`ComponentRegistry<IObservableCalculator>`) and `Muon::Edm` (`BatchSchema` / `BatchFrame`), decoupled from fixed input/output structs so future `Recon` EDM representations and newly discovered observables plug in without breaking existing consumers, while shipping built-in calculators for multi-epoch directional exposure/flux/relative transmission $R \pm \sigma_R$ and common track/detector distributions (zenith, residuals, cluster charge, planar DUT spatial efficiency). Tomographic inversion/imaging remains strictly outside `MuonCore`.
- Refactor **`McapFileSource`** and **`McapChunkSource`** in `Muon::Io` (`core/io/src/mcap_io.cc`) to $O(1)$ bounded-memory incremental batch streaming (pre-reading only lightweight `/daq/clock_corr` anchors and streaming `/daq/raw_frames` lazily across `NextBatch()` / `Read()`).
- Unify **`Muon::Io`** and `muon-pipe export` around `ADR-016` §3 Option A: always-on standard `.edm` (Zstd+CRC), `.mcap`, `.arrow` (vendored Apache `nanoarrow` IPC/Feather v2), `.csv`, `.json` (with 4-layer `muon.provenance.v1`), and publication `.svg`, plus runtime-queried optional native `-DMUON_WITH_ROOT=ON` (real CERN ROOT `TFile`/`TTree`/`TH1D`) and `-DMUON_WITH_ARROW=ON` (real Apache Parquet C++), with zero bespoke/DIY binary container encoders.

## Capabilities

### New Capabilities

- `observables`: Open-set pre-inversion physical and detector observables framework (`Muon::Observables`, `IObservableCalculator` registry on `Muon::Component`) and built-in directional exposure/flux/transmission & track/detector distribution calculators (`ADR-002`, `ADR-019`, `ADR-021`, `ADR-026`).

### Modified Capabilities

- `edm-and-io`: Streaming $O(1)$-memory `McapFileSource`/`McapChunkSource`, unified `Muon::Io` dataset export API + `CompiledExportFormats()` capability reporting, and genuine optional `-DMUON_WITH_ROOT` / `-DMUON_WITH_ARROW` backends (`ADR-002`, `ADR-016` §3, `ADR-026`).

## Impact

- Adds `core/observables/` (`libmuon_core_observables.so`), updates `core/io/` and `core/cli/` (`muon-pipe export`), and preserves 100% hardware-free, Backbone-free, Protobuf-free `MuonCore` purity on both `x86_64` and `OK3568-C` ARM64 Buildroot.

## Approval

Status: approved
By: owner (human, authority: owner; approved Phase 3B Option A & open-set `Muon::Observables` boundary: "1. 用方案A; 2. 同意... 同意")
Date: 2026-12-27
