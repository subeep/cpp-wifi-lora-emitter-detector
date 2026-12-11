#pragma once
// Connects the Lightbridge follow-up queue to the link-timing monitor and the Lightbridge
// decoder. In main.cpp, before the Scanner is built:
//     rfmon::lightbridge_followup::Followup lightbridge_followup;
//     rfmon::lightbridge_followup::connect(lightbridge_followup, symbol_timing, lightbridge_monitor);
// and after it is built:
//     scanner.set_lightbridge_followup(&lightbridge_followup);
#include "droneid_followup_wiring.hpp"
#include "lightbridge_followup.hpp"
#include "lightbridge_monitor.hpp"

#include <cstring>

namespace rfmon::lightbridge_followup {

// `timing` and `monitor` must outlive `followup`'s use by the scanner.
inline void connect(Followup& followup, const symbol_timing::Monitor& timing, lightbridge::Monitor& monitor) {
    followup.set_link_source([&timing] {
        std::vector<Sighting> out;
        for (const auto& r : timing.snapshot().history)
            if (r.timing_group && std::strcmp(r.timing_group, "32.8kHz") == 0)
                out.push_back({r.center, droneid_followup::steady_seconds(r.observed), false});
        return out;
    });
    followup.set_packet_source([&monitor] {
        std::vector<Sighting> out;
        if (!monitor.running()) return out;
        for (const auto& p : monitor.recent_packets())
            if (p.channel_hz > 0) out.push_back({p.channel_hz, droneid_followup::steady_seconds(p.observed), true});
        return out;
    });
    monitor.priority = [&followup](uint64_t capture_seq) { return followup.is_followup_capture(capture_seq); };
}

}  // namespace rfmon::lightbridge_followup
