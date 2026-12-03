# Raw Persistence Contracts (`core/contracts/science/persistence/`)

Machine-readable contracts for DAQ raw segment files and run/segment provenance
manifests (`daq:FR-004`, `daq:FR-005`, `DAQ-2`, `DAQ-4`, `DAQ-10` … `DAQ-12`,
`daq:ADR-009`, platform `ADR-016`).

## Design Choice (`DAQ-2` provisional recommendation)

- **Segment container (`raw_segment_format.yaml`, `muon.rawseg.v1`):**
  Self-describing append-only binary container (`8 B` file preamble `"MRAWSEG1"`
  followed by sequential `32 B` little-endian `MRSG` record envelopes + payload).
  - Zero mandatory third-party library dependencies on Buildroot C++17 (`codec = 0`
    uncompressed; optional `codec = 1` `zstd -1` for 32 GB `emmc_only` OK3568-C SKUs).
  - Crash-tail safe under abrupt field power cuts: every record carries its own
    `CRC-32/MPEG-2` over the payload, so a reader recovers all committed chunks up
    to an incomplete tail without needing a file-end summary index (unlike MCAP).
  - Preserves arbitrary frame boundaries across segment rotations (`DAQ-12`) and
    isolates demultiplexed status frames (`kStatusLogRecord`, `DAQ-10`) and
    periodic `ClockCorrelation` records (`kClockCorrelation`, `DAQ-4`, `DAQ-5`)
    from the byte-exact acquisition stream (`kRawDataChunk`).
  - `RawSegmentReader` transparently auto-detects legacy bare `.dat` files
    (`0xFF 0xAB 0x53` / `0xFA .. 0xFE`) alongside `.rawseg` files.
- **Run & segment manifest (`run_manifest.schema.json`):** JSON sidecar (mirrored
  in local `SQLite WAL` spool state) recording `boot_id`, clock sync state,
  `core_git_sha`, `conditions_snapshot_id` + `conditions_content_sha256`, segment
  hashes, and `backup_committed` status for `Retention ∧ BackupCommitted` pruning.
