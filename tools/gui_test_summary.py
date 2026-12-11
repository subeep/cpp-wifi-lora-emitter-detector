"""Summarize aggregate live GUI telemetry; counters can reset on reconnect."""
import json
import re
import statistics
import sys
from pathlib import Path
from collections import defaultdict

log = Path(sys.argv[1])
rows = []
bands = defaultdict(list)
cycles = {}
run = 0
last = 0
for line in log.read_text(errors='replace').splitlines():
    visit = re.search(r'VISIT (\d+) (\d+) ([0-9.]+) ([0-9.]+) ([0-9.]+) ([0-9.]+) ([01]) ([01])', line)
    if visit:
        c, seq, freq, rate, acquired, elapsed, valid, admitted = map(float, visit.groups())
        band = 'LoRa' if freq < 1000 else '2.4' if freq < 3000 else '5.1' if freq < 5500 else '5.8'
        bands[band].append((freq, rate, acquired, elapsed, valid, admitted))
    m = re.search(r'LIVE ([0-9.]+) (\S+) (.*) error=',line)
    if not m:
        continue
    row = dict(re.findall(r'(\w+)=([0-9.]+)',m[3]))
    if row.get('connected') != '1':
        continue
    row.update(t=float(m[1]),mode=m[2])
    rows.append(row)
    n = int(row['cycles'])
    if n < last:
        run += 1
    last = n
    if n and row['mode']=='coordinated':
        cycles[run,n] = float(row['cycle_s'])
out = dict(log=log.name, first_connected=rows[0]['t'] if rows else None, last=rows[-1] if rows else None,
           modes=sorted({r['mode'] for r in rows}), bands={})
if cycles:
    out.update(measured_cycles=len(cycles), mean_s=round(statistics.mean(cycles.values()),3),
               median_s=round(statistics.median(cycles.values()),3),max_s=max(cycles.values()))
for band, data in bands.items():
    f,r,a,t,v,b = zip(*data)
    out['bands'][band] = dict(visits=len(data),valid=int(sum(v)),admitted=int(sum(b)),
        centers_MHz=sorted(set(f)),rates_MSps=sorted(set(r)),mean_acquired_ms=round(statistics.mean(a)*1000,2),
        mean_elapsed_ms=round(statistics.mean(t)*1000,2))
print(json.dumps(out,indent=2))
