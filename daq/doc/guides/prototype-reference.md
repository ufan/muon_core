# Prototype software reference

The current DAQ hardware has been tested with the prototype DAQ software in [jw-1404/usb_app2](https://github.com/jw-1404/usb_app2). This hardware/software context was supplied by the project owner; it does not establish validation of the rewrite.

| Branch | Role | Use in this project |
| --- | --- | --- |
| [`daemon-dev`](https://github.com/jw-1404/usb_app2/tree/daemon-dev) | Dedicated version for the hardware and firmware attached to the lab test machine (`3a00ac2`) | Reference for lab hardware/firmware behavior, command sequencing, configuration, and debugging. Extracts and configures **absolute** thresholds (`floor(0x4000 − kσ)`). |
| [`deploy`](https://github.com/jw-1404/usb_app2/tree/deploy) | Field deployment version matching field firmware (`f9ba4e0`; also `deploy-device-2`, `deploy-device-3`) | Reference for deployed behavior and operational compatibility. Extracts and configures **relative** thresholds subtracting the pedestal center (`floor(mean + kσ) − 0x4000`), and integrates the per-file quasi-online `data_process.sh` pipeline and muon track publishing. |

Although `daemon-dev` and `deploy-*` match different on-board firmware versions and differ in threshold extraction/configuration and post-file pipeline hooks, **the recorded raw data format (`ffab53xx` frames) is identical in both versions**.

The test machine was also referred to as `jw-muon150-test`. The SSH alias verified in this workspace is `jw-muon-150test`; connect with `ssh jw-muon-150test`. Its remote hostname is `muon-150test`.

When comparing prototype behavior with the rewrite, record the branch and commit used, hardware configuration, test procedure, and results. Branch-specific behavior should be checked against the wire protocol and the attached hardware before becoming a rewrite requirement.

Build and deployment commands for the prototype have not yet been documented or verified here.
