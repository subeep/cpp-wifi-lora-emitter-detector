#pragma once
#include "coordinated_schedule.hpp"

namespace rfmon::coord {

inline constexpr double gui_default_rate = 50e6;

inline bool four_band_rate(double rate) { return rate == 48e6 || rate == 50e6; }

// RF coverage rotates independently of the one Wi-Fi primary decoded per visit.
// The last two fields are inclusive primary numbers, in the band's channel map.
struct CoverageWindow { size_t slot; double hz; int first, last; };
inline constexpr CoverageWindow coverage_windows[] = {
    {1,2418.5e6,1,4}, {1,2442.5e6,5,9}, {1,2465.5e6,10,13},
    {2,5172e6,36,36}, {2,5208e6,40,44}, {2,5242e6,48,48},
    {3,5743e6,149,149}, {3,5775e6,153,157}, {3,5806e6,161,161}, {3,5832e6,165,165}
};

inline double window_primary(const Visit& v, size_t turn) {
    if (v.kind == VisitKind::WifiChannel && four_band_rate(v.sample_rate_hz))
        for (const auto& w : coverage_windows) {
            if (w.hz != v.center_hz || v.band != (w.slot == 1 ? BAND_WIFI_2G4 : BAND_WIFI_5G)) continue;
            const int stride = w.slot == 1 ? 1 : 4;
            const int ch = w.first + stride * int(turn % ((w.last-w.first)/stride + 1));
            return (w.slot == 1 ? wifi_2g4_channels() : wifi_5g_channels()).at(ch);
        }
    return v.center_hz - WIFI_CHANNEL_CAPTURE_OFFSET_HZ;
}

inline Schedule schedule_for_rate(double rate) {
    if (!four_band_rate(rate)) {
        auto legacy = default_schedule(rate);
        // Keep the original channel sequence at 20 MS/s. 168 ms at SC16
        // fits the same USB ring as the shorter 50 MS/s captures.
        if (rate == 20e6)
            for (auto& slot : legacy.slots)
                if (slot.band != BAND_SUB_GHZ) slot.dwell_s = 0.160;
        return legacy;
    }
    Schedule s;
    // Keep LoRa packet time intact. Wideband captures have 160 ms after pre-roll.
    s.settle_s = 0.020;
    s.slots = {
        {BAND_SUB_GHZ, true, 1, 0.512, {}, "Sub-GHz LoRa"},
        {BAND_WIFI_2G4, true, 1, 0.160, {}, "2.4 GHz"},
        {BAND_WIFI_5G, true, 1, 0.160, {}, "5.1 GHz"},
        {BAND_WIFI_5G, true, 1, 0.160, {}, "5.8 GHz"}
    };
    const auto sub = scan_plan_for_band(BAND_SUB_GHZ).front();
    s.slots[0].visits.push_back({sub.band, VisitKind::SubGhz, sub.center_hz, sub.sample_rate_hz, sub.label});
    for (const auto& w : coverage_windows) {
        auto& slot = s.slots.at(w.slot);
        char label[80];
        std::snprintf(label, sizeof label, "%s wideband (%.1f MHz)", slot.name.c_str(), w.hz/1e6);
        slot.visits.push_back({slot.band, VisitKind::WifiChannel, w.hz, rate, label});
    }
    return s;
}
} // namespace rfmon::coord
