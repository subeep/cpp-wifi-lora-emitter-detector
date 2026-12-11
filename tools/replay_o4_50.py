"""Replay 50 MS/s FC32 recordings through the native worker, one process per capture."""
import json
import struct
import subprocess
import sys
from pathlib import Path

worker = Path(__file__).resolve().parents[1] / 'build/drone_native_worker'


def replay(path, reset):
    meta = json.loads(path.with_suffix('.json').read_text())
    rate = meta['sample_rate_hz']
    if (rate != 50000000 or meta['format'] != 'complex_float32_interleaved'
            or path.stat().st_size != meta['samples_written'] * 8):
        raise ValueError(f'Unexpected recording format or length in {path}')
    pos = frames = windows = hits = packets = positive_frames = 0
    with path.open('rb') as f, subprocess.Popen([worker], stdin=subprocess.PIPE,
                                                stdout=subprocess.PIPE) as p:
        if not json.loads(p.stdout.readline())['ready']:
            raise RuntimeError('worker unavailable')
        while data := f.read(8 * (50000 * (reset or 160))):
            count = 0
            # Match the coordinated add-on's 160 ms worker message limit.
            for offset in range(0, len(data), 8000000*8):
                chunk = memoryview(data)[offset:offset+8000000*8]
                p.stdin.write(struct.pack('<4sIdddQ', b'DDIQ', len(chunk)//8, rate,
                                          meta['center_freq_hz'], (pos+offset//8)/rate, frames+1 if reset else 1))
                p.stdin.write(chunk)
                p.stdin.flush()
                row = json.loads(p.stdout.readline())
                if 'error' in row:
                    raise RuntimeError(row['error'])
                evidence = row['o4_evidence']
                windows += len(evidence)
                count += sum(e['candidate'] for e in evidence)
                packets += len(row['native_packets'])
            hits += count
            positive_frames += int(count > 0)
            frames += 1
            pos += len(data)//8
        p.stdin.close()
        if p.wait(timeout=30):
            raise RuntimeError('worker failed')
    return dict(file=path.name, rate=rate, samples=pos, mode=f'independent_{reset}ms' if reset
                else 'continuous', frames=frames, positive_frames=positive_frames,
                windows=windows, candidates=hits, native_packets=packets)


if __name__ == '__main__':
    for name in sys.argv[1:]:
        for reset in (0, 72, 160, 168):
            print(json.dumps(replay(Path(name), reset)), flush=True)
