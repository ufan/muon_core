# system contracts (staged in core)

Contracts shared by every domain (core, HV, gas, env, pose, LV) and by the instrument
coordinator. They are staged here until a second consumer exists (platform engineering process §5).

| Contract | Content | Status |
|---|---|---|
| `domain_service/` | domain lifecycle state machine, health, alarms, capability conventions ([`domain_service.schema.json`](domain_service/domain_service.schema.json)). The DAQ service API in `../science/api/` builds on it | provisional (DAQ iteration 1, task 6) |
| `time/` | `Timestamp` ([`timestamp.schema.json`](time/timestamp.schema.json)), `ClockCorrelation` ([`clock_correlation.schema.json`](time/clock_correlation.schema.json)) | provisional (DAQ iteration 1, task 5) |
| `telemetry/` | signal catalog: name, unit, type, nominal rate, source domain, quality flags | planned (first sensor domain) |
| `conditions/` | conditions interchange: snapshot identity, content hash, validity intervals | planned (preprocess iteration) |

Principles (platform ADR-015):
- The edge appliance clock is the only time authority. Every source maps its own clock to it
  through clock-correlation records, with a recorded uncertainty. The accuracy budget is about 1 s.
- Telemetry reaches reconstruction only as conditions: a live provider online, and derived
  validity-interval payloads offline. Algorithms never query telemetry directly.
