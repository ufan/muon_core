# MUON DAQ Formal Protocol Description

Source document: `通信协议说明-251107-1539.docx`  
Source filename date string: `251107`, interpreted as `2025-11-07`  
Source revision dates: 2025-11-07 and 2025-11-11

## 1. Scope

This document converts the source communication note into a formal, implementation-oriented specification. The root-of-truth source is the Word document named `通信协议说明-251107-1539.docx`, and the filename itself explicitly carries the date string `251107` corresponding to `2025-11-07`. The companion ASN.1 module is [`schema/protocol.asn`](../schema/protocol.asn).

The protocol has two directions:

- Host PC -> DCM: command frames
- DCM -> Host PC: status frames and acquisition data frames

The acquisition data path is hierarchical:

1. `USB Frame`
2. `ADM Frame`
3. `Chip Frame`

## 2. System Workflow

The intended device workflow is:

1. Host sends `Check` to discover connected ADM boards.
2. Host sends configuration commands.
3. Host sends `Start` to begin acquisition.
4. Device streams acquisition `USB Frame` packets.
5. Host sends `Stop` to terminate acquisition and force reset.

After every command frame, the device shall return one 4-byte `StatusFrame` within `0..2 s`.

If the host does not receive a status frame within 2 seconds, the host shall:

1. send `Stop`
2. treat the device as reset/recovering
3. restart configuration

## 3. Common Conventions

### 3.1 Endianness

All acquisition data uploaded from DCM to the host is serialized in big-endian order.

### 3.2 Board Selection

`ADM_Select` is an 8-bit bitmap.

- bit7 corresponds to the eighth front-end board
- bit0 corresponds to the first front-end board
- a bit value of `1` means the board is selected

### 3.3 Reserved Operation Space

- `0x01` to `0x80`: front-end related operations
- `0x81` to `0xFD`: back-end related operations
- `0xFE` and `0xFF`: reserved for front-end/back-end internal communication and shall not be sent by the PC

### 3.4 USB Length Constraint for Host Commands

Host command frame lengths shall avoid integer multiples of 512 bytes, especially 512 and 1024 bytes, because the USB chip flag behavior would prevent the FPGA from reading the buffered command correctly.

## 4. Host to DCM Command Frames

### 4.1 Generic Command Frame

All command frames begin with the same 4-byte header:

| Byte index | Field | Size | Meaning |
| --- | --- | --- | --- |
| 0 | `frame_header` | 8 bit | Fixed `0xFA` |
| 1 | `adm_select` | 8 bit | Board selection bitmap |
| 2 | `op_type` | 8 bit | Operation code |
| 3 | `op_value` | 8 bit | Operation argument |

Optional payload bytes follow according to `op_type`.

### 4.2 Check Link

- `op_type = 0x01`
- `adm_select = 0xFF`
- `op_value = 0x00`

Purpose: discover which ADM boards are online.

### 4.3 Configure ADAS1128 Registers

- `op_type = 0x02`: write `REG1`
- `op_type = 0x03`: write `REG0`
- payload is a repeated tuple:
  - `chip_id`
  - `reg_value[23:16]`
  - `reg_value[15:8]`
  - `reg_value[7:0]`

The source document defines entries for chips `0..5`, and the count may be reduced or extended according to the ADM design.

Reset behavior: cleared by reset/stop.

### 4.4 Configure Threshold Data

- `op_type = 0x04`
- `op_value = ram_id`
- payload contains 128 channel threshold entries:
  - `channel_id`
  - `threshold[23:16]`
  - `threshold[15:8]`
  - `threshold[7:0]`

Reset behavior: preserved across reset/stop, lost on power-off.

### 4.5 Configure Threshold Count

- `op_type = 0x05`
- `op_value = threshold_count`

Reset behavior: cleared by reset/stop.

### 4.6 Configure Acquisition Mode

- `op_type = 0x06`
- `op_value = 0x01`: cosmic mode
- `op_value = 0x00`: baseline mode

Reset behavior: cleared by reset/stop.

### 4.7 Start or Stop Acquisition

- `op_type = 0x07`
- `op_value = 0x01`: start
- `op_value = 0x00`: stop

`adm_select` determines which front-end boards enter acquisition.

Stop behavior:

- front-end enters global reset
- threshold RAM contents are preserved
- other front-end configuration is cleared
- the back-end resets only the front-end communication path, not the PC communication path

### 4.8 Configure Trigger Layers

- `op_type = 0x81`
- `adm_select = 0x00`
- `op_value = trigger_layer_count`

Reset behavior: preserved across reset/stop, lost on power-off.

## 5. DCM to Host Status Frame

Status frame layout:

| Byte index | Field | Size | Meaning |
| --- | --- | --- | --- |
| 0 | `frame_header` | 8 bit | Fixed `0xFA` |
| 1 | `return_op_type` | 8 bit | Returned command type |
| 2 | `value` | 8 bit | Status byte |
| 3 | `frame_tail` | 8 bit | Fixed `0xFE` |

### 5.1 Status Interpretation

- `return_op_type = 0x00`: command decode error on the device, host shall resend or recover
- `return_op_type in {0x01..0x07}`:
  - `value` is an ADM acknowledgement bitmap
  - a bit set to `1` means the corresponding ADM board accepted the command
- `return_op_type = 0x81`:
  - `value = 0x00` means backend command failure
  - any non-zero `value` means backend command acceptance

## 6. DCM to Host Acquisition Data

## 6.1 USB Frame

Each uploaded packet contains exactly one `ADM Frame`.

| DW index | Wire value | Meaning |
| --- | --- | --- |
| 1 | `ffab53xx` | USB frame header, `xx = 0x0B` normal trigger, `0x0F` baseline mode |
| 2 | `xxxxd4yy` | `xxxx = frame_index`, `yy = adm_index` |
| 3 | `yyyyyyyy` | `dcm_sync_id` |
| 4..N | `ADM Frame` | exactly one embedded ADM frame |
| N+1 | `timestamp` | device timestamp in 8 ns units |
| N+2 | `ffcc0000` | fixed trailer |
| N+3 | `crc` | CRC check word |

Rules:

- `frame_index` is continuous and starts from 0
- discontinuity in `frame_index` indicates packet loss and severe hardware error
- multiple ADM frames belonging to one event are sent in separate USB frames
- those USB frames are not required to be ordered by `adm_index`

## 6.2 ADM Frame

| DW index | Wire value | Meaning |
| --- | --- | --- |
| 0 | `ac0fxxxx` | `xxxx = frame_length_words`, where `frame_length_words = byte_length / 4 + 5` |
| 1 | `trigger_id` | event identifier |
| 2 | `yyyyyyyy` | `adm_sync_id` |
| 3 | `byte_length` | byte count excluding ADM header and trailer |
| 4..M | chip frames | one frame per chip, ordered by chip index |
| M+1 | `fffeaaaa` | fixed ADM trailer |

Rules:

- `adm_index` is not inside the ADM frame body; it is supplied by the enclosing USB frame
- `adm_sync_id` identifies the sampling cycle count
- within one logical event, all frames sharing the same `trigger_id` should carry the same `SYNC_ID`

## 6.3 Chip Frame

| DW index | Wire value | Meaning |
| --- | --- | --- |
| 0 | `faxxyyee` | `xx = chip_id`, `yy = ram_id`, `ee = word_count` |
| 1 | `xxyyzzzz` | temperature record, source text fixes `yy = 0x0A`, `zzzz = TEMP` |
| 2..O+1 | `xxyyyyyy` | hit channel records, `xx = channel_id`, `yyyyyy = adc_data(24 bit)` |
| O+2 | `xxyyzzzz` | trailer telemetry, `xx = 0x81`, `yy = status_register`, `zzzz = voltage_test` |
| O+3 | `xxyyyyyy` | `xx = 0x82`, `yyyyyy = config_register_0` |
| O+4 | `xxyyyyyy` | `xx = 0x83`, `yyyyyy = config_register_1` |

Rules:

- one chip frame contains all over-threshold channels for one chip
- non-hit channels are compressed out
- if a chip has no over-threshold channels, an empty chip frame is still uploaded so the three-layer frame structure remains stable
- `ram_id` aligns the chip view window inside one event

## 7. Event Aggregation Model

For host-side event building:

- strict event key: `trigger_id`
- informational metadata: `sync_id`, `frame_index`, `device_timestamp`
- one event may gather up to 8 ADM payloads
- `sync_id` should be checked for consistency, but it is not the primary aggregation key

Recommended event fields are defined in the ASN.1 `Event` type.

## 8. Reset and Persistence Semantics

| Item | After stop/reset | After power loss |
| --- | --- | --- |
| ADAS1128 register configuration | cleared | cleared |
| threshold data RAM | preserved | lost |
| threshold count | cleared | cleared |
| acquisition mode | cleared | cleared |
| trigger layers | preserved | lost |

## 9. Compliance Notes

An implementation is compliant with this formal description if it:

1. emits and accepts the exact frame sentinels and packed word layouts defined above
2. treats every command as acknowledged only after a valid `StatusFrame`
3. enforces the `0..2 s` status timeout rule
4. aggregates acquisition data by `trigger_id`
5. treats `frame_index` discontinuity as a fault
