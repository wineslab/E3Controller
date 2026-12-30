# Service models

The controller serves two RAN functions, one Service Model each:

| RAN function | Service model | Code | For | Encodings |
|---|---|---|---|---|
| RF=1 | Spectrum  | `src/e3sm/sm_spectrum/` | dApps that report PRBs to an xApp; the legacy IQ path | JSON or ASN.1 (APER); the legacy IQ indication APER only |
| RF=2 | L1-KPM | `src/e3sm/l1_kpm/` | L1 spectrum sensing | JSON or ASN.1 (APER) |

How they are fed is in [Architecture](architecture.md); what they do not do yet
is in [Known limitations](known-limitations.md).

## L1-KPM (RF=2): E3SM-L1-KPM version 1

The grammar in `src/e3sm/asn/e3sm_layer1.asn` is the one of the E3SM-L1-KPM
specification, version 1 (libe3 `docs/e3sm/l1-kpm/`), copied unchanged. Its JSON
keys are those of NVIDIA Aerial's public E3 message schema v1.2.0 (see
[Attribution](../README.md#attribution)).
- **Slot-shared values at the root.** One indication carries `timestamp`, `sfn`,
  `slot` and `n_cells` there.
- **Cell values in `cells`.** Everything of the one cell this RAN node serves is
  in the single entry of `cells`.

```json
{"timestamp": 1234567890123, "sfn": 512, "slot": 9, "n_cells": 1,
 "cells": [{"iq_samples": {"shm_name": "/e3_ran_buffers", "fh_buffer_index": 0, "fh_write_index": 17},
            "n_rx_ant": 4, "valid_symbol_mask": 16383}]}
```

APER carries the same fields in `L1KPM-Indication` / `L1KPM-CellData`. The
controller produces telemetry IDs 1 (`iq_samples`), 4, 5, 6, 8 (`n_rx_ant`), 10
(`n_cells`) and 1000 (`valid_symbol_mask`), and sends all of them to every
subscriber, whichever IDs it asked for.

**Uplink symbols (`validSymbolMask`).** Bit s is 1 if symbol s of the slot is
uplink, 0 for the DL and guard symbols of a mixed slot, and all bits are set on
FDD.
- **Where it comes from.** The gNB computes it from its TDD pattern when the slot
  hook fires, with the same call it uses to ask the RU for uplink symbols. The
  codelet passes it through (see
  [`codelets/uplink_slot_samples/README.md`](../codelets/uplink_slot_samples/README.md)).
- **How the dApp uses it.** The shared-memory row still holds all 14 symbols; the
  dApp uses the mask to skip the ones that carry no uplink. A dApp should treat a
  missing mask as `0x3FFF` (all symbols), which is what an older RAN sends.

**Not sent:**
- `cell_id` (ID 7): the codelet does not surface the PCI.
- `n_ue` (ID 34) and `ues`: `n_ue` counts the `ues` entries an indication
  carries, and the controller carries none yet.

**Breaking change from version 1.** Version 1 had a flat root (`iq_samples`,
`n_rx_ant`, `valid_symbol_mask` next to `sfn`), and that layout is gone in both
encodings. A dApp reads `cells[0].iq_samples` now, as NVIDIA's own dApps do since
schema v1.2.0. An ASN.1 dApp needs this grammar. The slot hook context
(`jbpf_ran_slot_ctx`) also changed, so build the gNB and the codelets from
matching trees.

**Indications for slots without PUSCH.** The specification's PUSCH path runs
only for slots in which a cell receives PUSCH. This controller sends an
indication for every slot the gNB publishes, including the slots no UE
transmits in (`slot_filter.ue_free_only`, see [Usage](usage.md)). That case is
an open item of the specification.

## RAN function data (RF=2)

The setup response describes RF=2 with `L1KPM-RanFunctionData`: `name`
`L1-KPM`, `version` 2, `description`, and one stream descriptor for every
telemetry identifier of the specification
([`e3sm_layer1_streams.h`](../src/e3sm/l1_kpm/e3sm_layer1_streams.h)).
- **IDs the controller produces** are `available`:
  - ID 1 goes through the shared memory region. The descriptor gives its
    `memory_key` and, for one of the two buffers, `memory_size_bytes` and
    `num_rows`, computed from `shm.size_bytes` and the row size.
  - The other produced IDs are inline (`protocolData`, keyword = the JSON key).
- **Every other ID** is `unavailable`, with no delivery.

| Encoding | `ranFunctionData` bytes |
|---|---|
| `asn1` | APER `L1KPM-RanFunctionData`, about 3 kB |
| `json` | `{"name":"L1-KPM","version":1,"description":...,"streams":[{"telemetryIdentifier":1,"stream_id":"iq_samples","data_type":"array(int16)","status":"available","delivery_method":{...}}, ...]}`, about 10 kB |

A JSON setup response carries this object nested as JSON
([wineslab/libe3#118](https://github.com/wineslab/libe3/pull/118), libe3 0.2.6 and
later). libe3 0.2.5 and older wrote a hex string of these bytes instead.

## Spectrum (RF=1)

The grammar, `src/e3sm/asn/e3sm_spectrum.asn`, is OAI's gNB Spectrum Service
Model, copied unchanged from its
`openair2/E3AP/service_models/spectrum_sm/MESSAGES/ASN1/V1/e3sm_spectrum.asn`
(commit c2fc976521). It is the grammar the adaptive_cpu dApp speaks with OAI's
gNB, so the same dApp works with both. Compared with the E2SM-DAPP bridge's copy
it adds the cell configuration indication, the sensing reservation and capture
PUSCH slot controls, and an extensible `Spectrum-PRBBlacklistReport`; the
controller relays reports without decoding them.

One section at the end is the controller's own: `Spectrum-IQDataIndication`, the
indication of the **obsolete** eCPRI IQ path (the `ecpri_iq_samples` codelet). Its
bytes are unchanged from the previous grammar, and it goes away with that path.

What the controller encodes and decodes itself:

| Message | APER (`asn1`) | JSON (`json`) |
|---|---|---|
| RAN function data | `Spectrum-RanFunctionData` | `{"name":"spectrum_sm","version":1,"description":"..."}` |
| dApp control (id 1, PRB blacklist) | `Spectrum-DAppControlData` | `{"controlType":"prbBlacklist","controlPayload":{"prbBlacklistControl":{"blacklistedPRBs":[...]}}}`, as OAI's gNB takes it |
| Outcome of an xApp control | `Spectrum-ApplyOutcomeData` | the same APER, as OAI's gNB sends it |
| IQ indication (legacy) | `Spectrum-IQDataIndication` | not sent |

The other alternatives of `Spectrum-DAppControlPayload` (a sensing policy,
sensing slot reservation or capture PUSCH slots) are refused with a NACK. With
`prb_block.enabled` the PRB blacklist is applied in the gNB's scheduler, as OAI
applies it: every data allocation avoids the listed PRBs in every slot, UL and
DL, until the next control replaces the list, and an empty list clears it. The
ACK follows once the block is in the gNB. See
[Usage](usage.md#blocking-the-prbs-a-dapp-detected-prb_block) and
[Known limitations](known-limitations.md#prb-block-data-channels-only).

`Spectrum-SensingPolicyControl` has a BOOLEAN, and libe3 ships no BOOLEAN runtime,
so `src/e3sm/asn/CMakeLists.txt` compiles asn1c's own (only while libe3 has none).
It generates the types with libe3's codec set (`-no-gen-BER -no-gen-JER
-no-gen-OER`), because libe3's `asn_config.h` decides the layout of every type
table.

## E2SM-DAPP at a glance

The gNB's E2SM-DAPP service model (RAN function 255) connects xApps and dApps:
dApp reports go up to the xApps, and xApp controls come down to the dApps. Every
E2 message passes through the near-RT RIC, and everything between the gNB and
the E3Controller through a jbpf codelet. The next two sections have the details.

```mermaid
sequenceDiagram
    participant X as xApp
    participant G as gNB
    participant C as E3Controller
    participant D as dApp

    G->>X: E2 Setup, RAN function 255
    D->>C: E3 Setup and Subscription

    Note over X,D: dApp reports
    X->>G: RIC Subscription
    G->>C: an xApp is listening
    D->>C: E3-DAppReport
    C->>G: report
    G->>X: RIC Indication (dApp id, sequence id S, report)

    Note over X,D: xApp controls
    X->>G: RIC Control Request (dApp id, S, control)
    G->>C: control
    C->>D: E3-XAppControlAction (S)
    D->>C: E3-DAppControlAction, PRB block (S)
    C->>G: PRB block
    G->>C: on air (SFN, slot)
    C->>G: outcome
    G->>X: RIC Control Acknowledge (S, outcome)
```

The xApp's control names the dApp and the sequence id S of the report it
answers. The gNB acknowledges the control once the PRB block is on air, with an
outcome that says when the block was installed and when it went on air; with no
outcome within 150 ms, it acknowledges without one.

## dApp reports to an xApp (E2SM-DAPP)

A dApp's `E3-DAppReport`, for example the PRBs where it detected an incumbent, is
passed on to the gNB, whose E2SM-DAPP service model (RAN function 255) sends it to
the subscribed xApps. On OAI the gNB's own E3 agent does this. Here the E3 agent
is a separate process, so the report goes through a codelet: `DAppReportRelay`
(`src/e3sm/dapp_report_relay.*`) loads `dapp_report_relay` into the gNB with the
first report and sends it the reports as control input, and ocudu's bridge
(`ocudu_janus/e3_dapp/`) takes them from there.

Nobody decodes the report on the way. The xApp decodes it with the service model
of the report's RAN function, in the encoding of the dApp's E3 link: a Spectrum
report on an ASN.1 link is APER `Spectrum-DAppReportData`. A JSON link nests
`reportData` as a JSON object or array, like `ranFunctionData` above, so the xApp
gets that JSON text.

The controller forwards reports only while an xApp is subscribed, which the
codelet tells it, and drops them otherwise (`no_xapp`). The dApp is not told and
keeps reporting, as with OAI. `dapp_reports.enabled: false` turns the relay off.

The codelet's [README](../codelets/dapp_report_relay/README.md) has the whole
path, the contract with ocudu, the configuration and the counters on both sides.

## xApp controls to a dApp (E2SM-DAPP)

The other way round, an xApp sends a RIC Control Request for a dApp, and the gNB
answers with a RIC Control Acknowledge once the dApp's PRB block is on air, as
OAI's gNB does:

1. ocudu's bridge fires the hook `e3_dapp_xapp_control`, and the codelet
   `xapp_control_relay/xapp_control_forward` copies the control to
   `XAppControlRelay` (`src/e3sm/xapp_control_relay.*`).
2. The relay sends it to the dApp as an `E3-XAppControlAction`, with the
   control's sequence id. An unknown dApp gets no control, and the gNB an
   outcome saying nothing was applied, at once.
3. The dApp answers with a PRB blacklist control carrying the same sequence id.
   `E3SMSpectrum` and `PrbBlockRelay` handle it as any other, and once the
   block's first slot is reported, build the outcome: an APER
   `Spectrum-ApplyOutcomeData` with when the block was accepted
   (`installedTimestamp`) and went on air (`onAirTimestamp`, SFN, slot), all
   CLOCK_REALTIME. A block replaced before it reached the air carries only
   `installedTimestamp`; a refused one, no outcome
   (`src/e3sm/xapp_control_outcome.h`).
4. The codelet `xapp_control_relay/xapp_control_outcome` hands the outcome to
   the bridge, and the gNB sends the RIC Control Acknowledge. The RAN takes the
   outcome's time once: the acknowledge carries the timestamp of the
   `Spectrum-ApplyOutcomeData`, or the gNB's own time when there is none. The
   gNB sends an acknowledge without an outcome when nothing comes back within
   150 ms.

The codelets load and unload together with `prb_block`, on the first and last
RF=1 subscription, since the PRB block is the only control a dApp can apply.
Without them the gNB acknowledges every control at once, as not applied. On a
JSON E3 link libe3 carries only JSON control data: an xApp control in another
encoding does not reach the dApp, and the gNB answers it at the timeout. See the
codeletset's [README](../codelets/xapp_control_relay/README.md).

## Adding a New Service Model

There are two flavours of SM, depending on what data it needs:

**Controls-only SM** (no IQ pipeline subscription) — declares `telemetry_ids() = {}`:
1. Extend `libe3::ServiceModel`; declare `telemetry_ids() = {}` and the relevant `control_ids()`.
2. Implement `handle_control_action()` and `ran_function_data()`.
3. Add ASN.1 types in `src/e3sm/asn/` and wrapper encoders alongside the existing ones.
4. Register in `e3_controller.cpp`:
   ```cpp
   agent.register_sm(std::make_unique<MyControlSM>(agent));
   ```

**IQ-consuming SM** — see `E3SMSpectrum` (RF=1) and `E3SMLayer1` (RF=2):
1. Same `libe3::ServiceModel` extension, but with `telemetry_ids() = {1}`.
2. Take a pipeline reference in your constructor — `IqPipeline&` (per-section,
   BFP-decompressed `ecpri_iq_samples` → `DecompressedSample`) or `SlotIqPipeline&`
   (per-slot `uplink_slot_samples` → `SlotSample`). Add a new pipeline if your
   codelet emits a different stream.
3. In `init()`, register the consumer: `pipeline.register_consumer([this](const auto& s){ on_sample(s); });`. Doing this in `init()` (one-shot at SM registration) — not `start()` — keeps the consumer wired across libe3's start/stop cycles.
4. In `start()`, call `pipeline.start()`. In `stop()`, call `pipeline.stop()`. This is what makes codelet load + worker thread *lazy*: nothing connects to LCM IPC until the first dApp subscribes to this SM.
5. Implement `on_sample()` and any per-slot/per-symbol assembly logic, then encode once in the agent's configured encoding (`agent.config().encoding`) and emit one indication per subscriber via `get_subscribers()` + `emit_outbound()`.
6. Register in `e3_controller.cpp` — no explicit start needed; libe3 calls `SM::start()` on first subscription and `SM::stop()` on last unsubscribe:
   ```cpp
   agent.register_sm(std::make_unique<MyTelemetrySM>(iq_pipeline, agent, ...));
   // … no manual start; libe3 will call it lazily on first dApp subscribe …
   ```

> **Launch order matters:** the LCM IPC socket the pipeline uses to load codelets belongs to ocudu, so it must be running before the *first dApp subscribes* (controller can boot earlier — it doesn't touch LCM IPC until then).

> **Note:** Do NOT release jbpf buffers in your SM — the pipeline that delivered the sample owns them and releases each one after the fan-out.
