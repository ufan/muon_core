# Tasks

## Implementation

- [x] 1.1 Create `core/observables/` (`Muon::Observables`) with open-set `IObservableCalculator` / `ObservableRegistry` (`Muon::Component`) consuming `BatchSchema`/`BatchFrame` + optional `ExposureEpochSummary[]` context and producing extensible `ObservableArtifact` maps, plus built-in calculators (`observables.directional_flux`, `observables.track_distributions`, `observables.dut_efficiency_2d`).
- [x] 1.2 Refactor `McapFileSource` and `McapChunkSource` in `core/io/src/mcap_io.cc` to lazy incremental streaming with bounded memory (`O(1)` per batch) while preserving `/daq/clock_corr` UTC anchoring and standalone `.cond.db.zst` attachment inspection.
- [x] 1.3 Extend `Muon::Io` and `muon-pipe export` with unified dataset/observable export (`.edm`, `.mcap`, `.arrow`, `.csv`, `.json`, `.svg`), `CompiledExportFormats()` capability discovery, and genuine optional `-DMUON_WITH_ROOT=ON` (CERN ROOT) and `-DMUON_WITH_ARROW=ON` (Apache Parquet C++) writers (`ADR-016` §3).

## Verification

- [x] 2.1 Run `muon verify core` covering open-set custom observable registration on non-Track EDM columns, multi-epoch directional flux/transmission parity (`R = 1.000 +/- 1e-3`), multi-batch streaming `McapFileSource` bounded-buffer verification, `muon-pipe export` format parity, and optional CERN ROOT (`root -l -b -q`) readback when compiled with `-DMUON_WITH_ROOT=ON`.
- [x] 2.2 Run `muon verify --remote --preset asan|tsan core` on `jw-x86-verify` and `muon target build core` on `jw-ok3568-dev` (hardware bench not required for hardware-free `core/`).
