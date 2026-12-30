# xapp_control_relay

Carries xApp controls for a dApp (E2SM-DAPP RIC Control Requests, RAN function
255) from the gNB to the E3Controller, and their outcome back, so the gNB can
send the RIC Control Acknowledge once the control is on air.

| | `forward` (`xapp_control_forward.c`) | `outcome` (`xapp_control_outcome.c`) |
|---|---|---|
| Hook | `e3_dapp_xapp_control`, a jbpf **control** hook, fired once per control | `e3_dapp_report_poll`, every 0.5 ms while an xApp is subscribed or a control waits |
| Program type | `jbpf_e2_dapp` (ctx `jbpf_e2_dapp_ctx`; data spans the `e3_xapp_control_msg`) | `jbpf_e2_dapp` (data is 0) |
| Channel | out `xapp_control_out`: `e3_xapp_control_msg` | in `outcome_in`: `e3_xapp_control_outcome_msg` |
| Does | copies the control out, returns `E3_XAPP_CONTROL_FORWARDED` | hands each outcome to the gNB with the helper `e3_xapp_control_outcome_push` |
| Contract | `../include/jbpf_e3_dapp_api.h`, byte-identical in ocudu's `ocudu_janus/e3/` | same |

The path of one control:

1. The gNB fires `e3_dapp_xapp_control`. `forward` copies the control to the
   E3Controller. With no codelet loaded the hook returns 0, and the gNB
   acknowledges the control at once, as not applied.
2. The E3Controller (`src/e3sm/xapp_control_relay.cpp`) sends it to the dApp as
   an E3 XAppControlAction, unless the dApp is not registered.
3. The dApp sends the PRB block back as an E3 control carrying the same sequence
   id, and `prb_block` puts it on air.
4. The E3Controller encodes the outcome as an APER `Spectrum-ApplyOutcomeData`
   (when the block was installed and when it went on air, with its SFN and
   slot) and sends it to `outcome_in`, with the time it built it
   (`built_ts_ns`). A control that could not be applied gets an empty outcome.
5. `outcome` hands it to the gNB, which sends the RIC Control Acknowledge,
   stamped with `built_ts_ns`: the RAN takes the outcome's time once. The gNB
   sends one without an outcome, stamped with its own time, if the outcome is
   empty or nothing comes back within 150 ms.

The E3Controller loads the set together with `prb_block`, when the first dApp
subscribes to RAN function 1 with `prb_block.enabled: true`, and unloads it when
the last one leaves: the PRB block is the only control a dApp can apply.
