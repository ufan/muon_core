# Prototype software reference

The current DAQ hardware has been tested with the prototype DAQ software in [jw-1404/usb_app2](https://github.com/jw-1404/usb_app2). This hardware/software context was supplied by the project owner; it does not establish validation of the rewrite.

| Branch | Role | Use in this project |
| --- | --- | --- |
| [`daemon-dev`](https://github.com/jw-1404/usb_app2/tree/daemon-dev) | Dedicated version for the hardware attached to the lab test machine | Reference for hardware-specific behavior, command sequencing, configuration, and debugging. |
| [`deploy`](https://github.com/jw-1404/usb_app2/tree/deploy) | Latest version in field deployment | Reference for deployed behavior and operational compatibility. |

The test machine was also referred to as `jw-muon150-test`. The SSH alias verified in this workspace is `jw-muon-150test`; connect with `ssh jw-muon-150test`. Its remote hostname is `muon-150test`.

When comparing prototype behavior with the rewrite, record the branch and commit used, hardware configuration, test procedure, and results. Branch-specific behavior should be checked against the wire protocol and the attached hardware before becoming a rewrite requirement.

Build and deployment commands for the prototype have not yet been documented or verified here.
