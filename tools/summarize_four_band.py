"""Generate a compact comparison from this project's receive-only checks."""
import json
from pathlib import Path
from statistics import mean

root = Path(__file__).resolve().parents[1]
runs = [json.loads((root / f'final-{rate}.json').read_text()) for rate in (50, 20)]
print("FOUR-BAND COORDINATED MODE  |  B210  |  RECEIVE ONLY")
print("Launch", root / 'run-wideband.sh')
print("Settings > 50 MS/s (default) or 20 MS/s > Connect / Reconnect")
print("20 MS/s uses the legacy centres with 160 ms Wi-Fi dwell. Changing rate resets schedule edits.")
print()
print("At 50 MS/s each pass visits one centre in each slot, in this order.")
for slot in runs[0]['slots']:
    print("  ", slot['name'])
print("Sub-GHz uses 5 MS/s. The other slots use the selected input rate.")
print("Wideband dwell is 512 ms for LoRa and 64 ms for each Wi-Fi group, plus 8 ms pre-roll and 100 ms settling.")
print("The 1.136 s wideband estimate excludes hardware, rate switching and host overhead.")
print("The 13/4/5 Wi-Fi primary lists rotate independently. A full sweep takes 13 cycles.")
print("The live checks used ML and disabled extra follow-up visits for fixed order.")
print()
def row(name, fn):
    print(f'{name:40}', *(str(fn(r)).rjust(14) for r in runs))
row('Requested Wi-Fi rate (MS/s)', lambda r: r['wifi_rate_override_hz']/1e6)
row('Test duration (s)', lambda r:r['seconds'])
row('Complete cycles', lambda r:r['cycles'])
row('Average cycle (s)', lambda r:round(mean(r['measured_cycle_s']),2))
row('Order violations',lambda r:r['visit_order_violations'])
row('Overflows',lambda r:r['overflows'])
row('Empty captures',lambda r:r['empty_captures'])
row('Processing lane drops',lambda r:sum(s['lane_drops'] for s in r['slots']))
row('Observer metadata mismatches',lambda r:r['observer_record_mismatch'])
row('Valid visits',lambda r:sum(s['valid'] for s in r['slots']))
row('Total visits',lambda r:sum(s['visits'] for s in r['slots']))
row('FCS-valid Wi-Fi frames',lambda r:sum(r['fcs_valid_frames_by_band'].values()))
row('BLE packets',lambda r:r['short_range']['ble_packets'])
row('802.15.4 frames',lambda r:r['short_range']['zigbee_frames'])
row('LoRa capture records',lambda r:r['lora_capture_records'])
row('Valid LoRa headers',lambda r:r['lora_header_valid_rows'])
row('ML processed',lambda r:r['ml']['processed'])
row('ML invalid',lambda r:r['ml']['invalid'])
row('Drone timing completed',lambda r:r['symbol_timing']['completed'])
row('Drone timing invalid',lambda r:r['symbol_timing']['invalid'])
row('Native worker samples dropped',lambda r:r['native']['dropped'])
row('Native worker packets',lambda r:r['native']['packets'])
print()
for r in runs:
    print('Visits at',r['wifi_rate_override_hz']/1e6,'MS/s')
    for slot in r['slots']:
        print(' ',slot['name'],slot['valid'],'valid of',slot['visits'])
print('Short receive-only comparisons do not establish sustained reliability.')
print('These historical runs predate native 50 MS/s timing. No live drone decode was verified.')
print('Packet counts depend on traffic. Zero packets do not prove a decoder failure.')
print('20 and 50 MS/s are sample rates. Usable RF width was not measured.')
print('The current scanner still processes one Wi-Fi primary per visit.')
print('The B210 retunes between bands. The X310 was not tested.')
print()
print('Offline checks and live logs are separate. See update-tests.log,')
print('final-tests.log and final-50.json / final-20.json in the isolated folder.')
