# Lightbridge in RF Monitor: what is built, offline results, B210 live test

7 December 2026. Implements [LIGHTBRIDGE_UI_INTEGRATION_PLAN.md](LIGHTBRIDGE_UI_INTEGRATION_PLAN.md).
Offline qualification is complete. The live B210 test has not been run yet.

## What is built

| Part | Files |
|---|---|
| Build option `RFMON_ENABLE_LIGHTBRIDGE` (off by default; on in `build/`). Studio's decoder sources compiled into `rfmon_lb_decoder`, linked only by the worker. Maps copied to `build/lightbridge_profiles/` with `manifest.json` (SHA-256 of each map, Studio commit `936043d`, which now has no local changes) | `CMakeLists.txt` |
| Worker process: `DownlinkDecoder` + `AircraftTracker`, one segment per visit, never joined across visits, packets mapped back to their visit and device time, map hash check at start | `tools/lightbridge_worker.cpp` |
| Host monitor: admission (contiguous, device clock, 20/50 MS/s, 2.4/5.8 GHz, ≤650 ms ordinary / ≤1.05 s follow-up), one waiting visit, whole-visit shedding, priority for follow-ups, restart with backoff, stays down with the reason when maps are missing | `src/drones/lightbridge_monitor.{hpp,cpp}` |
| Aircraft state: latest value of every field, last 200 packets, positions, worker-restart and session-merge re-keying, 60 s expiry | `src/drones/lightbridge_state.hpp` |
| Evidence: `Detection.lightbridge`; a decoded aircraft is its own row, folding in the one Lightbridge link-only row whose captures hold its channel; **Confirmed** (model from the OSD message, else "DJI Lightbridge aircraft (model pending)"); band-bar point mark; drone tracks; grouping (decoded vs link-only = likely same drone, two decoded = different) | `evidence_claims.hpp`, `model_verdict.hpp`, `band_bar.hpp`, `drone_tracks.hpp`, `drones_page.cpp` |
| Drones page details (right): live line (pkt/s, last packet), **Follow this aircraft**, telemetry cards (position, height, speed, attitude, battery, flight, gimbal, home, camera), each with its own age and highlighted for 1 s on change; positions sketch; all fields (raw ones hidden by default); **decoded packets list: click one for its fields, CRC status, burst quality and bytes** | `drones_page.{hpp,cpp}` |
| Follow-up visits: 500 ms, centred 5 MHz off a decoded channel (search around the link at 20 MS/s), ≤25 % of receiver time, 50 % while following, link-only searches give up after 6 visits and rest 120 s. DroneID follow-ups no longer open on Lightbridge links | `lightbridge_followup.hpp`, `lightbridge_followup_wiring.hpp`, `droneid_followup_wiring.hpp`, `scanner.{hpp,cpp}` |
| App wiring, Diagnostics lines, live-check flags | `main.cpp`, `tools/coordinated_live_check.cpp` |

The base wideband dwell stays at **160 ms** (results below).

## Offline results (all pass)

Raw outputs: [lightbridge-offline-results/](lightbridge-offline-results/). Re-run with
`tools/lightbridge_offline_tests.py build OUT` (about 40 min) and `ctest` (100 tests).

**Parity with Studio, continuous decode (packet bytes, time to 1 ms, decoded fields):**

| Recording | Studio | Worker | Matched |
|---|---:|---:|---:|
| P4 Pro 5.8 GHz QPSK key 0xd3, 20 s | 208 | 208 | 208 |
| P4 Pro 2.4 GHz auto channel, 20 s | 114 | 114 | 114 |
| P4 Pro 2.4 GHz ch 13, 20 s | 0 | 0 | (none in either) |
| P4 2.4 GHz 16-QAM plaintext, 20 s | 1389 | 1389 | 1389 |
| Inspire 2 2.4 / 5.8 GHz (Tampere) | 99 / 53 | 99 / 53 | all |
| P4 Pro+ 2.4 GHz, M210 5.8 GHz (Tampere) | 23 / 12 | 23 / 12 | all |
| 50 MS/s synthetic, P4 + P4 Pro 21 MHz apart, 10 s | 806 | 806 | 806 |

**Parity, separate visits** (Studio decoding each segment alone vs worker visits): 10×168 ms 108/108,
10×512 ms 361/361.

**Dwell yield** (visits 2 s apart, 3 start offsets; ratio to continuous packets per observed second):

| Visit | P4 Pro 5.8 | P4 2.4 | 50 MS/s two aircraft | P4: visits with an OSD (position) message |
|---|---|---|---|---|
| 160 ms | 0.71–1.19 | 0.74–1.13 | 0.65–1.29 | 13–18 of 30 |
| 250 ms | 0.68–1.10 | 0.79–1.13 | 0.75–1.11 | 16–21 of 30 |
| 500 ms | 0.87–1.01 | 0.90–1.01 | 0.91–1.02 | 23–28 of 30 |
| 1000 ms | 0.97–1.06 | 0.97–1.01 | 0.97–1.05 | 28–30 of 30 |

Short visits lose about 10 % of packets per observed second. The difference that matters is
how often position arrives: about half of 160 ms visits carry it, nearly all 500 ms ones do. So:
160 ms base dwell (other bands unchanged), 500 ms follow-ups for decoded aircraft. The P4 Pro
recordings contain no OSD message at all, so that aircraft stays "model pending" in them.

**Negative controls, zero packets:** X310 no-drone background 520 s (1048 captures), B210
no-drone background 17 s, X310 mixed non-drone scene 189 s, Mini 2 OcuSync 2 captures, Gaussian
noise at 20 and 50 MS/s on both bands. The decoder read no burst in any of them.

**Robustness:** 48 MS/s refused and counted; a NaN drops only its visit; reconnect every 3
visits recreates the decoder with no packet loss (47/47); missing maps and an altered map are
refused with the reason; without the QPSK/64-QAM maps the worker runs and marks them unavailable.

**Through the real Scanner** (`test_lightbridge_scanner`: coordinated 50 MS/s, GUI schedule,
playback radio): both aircraft decoded on their channels with their keys, two Confirmed rows,
follow-ups 5 MHz above each channel at 23 % of receiver time, every slot kept running, no
overflow, following = 7 visits in 8 cycles. Worker peak 502 MB.

**Cost:** 20 MS/s 0.3× real time; 50 MS/s with two aircraft 0.84× real time at 4 threads
(1.28× at 2, hence 4 by default). The observer's copy into the queue: 26 ms for a 168 ms and
86 ms for a 508 ms 50 MS/s capture (on the processing lane; the native DroneID path copies the
same visits). The GUI app starts the worker and it exits with the app.

## B210 live test (next)

Receive only. Run from `coordinated-wideband/`, an authorized Lightbridge aircraft (P4 / P4 Pro)
linked and on, the B210 connected, nothing else using it. Each run 10 minutes.

```bash
mkdir -p live-lb
# 1. A/B at the GUI's 50 MS/s: Lightbridge off, then on (packets logged), then following.
build/coordinated_live_check --device b210 --seconds 600 --no-lightbridge --json live-lb/off-50.json | tee live-lb/off-50.log
build/coordinated_live_check --device b210 --seconds 600 --json live-lb/on-50.json --lightbridge-log live-lb/on-50.ndjson | tee live-lb/on-50.log
build/coordinated_live_check --device b210 --seconds 300 --follow-lightbridge --json live-lb/follow-50.json --lightbridge-log live-lb/follow-50.ndjson | tee live-lb/follow-50.log
# 2. 20 MS/s (decoder reach +-3 MHz; follow-ups search around the link).
build/coordinated_live_check --device b210 --rate 20e6 --seconds 600 --json live-lb/on-20.json --lightbridge-log live-lb/on-20.ndjson | tee live-lb/on-20.log
# 3. Negative: aircraft and controller off.
build/coordinated_live_check --device b210 --seconds 600 --json live-lb/negative-50.json | tee live-lb/negative-50.log
# 4. The GUI: Drones page, select the aircraft, check the telemetry updates; click packets; Follow.
./run-wideband.sh
```

What to compare (`lightbridge` and the existing sections of each JSON):

- Lightbridge rows Confirmed with the right model; channel matches the aircraft; `telemetry` sane.
- `refresh` → OSD median gap: expect about 2 s normally, about 1–1.5 s while following.
- On vs off: no extra `overflows`, native DroneID drops, Wi-Fi lane drops or BLE/LoRa loss;
  median and p95 cycle time within 5 % when no aircraft is present.
- `skipped_busy` low, `restarts` 0, `unmapped` 0, `worker_peak_mb` and `max_copy_ms` recorded.
- Negative run: zero Lightbridge packets and no follow-up that does not give up.
