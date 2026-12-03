# Core Scientific Architecture & Decisions (`core/`)

Status: current design baseline (confirmed by owner 2026-12-03).  
System constraints: [platform ADR-001](../../platform/docs/adr/ADR-001_reconstruction_runtime.md), [ADR-002](../../platform/docs/adr/ADR-002_muon_edm_serialization.md), [ADR-008](../../platform/docs/adr/ADR-008_data_sources_and_verification.md), [ADR-016](../../platform/docs/adr/ADR-016_edge_buildroot_and_multi_backend_analytics.md).  
Target hardware baseline: Forlinx OK3568-C (`RK3568` 4× Cortex-A55, 4 GB RAM, 32 GB onboard eMMC + optional external SSD), Buildroot Linux 5.10 (`C++17`, GCC 9.3/10.3) and x86_64/ARM64 Linux servers/desktops.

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

## `core:ADR-002`: Declarative `muon::alg::Algorithm` Framework on `Taskflow v3.11.x` (C++17)

### Decision

- Every preprocessing and reconstruction stage is a compiled `muon::alg::Algorithm` (`MUON_REGISTER_ALGORITHM`, inspired by **JANA2 `JOmniFactory`** and **CERN `Gaudi::Functional`**), completely specified by member handles:
  - `Input<T>` and `Output<T>` (remappable collection tags resolved to integer `SlotId`s at pipeline `configure()` time);
  - `Condition<T>` (read-only handle into the run's immutable `ConditionsSnapshot`);
  - `Parameter<T>` (runtime JSON/CLI tunable without recompilation).
- Execution uses header-only **`Taskflow v3.11.x`** (C++17 compatible with OK3568-C GCC 9/10). At startup, `PipelineGraphBuilder` validates producer/consumer handles (acyclic, single writer per slot) and synthesizes the `tf::Pipeline` + parallel `tf::Subflow` DAG automatically (supporting multi-branch execution such as simultaneous strict `k>=3` and loose `k>=2` tracking).
- Algorithms declare one of three traits: `kStatelessBatch` (`execute() const` across parallel batch tokens), `kStatefulWindow` (serial cross-batch assembly such as `TriggerEventBuilder` carrying partial events across segment boundaries), or `kRunReduction` (run-wide accumulation + `finalize_run()`, such as streaming Welford baseline pedestal/threshold calibration).

---

## `core:ADR-003`: Uniform Four-Scope Telemetry Engine (`muon::mon`)

### Decision

- Inspired by **CERN `daqling` (`registerMetric`)** and **`Gaudi::Accumulators`**, hot-path code never allocates strings, formats JSON, or takes locks:
  - Taskflow worker stages update cache-line-aligned per-worker slots (`PerWorkerSlot<T>`); I/O threads update `std::memory_order_relaxed` atomics (`Counter`, `Gauge`, `StatAccum`, `Hist1D<NBins>`).
  - Metrics are organized across four uniform scopes: **`Scope::kDaq`** (bytes, CRC, `frame_index` gaps, buffer/disk watermarks, validated live exposure time), **`Scope::kEvent`** (trigger/build rates, `sync_id`/`ram_id` mismatches, per-stage latency), **`Scope::kLayer`** (`PlaneMetric` indexed `[layer][axis]`: occupancy, splash cuts, cluster width/charge MIP, efficiency), and **`Scope::kChip`** (`ChipMetric` indexed `[link][chip]`: `TEMP`, `VT`, `SR`, `CR0`/`CR1` readback SEU mismatch, pedestal RMS).
- A cold 1 Hz `TelemetryHarvester` thread snapshots registered accumulators, computes `ACCUMULATE`, `RATE`, `AVERAGE`/`RMS`/`MAX`, and `LAST_VALUE`, evaluates threshold alarms, and fans out through pluggable `ITelemetrySink` backends (live HTTP/WebSocket, optional local SQLite DB for short offline surveys, and optional remote time-series DB for long connected deployments).
