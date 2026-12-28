# Core Scientific Architecture & Decisions (`core/`)

Status: current design baseline (updated 2026-12-11 per ADR-019/020/021).  
System constraints: [platform ADR-001](../../platform/docs/adr/ADR-001_reconstruction_runtime.md), [ADR-002](../../platform/docs/adr/ADR-002_muon_edm_serialization.md), [ADR-008](../../platform/docs/adr/ADR-008_data_sources_and_verification.md), [ADR-016](../../platform/docs/adr/ADR-016_edge_buildroot_and_multi_backend_analytics.md), [ADR-019](../../platform/docs/adr/ADR-019_unified_v3_backbone_gateway_core_and_ok3568_bsp.md), [ADR-020](../../platform/docs/adr/ADR-020_v3_modular_contracts_edm_layering_and_webui.md), [ADR-021](../../platform/docs/adr/ADR-021_unified_boost_histogram_alignment_lifecycle_and_modular_qc.md).  
Target hardware baseline: Forlinx OK3568-C (`RK3568` 4× Cortex-A55, 4 GB RAM, 32 GB onboard eMMC + optional external SSD), Linux `6.1.118`, Buildroot `2024.02` (`C++17`, GCC `12.4.0`, `glibc 2.41`, `systemd 254.9`) and x86_64/ARM64 Linux servers/desktops.

---

## `core:ADR-001`: `MuonEDM`, Central `BatchFrame` Store and Uniform Multi-Format I/O

### Decision

1. **Pure C++17 `FlatTable<T>` + `T::reflect()` (no custom YAML code generator):**
   - EDM types are plain C++17 structs with zero external build dependencies, exposing `static constexpr auto reflect()` (`std::tuple` of `Field` and `RelField` descriptors).
   - `FlatTable<T>` stores contiguous `std::vector<T> rows` partitioned across $N$ events via CSR `uint32_t event_offsets[N + 1]`, plus strongly-typed pointer-free `OneToOne<Target>` (`uint32_t` index), non-intrusive `OneToMany<Target>` (`{offset, count}` into the owning table's index pool), `VarLenPool<Elem>` (for variable-length arrays), and optional runtime `Decoration<T>` columns.
2. **Immutability and zero-allocation `BatchFrameDepot`:**
   - Only the producing algorithm receives `MutableTable<T>`; once sealed into `BatchFrame`, all downstream stages receive `ConstTable<T>`.
   - `BatchFrameDepot` pre-allocates and recycles `BatchFrame` tokens (`size = 0`, capacities retained) so steady-state online processing performs zero `malloc`/`free`.
3. **Three-tier schema modularity:**
   - *Engine (`core/edm/`):* type-agnostic `SlotId`-indexed `BatchFrame`.
   - *Pipeline-family intermediate schemas:* independent per readout principle (`planar_edm.hh` for multi-layer strip-centroid Micromegas: `ChipDiag`, `RawDigi`, `StripHit`, `Cluster1D`; future full-waveform $\mu$TPC schemas deferred until hardware is available, with no forced sharing of intermediate hit/cluster types).
   - *Canonical scientific output (`canonical_tracks.hh`):* `EventHeader`, `Track` (reference `ref_z_mm`, `x0_mm`, `y0_mm`, `kx`, `ky`, covariance, `chi2`, `ndf`, `t0_ns`), and `RunExposure` — the unified handoff to muography `imaging` and `analysis`.
4. **Customizable 32-bit `ElecID32` and `DetID32`:**
   - Bitfield layouts are defined per detector in `ConditionsSnapshot` (`BitField32Schema`); `DetID32` is MSB-ordered (`[layer | axis | strip]`) for branchless integer-sort clustering, and `StripHit` retains both `det_id` and `elec_id` inline.
5. **Uniform C++17 `IFrameWriter` / `IFrameReader` with `AIDASoft/podio` as reference:**
   - Algorithms never call format-specific APIs. `FrameIoRegistry` provides `IFrameWriter` / `IFrameReader` over three CMake-selectable backends driven by `T::reflect()`:
     - `Muon::IoBinary` (always ON; compact `zstd` + CRC binary for OK3568-C Buildroot edge and replay);
     - `Muon::IoRoot` (`-DMUON_WITH_ROOT=ON`; dictionary-free CMS NanoAOD-style `TTree` and `RNTuple`);
     - `Muon::IoParquet` (`-DMUON_WITH_ARROW=ON`; native Apache Arrow / Parquet for cloud pipelines).
   - **`AIDASoft/podio`** remains the canonical reference implementation for `Frame` semantics, relation handling, and future EDM iterations.

---

## `core:ADR-002`: Declarative `muon::pipeline::IStage` Framework on `oneTBB` Flow Graph (C++17)

### Decision

- Every preprocessing and reconstruction stage is a compiled `muon::pipeline::IStage` (`StageRegistry`, inspired by **JANA2 `JOmniFactory`** and **CERN `Gaudi::Functional`**), completely specified by `StageDescriptor` ports:
  - Remappable input/output column tags resolved to integer `SlotId`s at `PipelineCompiler::Compile()` time;
  - Read-only `ConditionsBundle` (geometry, 3-zone apertures, channel map, `LayerTuningProfile`, alignment, pedestals);
  - Runtime TOML parameters without recompilation (`T1_standard_muon.toml` Tier-1 analytical baseline, `T8_advanced_mva_muon.toml` Tier-2 MVA plugin, `T9_dut_calibration_bench.toml` Reference-Telescope + DUT calibration, `T10_4layer_muon.toml` 4-layer stacks).
- Execution uses **`oneTBB`** (`tbb::flow::graph` + bounded token concurrency, C++17 compatible with OK3568-C GCC `12.4.0`). At startup, `PipelineCompiler` validates producer/consumer handles (acyclic, single writer per slot) and synthesizes the parallel DAG automatically.
- Stages declare concurrency traits (`kParallel` vs `kSerial` for stateful cross-batch assembly such as `TriggerEventBuilder` carrying partial events across segment boundaries).

---

## `core:ADR-003`: Uniform Telemetry (`muon::monitoring`) & Modular Scientific QC (`Muon::Qc`)

### Decision

- Inspired by **CERN `daqling`** and **`Gaudi::Accumulators`**, hot-path code never allocates strings, formats JSON, or takes locks:
  - `oneTBB` worker stages update per-stage metrics and pImpl-isolated `Boost.Histogram` accumulators (`ADR-021`, `<boost/histogram.hpp>` strictly in `.cc`).
  - Modular offline & online scientific Data Quality Control lives in `Muon::Qc` (`IQcComponent` registry, 9 built-in components including `DutCalibrationQc`, bounded sliding-window `PullRingBuffer`, `90×72` tilt-aware `AngularExposureQc`, 6 declarative TOML profiles in `core/configs/qc/`, and 5-state `UsabilityStatus` classification).
