# Device control specification

Status: initial proposal migrated from the original README; implementation and protocol conformance have not been verified.

Related requirements: FR-001, FR-002, and FR-003 in [feature requirements](../feature-requirements.md). See [architecture decisions](../architecture-decisions.md).

## State machine requirements

The state machine should be service-owned and authoritative.

Required properties:

- single writer for device commands
- explicit transition rules
- timeout-aware command execution
- recovery path on missing status frame
- persistent run/session context
- observable state transitions for clients

### Command execution rule

For every device command:

1. validate the request against current state
2. serialize command transmission
3. start command timeout tracking
4. wait for exactly one status frame
5. update state and health based on the result
6. emit structured transition and command result events

This directly matches the protocol requirement that every command must produce one 4-byte status frame within 0 to 2 seconds.

### Recovery rule

If a status frame is missing or invalid:

- transition to `fault_recovery`
- send `Stop`
- reset volatile host-side acquisition state
- re-enter the link/configuration path deliberately

Do not leave recovery policy in the UI layer.
