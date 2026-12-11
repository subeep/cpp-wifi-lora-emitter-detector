#include "four_band_schedule.hpp"
#include "shortrange/monitor.hpp"
#include "shortrange_synth.hpp"
#include <iostream>
#include <set>
#include <stdexcept>

using namespace rfmon;
using namespace shortrange_synth;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Independent test source: reconstruct the 4 MS/s waveform on a 48 or
// 100 MS/s grid, then take every second sample for the 50 MS/s fixture.
void inject(std::vector<cf>& iq, size_t at, const std::vector<cf>& bb, double offset, double rate) {
    const size_t stride = rate == 50e6 ? 2 : 1;
    const size_t up = rate * stride / 4e6;
    std::vector<cf> grid(bb.size() * up);
    for (size_t i = 0; i < bb.size(); ++i) grid[i * up] = bb[i] * float(up);
    const auto wave = decimate_fir(grid, blackman_lowpass(0.5 / up, 0.25 / up), stride);
    for (size_t i = 0; i < wave.size(); ++i)
        iq.at(at+i) += wave[i] * cf(std::polar(0.2, 2*M_PI*offset*i/rate));
}

int main() {
    static_assert(coord::gui_default_rate == 50e6);
    auto compatibility = coord::schedule_for_rate(20e6);
    for (auto& slot : compatibility.slots) {
        require(slot.dwell_s == (slot.band == BAND_SUB_GHZ ? 0.512 : 0.160), "20 MS/s dwell");
        slot.dwell_s = 0.512;
    }
    require(coord::schedule_hash(compatibility) == coord::schedule_hash(coord::default_schedule(20e6)), "legacy order");
    for (double rate : {48e6, 50e6}) {
        const auto s = coord::schedule_for_rate(rate);
        require(s.slots.size() == 4 && coord::validate(s, rate).empty(), "validation");
        require(!coord::validate(s, 20e6).empty(), "rate limit");
        require(std::abs(coord::estimate(s).cycle_s - 1.104) < 1e-9, "cycle time");
        require(s.slots[0].dwell_s == .512 && s.settle_s == .020 && s.preroll_s == .008, "timing");
        const size_t sizes[] = {1,3,3,4};
        std::set<double> primaries;
        const double lo[] = {863e6,2400e6,5150e6,5725e6}, hi[] = {868e6,2484e6,5250e6,5850e6};
        for (size_t i = 0; i < 4; ++i) {
            auto slot = s.slots[i];
            size_t cursor = 0;
            std::set<double> seen;
            for (size_t j = 0; j < sizes[i]; ++j) {
                auto idx = coord::next_visits(slot, cursor);
                require(idx.size() == 1 && idx.front() == j, "rotation");
                const auto& v = slot.visits.at(idx.front());
                require(v.center_hz >= lo[i] && v.center_hz <= hi[i], "band order");
                require(v.sample_rate_hz == (i ? rate : 5e6), "visit rate");
                seen.insert(v.center_hz);
            }
            require(cursor == 0 && seen.size() == sizes[i], "full sweep");
            if (i) {
                require(slot.dwell_s == .160, "wideband dwell");
                std::vector<double> centres(seen.begin(), seen.end());
                double missing = 0;
                for (auto gap : coord::uncovered(lo[i], hi[i], centres, coord::usable_half_span(rate)))
                    missing += gap.second - gap.first;
                require(missing <= (hi[i]-lo[i]) * .05, "less than 95 percent RF coverage");
                for (const auto& v : slot.visits)
                    for (size_t turn=0; turn<5; ++turn) {
                        double hz = coord::window_primary(v, turn);
                        require(std::abs(hz-v.center_hz)+10e6 <= rate/2, "clipped Wi-Fi primary");
                        primaries.insert(hz);
                    }
            } else {
                for (double hz : LORA_LISTEN_CHANNELS_HZ)
                    require(std::abs(hz-*seen.begin())+250e3 <= coord::usable_half_span(5e6), "LoRa coverage");
            }
            slot.enabled = false;
            require(coord::next_visits(slot, cursor).empty() && !cursor, "disabled slot");
        }
        for (const auto& channels : {wifi_2g4_channels(), wifi_5g_channels()})
            for (auto entry : channels) require(primaries.count(entry.second), "missing Wi-Fi primary");
        std::vector<cf> iq(size_t(rate * 0.010));
        std::mt19937 rng(17);
        std::normal_distribution<float> noise(0, 0.002);
        for (auto& x : iq) x = {noise(rng), noise(rng)};
        const auto center = s.slots[1].visits.at(0).center_hz;
        inject(iq, 10000, ble::modulate(ble_adv_pdu(), 38), 2426e6 - center, rate);
        inject(iq, 150000, ieee802154::modulate(zigbee_beacon()), 2430e6 - center, rate);
        shortrange::Monitor monitor;
        monitor.process(iq.data(), iq.size(), rate, center, "synthetic");
        const auto result = monitor.snapshot();
        std::cout << rate/1e6 << " MS/s: BLE " << result.ble_packets << ", Zigbee " << result.zigbee_frames << std::endl;
        require(result.ble_packets == 1 && result.zigbee_frames == 1, "synthetic decode");
    }
}
