#!/usr/bin/env python3
"""Compare Lightbridge Studio's offline decode with tools/lightbridge_replay on the same interval.

    lightbridge_compare.py REF.json REPLAY.json [--start-s S] [--tolerance-ms 1]

REF.json comes from lightbridge_downlink_ref (Studio's CLI): packet time_s is file seconds.
REPLAY.json comes from lightbridge_replay: packet device_time_s is file seconds.
A packet matches when its wire bytes are identical and its time agrees to the tolerance.
Exit status 0 only when every packet matches in both directions.
"""
import argparse
import json
import sys


def load(path, time_key):
    with open(path) as f:
        data = json.load(f)
    return [(p.get("hex", ""), float(p.get(time_key, 0.0)), p) for p in data.get("packets", [])]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ref")
    ap.add_argument("replay")
    ap.add_argument("--tolerance-ms", type=float, default=1.0)
    ap.add_argument("--fields", action="store_true", help="also require identical decoded fields")
    a = ap.parse_args()
    ref = load(a.ref, "time_s")
    rep = load(a.replay, "device_time_s")
    tol = a.tolerance_ms / 1e3
    used = [False] * len(rep)
    missing, field_diffs = [], 0
    max_dt = 0.0
    for h, t, p in ref:
        hit = None
        for i, (h2, t2, p2) in enumerate(rep):
            if not used[i] and h2 == h and abs(t2 - t) <= tol:
                hit = i
                break
        if hit is None:
            missing.append((t, p.get("command_label", "")))
            continue
        used[hit] = True
        max_dt = max(max_dt, abs(rep[hit][1] - t))
        if a.fields:
            f1 = [(f["name"], f["value"]) for f in p.get("fields", [])]
            f2 = [(f["name"], f["value"]) for f in rep[hit][2].get("fields", [])]
            field_diffs += f1 != f2
    extra = [(rep[i][1], rep[i][2].get("command_label", "")) for i in range(len(rep)) if not used[i]]
    out = {"reference": len(ref), "replay": len(rep), "matched": len(ref) - len(missing),
           "missing": len(missing), "extra": len(extra), "max_time_difference_ms": max_dt * 1e3,
           "field_differences": field_diffs, "first_missing": missing[:5], "first_extra": extra[:5]}
    print(json.dumps(out))
    return 0 if not missing and not extra and not field_diffs else 1


if __name__ == "__main__":
    sys.exit(main())
