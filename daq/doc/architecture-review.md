# Architecture review — 2026-10-20

Status: evaluation and proposals, pending project-owner decisions. This review does not supersede existing architecture decisions or authorize implementation of the alternatives below.

## Assessment

Keep the service-owned acquisition lifecycle, one command owner, target-specific hardware references, replayable raw capture, and isolated online monitoring. A single process with bounded worker queues is a reasonable first deployment for one FX3/DCM. Multiple processes, a generic plugin system, or a distributed messaging framework are not justified by current measured requirements.

The implementation is an early scaffold rather than an operational DAQ service. The largest gaps are execution ownership, buffer/failure semantics, and explicit event/run identity, rather than the choice of web API technology.

## Evidence from the current implementation

| Finding | Evidence | Implication |
| --- | --- | --- |
| Fan-out is synchronous | `RawFrameBus::Publish` invokes callbacks inline in `src/stream/raw_frame_bus.cc`. | A slow callback blocks the publisher; consumer isolation is not implemented. Introduce bounded queues at actual worker boundaries. |
| Command ownership is duplicated | Both dispatcher and state snapshot retain command context; dispatcher sends before recording it. | Centralize ownership and define failure/reentrancy behavior. The single-owner threading contract must be explicit. |
| State transitions omit required context | `Handle` accepts bare `kStatusOk`; configuring advances immediately to ready. | A controller must validate operation/board acknowledgements and configuration-plan completion before delivering typed results. |
| Recovery effects are descriptive | Transition results contain action strings, without implemented execution of timers, Stop, draining, or persistence finalization. | Use typed effects and one controller to execute them; test action order and failures. |
| Health can overwrite faults | `MarkDegraded(false)` sets health to OK regardless of lifecycle/fault context. | Derive health from active conditions, with fatal faults taking precedence. |
| Transport boundary embeds protocol context | `ITransport::SendCommand` accepts `CommandContext`, while receive/cancellation APIs are absent. | Keep driver/byte I/O separate from the FX3 codec and configuration sequencer. Add only interfaces required by the first target and mocks. |
| Host wall time is absent | Shared types currently expose `steady_clock` timestamps only. | Use monotonic time for deadlines and elapsed durations, plus wall-clock microseconds for recorded host date/time. |
| Validation is minimal | The smoke executable covers three transitions; CTest registers zero tests. | Add protocol fixtures, transition/effect tests, stream partition tests, fault injection, and replay benchmarks before hardware runs. |

Build verification: configured and built in `/tmp/muon-daq-architecture-review` with `-Wall -Wextra -Wpedantic`; smoke executable passed. C++20 designated initializers generate warnings under the configured C++17 standard. No hardware acquisition, performance, or failure-recovery tests were run.

## Hardware and prototype cross-check

The authoritative [FX3/gen1 specification](../ref/fx3/gen1/formal_protocol_spec.md) requires one status per command within two seconds, grouping by `trigger_id`, and fault handling on frame-index discontinuity. It leaves implementation-critical details to resolve, including the CRC algorithm/coverage and counter wrap/reset interpretation. A 16-bit frame index must eventually wrap; define expected modulo continuity against hardware evidence rather than flagging every numerical decrease.

Read-only prototype comparison used:

- [`daemon-dev`, commit 3a00ac2](https://github.com/jw-1404/usb_app2/tree/3a00ac2b1aecfc41619af59e15972ffc0791340c): `threads.py` has a USB reader, bounded queue, queue-full drops, and a batched writer using Python `flush()`; it does not establish power-loss durability. `main.py` contains an `0x08` Filter command absent from the current formal specification. Do not enable it without resolving the discrepancy against the hardware references.
- [`deploy`, commit f9ba4e0](https://github.com/jw-1404/usb_app2/tree/f9ba4e01b5d73fac5fe14c064ec837dc0d6ab1b7): changes configuration/threshold defaults and invokes external processing scripts when cosmic-mode writer shutdown occurs. This is a file-oriented processing reference, not evidence that incremental event building already exists. The invoked `online/` scripts were not present in the fetched tree and were not evaluated.

## Proposed execution model

One daemon contains a serialized control loop, a transport I/O worker, a raw writer worker, and an online processing worker. The API submits requests to the control loop; callbacks do no disk, tracking, or browser work. Thread count and transfer sizes remain subject to measurement.

```text
API/CLI -> serialized session controller -> protocol commands -> transport
                         ^                                      |
                         | validated status / faults            |
                         +--------------------------------------+

transport -> bounded raw queue -> append raw chunks -> online queue
                                                     -> FX3 decoder
                                                     -> event builder
                                                     -> lightweight tracking/metrics
                                                     -> throttled browser updates

persisted raw chunks -> replay input -> same decoder and event builder
```

Keep transport chunks distinct from USB wire frames: input calls may contain partial frames or multiple frames. Preserve original bytes before interpretation, and use a versioned capture envelope/manifest for target identity, run/configuration, chunk sequence, and host timestamps. Define crash-tail recovery and partial-write handling. Avoid requiring a second transaction log merely because capture is append-only.

A single online worker can initially decode, aggregate, and calculate lightweight quality metrics. Add another queue or worker only if profiling or failure isolation requires it. Do not introduce a dynamic plugin framework for one decoder.

For event state, retain FX3 `trigger_id` as the grouping key within a run/epoch, with source identity supplied by the session context. A new run/reset must not merge with old in-flight events. Define counter-wrap handling, board coverage, timeout flushing, duplicates, late arrivals, and missing-board accounting. Track geometry, channel mapping, and calibration revisions alongside monitoring results. Separate trigger/event counts from selected muon counts and report exposure, incomplete events, and monitoring loss.

## Persistence alternatives requiring a decision

| Policy | Benefit | Cost |
| --- | --- | --- |
| Publish after append; periodic `fdatasync`/`fsync` | Simple initial path; monitoring avoids waiting for every durability checkpoint. | OS-cached data can be lost on power failure; publish written and durable offsets separately. |
| Publish only after durability checkpoint | Published data is covered by the completed durability operation. | Monitoring latency includes batching/flush latency; storage stalls affect availability. |
| Independent writer and monitoring branches | Monitoring can remain responsive during writer stalls. | Monitoring may describe unrecorded data; more coordination and a change to persistence-before-publication policy. |

Recommendation pending loss/latency requirements: append before live publication, periodic durability checkpoints, and explicit written/durable watermarks. Queue capacity must absorb measured temporary stalls, not hide sustained overload. At incoming rate R and tolerated stall T, a starting byte budget is at least R × T plus in-flight and safety headroom. Stop before recorder exhaustion if raw loss is forbidden; finite RAM cannot isolate indefinitely failing storage.

Linux documents file and directory durability separately in [fsync(2)](https://www.man7.org/linux/man-pages/man2/fsync.2.html). Python flush or successful buffered writes alone are insufficient evidence of stable-storage durability.

## Researched alternatives

| Design | When it fits | Assessment for this project |
| --- | --- | --- |
| Small custom C++ daemon with bounded queues | One initial hardware target, embedded operation, focused API | Recommended baseline pending scale and performance requirements. |
| Acquisition daemon plus separate monitor process | Independent monitor restarts, heavy tracking, Python analysis | Reasonable next step if operational requirements justify IPC and supervision. Start with a simple local channel or capture replay. |
| MIDAS | Experiment-wide run control, equipment configuration, logging, monitoring | Evaluate adoption if these broad capabilities are needed; otherwise borrow its separation of acquisition, buffering, and event building. |
| EUDAQ2 | Multiple detector producers and coordinated collection | Strong candidate if synchronized multi-device acquisition becomes central. Assess integration effort and embedded footprint before adoption. |
| FairMQ pipeline | Large distributed processing and multiple message transports | Excess complexity for the first FX3 target unless scaling measurements justify it. |

Primary sources consulted:

- [libusb asynchronous I/O](https://libusb.sourceforge.io/api-1.0/group__libusb__asyncio.html): completion callbacks run in event-handling context and cancellation completes asynchronously. Prefer this model if throughput/cancellation requirements warrant it; never treat transfer completion as a wire-frame boundary.
- [MIDAS event buffer](https://daq00.triumf.ca/MidasWiki/index.php/Event_Buffer): buffering separates acquisition from storage timing.
- [MIDAS event builder](https://daq00.triumf.ca/MidasWiki/index.php/Event_Builder): required-source coverage and fragment serial consistency are explicit.
- [EUDAQ2 repository](https://github.com/eudaq/eudaq) and [user manual](https://eudaq.github.io/manual/EUDAQUserManual_v2.pdf): separate hardware producers, collection, conversion, monitoring, and run control. The linked manual describes v2.0.0 and is historical architecture context.
- [FairMQ documentation](https://fairrootgroup.github.io/FairMQ/latest/): asynchronous message passing and replaceable transport implementations for larger processing workflows.

## Decisions requested

1. First-release scale: one DCM per daemon, several independent devices, or synchronized event building across DCMs?
2. Recording policy: controlled stop on storage failure or continue with recorded gaps? What power-loss window is acceptable, and may live publication precede the durability checkpoint?
3. Performance envelope: peak bytes/s and events/s, boards/chips, CPU/RAM/storage, monitoring update latency, and whether track-quality processing must include every event.
4. Deployment boundary: keep lightweight monitoring in the daemon initially, or require independent restart/isolation from the start?

Resolve the first three before fixing queue sizes, threading, event expiration, or storage batching. Resolve acquisition start/stop ordering, status/data endpoint ownership, and counter behavior through protocol fixtures and controlled hardware tests. Do not change existing design decisions solely on this review without recording the selected policies.
