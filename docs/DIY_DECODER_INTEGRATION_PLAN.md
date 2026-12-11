# DIY drone links (dronedet) on the Drones page: integration plan

8 December 2026 · Proposed, revision 2. Source: `/home/sudeep/Music/diy_decoder` ("dronedet").

Revision 2 follows three instructions:
- Build and prove everything in `coordinated-wideband/` first. Main comes later.
- Every dronedet decoder must work here, and every existing RF Monitor decoder must give exactly the same
  results as before.
- A fast gate must start only the decoder a burst needs, instead of offering each burst to every decoder.

## 1. What dronedet is (short)

dronedet is a C++17 passive decoder for drone links that are not DJI.

| Family | Bands | Decoded | Tested on |
|---|---|---|---|
| FlySky AFHDS 2A | 2.4 GHz | TX/RX ID, 14 channels, failsafe, telemetry | Real FS-i6S, live |
| FrSky D8/D16/ACCESS, Futaba S-FHSS, Spektrum DSM2/X/R | 2.4 GHz | ID, channels, hop info | Synthetic |
| Toy drones (Bayang, SymaX, MJXQ, CX10, H8 3D, V2x2, KN, MT99xx, Q303, V911S, E01X, Hubsan) | 2.4 GHz | ID, sticks, trims, switches | Synthetic |
| SiK + MAVLink | 433/868/915 MHz | sysid, position, battery, mode | HackRF, live |
| ExpressLRS OTA v4, mLRS | 868/915 (mLRS also 433) MHz | UID, sticks, armed, GPS, battery, flight mode, MAVLink | Synthetic, HackRF fixture |
| TBS Crossfire 150 Hz | 868/915 MHz | identified by timing, no payload | Synthetic |
| 2.4 GHz unidentified hoppers (opt-in) | 2.4 GHz | candidates only | Synthetic |
| 5.8 GHz FPV video | 5.33–5.96 GHz | analog channel and PAL/NTSC; digital system by shape | Synthetic |
| Wi-Fi drones, MAVLink over Wi-Fi, wfb-ng / OpenHD | 2.4 / 5.8 GHz | SSID/OUI, MAVLink | Synthetic, home recordings |
| DJI link type by OFDM symbol length | 2.4 GHz | link type | Public recordings |

How its pipeline works:
1. An STFT burst extractor finds bursts.
2. A shape router checks each burst's duration and bandwidth against every protocol profile.
3. `try_decode` calls **every decoder whose profile fits, in a fixed order, until one passes its CRC**.
   Each decoder demodulates the burst itself, with its own `SyncBank`.
4. Running alongside: a LoRa scanner on all raw samples (sub-GHz), a video spectrum scanner (5.8 GHz), and
   802.11 / DJI checks on wideband bursts.

What that routing costs, from dronedet's own measurements at 30.72 MS/s:
- A burst offered to the wrong decoder costs DSM 0.28–0.31 ms, FrSky 0.42–0.43 ms and S-FHSS 0.16 ms. Toy
  decoders cost 0.10–0.5 ms.
- A burst that carries a valid sync word but fails the CRC costs 0.5–1.3 ms.
- In a FlySky-heavy window, about 95 FlySky bursts a second also fit the DSM profile and are tried as DSM.
- Every Bluetooth packet shaped like a toy burst costs a toy decode attempt.
- At 2.4 GHz the same burst can be demodulated three or four times (FrSky, Futaba, toys).

## 2. Ground rules for this integration

- **Work only in `coordinated-wideband/`.** Nothing changes in main until every check below passes there.
- **Leave the Music checkout untouched.** dronedet is not under git and is edited daily. Copy a dated snapshot
  of its engine into `coordinated-wideband/third_party/dronedet/`. Record a SHA-256 per file and the date in a
  manifest. All our changes live in our own files: the gate, the router and the worker. A refresh means a new
  snapshot plus rerunning the checks.
- **Existing decoders don't change.** The default schedule, DSP and every current decoder stay as they are.
  The only shared changes are:
  - one observer tap;
  - the IQ fan-out (§4), which the Lightbridge worker also moves to.

  Both are proven unchanged by the golden replay in §6.
- **Turn off what RF Monitor already does.** The worker doesn't run dronedet's DJI-link check, 802.11
  receivers or generic LoRa fingerprint. RF Monitor already has symbol timing, Lightbridge, DroneID, Wi-Fi and
  the LoRa page. What is worth learning from dronedet's and OnAir's DJI code goes into our native detector instead:
  [NATIVE_DJI_DETECTOR_IMPROVEMENTS.md](NATIVE_DJI_DETECTOR_IMPROVEMENTS.md).

## 3. The fast gate

**Goal:** each burst reaches at most one decoder, usually the right one. Nothing the exhaustive router would
decode may be lost.

The gate sits in our own router (`tools/diy/router.{hpp,cpp}`). It replaces `Detector`'s routing step. It uses
dronedet's public parts: `BurstExtractor`, `TrackerBank`, `IdentityTracker`, the `BurstDecoder`
implementations, `SyncBank`, `LoraScanner`, `VideoScanner`. dronedet's own `Detector` stays in the worker as
the exhaustive reference, for audits and tests.

Each stage costs less than the one after it, and each can only narrow the set of decoders a burst goes to:

| Stage | Test | Data it needs | Cost per burst (target) |
|---|---|---|---|
| **G0 Band** | Only the profiles for the visit's band and rate (`default_profiles_for`) | visit centre | none |
| **G1 Shape** | Duration and occupied bandwidth fit the profile (existing `fits`). Then drop shadows (images or spurs of a stronger burst) | the burst from the STFT | ~1 µs |
| **G2 Known link** | A confirmed link predicts its next bursts: start time ≈ last + k × slot, and frequency in its channel set or hop list (FrSky v2/ACCESS and DSMX hop lists come from the ID). A match goes **only** to that link's decoder. If it fails, the burst falls through to G3 | per-link state from decoded frames | ~1 µs |
| **G3 Channel grid** | The burst centre must sit on a family's RF channel grid, within the tolerance from its crystal error: CC2500 channel tables, 1 MHz nRF24/DSM/A7105 grids, FlySky's table. Families off the grid are dropped. BLE advertising channels are noted for G5 | the gate's channel tables | ~1 µs |
| **G4 Modulation probe** | Mix the burst head (~150–300 µs) to baseband, decimate once (CIC), run one FM discriminator, then estimate **bit rate** (transition-interval histogram) and **deviation**. Only families whose rate and deviation match survive | samples of the burst head | ~20–60 µs |
| **G5 Sync screen** | **One** shared `SyncBank`, holding every surviving family's sync words and addresses, run once at the G4 rate on the burst head. A hit names the family and goes to that decoder only. The BLE access address 0x8E89BED6 → drop as Bluetooth. No hit → no decode, but the burst still counts for rhythm detection | one demodulation | ~50–150 µs |

Bursts that are not GFSK keep their own paths:
- **Sub-GHz LoRa:** the scanner works on raw samples.
- **Crossfire:** recognised by its timing lattice (its existing `claims`).
- **SiK:** the existing rule still applies; SiK is skipped inside a LoRa packet.

**Safety net (audit mode).** The exhaustive `Detector` also runs on a sample of visits, chosen at random and
at most 1 in N, or on every visit when there is spare CPU. Its frames are compared with the gated router's:
- **gate miss:** exhaustive decoded a frame the gate did not;
- **gate extra:** the gate decoded a frame exhaustive did not.

Both are counted per family and stage, and shown in Diagnostics. Audit mode can be switched to 100 % for
testing. Any gate miss on a fixture fails the build checks.

**What makes it fast:**
- Most non-RC bursts stop at G1 or G3, where only the shape and channel grid are checked.
- A known link's bursts skip G4 and G5 entirely.
- The remaining bursts are demodulated once (G5) plus once by the chosen decoder. Today they are
  demodulated once per fitting decoder.

A later optional step would hand the G5 sync hit straight to the decoder, removing the second demodulation.
That needs a small, documented change to the snapshot's decoder interface.

**How it is tuned, on recordings only:**
- Rate and deviation classes and their tolerances come from dronedet's own profiles and test generator. They
  are then checked on the corpus: the real FS-i6S recordings, the ambient recording, and our X310 and B210
  backgrounds.
- G2 prediction tolerances start from dronedet's slot tolerances (`slot_tol_s`) and channel tables.
- Every stage threshold is chosen so the stage misses nothing on the fixture set, then widened by a stated
  margin.

## 4. Architecture

```
Scanner IQ observer ──one copy──▶ IqFanout: shared-memory visit slots (memfd, refcounted)
                                       │                           │
                          LightbridgeMonitor              DiyLinkMonitor (host)
                                       │                           │ pipe: visit refs in / NDJSON out
                             lightbridge_worker            diy_worker (child)
                                                             ├─ gated router (G0–G5) → decoders
                                                             ├─ exhaustive dronedet Detector (audit)
                                                             ├─ LoraScanner (sub-GHz) · VideoScanner (5.8 GHz)
                                                             └─ TrackerBank per band → IdentityTracker
                                                                           ▼
                                DiyState: links keyed by protocol + tx_id; latest fields, frames, positions
                                                                           ▼
                                  drone_claims::detections(…, diy_links) → Detection.diy → Drones page
```

- **Why a worker process:**
  - dronedet builds with `-march=native`, `-fcx-limited-range` and `-fopenmp-simd`;
  - most of its decoders are synthetic-only;
  - it is GPL-3.0.

  A separate process keeps all of that out of the GUI.
- **Why the fan-out:** copying a 168 ms, 50 MS/s visit for Lightbridge already takes ~26 ms on the processing
  lane. A second worker must not add a second copy. The observer copies each visit once into a free slot, or
  skips it for every consumer (counted by cause). Each worker releases the slot when it is done.
- **One `Detector` and router per (centre, rate)**, created lazily. Each band has one `TrackerBank`, so a
  hopping link seen in different 2.4 GHz windows counts as one link.
- **Timing:**
  - `apply_sweep_timing()` uses the revisit time the scanner reports for each band;
  - each visit is one segment, on device time;
  - visits are never joined;
  - a new radio session, a rate change or time going backwards resets the band.

## 5. Making every decoder reachable here

The default coordinated schedule (50 MS/s) covers:
- 2.4 GHz at 2398.5–2485.5 MHz;
- sub-GHz at 863.5–867.5 MHz;
- 5.8 GHz at about 5723–5852 MHz.

That leaves 433 MHz, 915 MHz, most of 868 MHz and the outer 5.8 GHz video channels with no visits. So that
**every** decoder can be shown to work through the Scanner, add **optional visits, off by default**:
- 433.92 MHz (5 MS/s);
- 868 MHz wide (863–870 MHz);
- 915 MHz;
- a 5.65–5.95 GHz video survey (short dwells).

They are off by default, so the default schedule and every existing decoder's input stay exactly as they are.
Whether to turn any of them on by default is a separate decision, made after measuring cycle time.

## 6. Checks

### 6.1 Golden replay: existing decoders unchanged (gates every step)

Before any change, record a **baseline** in `coordinated-wideband`:
- play fixed IQ through the real Scanner with the playback radio, at 50 and 20 MS/s;
- cover Wi-Fi, BLE/Zigbee, LoRa, DroneID/O4, Lightbridge and quiet backgrounds;
- capture every output: Wi-Fi frames, BLE/802.15.4 packets, LoRa records and headers, DroneID packets,
  symbol-timing results, link clocks, classifier outputs, Lightbridge packets, drone rows, logs.

Store sorted, hashed results.

After each step, replay the same input twice: once with DIY **off**, once with DIY **on**. Both must equal
the baseline. Anything that depends on wall-clock time is listed and checked by value, not by hash.

The existing ctest suite (100 tests) and the Lightbridge parity results must also still pass.

### 6.2 Every dronedet decoder works here

One row per family, in each of these setups:
- (a) dronedet's own `dronedet_detect` on the fixture: the reference;
- (b) our worker, exhaustive;
- (c) our worker, gated;
- (d) through the Scanner with the playback radio, at our visit geometry: 160 ms / 512 ms visits on the
  measured cycle, at 50 and 20 MS/s, with the optional visits where the band needs them.

Fixtures:
- dronedet's `txsim` synthetic files with their `.truth.json`;
- its real recordings (FS-i6S; SiK and ELRS HackRF captures);
- its corpus index.

What passes:
- (b) = (a) on the same samples;
- (c) = (b), with no gate misses;
- (d) reports the decoded values in the truth file, and confirms each link within a stated number of cycles
  (to be measured).

Families with no real recording are marked **synthetic-only** on the page and in the docs.

### 6.3 No false links

Zero decoded links on:
- our X310 no-drone background (520 s);
- the B210 background;
- the mixed non-drone scene;
- the DJI recordings (Mini 2, P4 / P4 Pro, Inspire 2);
- dronedet's ambient and home recordings.

dronedet's own false-decode checks (`rc24_check`, `toys_check`) must also pass, built from the snapshot.

### 6.4 Gate efficiency

For each recording, per stage:
- bursts in and out;
- decode attempts per burst;
- µs per burst;
- worker real-time factor, exhaustive vs gated;
- gate misses and extras.

Target: no misses. The worker's load at the default schedule should be well under one core-equivalent, and
the gated router should beat the exhaustive one by the measured factor. No speed-up is promised before it is
measured.

### 6.5 Load with everything on

Run all workers together: native DroneID, ML, Lightbridge, short range, dronedet. Compare against DIY off:
- no extra overflows or drops;
- no lost Wi-Fi lane admissions;
- median and p95 cycle time within 5 %.

### 6.6 Live

Use the FS-i6S over the air on the B210 and the X310, at 50 MS/s, 10 minutes each. Pass means:
- a decoded link row with its TX ID;
- the sticks move in the details panel;
- the gate audit shows 0 misses.

Then repeat with the radio off as a negative run. Other families are reported unverified until there is gear
(SiK pair, ELRS on the conducted path, a toy drone, an analog VTX into a load).

## 7. Drones page (after 6.2 passes offline)

No new page and no new tab. The decoders feed the same `map<id, Detection>` the DJI and Lightbridge paths
feed, through a new `Detection.diy` field. From there they go through the same `model_verdict` →
`group_rows` → `DroneTracks` → table and details path. The page only learns two new tiers, new evidence
kinds and one generic card component.

Two tiers, so a row always says how it was found:
- **Decoded link**: packets passed the protocol's CRC. The protocol and the ID are certain.
- **Detected link**: the link was recognised by its shape and rhythm (hop period, burst length, bit rate,
  channel grid) but no packet decoded: too weak, cut by the dwell, or a protocol we only identify
  (Crossfire, video). The protocol is a match, not a proof, and there is no ID.
This mirrors the DJI side, where a timing group without DroneID is a Family row, not Confirmed.

### 7.1 What becomes a row

| Source | Becomes | Where |
|---|---|---|
| CRC-valid packets from one transmitter (≥ 3 packets, ≥ 2 visits) | Table row, tier "Decoded link" | Drones table |
| Known protocol's rhythm matched on ≥ 3 visits, no CRC (includes Crossfire, which is identify-only) | Table row, tier "Detected link" | Drones table |
| Video emitter (analog FM line/sync shape or a digital-video signature) | Table row, tier "Detected link" | Drones table |
| A Detected link that later decodes | The same row moves up to "Decoded link"; it keeps its D-number | Drones table |
| Unidentified hopper (rhythm fits no known protocol) | Evidence entry, no row. Wi-Fi, Bluetooth and other hoppers would otherwise fill the table | Evidence tab, as classifier-only rows are today (decided 8 Dec 2026) |
| Single packet, or a packet that fails the second check | Nothing shown; counted | Diagnostics only |

### 7.2 Table columns (existing 7 columns, no new ones)

| Column | What a decoded link shows |
|---|---|
| Level | **"Decoded link"** (ranked after Likely, before Family) or **"Detected link"** (ranked after Family, before Reported) |
| Drone | D-number from `group_rows` (grouping rules below) |
| Model | Protocol text: "FPV link (ExpressLRS 2.4)", "Toy drone (Bayang)", "RC transmitter (FlySky AFHDS 2A), vehicle unknown", "FPV video transmitter (R5)". A MAVLink vehicle type is shown with "(self-reported)" |
| Identity | Protocol's own ID: tx_id, ELRS UID tail, DSM mfg_id, MAVLink sysid. "—" for Detected links and video |
| Band | Hop span ("2400–2480") or the video channel frequency |
| Last seen | As today |
| Evidence | New kinds **"RC link"**, **"Video"**, **"Telemetry"** added to `evidence_kinds` after Remote ID |

### 7.3 Grouping

- Same protocol and same tx_id → one drone, certain.
- Same MAVLink sysid across SiK / mLRS / ELRS → one drone, certain.
- RC link and video emitter heard in the same cycles → separate rows, with "possibly same as Dn" under the
  Model text. They are never merged automatically.
- A DIY link never merges into a DJI or Lightbridge row.

### 7.4 Band bar

- FHSS link: a thin line across its hop span on the band's track.
- Video: a block at its channel with its occupied width.
- The tooltip gives the protocol, ID and last seen.

### 7.5 Details panel (selected row)

From top to bottom, reusing the existing `draw_details` order:

1. **Header.** Tier badge, model text and the verification badge per family: "checked on recordings
   only" until 6.6 passes for that family, then nothing.
2. **Basis line.** Decoded: "N CRC-valid packets from one transmitter in T s. This proves a transmitter,
   not a drone." Detected: "Hop rhythm and bit rate match ExpressLRS 250 Hz on N visits; no packet
   decoded." A Detected row shows only the facts; there are no sticks, telemetry or packets to show.
3. **Signal and identity** (`key_value` table): protocol and version, identity, packet rate and period,
   hopping (channel count, span), level and SNR, visits heard / visits on band, the gate stage that
   admitted it, and audit misses for it.
4. **Sticks** (RC families that carry channels): one bar per channel in µs (1000–2000), armed state and
   failsafe flag. Hidden for families without channel data.
5. **Telemetry cards**: the Lightbridge cards become one generic component used by both. The cards shown
   are whatever the link carries: link (RSSI, LQ), battery, position (sats, alt), attitude, flight mode.
   A family without telemetry shows no cards.
6. **Position**: when GPS is decoded, it goes to the existing positions sketch and drone tracks, with
   "self-reported" on the source.
7. **Packets**: last 50 decoded packets (time, frequency, type, short summary). Click one to see its
   fields and bytes. Bytes stay in memory only.
8. **Same drone**: existing relations block, with the grouping reason.

### 7.6 Per family: what the panel can show

| Family | Identity | Facts | Sticks | Telemetry / position |
|---|---|---|---|---|
| ExpressLRS 2.4 / 900 | UID tail | rate, hop span, switch mode | yes | if telemetry on: link, battery, GPS, mode |
| Crossfire (always Detected) | — | rate, period, channels, shift (identify only) | no | no |
| FlySky AFHDS 2A | tx_id | rate, channel list | yes | RX telemetry if present |
| FrSky D8 / D16 | tx_id | rate, hop table | yes | RSSI, A1/A2 |
| DSM2 / DSMX | mfg_id | rate, channel pair | yes | no |
| Toy protocols (Bayang, etc.) | tx address | rate, channels | yes | no |
| SiK / mLRS (MAVLink) | sysid / compid | rate, net ID | no | MAVLink: GPS, battery, attitude, mode, vehicle type |
| Analog video (Detected) | — | channel name (R5 / A4), PAL/NTSC, width, duty | no | no |
| Digital video, non-DJI (Detected) | — | system, width, duty, symbol / CP | no | no |

### 7.7 Diagnostics, alerts, logs, settings

- **Diagnostics tab:** per band, worker load, counts at each gate stage, audit misses and extras,
  worker restarts and snapshot hash.
- **Alerts:** through `DroneTracks` as today. A new decoded link raises the same "new drone" alert, with
  the tier shown.
- **Logs:** link fields go to `drone_detections.jsonl` (tier, protocol, identity, rate, span, telemetry
  values). Payload bytes are not logged.
- **Settings:** one switch per family group (RC links, MAVLink, video), the audit rate, and the optional
  visits (off by default).

## 8. Order

| Step | Content | Gate to next step |
|---|---|---|
| 0 | Back up `coordinated-wideband`; build the golden-replay harness; record the baseline | Baseline reproducible twice |
| 1 | Snapshot dronedet into `third_party/dronedet` with its manifest; `RFMON_ENABLE_DIY` target | Builds off and on; 6.1 equal |
| 2 | IqFanout; move Lightbridge onto it | 6.1 equal; Lightbridge parity unchanged; observer time no higher |
| 3 | `diy_worker`, exhaustive only, with optional visits | 6.2 (a)=(b)=(d); 6.3; 6.1 equal |
| 4 | Gate G0–G5 plus audit mode | 6.2 (c)=(b), no misses; 6.4 measured; 6.1 equal |
| 5 | Host monitor, state, Drones page | 6.5; 6.1 equal |
| 5b | Native detector changes FA1–FA9, DroneID pre-gate DG1 (one at a time) | Its own before/after tables; 6.1 equal with the changes off |
| 6 | Live FS-i6S on B210 and X310 | 6.6 |
| 7 | Only then: plan the move to main | — |

## 9. Decisions needed

1. **Verdict wording** for decoded RC and video links: the "Decoded link" tier as above, or another.
2. **Snapshot refresh:** the snapshot is copied once, and refreshed by hand when you want dronedet's new work
   (proposed). The alternative is to follow the live Music checkout.
3. **Optional visits:** confirm they stay off by default once proven. If not, say which should go into the
   default schedule.
4. **Audit rate in normal use:** for example 1 visit in 20, or only when there is spare CPU.
