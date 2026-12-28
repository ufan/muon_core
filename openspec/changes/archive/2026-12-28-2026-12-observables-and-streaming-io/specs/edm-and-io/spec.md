# Spec Delta

## Purpose

Upgrades `Muon::Io` (`core/io/`) to bounded-memory streaming MCAP ingestion and unified `ADR-016` §3 Option-A analytics/publication exports with honest capability discovery (`ADR-002`, `ADR-016`, `ADR-026`).

## MODIFIED Requirements

### Requirement: Hardware-free MuonCore dependency purity
`MuonCore` targets (`Muon::Edm`, `Muon::Conditions`, `Muon::Pipeline`, `Muon::Preprocess`, `Muon::Recon`, `Muon::Calibration`, `Muon::Observables`, `Muon::Monitoring`, `Muon::Qc`, `Muon::Io`, `muon-pipe`) SHALL have zero link or header dependencies on `daq/`, `backbone/`, `Protobuf`, `ZeroMQ`, `libusb`, or `libhv`, enforced by `muon_assert_targets_forbid_links` (`ADR-019`, `COND-011`).

#### Scenario: CMake link audit on relocated MuonCore install
- **WHEN** `MuonCore` is built and consumed via `find_package(MuonCore)` after relocating the install prefix
- **THEN** link audits confirm zero transitive dependencies on IPC, USB, HTTP, or Protobuf libraries

### Requirement: Standard I/O backends and 4-layer provenance envelope
`Muon::Io` SHALL stream raw `.dat` and `.mcap` captures in bounded $O(1)$ per-batch memory (honoring `/daq/clock_corr` anchors), persist always-on `.edm` (Zstd + CRC32), `.mcap`, `.arrow` (`nanoarrow` IPC), `.csv`, `.json`/`.jsonl`, and `.svg` outputs with 4-layer `muon.provenance.v1`, and activate optional Parquet (`-DMUON_WITH_ARROW=ON`) and ROOT (`-DMUON_WITH_ROOT=ON`) writers strictly via real upstream SDKs (`CompiledExportFormats()`, `ADR-016` §3, `ADR-026`).

#### Scenario: Standalone MCAP export and replay round-trip
- **WHEN** `muon-pipe` or `McapFileSource` streams a standalone `.mcap` with `/daq/clock_corr` anchors and companion `.cond.db.zst`
- **THEN** `Open()` buffers zero raw-frame payloads in memory, `NextBatch()` yields deterministic UTC-anchored batches, and `muon.provenance.v1` metadata, run ID, and condition bundle digests survive round-trip inspection

#### Scenario: Honest export capability reporting across default edge/workstation and optional ROOT/Arrow builds
- **WHEN** a consumer queries `CompiledExportFormats()` or requests an export format from `Muon::Io` / `muon-pipe export`
- **THEN** always-on formats (`edm`, `mcap`, `arrow`, `csv`, `json`, `svg`) succeed without DIY binary encoders, while `root` and `parquet` are advertised and written strictly when `-DMUON_WITH_ROOT=ON` or `-DMUON_WITH_ARROW=ON` is compiled in
