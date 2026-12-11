# Lightbridge integration for RF Monitor

7 December 2026 · Proposed implementation in `/home/sudeep/Documents/newrocktest-cpp/coordinated-wideband`

## Decision

Add Lightbridge downlink as a separate, optional C++ worker alongside the existing native DJI/O4 worker. Feed it the same receive-only captures. Keep the scanner in charge of the radio, schedule and timestamps. Start with recorded IQ, then run in the background with diagnostics only, then enable evidence on the Drones page. Keep the existing 20 and 50 MS/s schedules unchanged until the comparison tests justify a change.

**First deliverable:** a repeatable offline test that sends the same recording through Lightbridge Studio and the new RF Monitor worker, compares packet events, and measures how much is lost when the recording is split into the GUI's actual visits. This resolves the biggest uncertainty before changing live behavior.

## What is already available

- The source is [Lightbridge Studio](/home/sudeep/Music/lb_decode/apps/lightbridge_studio), a C++17 project with an existing `lb_decoder` library. The local checkout is at `0948cae` with uncommitted changes in 11 Studio files, including the wideband implementation. Record the commit, local diff and map hashes together. A checkout of HEAD alone may omit required work. Do not modify the source checkout.
- A clean Release build in a temporary directory with `LB_BUILD_GUI=OFF` and `LB_ENABLE_UHD=OFF` passed [all seven standalone tests](lightbridge-offline-tests.txt). This verifies the source builds here without Qt or a second radio. No integrated or live Lightbridge test has run.
- [Downlink API](/home/sudeep/Music/lb_decode/apps/lightbridge_studio/include/lb/downlink.hpp) accepts complex float IQ at 20 or 50 MS/s. At 50 MS/s it already searches multiple channels and performs its own conversion. Pass original samples. The uplink API is 20 MS/s only. Defer uplink to a separate opt-in milestone. Reject unsupported rates such as 48 MS/s visibly.
- [Studio's wideband results](/home/sudeep/Music/lb_decode/outputs/wideband_20261205/results.txt) compare synthetic 50 MS/s mixtures with 20 MS/s recordings. Individual cases recovered 87.2–100% of reference packets. Some wideband results had additional packets. Review differences in both directions. These figures do not establish live sensitivity, support for every model or performance on 168 ms visits.
- RF Monitor already has Lightbridge timing, clock consistency checks and model hints in `src/drones/symbol_timing_monitor.cpp`, `link_clock.cpp`, `evidence_claims.hpp` and `model_verdict.hpp`. A timing match and an independently checksum-validated packet answer different questions. Keep both visible.

## Implementation sequence

### 1. Isolate the dependency

Add `RFMON_ENABLE_LIGHTBRIDGE` defaulting off and a configurable `LIGHTBRIDGE_SOURCE_DIR` to the isolated CMake project. Build Studio separately with its GUI and UHD disabled, using the same compiler and C++ ABI. Import its static library for a new `lightbridge_worker` target and link FFTW3 double precision and Threads. Verify the JSON header dependency. Keep Studio's generic targets and profile staging out of the host build tree. Avoid a hard-coded runtime path into Music.

Package `downlink_slot_map.bin`, `downlink_qpsk_map.bin` and `downlink_qam64_map.bin` from Studio's profiles directory with a versioned manifest. Check hashes and loadability at startup. Missing base map disables this worker with an actionable error. Missing optional maps must visibly mark the affected modulation unavailable. Confirm redistribution rights before bundling outside the local project.

**Exit check:** build with the feature both off and on. Missing resources, worker exit or version mismatch must leave the GUI and existing decoders usable.

### 2. Implement the adapter and replay first

Use `src/drones/lightbridge_monitor.{hpp,cpp}` for queueing, lifecycle and snapshots, and `tools/lightbridge_worker.cpp` for the library adapter. Reuse the existing process supervision pattern, with a separate protocol version, queue and counters. The worker should never construct a Studio receiver or scan controller.

1. Send an explicit begin-visit record with run ID, radio session, capture sequence, continuity epoch, device time, actual sample rate, actual stream centre and total sample count. Include an ordered sample offset on each bounded FC32 block. End each visit explicitly. Check counts, finite input, framing limits and offsets before accepting data.
2. Construct `lb::DownlinkDecoder` with the actual rate, map paths and source ID. Use `consume()` with a monotonic sample timeline. Process consecutive blocks of one visit together. On retune call `flush()` before `set_center_frequency()`. Flush the final partial window at the end of an isolated visit. Use `finish()` on shutdown. Recreate the decoder on a new radio session, rate change or backwards time jump.
3. Reject incomplete or discontinuous visits in the first release. Explicitly break continuity on a queue drop, overflow, timeout or lost message. Never join samples across retunes. Preserve the library's per-channel state only within the same valid session. Cap pending result storage and expire stale source mappings.
4. Register packet, progress and log callbacks. The library can release earlier buffered results later. Resolve `radio.burst_first_sample` against a bounded source-interval index, using the original visit and device time. Never assign a delayed result to the current tuning by default. Count unmappable results and exclude them from live rows.
5. Return compact versioned events and aggregate stats. Retain a deduplication key based on session, original sample interval, channel and packet digest. Exclude raw payloads, keys and personal identifiers from routine logs.

**Exit check:** on identical input, rate, profiles and boundaries, compare packet digests, timestamps and counts with Studio. Investigate every unexplained extra, missing or duplicate event. Test two overlapping channels and delayed callbacks after a retune.

### 3. Integrate without blocking existing decoders

Attach one shared subscription at the existing IQ observer in `src/main.cpp` and mirror it in `tools/coordinated_live_check.cpp`. Read `CaptureRecord::stream_center_hz()`, not the selected Wi-Fi primary. Respect `contiguous()`, the actual rate, device clock and sample count. Skip 5 MS/s LoRa, stale sessions and unsupported input. Start with ordinary 2.4/5 GHz visits only. Explicitly exclude dedicated DroneID follow-ups using their capture classification. Do not trigger new retunes.

The observer receives a temporary IQ reference. Never retain a raw pointer. Initially reserve a bounded reusable buffer before copying and return immediately if none is available. Benchmark the copy on the Wi-Fi processing lane. If it reduces admission, use shared immutable capture ownership across consumers before enabling live mode. Keep FFT work, pipe writes and result parsing off that lane and off the GUI thread.

| Proposed starting budget | Rationale |
|---|---|
| One active and one waiting 168 ms visit | Each 50 MS/s capture has 8.4M FC32 samples or 67.2 MB. Two host buffers need 134.4 MB before worker memory. |
| Two Studio processing threads via LB_THREADS | Compare 1, 2 and 4 with the native, ML and short-range workers enabled. Set this only in the child. |
| Separate native queue | Preserve the existing 80M-sample, 16-chunk native limit. Count Lightbridge backpressure independently. |
| Whole-visit shedding | When saturated, skip the new visit, record the cause and mark the gap. Never silently truncate a visit. |

Measure total resident memory including Studio's internal buffers, IPC, maps and staging. A 1.008 s follow-up alone is 403.2 MB of FC32. Do not admit these by default. Split longer standalone streams into bounded contiguous blocks or report them unsupported until that path is tested.

### 4. Validate the actual coordinated schedule

The Studio decoder normally works on approximately 500 ms windows with overlap. Its final processing path accepts shorter buffers. The current 160 ms dwell plus 8 ms pre-roll produces only 168 ms per tuning. Test both the complete capture and the valid dwell after pre-roll, keeping the corresponding original timestamps. A successful flush does not establish equal packet yield.

The table uses Studio's approximately ±15.27 MHz channel-centre reach at 50 MS/s. It describes nominal channel-centre eligibility, excluding hardware response and interference. RF Monitor's generic spectrum display has a different usable span.

| Band | Current receiver centres in MHz | What to verify |
|---|---|---|
| 2.4 GHz | 2418.5, 2442.5, 2465.5 | Adjacent windows overlap. Channel centres near either band edge can fall outside the decoder's reach. |
| 5.1 GHz | 5172, 5208, 5242 | Both centre spacings exceed twice the decoder reach. Mark the two interior gaps in coverage calculations. |
| 5.8 GHz | 5743, 5775, 5806, 5832 | First two spacings exceed twice the reach. Test the edges separately. |
| Sub-GHz | 865.5 at 5 MS/s | No Lightbridge work. Keep LoRa unchanged. |

Compute coverage from `downlink_channel_reach_hz(actual_rate)` at runtime. At 20 MS/s reach is approximately ±3 MHz. Keep the 20 MS/s schedule and verify its coverage separately. If short visits lose too many packets, compare longer individual visits on recorded IQ first. Report yield per observed second, wall-clock revisit time and impact on all other bands before changing defaults. Never emulate a longer capture by splicing visits.

### 5. Evidence and GUI

Add a distinct Lightbridge event type in `src/drones/evidence_claims.hpp` and a read-only diagnostics section in `src/drones_page.cpp`. Drain each worker event once using a sequence cursor. Keep the existing native DroneID ingestion and O4 counters unchanged.

| Evidence | UI interpretation |
|---|---|
| Existing timing or classifier hint | Possible Lightbridge waveform. Keep existing ambiguity and clock consistency rules. |
| Burst with no validated packet | Diagnostic activity only. No new confirmed aircraft row. |
| Downlink packet passing header CRC8 and packet CRC16 | Lightbridge packet received. Show original observation time, channel, count and age. Checksums do not authenticate identity. |
| Independent Remote ID or DroneID observation | Separate evidence. Do not merge solely by time, frequency, model hint or packet count. |

Display enabled state, map availability, actual input rate, visits offered/accepted/skipped by reason, samples processed, queue age, processing time, packet count, duplicates, errors and worker restarts. Expire live indicators using observation time. Clear state on reconnect. Log aggregate counters in both GUI and live-check reports. Keep detailed telemetry interpretation and cross-session association outside the first release.

## Test and release criteria

1. **Standalone baseline.** Rebuild the exact local source, run Studio's seven tests and preserve profile hashes and replay manifests. Verify the bundled maps on a machine without the Music checkout.
2. **Recorded IQ.** Run authorized 20 MS/s reference files and Studio's synthetic 50 MS/s cases. Compare continuous, 168 ms, 160 ms and 500 ms segments at varied start offsets. Report unique reference matches, misses, extras, truncated bursts and latency by recording. Require parity with Studio for identical segmentation. Treat loss from segmentation as a separate scheduling decision.
3. **Negative controls.** Use Wi-Fi-only, BLE/Zigbee, other DJI waveforms, quiet RF, corrupt input, missing maps, gaps and timestamp resets. Require zero false packet promotions on the labelled negative set and no cross-gap assembly. Report tested duration and sample counts.
4. **Load and recovery.** Replay the December 7 visit timings, including follow-up bursts, with Lightbridge off and on. Measure native drops by cause, SDR overflows, Wi-Fi lane admission, BLE/Zigbee busy counts, LoRa processing, CPU, memory, queue age and latency. Test worker crash, stalled output, restart and GUI disconnect. Synthetic silence tests transport only.
5. **Live comparison.** Use a known authorized bench source and a separate negative run. Compare matched 20 and 50 MS/s B210 sessions with the feature off and on for at least 10 minutes per condition. Repeat independently on X310. Proposed release criteria are no additional overflows or native drops, no increasing backlog, under 5% increase in median and p95 cycle time, and at least one independently verified positive recording per claimed radio/rate. Report inconclusive positives as unverified.
6. **Rollout.** Start disabled. Enable diagnostics first, then the packet evidence panel. Disable the worker and drain or discard queued visits on rollback. Preserve all other decoder settings. Defer automatic schedule changes, uplink integration and additional protocol interpretation until separately tested.

## Reproduction

Run from the isolated project. Use a fresh temporary build directory so neither project is modified by the standalone build.

```bash
studio=/home/sudeep/Music/lb_decode/apps/lightbridge_studio
b=$(mktemp -d /tmp/lb-plan-XXXXXX)
cmake -S "$studio" -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release -DLB_BUILD_GUI=OFF -DLB_ENABLE_UHD=OFF
cmake --build "$b" -j5
ctest --test-dir "$b" --output-on-failure
```
