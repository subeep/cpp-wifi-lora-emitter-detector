# Native DJI detector: what to take from dronedet and OnAir

8 December 2026 · Proposed, not built. This is part of the DIY integration
([DIY_DECODER_INTEGRATION_PLAN.md](DIY_DECODER_INTEGRATION_PLAN.md)).

**Decision.** dronedet's DJI 2.4 GHz tracker (`dji24.cpp`), its digital-video DJI signatures (`video.cpp`) and
OnAir's `dji_rx.cpp` stay **off**, because RF Monitor already covers the same ground:
- `symbol_timing` with link clock and frame timing;
- Lightbridge decoding;
- native DroneID and O4.

Instead, the methods worth having are moved into our own detector. Each change is adopted only if it passes the
checks at the end of this document.

## How the two detectors differ

| | Ours (`src/drones/symbol_timing.*`) | dronedet (`ofdm.cpp`, `dji24.cpp`) |
|---|---|---|
| Input | 24 fixed blocks of 131072 samples over the whole capture band (50 MHz), whether or not anything is on air | Only inside detected wideband bursts, after band-isolating the burst's own occupied band, skipping the 50 µs ramp |
| Statistic | \|autocorrelation\| at each hypothesis lag ÷ median of the ±50-lag neighbourhood. Flag at ratio ≥ 4; a group needs ≥ 30 % of blocks | Strongest isolated peak over every lag from 2.5 to 150 µs, with parabolic lag refinement. Must sit within tolerance of a signature, pass ρ ≥ max(0.03, 3× noise expectation 0.886/√N), and stay ≤ 0.33 |
| Impostor guards | Narrowband spikes capped in frequency; the Lightbridge group also needs 3 agreeing clock readings (evidence stage) | Whole- vs half-microsecond **comb test**, because 802.11b DSSS's 1 µs chips gave impostor peaks at 66.00, 92.00 and 34.00 µs. Tight tolerances (genuine symbols land within 0.04 µs of nominal) |
| Extra outputs | Subcarrier-grid phase, link clock ppm, frame timing across captures | Cyclic-prefix length (from folding c[n] = y[n]·y*[n+L]); burst on/off times |
| Measured frame structure (Tampere, RFUAV) | not used | Lightbridge 9.78 ms on / 4.22 ms off (14.0 ms frames); OcuSync 5 ms frames with 0.9–2 ms gaps; O4 ~0.5 ms bursts every ~2.5 ms |
| Mavic Mini "enhanced Wi-Fi" | blind spot: model table group `nullptr`; T07 probe flagged it only weakly at 12.8 µs | 12.8 µs symbol + 3.2 µs CP + ~4.5 MHz occupied bandwidth |

Each method has a strength the other lacks:
- **Ours:** taking the magnitude of the **whole-block** complex sum lets random DSSS data signs average out.
  That probably makes us less exposed to the 1 µs comb than dronedet's sum of per-chunk magnitudes.
- **dronedet's:** band isolation and burst gating make weak or bursty links stronger. They also stop one
  window's signals being mixed together.

The October–November work left two open false-alarm cases:
- **12 Nov live check:** a `32.8kHz` (Lightbridge) group fired on seven captures at 2401–2419 MHz in one run.
  No IQ was kept, so it is unexplained. That range is 802.11b channel 1.
- **21 Nov:** the probe grouped Mini 2 and 5.8 GHz Wi-Fi captures as Lightbridge, with clock readings scattered
  from −30 to +20 ppm. The evidence stage now needs 3 clock readings that agree, so those rows are filtered,
  but the probe still flags those captures.

## What changes in each stage of the version detector

Today the OcuSync generation comes from four stages. The changes below touch the first two and add a third
input; the version table and the same-drone clock matching stay as they are.

| Stage | Today | After FA1–FA9 |
|---|---|---|
| 1. Subcarrier spacing (`symbol_timing` probe) | CP-lag ratio over 24 fixed blocks of the whole 50 MHz window. Groups: 15 kHz, 30 kHz, 15+30, Lightbridge, Wi-Fi | Same hypotheses and groups. Each flag must also be a real, centred peak (FA1), not a DSSS comb (FA2), not too strong (FA3) or too weak (FA4). It is measured per occupied region (FA5), so the result carries that link's **frequency and occupied width**, and is averaged over blocks where the region is on air (FA6). New group: Mini / Mini SE 12.8 µs (FA8). |
| 2. Frame structure (new) | Not measured | FA7: from the region's power envelope, burst on/off lengths and period. OcuSync ~5 ms frames, O4 ~0.5 ms bursts every ~2.5 ms, Lightbridge 9.78/4.22 ms. It confirms or argues against the spacing group (evidence, not a veto). FA9 adds the CP length, which can separate DJI 15 kHz from SIYI / Skydroid / Herelink 15 kHz links. |
| 3. Frame timing and link clock (`frame_timing.hpp`, `link_clock`) | The symbol grid's position across captures, fitted to one line: the drone's crystal ppm, used to tell drones apart | **Unchanged.** It gets cleaner inputs only: a capture that stage 1 now rejects no longer adds a grid sample. |
| 4. Version wording (`model_verdict`: `link_family`, `generations`) | Group → family (15 kHz "OcuSync family", 30 kHz "O4", 15+30 "O3", Lightbridge), narrowed by band and DroneID | **Unchanged mapping.** Two new inputs may narrow it once measured: FA7's frame pattern and FA5's occupied width. Neither narrows a generation until the corpus shows it separates generations without errors. |

The aim is fewer wrong groups, not new version claims. Whether frame structure or occupied width can split
the 15 kHz group (OcuSync 2 vs O3 vs O4+) is an open measurement on our recordings, not a promise.

## Proposed changes (each measured before adoption)

Ordered by cost. FA1–FA4 reuse the autocorrelation profile we already compute, so they cost almost nothing.

| # | Change | Aims at | Cost |
|---|---|---|---|
| **FA1** | **Peak check.** The hypothesis lag must be a local maximum of the profile, and its parabolic-refined lag within ±0.08 µs (15/30 kHz) or ±0.15 µs (Lightbridge) of nominal. Today we take the larger of the two neighbouring samples without checking | Skirts of a nearby, stronger non-DJI peak | ~free |
| **FA2** | **Comb guard.** Mean ρ at whole-µs lags minus mean ρ at half-µs lags, over 20–150 µs. Above a threshold (dronedet: DSSS ≥ 0.008, DJI ≤ 0.004) the block is not flagged | 802.11b DSSS impostors; the 12 Nov case | ~free |
| **FA3** | **Upper bound.** ρ above ~0.33 cannot come from a CP of at most 40 % of a symbol (analog video lines, tones, a strong repeated pattern) | Continuous non-OFDM emitters | free |
| **FA4** | **Absolute floor.** Also require ρ ≥ 3× the noise expectation for the samples measured | Low-level flags in quiet bands | free |
| **FA5** | **Band isolation from the FFT we already have.** Before the inverse FFT, keep only the bins of an occupied region (≥ 3.5 MHz, outer 10 % of the window dropped as edge). The autocorrelation is then that region's alone. One extra inverse FFT per region per block | Two transmitters in one window, weak links next to strong Wi-Fi, edge fold-back. Also gives each link's **frequency**, so Lightbridge follow-ups and DroneID channels can be centred directly | ~1 IFFT per region |
| **FA6** | **Time gating.** Measure blocks (or sub-blocks) where the region has energy, and compute the 30 % fraction over active blocks only | Bursty links (O4 ~20 % duty) diluted by empty blocks; flags made of noise blocks | small |
| **FA7** | **Frame-structure check.** From the region's power envelope (~50 µs resolution), measure on/off lengths and period, then compare with the group's measured structure: Lightbridge 9.78/4.22 ms, OcuSync 5 ms frames, O4 ~0.5 ms every ~2.5 ms. Agreement confirms the group; contention-style irregular timing (Wi-Fi) argues against it. This is evidence, not a hard veto, until it is measured on our own recordings | The 21 Nov Wi-Fi-as-Lightbridge case; a second independent feature next to symbol length | small |
| **FA8** | **Mavic Mini / Mini SE group.** 12.8 µs + ~4.5 MHz occupied (FA5) + 3.2 µs CP, kept separate from 802.11ax (20 MHz, HE) | Fills a blind spot (currently "Wi-Fi links look like Wi-Fi") | small |
| **FA9** | **CP length as a recorded attribute** (dronedet's fold method), for 15 kHz links | Later: telling OcuSync from third-party 15 kHz LTE-style links (SIYI, Skydroid, Herelink) by CP and frame timing | small |

### Native DroneID worker (`tools/drone_native_worker.cpp`)

Today it decodes every 20 ms window, on every listed DroneID channel inside the capture plus one automatic
pass. OnAir runs its expensive decoder only on sparse bursts. The plan rejected that method's period rule (OnAir
gives Lightbridge a 1 ms period, which dronedet's measurements contradict), but the idea of gating stands:

- **DG1 DroneID pre-gate.** A DroneID burst is ~0.64 ms, ~9–10 MHz wide, on a listed channel, every ~0.6 s.
  Run the Zadoff-Chu/turbo decoder only on windows holding an energy burst of that shape on that channel, plus
  the automatic pass on any burst of that shape.
  - CRC-24 already keeps false packets near zero, so the gain is **CPU**. That CPU is freed for longer
    follow-ups and the DIY worker.
  - Like the DIY gate, it has an audit mode: the exhaustive decode runs on a sample of visits, and any packet
    it finds that the gate skipped counts as a miss. Adoption needs zero misses on the DroneID corpus.
- **DG2 Second-opinion decoder (test only).** OnAir's DroneID decoder (`third_party/OnAir/core/src/dji/`: ZC
  sync, turbo, CRC-24A) runs offline on our DroneID corpus next to ours. Disagreements in either direction get
  reviewed. It is never in the live path.

## Checks before any change goes live

1. **Positives, before and after on every recording:**
   - Recordings: Air 3S, Mini 2 (live X310), P4 / P4 Pro (Lightbridge), Tampere (Inspire 2, M210, P4 Pro+,
     Mavic Pro), RFUAV (Mini 3, Mini 4 Pro, Avata 2), KU Leuven.
   - Measured per recording: captures flagged per group, link-clock usable fraction, Lightbridge parity.
   - No recording may lose a group it had.
2. **Negatives:** X310 no-drone background (520 s, 1048 captures), B210 background, X310 mixed non-drone scene,
   the 23 Oct background, and dronedet's home recordings (802.11b/g + FlySky). Count flagged captures and
   drone rows per change. Also record a **new 802.11b-heavy capture at 2412 MHz** to try to reproduce the
   12 Nov case.
3. **One change at a time,** each with its own before/after table, so we know what each guard buys.
4. **Golden replay** (DIY plan §6.1): with the changes off, the output is byte-identical to the baseline. With
   them on, only the symbol-timing results and the drone rows that depend on them may change, and each change
   is explained by the tables above.
5. **Live:** a 10-minute negative run and a Mini 2 run at 50 MS/s on the X310 and the B210, before and after.
