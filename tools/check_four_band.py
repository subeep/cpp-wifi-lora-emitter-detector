"""Verify a fixed four-band run from coordinated_live_check --no-followup.
Exit 1 on acquisition or dispatch failures. Packet presence depends on the
environment, so counts are reported separately from schedule correctness.
"""
import json
import sys
from collections import defaultdict
from pathlib import Path


def check(path):
    run = json.loads(Path(path).read_text())
    rate = run['wifi_rate_override_hz']
    errors = []

    def require(ok, label):
        if not ok:
            errors.append(label)

    require(rate in (48e6, 50e6), 'wrong profile')
    require(run['connected'] and not run['error'], 'radio connection')
    require(run['cycles'] >= 1, 'no completed cycle')
    require(len(run.get('slots', [])) == 4, 'expected four slots')
    require(not run['followup']['enabled'], 'run with --no-followup')
    for key in ('visit_order_violations', 'overflows', 'empty_captures', 'observer_record_mismatch'):
        require(run[key] == 0, f'{key}={run[key]}')
    for slot in run.get('slots', []):
        require(slot['visits'] > 0 and slot['valid'] == slot['visits'], slot['name'] + ' invalid visit')
        require(slot['lane_drops'] == 0 and slot['analysed'] == slot['visits'], slot['name'] + ' lane drops')

    groups = defaultdict(list)
    for v in run.get('completed_visits', []):
        groups[v['cycle']].append(v)
    # The scanner keeps 160 visits. Only the first and last groups can be partial.
    complete = 0
    for cycle, visits in sorted(groups.items()):
        if len(visits) < 4 and cycle in (min(groups), max(groups)):
            continue
        require(len(visits) == 4, f'cycle {cycle} length')
        complete += len(visits) == 4
        ranges = [(863,868), (2400,2484), (5150,5250), (5725,5850)]
        for i, (v, (low, high)) in enumerate(zip(visits, ranges)):
            require(low <= v['center_hz']/1e6 <= high, f'cycle {cycle} slot {i} order')
            require(abs(v['rate_hz'] - (rate if i else 5e6)) < 1, f'cycle {cycle} slot {i} rate')
            require(abs(v['acquired_s'] - (0.520, 0.072, 0.072, 0.072)[i]) < 1e-6, f'cycle {cycle} slot {i} length')
    require(complete > 0, 'no complete visit records')
    sr = run['short_range']
    require(sr['decoded'] > 0 and not sr['busy'] and not sr['unsupported'], 'BLE/802.15.4 processing')
    require(run['observer_calls'] > 0, 'no IQ observer calls')
    print(path, 'cycles', run['cycles'], 'complete groups retained', complete)
    print('Wi-Fi valid FCS', sum(run['fcs_valid_frames_by_band'].values()),
          'BLE', sr['ble_packets'], '802.15.4', sr['zigbee_frames'], 'LoRa valid headers', run['lora_header_valid_rows'])
    print('Acquisition and dispatch:', ', '.join(errors) if errors else 'PASS')
    return bool(errors)


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit('Pass one or more live JSON summaries')
    sys.exit(int(any([check(path) for path in sys.argv[1:]])))
