# Time Base Contracts (`core/contracts/system/time/`)

System-wide time representation and clock-correlation records shared by DAQ,
future sensor/hardware domains (`hv`, `gas`, `env`, `pose`), and offline
reconstruction (platform `system_architecture.md` §6, `ADR-015`; staged here
until a second domain consumes `muon_contracts`).

## Rationale

- **Single edge time authority:** Only the edge appliance (`OK3568-C`) maintains
  system time (`CLOCK_MONOTONIC` + UTC with explicit sync state and uncertainty
  budget). Readout boards (`fx3/gen1` 32-bit 8 ns wrapping counter, future
  front-ends) run free-running oscillators that drift and wrap (`DAQ-5`).
- **Offline reconstructibility (`DAQ-4`):** Every raw capture embeds a run
  start `Timestamp` (with `boot_id`, `sync_state`, `uncertainty_ns`) plus
  periodic `ClockCorrelation` records mapping `(source_ticks ↔ mono_ns, utc_ns)`
  so downstream offline reconstruction can unwrap 32-bit device counters
  deterministically across multi-day runs and NTP step/slew events.

## Schemas

- [`timestamp.schema.json`](timestamp.schema.json): canonical host `Timestamp`
  (`utc_ns`, `mono_ns`, `boot_id`, `uncertainty_ns`, `sync_state`).
- [`clock_correlation.schema.json`](clock_correlation.schema.json): periodic
  mapping between a hardware clock (`source_id`, `source_ticks`,
  `tick_period_ns`, `wrap_modulus_ticks`) and a host `Timestamp`.
