#pragma once
// Lightbridge follow-up visits (coordinated mode; docs/LIGHTBRIDGE_UI_INTEGRATION_PLAN.md).
//
// An ordinary visit gives the Lightbridge decoder 160 ms of a band every few seconds. When a
// Lightbridge link is seen (its 10.9 kHz symbol timing), or the decoder reads a packet, this
// queue asks the scanner for extra, longer visits centred on that aircraft so its telemetry
// keeps arriving. Until a packet gives the exact channel, the visit is centred where the link
// was heard. "Follow" (from the Drones page) pins one channel and raises the time share.
//
// Plain state and arithmetic behind one mutex, like droneid_followup.hpp: no radio, threads or
// decoder. The scanner calls plan() once per cycle. Times are steady-clock seconds.
#include "droneid_followup.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace rfmon::lightbridge_followup {

using droneid_followup::Band;
using droneid_followup::Visit;

struct Config {
    double dwell_s = 0.5;        // valid time per visit: about the decoder's own window
    double max_share = 0.25;     // most of the scanner's time these visits may take
    double focus_share = 0.5;    // ... while the user follows an aircraft
    double hold_s = 30;          // a target ends this long after its last sighting
    double merge_hz = 4e6;       // sightings this close are one target
    // A target opened by link timing alone gets this many visits to yield a packet; then that
    // part of the band rests for cooldown_s. (Wi-Fi at 5.8 GHz is sometimes timed as Lightbridge.)
    int max_link_visits = 6;
    double cooldown_s = 120;
};

inline std::string validate(const Config& c) {
    if (!(c.dwell_s >= 0.2 && c.dwell_s <= 1.0)) return "Lightbridge follow-up dwell must be 0.2-1.0 s";
    if (!(c.max_share >= 0 && c.max_share <= 0.5) || !(c.focus_share >= c.max_share && c.focus_share <= 0.6))
        return "Lightbridge follow-up share out of range";
    if (!(c.hold_s >= 1 && c.hold_s <= 600)) return "Lightbridge follow-up hold out of range";
    return "";
}

// A Lightbridge link (packet = false: hz is the capture centre it was heard in) or a decoded
// packet (packet = true: hz is the aircraft's channel).
struct Sighting { double hz = 0, seen_s = 0; bool packet = false; };

struct Target {
    double hz = 0;           // channel when `exact`, else the centre the link was heard at
    bool exact = false;
    double opened_s = 0, last_s = 0;
    uint64_t visits = 0;
};

struct Status {
    bool enabled = true;
    std::vector<Target> targets;
    double focus_hz = 0;
    double credit_s = 0;
    uint64_t planned = 0, visits = 0, valid_visits = 0, requests = 0, expired = 0, gave_up = 0, suppressed = 0;
};

// Capture centre for a channel: off the channel so it stays clear of the DC notch, and well
// inside the decoder's reach (about +-15.3 MHz at 50 MS/s, +-3 MHz at 20 MS/s).
inline double capture_offset_hz(double rate_hz) { return rate_hz >= 40e6 ? 5e6 : 1.5e6; }

class Followup {
public:
    explicit Followup(Config config = {}) : config_(validate(config).empty() ? config : Config{}) {}

    Config config() const { std::lock_guard lock(mutex_); return config_; }
    bool set_config(const Config& c) {
        if (!validate(c).empty()) return false;
        std::lock_guard lock(mutex_);
        config_ = c;
        return true;
    }
    void set_enabled(bool on) {
        std::lock_guard lock(mutex_);
        status_.enabled = on;
        if (!on) { status_.targets.clear(); status_.focus_hz = 0; status_.credit_s = 0; }
    }
    bool enabled() const { std::lock_guard lock(mutex_); return status_.enabled; }

    void set_link_source(std::function<std::vector<Sighting>()> f) { std::lock_guard lock(mutex_); link_source_ = std::move(f); }
    void set_packet_source(std::function<std::vector<Sighting>()> f) { std::lock_guard lock(mutex_); packet_source_ = std::move(f); }
    void seen(const Sighting& s) { std::lock_guard lock(mutex_); on_sighting(s); }

    // Follow one aircraft: its channel every cycle at the higher share. Ends with the target.
    void focus(double channel_hz, double now_s) {
        std::lock_guard lock(mutex_);
        if (!status_.enabled || !(channel_hz > 0)) return;
        on_sighting({channel_hz, now_s, true});
        status_.focus_hz = channel_hz;
    }
    void clear_focus() { std::lock_guard lock(mutex_); status_.focus_hz = 0; }
    double focus_hz() const { std::lock_guard lock(mutex_); return status_.focus_hz; }

    std::vector<Visit> plan(double now_s, double cycle_s, double overhead_s, double rate_hz) {
        std::function<std::vector<Sighting>()> links, packets;
        { std::lock_guard lock(mutex_); links = link_source_; packets = packet_source_; }
        std::vector<Sighting> fresh;
        try {
            if (packets) for (const auto& s : packets()) fresh.push_back(s);
            if (links) for (const auto& s : links()) fresh.push_back(s);
        } catch (...) {}

        std::lock_guard lock(mutex_);
        // Packets first: an exact channel absorbs the link sightings around it.
        for (const auto& s : fresh) if (s.packet && s.seen_s > packet_mark_) on_sighting(s);
        for (const auto& s : fresh) if (s.packet) packet_mark_ = std::max(packet_mark_, s.seen_s);
        for (const auto& s : fresh) if (!s.packet && s.seen_s > link_mark_) on_sighting(s);
        for (const auto& s : fresh) if (!s.packet) link_mark_ = std::max(link_mark_, s.seen_s);
        expire(now_s);
        for (auto it = status_.targets.begin(); it != status_.targets.end();) {
            if (!it->exact && int(it->visits) >= config_.max_link_visits) {
                cooldowns_.push_back({it->hz, now_s + config_.cooldown_s});
                ++status_.gave_up;
                it = status_.targets.erase(it);
            } else {
                ++it;
            }
        }
        cooldowns_.erase(std::remove_if(cooldowns_.begin(), cooldowns_.end(),
                                        [&](const auto& c) { return now_s > c.second; }), cooldowns_.end());

        std::vector<Visit> out;
        if (!status_.enabled || status_.targets.empty() || !(cycle_s > 0) || !(overhead_s >= 0) || !(rate_hz > 0)) {
            status_.credit_s = 0;
            return out;
        }
        const double share = status_.focus_hz > 0 ? config_.focus_share : config_.max_share;
        const double cost = config_.dwell_s + overhead_s;
        status_.credit_s = std::min(status_.credit_s + share / (1 - share) * cycle_s, 4 * cost);
        while (status_.credit_s >= cost && out.size() < 4) {
            Target* t = nullptr;
            if (status_.focus_hz > 0) {
                for (auto& x : status_.targets) if (std::abs(x.hz - status_.focus_hz) <= config_.merge_hz) t = &x;
            }
            if (!t) t = &status_.targets[cursor_++ % status_.targets.size()];
            double centre = t->hz;
            if (t->exact) {
                centre = t->hz + capture_offset_hz(rate_hz);
            } else if (rate_hz < 40e6) {
                // 20 MS/s reaches only +-3 MHz: step around where the link was heard.
                static constexpr double steps[] = {0, -6e6, 6e6};
                centre = t->hz + steps[t->visits % 3];
            }
            Band band;
            if (!droneid_followup::band_of(t->hz, band)) { status_.credit_s = 0; break; }
            char text[80];
            std::snprintf(text, sizeof text, "Lightbridge follow-up %.1f MHz%s", t->hz / 1e6, t->exact ? "" : " (link)");
            out.push_back({band, t->hz, centre, config_.dwell_s, text});
            ++t->visits;
            status_.credit_s -= cost;
            ++status_.planned;
            if (status_.focus_hz > 0) break;  // one focused visit per cycle keeps the rest of the scan going
        }
        return out;
    }

    void visit_done(const Visit&, uint64_t capture_seq, bool valid) {
        std::lock_guard lock(mutex_);
        ++status_.visits;
        status_.valid_visits += valid;
        if (capture_seq) {
            captures_.push_back(capture_seq);
            if (captures_.size() > 32) captures_.pop_front();
        }
    }
    bool is_followup_capture(uint64_t capture_seq) const {
        std::lock_guard lock(mutex_);
        return capture_seq && std::find(captures_.begin(), captures_.end(), capture_seq) != captures_.end();
    }
    Status status() const { std::lock_guard lock(mutex_); return status_; }

private:
    void on_sighting(const Sighting& s) {
        Band band;
        if (!status_.enabled || !std::isfinite(s.seen_s) || !(s.hz > 0) || !droneid_followup::band_of(s.hz, band)) return;
        // Two exact channels are one target only when they nearly agree; a link's capture holds
        // every channel within about 20 MHz of where it was heard.
        Target* best = nullptr;
        double best_d = 1e300;
        for (auto& t : status_.targets) {
            if ((t.hz < 3e9) != (s.hz < 3e9)) continue;
            const double d = std::abs(t.hz - s.hz);
            const double limit = t.exact && s.packet ? config_.merge_hz : 20e6;
            if (d <= limit && d < best_d) { best = &t; best_d = d; }
        }
        if (best) {
            if (s.packet) { best->hz = s.hz; best->exact = true; }
            best->last_s = std::max(best->last_s, s.seen_s);
            return;
        }
        if (!s.packet)
            for (const auto& [hz, until] : cooldowns_)
                if ((hz < 3e9) == (s.hz < 3e9) && std::abs(hz - s.hz) <= 20e6 && s.seen_s < until) {
                    ++status_.suppressed;
                    return;
                }
        if (status_.targets.size() >= 8) return;
        status_.targets.push_back({s.hz, s.packet, s.seen_s, s.seen_s, 0});
        ++status_.requests;
    }
    void expire(double now_s) {
        const auto before = status_.targets.size();
        status_.targets.erase(std::remove_if(status_.targets.begin(), status_.targets.end(),
                                             [&](const Target& t) { return now_s - t.last_s > config_.hold_s; }),
                              status_.targets.end());
        status_.expired += before - status_.targets.size();
        if (status_.focus_hz > 0 &&
            std::none_of(status_.targets.begin(), status_.targets.end(),
                         [&](const Target& t) { return std::abs(t.hz - status_.focus_hz) <= config_.merge_hz; }))
            status_.focus_hz = 0;
    }

    mutable std::mutex mutex_;
    Config config_;
    Status status_;
    std::function<std::vector<Sighting>()> link_source_, packet_source_;
    double link_mark_ = -1e300, packet_mark_ = -1e300;
    std::size_t cursor_ = 0;
    std::deque<uint64_t> captures_;
    std::vector<std::pair<double, double>> cooldowns_;  // (hz, until_s) after a link-only target gave up
};

}  // namespace rfmon::lightbridge_followup
