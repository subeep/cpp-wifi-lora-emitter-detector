# Lightbridge decoding in the Drones page: integration plan

**Status:** implemented and qualified offline; see [LIGHTBRIDGE_STATUS.md](LIGHTBRIDGE_STATUS.md) for results
and the B210 live-test procedure. Decisions taken: Confirmed before the model arrives, 500 ms follow-ups,
Follow capped at 50 %, 160 ms base dwell kept.

7 December 2026 · Builds on [LIGHTBRIDGE_INTEGRATION.md](LIGHTBRIDGE_INTEGRATION.md) (worker isolation, IPC,
safety and release criteria still apply). This document adds the scheduling change, the Confirmed row and
the live telemetry panel.

## Goal

1. A CRC-valid Lightbridge downlink packet produces a **Confirmed** drone row on the Drones page, just like
   a readable OcuSync 1/2/3 DroneID packet does today.
2. Selecting that row shows the aircraft's **live telemetry on the right** (position sketch, height, speed,
   attitude, battery, GPS, home point, gimbal, flight state). The panel updates as new packets arrive.
3. The panel also lists the aircraft's **decoded packets**. Clicking one shows its decoded fields and bytes.
4. Lightbridge visits get **more dwell time** so packets and telemetry arrive often enough to be useful,
   without slowing every other band.

## What the source gives us

From `lightbridge_studio` (`downlink.hpp`, `downlink_fields.cpp`, `aircraft.hpp`):

- Each emitted packet already carries: message label and summary, an ordered `fields` list
  (name, value, unit, byte offset, confidence `verified` / `plausible` / `raw`), sequence, CRC flags, and a
  `radio` block (channel_hz, rx_center_hz, modulation, telemetry_key, carrier offset, burst sample).
- Decoded messages: 09/01 OSD (model / product type, lat, lon, height, velocity x/y/z, pitch/roll/yaw,
  satellites, FC state, no-RC flag, go-home reason, motor time), 09/02 home point, 05/06 battery
  (charge, V, A, mAh, cells, temperature, cycles), 03/51 FC battery and flight-time estimates, 04/05 gimbal,
  02/80 camera / SD, 09/00 per-power-on session ID, 0a/0e vision text, plus several raw-status messages.
- `lb::AircraftTracker` already groups packets into aircraft by channel, telemetry XOR key and session ID,
  labels them with the model once 09/01 arrives, and keeps the latest value of every field.
- There is **no aircraft serial number** in the downlink. Identity is session ID + telemetry key + channel.

## Design overview

```
Scanner IQ observer ──copy/shared ref──▶ LightbridgeMonitor (host) ──pipe──▶ lightbridge_worker (child)
        ▲                                     │   ▲                         lb::DownlinkDecoder
        │ follow-up visits                    │   └── NDJSON events ◀────── lb::AircraftTracker
 LightbridgeFollowup ◀── link timing (32.8kHz) │
                     ◀── packets / channels ───┘
                                              ▼
                           drone_claims::detections()  → Detection.lightbridge
                                              ▼
                     drones_page: Confirmed row + telemetry panel + packet list
```

The decoder and tracker run **in the worker process**, as planned before. The host never links Studio code.
It keeps only the aircraft state and recent packets it receives as compact events.

## Part A: dwell time and scheduling

### Current timing (50 MS/s GUI default)

| Item | Value |
|---|---|
| Wideband visit | 160 ms dwell + 8 ms pre-roll + 20 ms settle |
| Cycle | LoRa ≈0.54 s + 3 wideband visits ≈0.56 s ≈ **1.1 s** |
| Revisit of one 2.4 GHz window | every 3 cycles ≈ 3.3 s; 5.8 GHz every 4 ≈ 4.4 s |
| Lightbridge in one visit | ≈ 12 downlink bursts (14 ms frame); Studio normally decodes ~500 ms windows |

### Options considered

| Option | Cycle | Revisit 2.4 / 5.8 | Cost |
|---|---|---|---|
| Keep 160 ms everywhere | 1.1 s | 3.3 / 4.4 s | Lightbridge sees ~4–5% of the time; yield unknown |
| 250 ms everywhere | 1.4 s | 4.2 / 5.6 s | +27% revisit for Wi-Fi, BLE, LoRa share drops; 102 MB/visit |
| 500 ms everywhere | 2.1 s | 6.4 / 8.5 s | Doubles revisit for every band; 203 MB/visit |
| **160 ms base + Lightbridge follow-up of 500 ms when a link is seen** | 1.1 s idle, ≈1.6 s with one aircraft | unchanged when idle | Cost only while a Lightbridge aircraft is present |

### Decision

- **Lightbridge follow-up visits (main change).** Add `src/drones/lightbridge_followup.hpp`, modelled on
  `droneid_followup.hpp` (same plan()/share-credit design, same scanner hook):
  - Opens when the symbol-timing monitor reports a `32.8kHz` (Lightbridge) link, or when a Lightbridge
    packet or burst candidate is reported. Stays open while sightings continue (hold 30 s), cools down
    after it times out.
  - Visit centre: the decoded `channel_hz` once known; before that, the burst-gate offset reported by the
    worker; before that, the centre of the visit that saw the link. At 50 MS/s (reach ±15.27 MHz) this
    always covers the link. At 20 MS/s (reach ±3 MHz) the centred follow-up is what makes decoding work.
  - Defaults: dwell **500 ms** (range 200–1000 ms), share cap **25%** of scanner time, shared with the
    DroneID follow-up so both together never exceed 40%.
  - Classified as `VisitKind::DroneOnly` follow-up so the Wi-Fi primary decoder and native DroneID worker
    treat it as they do today.
  - **Stop opening DroneID follow-ups for `32.8kHz` links.** Lightbridge has no DroneID, so those visits
    are wasted today. They go to the Lightbridge follow-up instead.
- **"Follow this aircraft" button** in the telemetry panel. While on, the share cap rises to 50% and the
  follow-up repeats every cycle on that aircraft's channel. This gives telemetry updates about every 1–1.5 s.
  It turns off automatically when the aircraft is lost for 30 s, or when the user turns it off.
- **Base wideband dwell:** stays 160 ms by default. It is already editable per slot in the Coordinated
  panel. Change the default only if the Part B replay shows that 250 ms gives clearly more packets per
  observed second than the follow-up alone.
- **Limits:** 500 ms at 50 MS/s FC32 = 203 MB per visit (below `MAX_VISIT_IQ_BYTES` 512 MB). The Lightbridge
  queue holds one active + one waiting visit. Shared immutable capture ownership becomes **required**,
  not optional, before 500 ms follow-ups ship, so a 203 MB capture is not copied per consumer.

Expected telemetry freshness with one aircraft: ≈ every 1.6–2 s in normal mode; ≈ 1–1.5 s with
"Follow this aircraft". It updates in steps, not continuously, because the radio is time-shared. The
panel says this.

## Part B: worker and host monitor

As in the earlier doc (steps 1–2), plus these specifics:

**Worker (`tools/lightbridge_worker.cpp`)**: owns `lb::DownlinkDecoder` and `lb::AircraftTracker`. Emits
newline-delimited JSON, protocol `lightbridge-worker-v1`:

| Event | Content |
|---|---|
| `packet` | seq, aircraft_id, visit ref (run, session, capture_seq), device time of first sample, channel_hz, rx_center_hz, modulation, key, carrier offset, command set/id, label, summary, `fields[]` (name, value, unit, confidence), CRC flags, length; `hex` only when the UI asks for packet bytes (see below) |
| `aircraft` | id, label, model, product code, session, key, channel, modulation, first/last device time, packet count, rate (pkt/s) |
| `merge` | old id → surviving id (session merge) |
| `burst` | channel estimate for bursts that did not yield packets, for follow-up centring only |
| `stats` | visits accepted/skipped by reason, samples, queue age, processing ms, maps loaded, errors |

Packet bytes: keep `hex` in the event (≤ ~300 B per packet). The host stores it only in the in-memory packet
ring for the packet-detail view and never writes it to routine logs.

**Host (`src/drones/lightbridge_monitor.{hpp,cpp}`)**: process supervision copied from the native worker,
plus a state model the page reads through `snapshot()`:

```cpp
struct LbField { std::string message, name, unit, value_text, confidence; double value{}; bool numeric{};
                 Clock::time_point observed; };
struct LbPacket { uint64_t seq; Clock::time_point observed; double channel_hz; std::string modulation,
                  label, summary, hex; int key; std::vector<LbField> fields; };
struct LbAircraft {
    std::string row_id;            // "lightbridge:<session>" or "lightbridge:key<k>@<MHz>" until a session arrives
    std::string label, model, session; int product_code{-1}, key{-1};
    double channel_hz{}, carrier_offset_hz{}, rate_pps{}; std::string modulation;
    Clock::time_point first, last; uint64_t packets{};
    std::vector<std::string> field_order; std::map<std::string, LbField> fields;  // latest per field
    std::deque<LbPacket> recent;   // newest last, capped at 200
    ReportedPositions positions;   // aircraft (09/01 with a fix) and home (09/02), reused by draw_positions
};
```

- Field observation time comes from the packet's original visit (device time → wall clock), never "now".
- The aircraft is held for `packet_lifetime` (60 s) after its last packet. Merges and worker restarts
  re-key by session ID so the row does not flicker or duplicate.
- A `version` counter increments on each change so the page can show "updated" highlights cheaply.

**Exit check (offline, before any UI)**: replay Studio's recordings through the worker in 160, 250 and
500 ms segments. Compare packets and fields to Studio. Record packets per observed second and per-field
update intervals. These numbers decide the base-dwell question above.

## Part C: evidence model (`evidence_claims.hpp`, `model_verdict.hpp`)

- Add `std::optional<LightbridgeEvidence> lightbridge` to `Detection` (aircraft snapshot + recent packets).
- `detections()` takes the Lightbridge aircraft list and creates a row per aircraft (id `row_id` above).
  If exactly one link-only `32.8kHz` link cluster covers the aircraft's channel within the link lifetime,
  attach that link's timing to the same row (as packets are folded into links today). Otherwise the link
  row stays separate and `group_rows` relates them (next point).
- `group_rows`: a Lightbridge packet row and a Lightbridge link-only row on the same channel within 45 s
  → **Likely same drone**. Different session IDs or keys → **Probably not**. A Lightbridge aircraft and a
  readable OcuSync DroneID model → **Probably not** (the existing `model_rules_out` rule extended).
- `verdict()`: new first branch:
  - CRC-valid Lightbridge packets **and** a product type in the table → **Confirmed**, model = product
    name (e.g. "Phantom 4 Pro"), link "Lightbridge", basis "Lightbridge downlink telemetry names the model
    (CRC-checked, self-reported)".
  - CRC-valid packets but no 09/01 yet → **Confirmed**, model "DJI Lightbridge aircraft (model pending)",
    basis "Lightbridge downlink packets decoded; model not yet reported". *(Decision point: the alternative
    is to keep it at Family until the model arrives. Recommended: Confirmed, because a CRC-valid downlink
    packet proves a Lightbridge aircraft is present. 09/01 arrives within seconds in practice.)*
  - Product code not in table → Unknown with the code, as for DroneID.
- `evidence_kinds`: add `"Lightbridge"`. Tier help text for Confirmed is extended to mention Lightbridge.
- `drone_tracks` / alerts: a Lightbridge row opens a track and an alert like a DroneID row does.

## Part D: Drones page UI (`src/drones_page.cpp`)

**Table row** (no layout change): Level badge **Confirmed**; Model "Phantom 4 Pro · Lightbridge"; Identity
"Session 1a2b3c… · key 0xd3" (or "plaintext"); Band "2.4 GHz · 2441.5 MHz"; Evidence "Link · Lightbridge".

**Band bar**: a packet-style mark at `channel_hz`, labelled like OcuSync rows ("D1 Phantom 4 Pro LB · 2441.5").

**Details panel (right side)** for a row with `lightbridge`. The existing sections stay; these are added
in this order:

1. Header (existing): tier badge, model, basis. Plus a live line: `● Live · 3.4 pkt/s · last packet 1.2 s ago`
   (green ≤ 5 s, amber ≤ 30 s, grey after). A **Follow this aircraft** toggle sits beside it (Part A).
2. **Telemetry** cards in a 2-column grid. Each card shows its value and its own age, and flashes briefly
   when its value changes:
   | Card | Fields |
   |---|---|
   | Position | lat, lon, satellites, "no fix" when 0,0 |
   | Height | height (m), ultrasonic height |
   | Speed | ground speed √(vx²+vy²), vertical speed, vx/vy/vz on hover |
   | Attitude | pitch / roll / yaw |
   | Battery | charge %, pack V, current A, temperature; cells on hover |
   | Flight | FC state, no-RC flag, go-home reason, flight / go-home / land time |
   | Gimbal | pitch / roll / yaw, mode |
   | Camera | photo / recording, SD free |
   Cards with no data yet show "—" and stay out of the way.
3. **Reported positions** (existing `draw_positions`): aircraft and home from `LbAircraft::positions`,
   so the sketch works exactly as for OcuSync DroneID.
4. **All fields** (collapsible table): every latest field with message, value, unit, confidence and age.
   `raw` confidence fields are grey and hidden by default behind a "show raw" checkbox.
5. **Decoded packets** (collapsible, newest first, up to 200): time, message, summary, channel, modulation.
   Clicking a packet opens its detail below the list: all decoded fields, CRC status, sequence, key,
   burst/modulation quality, and hex bytes (copyable). The selection is held in `State` by packet seq and
   stays put while new packets arrive; a "jump to newest" button returns to the top.
6. **Signal and identity** (existing table) gains: Lightbridge channel, modulation, telemetry key, session ID,
   carrier offset, packets total.
7. **Copy details** includes the latest telemetry summary line.

Refresh: the page already redraws every frame. The panel reads `LightbridgeMonitor::snapshot()` (cheap copy
under a mutex, rebuilt only when `version` changed). No extra threads in the GUI.

**Diagnostics tab**: worker state, maps loaded, input rate, visits offered/accepted/skipped, queue age,
processing time, packets, duplicates, errors, restarts, follow-up status (open bands, share used).

## Implementation order and exit checks

| # | Work | Exit check |
|---|---|---|
| 0 | Snapshot `coordinated-wideband` in git; record Studio commit + diff + map hashes | Clean tree, manifest written |
| 1 | CMake option `RFMON_ENABLE_LIGHTBRIDGE`, Studio library import, map manifest | Builds on and off; missing maps disable cleanly |
| 2 | `lightbridge_worker` + replay tool | Packet parity with Studio on identical segments; 160/250/500 ms yield table |
| 3 | `LightbridgeMonitor` + tests (events, merge, expiry, restart re-key, packet ring cap) | Unit tests pass |
| 4 | Evidence: `Detection.lightbridge`, verdict, grouping, kinds, tracks | New tests in drone claims / drones page helpers |
| 5 | UI: row, band-bar mark, telemetry cards, fields, packet list + detail, diagnostics | GUI smoke test with a recorded-IQ replay feeding the monitor |
| 6 | Shared capture ownership in the IQ observer path | No extra copy per consumer; memory measured |
| 7 | `LightbridgeFollowup` + scanner hook + DroneID follow-up no longer opening on 32.8 kHz + Follow button | Schedule tests: share caps, centring, cooldown; idle cycle unchanged |
| 8 | Live: B210 at 50 and 20 MS/s with an authorized Lightbridge source, then a negative run | Release criteria from the earlier doc; telemetry update interval measured |

Steps 3–5 can be developed against the replay tool, before anything changes in the live schedule.

## Open decisions

1. Confirmed before the model byte arrives (recommended) or Family until 09/01.
2. Follow-up dwell default 500 ms (recommended) vs 1 s (higher yield, 403 MB per visit, longer gaps elsewhere).
3. Whether "Follow this aircraft" may exceed 50% share (it delays LoRa and Wi-Fi visits).
4. Redistribution of the three map files outside this machine (needed before bundling).
