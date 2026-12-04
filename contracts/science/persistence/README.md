# Raw Persistence Contracts (`core/contracts/science/persistence/`)

Machine-readable contracts for DAQ raw segment files, realtime inline parsing
diagnostics, and run/segment provenance manifests (`daq:FR-004`, `daq:FR-005`,
`DAQ-2` approved, `DAQ-4`, `DAQ-10` … `DAQ-12`, `daq:ADR-009`, `daq:ADR-010`,
platform `ADR-016`).

## Design Choice (`DAQ-2` approved 2026-12-04)

- **Multi-channel Foxglove MCAP segment container (`mcap_segment_profile.yaml`, `mcap.v1`):**
  Standard Foxglove MCAP (`foxglove/mcap v2.2.0`, MIT, Zstd compression `-1`)
  storing immutable raw acquisition bytes alongside realtime parsing diagnostics
  in a single self-describing, portable file:
  - `/daq/raw_frames`: immutable byte-exact acquisition stream (4-byte `FA..FE`
    control/status frames demultiplexed out per `DAQ-10`; arbitrary chunk
    boundaries supported per `DAQ-12`).
  - `/daq/parse_diag` ([`parse_diagnostics.schema.json`](parse_diagnostics.schema.json)):
    realtime inline frame-parsing diagnostics (CRC/sync flags, chip/hit counts,
    board `TEMP`/`VT`/`SR`/`CR0`/`CR1` status) emitted by `muon_daqd` so offline
    `muon_preprocess` and QA tools can inspect stream quality or start directly
    from the `.mcap` segment without modifying `/daq/raw_frames`.
  - `/daq/status_frames`: demultiplexed 4-byte `FA..FE` control/status frames (`DAQ-10`).
  - `/daq/clock_corr`: periodic `ClockCorrelation` records (`DAQ-4`, `DAQ-5`).
  - `muon.run_provenance`: embedded MCAP metadata record binding `run_id`,
    `boot_id`, `core_git_sha`, and `conditions_snapshot_id` / `sha256`.
  - **Durability & Integrity Guardrails (`daq:ADR-010`):**
    1. Custom `PosixSyncFileWriter` calling `::fdatasync` on flush/close.
    2. `1 Hz` `FlushChunk()` calling `writer.closeLastChunk(); sink.flush();`
       so unsealed files recover all committed chunks up to `< 1 s` before an
       abrupt power cut via forward record scan.
    3. `onChunk` CRC-32 verification in `McapRawSegmentReader` (detecting
       single-bit corruption inside compressed/uncompressed chunks).
    4. Transparent legacy bare `.dat` auto-detection fallback (`legacy.fx3.dat`).
- **Run & segment manifest (`run_manifest.schema.json`):** JSON sidecar (mirrored
  in local `SQLite WAL` spool state) recording `boot_id`, clock sync state,
  `core_git_sha`, `conditions_snapshot_id` + `conditions_content_sha256`, segment
  hashes, and `backup_committed` status for `Retention ∧ BackupCommitted` pruning.
- **Fallback (`P2`):** `muon.rawseg.v1` remains documented in `daq:ADR-010` and
  permitted in `run_manifest.schema.json` if a future constraint requires it.
