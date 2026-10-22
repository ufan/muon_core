# Instrument integration test harness

Status: agreed prototype scope, 2026-10-21. The harness and deployment commands are not yet implemented. This document records the plan for hardware tests, not a production upper-layer architecture.

## Components

| Service | Responsibility |
| --- | --- |
| `muon-daqd` | One DCM, acquisition control, durable raw spool, event building, status, and persistent alarms. |
| `muon-test-agent` | Subscribe to live outputs, upload finalized raw segments, retry after outages, and request peripheral exports through DAQ interfaces. |
| `muon-test-server` | Receive raw backups and event/status monitoring, verify backups, and return explicit acknowledgements. |

Run DAQ and the agent on `jw-muon-150test`. Run the server on a development PC, another Linux host, or locally for self-contained tests. Use lightweight Python test tooling with the standard library where practical, ordinary files, HTTP, journald, and sample systemd units. No broker, container platform, or production instrument controller is required for this prototype.

## Integration boundaries

- DAQ acquires independently of the agent, server, browser, and network. Their failure must not interrupt acquisition while local recording remains viable.
- Upload finalized immutable segments with stable IDs, byte sizes, and integrity checksums. The receiver acknowledges only verified, durably stored data; retries must be idempotent. Transport success alone is not a backup acknowledgement.
- Start with whole-segment retry. Add byte-offset transfer resume only if measured segment sizes and outage tests justify it. DAQ segment enumeration/read interfaces must support restartable catch-up without coupling acquisition to transfers.
- Keep live event/status monitoring separate from raw backup transfer, with bounded buffering and visible monitoring gaps.
- Disable automatic local deletion initially. Exercise any reclamation explicitly, only through the DAQ retention interface with confirmed-backup evidence. The test agent must not bypass DAQ ownership by deleting spool files directly.
- Export selected retained segments to an explicitly configured mounted directory with an integrity manifest. A directory export does not implicitly count as confirmed remote backup; keep that policy explicit.
- Historical built-event catch-up (stored objects versus regeneration from raw data) remains an open policy.

## Native Linux deployment

Use independently supervised systemd services; do not couple DAQ lifetime to the agent/server with a dependency that stops acquisition when they fail. Services must start without working external connectivity; destination retries belong to the agent.

Use `/var/lib/` for persistent state, `/run/` for runtime sockets/state, and journald for logs. Persistent acquisition alarms must survive service restart independently of log retention. Exact accounts, paths, ports, restart settings, and installation commands will be established by the runnable prototype.

## Required demonstrations

| Scenario | Evidence |
| --- | --- |
| Server unavailable, then restored | Capture continues locally; retained segments subsequently reach verified backup. |
| Agent killed mid-upload | Restart/retry produces one intact logical backup per segment. |
| Slow server or monitor | Bounded buffering and no consumer-induced acquisition stalls. |
| Local spool quota exhausted | Controlled acquisition stop, no overwrite of unexported/unconfirmed data, and a persistent alarm. |
| DAQ/host restarted | Capture state is recovered and the persistent alarm remains observable. |
| Export to configured mounted directory | Exported segment bytes and integrity manifest match the selected capture. |

Begin exhaustion tests with a small configurable spool quota, not by filling the host filesystem. Fake sources/fixtures make failure tests repeatable; hardware tests validate the same interfaces on FX3/gen1. Record commands, software revisions, results, and remaining untested behavior.

Related: [headless deployment requirements](../feature-requirements.md#headless-operation-and-external-integration), [hardware register](../supported-hardware.md), and [prototype software reference](prototype-reference.md).
