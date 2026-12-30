# conditions-v3 Specification

## Purpose
Defines the single-file SQLite v3 scientific conditions store (`0x4D434E33`), Lamport-ordered interval resolution, canonical RFC 8785 JCS documents, 3-tier precedence `ConditionsProvider`, and `ExposureEpochSummary` integration (`ADR-026..029`, `COND-001..019`).

## Requirements

### Requirement: Single-file SQLite v3 store and crash-safe WAL lifecycle
`SqliteConditionsStoreV3` SHALL persist all condition payloads inline as `json.zst` or `arrow.zst` (rejecting non-`0x4D434E33` databases), support read-only `O_RDONLY` / `sqlite3_deserialize` opening, use `PRAGMA synchronous=NORMAL` for streams with explicit checkpoint on promotion/shutdown, and survive `SIGKILL` without corrupting committed windows (`COND-003`, `COND-004`, `COND-018`).

#### Scenario: Read-only concurrent queries during write checkpoint
- **WHEN** multiple reader threads query a v3 store inside a `0555` directory or concurrently with a WAL writer
- **THEN** queries succeed without mutating the database or leaking SQLite statements

### Requirement: Canonical document hashing and 1-hop CoW timelines
`ConditionDocument` SHALL separate `[meta]`, `[calibration]`, and `[params]` across `.cond.toml` and `ECSV 1.0` `.cond.ecsv`, hash `[params]` exclusively via RFC 8785 (JCS) `sha256`, and restrict copy-on-write timeline branches to 1 hop from `online` (`ADR-027`, `ADR-028`, `COND-002`, `COND-010`, `COND-012`).

#### Scenario: Metadata edits preserve params digest
- **WHEN** `[meta]` or `[calibration]` fields change while `[params]` remains identical
- **THEN** the `[params]` SHA-256 digest is unchanged while per-window `calibration_json` preserves each epoch certificate

### Requirement: 3-tier ConditionsProvider precedence and Lamport IOV resolution
`ConditionsProvider` SHALL resolve active conditions using `P3 > P2 > P1` precedence (`[conditions.{sources,defaults,bindings}]`), enforce `max_pre_iov_grace_s = 0` by default, resolve overlapping windows via Lamport-ordered `cond_set_cuts`, and expose `ExposureEpochSummary` through `IAcceptanceModel` (`ADR-026`, `COND-005..009`, `COND-017`).

#### Scenario: Historical replay timestamp isolation
- **WHEN** a `BatchFrame` carries an authoritative historical UTC observation timestamp
- **THEN** `ConditionsProvider` resolves the condition window valid at that observation time rather than current wall-clock time

### Requirement: Nominal day-0 gas seeding and acyclic chamber-response epoch dependencies
`ConditionsEditor::InitStore` and `ConditionsBridge::EnsureInitGenesis` SHALL seed day-0 `t=0` `gas.operating_state` at nominal `hv_state = "on"` and package `ref_mesh_hv_v` (`relative_gain == 1.0`, while `"off"`/`"tripped"` yields `0.0`). `PlanarChamberResponseCodec` SHALL declare `epoch_dependencies = ["planar.geometry", "planar.alignment"]`, and `PlanPatch`/`Promote` SHALL pre-index multi-edit payload SHAs (`ADR-029`, `TD-QUAL-23`, `TD-QUAL-27`).

#### Scenario: Order-independent atomic promotion of alignment and chamber response
- **WHEN** a `patch.toml` promotes both `planar.alignment` and `planar.chamber_response` whose certificate references the new `planar.alignment` SHA-256
- **THEN** `PlanPatch` and `Promote` succeed regardless of edit ordering while rejecting stale alignment digests
