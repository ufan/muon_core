# Specifications

Put detailed feature and interface contracts here: state transitions, command/status behavior, persistence formats, consumer policies, service APIs, and integration contracts.

Each specification should state its status, link relevant [requirement IDs](../feature-requirements.md), describe behavior and failure handling, and define testable acceptance criteria. Link applicable [architecture decisions](../architecture-decisions.md).

Keep executable procedures in [../guides/](../guides/README.md). Review the state-machine specification against the wire protocol when changing device control behavior.

## Initial specifications

- [Real-time event builder](event-builder.md): general streaming, completion, timestamp, and monitoring requirements.
- [FX3 event builder profile](event-builder-fx3.md): trigger-based identity and USB/ADM/chip decoding, initially for `fx3/gen1`.
- [Host-side state machine](state_machine.md): formal states, transitions, and recovery behavior.
- [Device control](device-control.md): command execution, status deadlines, and recovery.
- [Service API](service-api.md): interface classes and example endpoints/subscriptions.
