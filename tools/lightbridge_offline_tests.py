#!/usr/bin/env python3
"""Offline qualification of the Lightbridge worker (docs/LIGHTBRIDGE_UI_INTEGRATION_PLAN.md).

    lightbridge_offline_tests.py BUILD_DIR OUT_DIR [--quick]

Runs, in order, and writes OUT_DIR/results.json plus a readable OUT_DIR/results.txt:
  parity        Studio's own offline decode (lightbridge_downlink_ref) and the worker on the same
                continuous interval: every packet must match (bytes, time to 1 ms, decoded fields).
  segment       Studio decoding each segment separately and the worker decoding the same segments
                as separate visits: the packets must match (plaintext recording, so no key search).
  yield         Packets per observed second for visits of 160, 168, 250, 500 and 1000 ms against
                the continuous decode, at three start offsets (the dwell decision).
  negative      Recordings with no Lightbridge aircraft: no packet may come out.
  robustness    Unsupported rate, NaN input, radio reconnects, missing / tampered / partial maps.
Receive-only: reads existing recordings, never opens a radio.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

CAP = "/media/sudeep/Storage/lb_decode_captures"
XS = "/media/sudeep/Storage/x310_sessions"
WIDE = "/tmp/claude-1000/-home-sudeep-Music-lb-decode/709034d9-ff17-4104-a790-a4f4eba16351/scratchpad"

PARITY = [
    # name, file, extra args (both tools), seconds
    ("P4 Pro 5.8 GHz QPSK key 0xd3", f"{CAP}/p4p_b_20261203_x310_58ch19_60s/5821500000.sc16", [], 20),
    ("P4 Pro 2.4 GHz auto channel", f"{CAP}/p4p_b_20261203_x310_24auto_60s/2448000000.sc16", [], 20),
    ("P4 Pro 2.4 GHz channel 13", f"{CAP}/p4p_b_20261203_x310_ch13_60s/2408000000.sc16", [], 20),
    ("P4 2.4 GHz 16-QAM plaintext", f"{CAP}/static_20261125_ch19/2468000000.sc16", [], 20),
    ("Inspire 2 2.4 GHz (Tampere)", f"{CAP}/_inspire2_tampere/i2_2G.sc16", ["--freq", "2440"], 0),
    ("Inspire 2 5.8 GHz (Tampere)", f"{CAP}/_inspire2_tampere/i2_5G_1.sc16", ["--freq", "5800"], 0),
    ("P4 Pro+ 2.4 GHz (Tampere)", f"{WIDE}/tam/DJI_phantom_4_pro_plus_2G.sc16", ["--freq", "2440"], 0),
    ("M210 5.8 GHz (Tampere)", f"{WIDE}/tam/DJI_matrice_210_5G_1of2.sc16", ["--freq", "5800"], 0),
    ("50 MS/s synthetic: P4 + P4 Pro, 21 MHz apart", f"{WIDE}/wide/c_far/2440000000.sc16", [], 10),
]
YIELD = [
    ("P4 Pro 5.8 GHz", f"{CAP}/p4p_b_20261203_x310_58ch19_60s/5821500000.sc16", [], 60),
    ("P4 2.4 GHz plaintext", f"{CAP}/static_20261125_ch19/2468000000.sc16", [], 60),
    ("50 MS/s synthetic two aircraft", f"{WIDE}/wide/c_far/2440000000.sc16", [], 10),
]
VISITS = [0.160, 0.168, 0.250, 0.500, 1.000]
OFFSETS = [0.0, 0.37, 0.81]


def run(cmd, timeout=3600):
    t = time.time()
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return p, time.time() - t


class Suite:
    def __init__(self, build, out, threads):
        self.b, self.out, self.threads = build, out, threads
        self.maps = os.path.join(build, "lightbridge_profiles")
        self.results = {"started": time.strftime("%Y-%m-%d %H:%M:%S"), "cases": []}
        self.failures = 0

    def map_args(self, maps=None, manifest=True):
        maps = maps or self.maps
        out = ["--slot-map", f"{maps}/downlink_slot_map.bin", "--qpsk-map", f"{maps}/downlink_qpsk_map.bin",
               "--qam64-map", f"{maps}/downlink_qam64_map.bin"]
        return out

    def replay(self, files, extra, json_out=None, maps=None, manifest=True):
        maps = maps or self.maps
        cmd = [f"{self.b}/lightbridge_replay", "--worker", f"{self.b}/lightbridge_worker", "--maps", maps,
               "--threads", str(self.threads)]
        if manifest:
            cmd += ["--manifest", f"{maps}/manifest.json"]
        cmd += list(files) + extra
        if json_out:
            cmd += ["--json", json_out]
        p, dt = run(cmd)
        line = p.stdout.strip().splitlines()[-1] if p.stdout.strip() else "{}"
        try:
            s = json.loads(line)
        except json.JSONDecodeError:
            s = {"error": p.stdout[-500:] + p.stderr[-500:]}
        s["_seconds"] = dt
        s["_exit"] = p.returncode
        return s

    def ref(self, file, extra, json_out):
        cmd = [f"{self.b}/lightbridge_downlink_ref", file, "--quiet", "--json", json_out] + self.map_args() + extra
        p, dt = run(cmd)
        return p.returncode == 0, dt, p.stderr[-400:]

    def compare(self, ref_json, rep_json, fields=True):
        cmd = [sys.executable, os.path.join(os.path.dirname(__file__), "lightbridge_compare.py"), ref_json, rep_json]
        if fields:
            cmd.append("--fields")
        p, _ = run(cmd)
        return p.returncode == 0, json.loads(p.stdout.strip() or "{}")

    def case(self, kind, name, ok, **data):
        self.results["cases"].append({"kind": kind, "name": name, "ok": bool(ok), **data})
        self.failures += not ok
        print(f"[{'PASS' if ok else 'FAIL'}] {kind}: {name}  " +
              json.dumps({k: v for k, v in data.items() if not isinstance(v, (dict, list))}), flush=True)
        self.save()

    def save(self):
        with open(os.path.join(self.out, "results.json"), "w") as f:
            json.dump(self.results, f, indent=1)

    # ------------------------------------------------------------------ cases
    def parity(self, quick):
        for name, file, extra, seconds in PARITY[:3] if quick else PARITY:
            if not os.path.exists(file):
                self.case("parity", name, True, skipped="recording not present")
                continue
            sec = ["--seconds", str(seconds)] if seconds else []
            tag = name.replace(" ", "_").replace("/", "_").replace(":", "").replace(",", "")
            rj, pj = f"{self.out}/{tag}_ref.json", f"{self.out}/{tag}_replay.json"
            ok_ref, ref_s, err = self.ref(file, extra + sec, rj)
            rep = self.replay([file], extra + sec, pj)
            ok, cmp = self.compare(rj, pj) if ok_ref else (False, {"error": err})
            self.case("parity", name, ok and rep.get("worker", {}).get("unmapped", 1) == 0, file=file,
                      reference=cmp.get("reference"), replay=cmp.get("replay"), matched=cmp.get("matched"),
                      missing=cmp.get("missing"), extra=cmp.get("extra"),
                      max_time_difference_ms=cmp.get("max_time_difference_ms"),
                      field_differences=cmp.get("field_differences"), unmapped=rep.get("worker", {}).get("unmapped"),
                      studio_s=round(ref_s, 2), worker_processing_s=round(rep.get("processing_s", 0), 2),
                      realtime_factor=round(rep.get("realtime_factor", 0), 3), peak_mb=round(rep.get("worker_peak_mb", 0)),
                      labels=rep.get("labels"))

    def segment_parity(self):
        # Plaintext P4: every packet is emitted whatever the key state, so segments compare 1:1.
        file = f"{CAP}/static_20261125_ch19/2468000000.sc16"
        for visit in (0.168, 0.512):
            period, n = 2.048, 10
            merged = {"packets": []}
            for k in range(n):
                rj = f"{self.out}/seg_ref_{visit}_{k}.json"
                self.ref(file, ["--start", str(k * period), "--seconds", str(visit)], rj)
                with open(rj) as f:
                    merged["packets"] += json.load(f)["packets"]
                os.remove(rj)
            rj, pj = f"{self.out}/seg_ref_{visit}.json", f"{self.out}/seg_replay_{visit}.json"
            with open(rj, "w") as f:
                json.dump(merged, f)
            rep = self.replay([file], ["--visit", str(visit), "--period", str(period), "--seconds", str(n * period)], pj)
            ok, cmp = self.compare(rj, pj)
            self.case("segment", f"P4 plaintext, {n} separate {visit * 1e3:.0f} ms visits", ok,
                      reference=cmp.get("reference"), replay=cmp.get("replay"), matched=cmp.get("matched"),
                      missing=cmp.get("missing"), extra=cmp.get("extra"), visits=rep.get("visits"))

    def yields(self, quick):
        for name, file, extra, seconds in YIELD[:1] if quick else YIELD:
            if not os.path.exists(file):
                continue
            cont = self.replay([file], extra + ["--seconds", str(seconds)])
            base = cont.get("packets_per_observed_s", 0)
            rows = []
            for visit in VISITS:
                for off in OFFSETS[:1] if quick else OFFSETS:
                    period = max(2.0, visit + 0.5)
                    r = self.replay([file], extra + ["--seconds", str(seconds), "--start", str(off), "--visit",
                                                     str(visit), "--period", str(period)])
                    rows.append({"visit_ms": round(visit * 1e3), "start_s": off, "visits": r.get("visits"),
                                 "observed_s": r.get("observed_s"), "packets": r.get("packets"),
                                 "packets_per_observed_s": round(r.get("packets_per_observed_s", 0), 2),
                                 "relative_to_continuous": round(r.get("packets_per_observed_s", 0) / base, 3) if base else None,
                                 "visits_with_packets": r.get("visits_with_packets"),
                                 "visits_with_osd": r.get("visits_with_osd"), "duplicates": r.get("duplicates"),
                                 "realtime_factor": round(r.get("realtime_factor", 0), 3),
                                 "max_visit_ms": round(r.get("max_visit_ms", 0)), "peak_mb": round(r.get("worker_peak_mb", 0))})
            self.case("yield", name, True, continuous_packets_per_s=round(base, 2),
                      continuous_realtime_factor=round(cont.get("realtime_factor", 0), 3), rows=rows)

    def negative(self, quick):
        import glob
        sets = [
            ("X310 held-out background, no drone (bg-heldout-B)", sorted(glob.glob(f"{XS}/bg-heldout-B-20261116-114917/cap*.sc16"))),
            ("B210 background, no drone (bg-b210-A)", sorted(glob.glob("/media/sudeep/Storage/b210_sessions/bg-b210-A-20261125-083739/cap*.sc16"))),
            ("X310 mixed non-drone scene, Air 3S off (2.4 + 5.8 GHz)",
             [f for f in sorted(glob.glob(f"{XS}/air3s-bg-ambient-A-20261110-083841/seg*.sc16")) if "_51" not in f and "_52" not in f]),
            ("Mini 2 OcuSync 2 with DroneID (own labelled)", sorted(glob.glob("/media/sudeep/Storage/drone_universal_classifier/own_x310_labelled/*/*.sc16"))),
        ]
        for name, files in sets:
            if quick:
                files = files[:20]
            if not files:
                self.case("negative", name, True, skipped="recordings not present")
                continue
            r = self.replay(files, ["--rate", "20"])
            self.case("negative", name, r.get("packets", -1) == 0 and r.get("_exit") == 0, inputs=r.get("inputs"),
                      observed_s=round(r.get("observed_s", 0), 1), packets=r.get("packets"),
                      bursts_read=r.get("worker", {}).get("bursts_read"), events=r.get("worker", {}).get("events"),
                      realtime_factor=round(r.get("realtime_factor", 0), 3), inputs_with_packets=r.get("inputs_with_packets"))
        for rate in (20, 50):
            for centre in (2440, 5800):
                r = self.replay([], ["--noise", "10", "--rate", str(rate), "--freq", str(centre), "--visit", "0.5", "--period", "0.5"])
                self.case("negative", f"Gaussian noise, {rate} MS/s at {centre} MHz, 10 s", r.get("packets", -1) == 0,
                          observed_s=r.get("observed_s"), packets=r.get("packets"),
                          bursts_read=r.get("worker", {}).get("bursts_read"))

    def robustness(self):
        file = f"{CAP}/p4p_b_20261203_x310_58ch19_60s/5821500000.sc16"
        base = ["--seconds", "10", "--visit", "0.5", "--period", "1"]
        good = self.replay([file], base)
        self.case("robustness", "baseline: 10 visits of 500 ms", good.get("packets", 0) > 0,
                  packets=good.get("packets"), visits=good.get("visits"))
        r = self.replay([file], base + ["--declared-rate", "48e6"])
        self.case("robustness", "48 MS/s declared: rejected, visible, no crash",
                  r.get("packets") == 0 and r.get("worker", {}).get("unsupported_rate", 0) > 0 or
                  (r.get("packets") == 0 and len(r.get("errors", [])) > 0),
                  packets=r.get("packets"), errors=len(r.get("errors", [])))
        r = self.replay([file], base + ["--nan-visit", "3"])
        bad = [e for e in r.get("errors", []) if "non-finite" in e.get("error", "")]
        self.case("robustness", "NaN in visit 4: that visit dropped, others decode",
                  len(bad) >= 1 and r.get("packets", 0) > 0 and r.get("worker", {}).get("nonfinite") == 1,
                  packets=r.get("packets"), baseline=good.get("packets"), errors=len(r.get("errors", [])))
        r = self.replay([file], base + ["--session-every", "3"])
        self.case("robustness", "radio reconnect every 3 visits: decoder recreated, packets continue",
                  r.get("packets", 0) > 0 and r.get("worker", {}).get("decoders", 0) >= 4,
                  packets=r.get("packets"), baseline=good.get("packets"), decoders=r.get("worker", {}).get("decoders"))
        with tempfile.TemporaryDirectory(dir="/tmp/opencode") as d:
            r = self.replay([file], base, maps=d)
            self.case("robustness", "maps missing: worker refuses with a reason", r.get("ready") is False,
                      reason=r.get("hello", {}).get("error"))
            shutil.copy(f"{self.maps}/downlink_slot_map.bin", d)
            shutil.copy(f"{self.maps}/manifest.json", d)
            r = self.replay([file], base, maps=d)
            avail = {k: v.get("available") for k, v in r.get("maps", {}).items()}
            self.case("robustness", "QPSK and 64-QAM maps missing: runs, those marked unavailable",
                      avail.get("downlink_slot_map") is True and avail.get("downlink_qpsk_map") is False,
                      maps=avail, packets=r.get("packets"), baseline=good.get("packets"))
            with open(f"{d}/downlink_slot_map.bin", "r+b") as f:
                f.seek(100)
                b = f.read(1)
                f.seek(100)
                f.write(bytes([b[0] ^ 0xff]))
            r = self.replay([file], base, maps=d)
            self.case("robustness", "slot map altered: hash check refuses it", r.get("ready") is False,
                      reason=r.get("hello", {}).get("error"))


def write_text(results, path):
    lines = [f"Lightbridge offline qualification, {results['started']}", ""]
    for c in results["cases"]:
        flag = "PASS" if c["ok"] else "FAIL"
        lines.append(f"[{flag}] {c['kind']}: {c['name']}")
        for k, v in c.items():
            if k in ("kind", "name", "ok", "rows", "labels", "inputs_with_packets"):
                continue
            lines.append(f"    {k}: {v}")
        if c.get("rows"):
            lines.append("    visit_ms start_s visits observed_s packets pkt/obs_s vs_cont visits_w_pkts visits_w_osd rt_factor max_visit_ms")
            for r in c["rows"]:
                lines.append("    {visit_ms:>8} {start_s:>7} {visits:>6} {observed_s:>10.2f} {packets:>7} {packets_per_observed_s:>9} "
                             "{relative_to_continuous!s:>7} {visits_with_packets:>13} {visits_with_osd:>12} {realtime_factor:>9} {max_visit_ms:>12}".format(**r))
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("build")
    ap.add_argument("out")
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--threads", type=int, default=4)
    ap.add_argument("--only", default="parity,segment,yield,negative,robustness")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    s = Suite(os.path.abspath(a.build), os.path.abspath(a.out), a.threads)
    only = a.only.split(",")
    if "parity" in only: s.parity(a.quick)
    if "segment" in only: s.segment_parity()
    if "yield" in only: s.yields(a.quick)
    if "negative" in only: s.negative(a.quick)
    if "robustness" in only: s.robustness()
    s.results["failures"] = s.failures
    s.save()
    write_text(s.results, os.path.join(a.out, "results.txt"))
    print(f"{s.failures} failures; results in {a.out}")
    return 1 if s.failures else 0


if __name__ == "__main__":
    sys.exit(main())
