#pragma once
// Lightbridge downlink aircraft as the app holds them (docs/LIGHTBRIDGE_UI_INTEGRATION_PLAN.md).
//
// The worker (tools/lightbridge_worker.cpp) decodes CRC-valid downlink packets and groups them
// into aircraft with Lightbridge Studio's tracker. This header turns its JSON events into the
// aircraft the Drones page shows: identity, the latest value of every decoded field, the recent
// packets, and the reported positions. No decoder code is linked here.
//
// Times are steady-clock: each packet's observation time is the time its visit was handed to the
// monitor plus the packet's offset inside that visit (never "now" at parse time).
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace rfmon::lightbridge {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

inline constexpr char protocol[] = "lightbridge-worker-v1";
// An aircraft stays listed this long after its last packet (the DroneID packet lifetime).
inline constexpr auto aircraft_lifetime = std::chrono::seconds(60);
inline constexpr std::size_t max_recent_packets = 200;
inline constexpr std::size_t max_aircraft = 32;

struct Field {
    std::string message, name, unit, text, confidence;  // confidence: verified / plausible / raw
    double number{};
    bool numeric{};
    Clock::time_point observed{};
    uint64_t updates{};
};

struct Packet {
    uint64_t serial{};  // host arrival order, unique for the monitor's lifetime
    Clock::time_point observed{};
    double device_time_s{}, channel_hz{}, rx_center_hz{}, carrier_offset_hz{};
    std::string modulation, label, sender, receiver, summary, hex;
    int key{-1}, command_set{}, command_id{}, sequence{};
    std::size_t length{};
    double heldout_rms{}, cp_coherence{}, residual_ratio{};
    int good_pilots{};
    int aircraft{};  // host aircraft id
    uint64_t visit{};
    std::vector<Field> fields;
};

struct Fix {
    double latitude{}, longitude{};
    std::optional<double> height_m, speed_m_s;
    Clock::time_point observed{};
};

struct Aircraft {
    int id{};                   // host id, stable while the app runs
    std::string label, model;   // label: model once known, else "Aircraft A"
    std::string session;        // per-power-on session ID once decoded
    int product_code{-1}, key{-1};
    double channel_hz{}, rx_center_hz{}, carrier_offset_hz{};
    std::string modulation;
    Clock::time_point first{}, last{};
    uint64_t packets{};
    std::vector<std::string> order;      // field keys in first-seen order
    std::map<std::string, Field> fields; // "message\x1fname" -> latest value
    std::deque<Packet> recent;           // newest last
    std::deque<Clock::time_point> times; // packet times, last 10 s
    std::optional<Fix> aircraft_fix, home_fix;
    uint64_t version{};                  // bumps on every change

    double rate(Clock::time_point now, double window_s = 5) const {
        std::size_t n = 0;
        for (const auto& t : times) n += t <= now && std::chrono::duration<double>(now - t).count() <= window_s;
        return n / window_s;
    }
    // Newest field of that name, any message.
    const Field* field(const std::string& name) const {
        const Field* best = nullptr;
        for (const auto& [key, f] : fields)
            if (f.name == name && (!best || f.observed > best->observed)) best = &f;
        return best;
    }
    std::optional<double> number(const std::string& name) const {
        const auto* f = field(name);
        if (!f || !f->numeric) return std::nullopt;
        return f->number;
    }
};
using AircraftPtr = std::shared_ptr<const Aircraft>;

inline std::string row_id(int aircraft_id) { return "lightbridge:" + std::to_string(aircraft_id); }

inline std::string key_text(int key) {
    if (key < 0) return "key not settled";
    if (key == 0) return "plaintext";
    char b[16];
    std::snprintf(b, sizeof b, "key 0x%02x", key);
    return b;
}

inline std::string value_text(const Json& v, const std::string& name, const std::string& unit) {
    char b[64];
    if (v.is_boolean()) return v.get<bool>() ? "yes" : "no";
    if (v.is_number_integer() || v.is_number_unsigned()) {
        std::snprintf(b, sizeof b, "%lld", static_cast<long long>(v.get<double>()));
    } else if (v.is_number_float()) {
        const double x = v.get<double>();
        const bool angle = unit == "°" && (name.find("atitude") != std::string::npos || name.find("ongitude") != std::string::npos);
        if (angle) std::snprintf(b, sizeof b, "%.7f", x);
        else if (std::abs(x - std::round(x)) < 1e-9 && std::abs(x) < 1e12) std::snprintf(b, sizeof b, "%.0f", x);
        else std::snprintf(b, sizeof b, "%.2f", x);
    } else if (v.is_string()) {
        return v.get<std::string>();
    } else {
        return v.dump();
    }
    return b;
}

inline bool plausible_fix(double lat, double lon) {
    return std::isfinite(lat) && std::isfinite(lon) && std::abs(lat) <= 90 && std::abs(lon) <= 180 &&
           (std::abs(lat) > 1e-6 || std::abs(lon) > 1e-6);
}

// Parses one worker packet event. Returns false when it is not a usable packet.
inline bool parse_packet(const Json& j, Packet& p) {
    if (!j.is_object() || !j.value("header_crc_valid", false) || !j.value("packet_crc_valid", false)) return false;
    p.label = j.value("command_label", std::string("Unnamed message"));
    p.sender = j.value("sender_name", std::string());
    p.receiver = j.value("receiver_name", std::string());
    p.summary = j.value("summary", std::string());
    p.hex = j.value("hex", std::string());
    p.command_set = j.value("command_set", 0);
    p.command_id = j.value("command_id", 0);
    p.sequence = j.value("sequence", 0);
    p.length = j.value("length", std::size_t{0});
    p.visit = j.value("visit", uint64_t{0});
    p.device_time_s = j.value("device_time_s", 0.0);
    if (const auto r = j.find("radio"); r != j.end() && r->is_object()) {
        p.channel_hz = r->value("channel_hz", 0.0);
        p.rx_center_hz = r->value("rx_center_hz", 0.0);
        p.carrier_offset_hz = r->value("carrier_offset_hz", 0.0);
        p.modulation = r->value("modulation", std::string());
        p.key = r->value("telemetry_key", -1);
        p.heldout_rms = r->value("heldout_rms", 0.0);
        p.cp_coherence = r->value("cp_coherence", 0.0);
        p.residual_ratio = r->value("residual_ratio", 0.0);
        p.good_pilots = r->value("good_pilots", 0);
    }
    if (const auto f = j.find("fields"); f != j.end() && f->is_array())
        for (const auto& item : *f) {
            if (!item.is_object()) continue;
            Field field;
            field.message = p.label;
            field.name = item.value("name", std::string());
            field.unit = item.value("unit", std::string());
            field.confidence = item.value("confidence", std::string());
            const auto& v = item.contains("value") ? item["value"] : Json();
            field.text = value_text(v, field.name, field.unit);
            field.numeric = v.is_number();
            if (field.numeric) field.number = v.get<double>();
            if (!field.name.empty()) p.fields.push_back(std::move(field));
        }
    return true;
}

// The aircraft the app holds, fed from worker events. Worker aircraft ids are mapped to host ids
// so a worker restart (ids start again at 1) or a session merge keeps the same row.
class State {
public:
    // A new worker process: its ids no longer mean the old ones.
    void new_worker() { worker_to_host_.clear(); }

    // `observed` already includes the packet's offset inside its visit.
    void packet(const Json& event, Clock::time_point observed) {
        Packet p;
        if (!parse_packet(event, p)) { ++rejected_; return; }
        const int worker_id = event.value("aircraft_id", 0);
        auto& a = aircraft_for(worker_id, p);
        p.serial = ++serial_;
        p.observed = observed;
        p.aircraft = a.id;
        if (a.packets == 0 || observed < a.first) a.first = observed;
        a.last = std::max(a.last, observed);
        ++a.packets;
        if (p.channel_hz > 0) a.channel_hz = p.channel_hz;
        if (p.rx_center_hz > 0) a.rx_center_hz = p.rx_center_hz;
        a.carrier_offset_hz = p.carrier_offset_hz;
        if (!p.modulation.empty()) a.modulation = p.modulation;
        if (p.key > 0 || (p.key == 0 && a.key < 0)) a.key = p.key;
        a.times.push_back(observed);
        while (!a.times.empty() && observed - a.times.front() > std::chrono::seconds(10)) a.times.pop_front();
        for (const auto& f : p.fields) {
            const std::string key = f.message + '\x1f' + f.name;
            auto it = a.fields.find(key);
            if (it == a.fields.end()) {
                a.order.push_back(key);
                it = a.fields.emplace(key, f).first;
            } else if (it->second.observed > observed) {
                continue;  // an older packet released late by the decoder
            }
            const uint64_t updates = it->second.updates + 1;
            it->second = f;
            it->second.observed = observed;
            it->second.updates = updates;
        }
        update_identity(a, p, observed);
        a.recent.push_back(std::move(p));
        while (a.recent.size() > max_recent_packets) a.recent.pop_front();
        ++a.version;
        ++version_;
        ++packets_;
    }

    // The worker's view of its aircraft: label, model, session, key; merges.
    void aircraft(const Json& list) {
        if (!list.is_array()) return;
        for (const auto& w : list) {
            const int worker_id = w.value("id", 0);
            const auto host = worker_to_host_.find(worker_id);
            if (host == worker_to_host_.end()) continue;
            auto it = aircraft_.find(host->second);
            if (it == aircraft_.end()) continue;
            auto& a = *it->second;
            bool changed = false;
            const auto set = [&](std::string& target, const std::string& value) {
                if (!value.empty() && value != target) { target = value; changed = true; }
            };
            set(a.label, w.value("label", std::string()));
            const auto model = w.value("model", std::string());
            if (!model.empty()) set(a.model, model);
            set(a.session, w.value("session", std::string()));
            if (changed) { ++a.version; ++version_; }
        }
    }
    void merge(int worker_from, int worker_to) {
        const auto from = worker_to_host_.find(worker_from);
        const auto to = worker_to_host_.find(worker_to);
        if (from == worker_to_host_.end()) return;
        if (to == worker_to_host_.end()) { worker_to_host_[worker_to] = from->second; return; }
        if (from->second == to->second) return;
        merge_host(from->second, to->second);
    }

    void expire(Clock::time_point now) {
        for (auto it = aircraft_.begin(); it != aircraft_.end();) {
            if (now > it->second->last && now - it->second->last > aircraft_lifetime) {
                for (auto w = worker_to_host_.begin(); w != worker_to_host_.end();)
                    w = w->second == it->first ? worker_to_host_.erase(w) : std::next(w);
                it = aircraft_.erase(it);
                ++version_;
            } else {
                ++it;
            }
        }
    }
    void clear() { aircraft_.clear(); worker_to_host_.clear(); ++version_; }

    // Immutable copies for the GUI thread (shared, so rows copy cheaply).
    std::vector<AircraftPtr> snapshot() const {
        std::vector<AircraftPtr> out;
        for (const auto& [id, a] : aircraft_) out.push_back(std::make_shared<const Aircraft>(*a));
        return out;
    }
    uint64_t version() const { return version_; }
    uint64_t packets() const { return packets_; }
    uint64_t rejected() const { return rejected_; }
    std::size_t size() const { return aircraft_.size(); }

private:
    Aircraft& aircraft_for(int worker_id, const Packet& p) {
        if (const auto it = worker_to_host_.find(worker_id); it != worker_to_host_.end() && aircraft_.count(it->second))
            return *aircraft_[it->second];
        // A worker id not seen before: the same aircraft as a held one when the key and channel
        // agree (a worker restart), otherwise a new aircraft.
        for (auto& [id, a] : aircraft_) {
            const bool mapped = std::any_of(worker_to_host_.begin(), worker_to_host_.end(),
                                            [&](const auto& w) { return w.second == id; });
            if (mapped) continue;
            if (p.key >= 0 && a->key == p.key && p.channel_hz > 0 && std::abs(a->channel_hz - p.channel_hz) <= 2e6) {
                worker_to_host_[worker_id] = id;
                return *a;
            }
        }
        if (aircraft_.size() >= max_aircraft) {
            auto stalest = std::min_element(aircraft_.begin(), aircraft_.end(),
                                            [](const auto& x, const auto& y) { return x.second->last < y.second->last; });
            for (auto w = worker_to_host_.begin(); w != worker_to_host_.end();)
                w = w->second == stalest->first ? worker_to_host_.erase(w) : std::next(w);
            aircraft_.erase(stalest);
        }
        const int id = ++next_id_;
        auto a = std::make_unique<Aircraft>();
        a->id = id;
        a->label = "Aircraft " + std::string(1, char('A' + (id - 1) % 26));
        worker_to_host_[worker_id] = id;
        return *(aircraft_[id] = std::move(a));
    }
    static void update_identity(Aircraft& a, const Packet& p, Clock::time_point observed) {
        for (const auto& f : p.fields) {
            if (f.name == "Aircraft model" && !f.text.empty()) a.model = f.text;
            if (f.name == "Product type" && f.text.size()) a.product_code = std::atoi(f.text.c_str());
            if (f.name.rfind("Session ID", 0) == 0 && !f.text.empty()) a.session = f.text;
        }
        if (p.command_set == 0x09 && p.command_id == 0x01) {
            const auto lat = value(p, "Latitude"), lon = value(p, "Longitude");
            if (lat && lon && plausible_fix(*lat, *lon)) {
                Fix fix{*lat, *lon, value(p, "Height"), {}, observed};
                const auto vx = value(p, "Velocity x"), vy = value(p, "Velocity y");
                if (vx && vy) fix.speed_m_s = std::hypot(*vx, *vy);
                a.aircraft_fix = fix;
            }
        } else if (p.command_set == 0x09 && p.command_id == 0x02) {
            const auto lat = value(p, "Home latitude"), lon = value(p, "Home longitude");
            if (lat && lon && plausible_fix(*lat, *lon)) a.home_fix = Fix{*lat, *lon, {}, {}, observed};
        }
    }
    static std::optional<double> value(const Packet& p, const std::string& name) {
        for (const auto& f : p.fields)
            if (f.name == name && f.numeric) return f.number;
        return std::nullopt;
    }
    void merge_host(int from, int to) {
        auto src = aircraft_.find(from), dst = aircraft_.find(to);
        if (src == aircraft_.end() || dst == aircraft_.end()) return;
        auto& a = *dst->second;
        const auto& b = *src->second;
        a.first = std::min(a.first, b.first);
        a.last = std::max(a.last, b.last);
        a.packets += b.packets;
        for (const auto& key : b.order) {
            const auto& f = b.fields.at(key);
            auto it = a.fields.find(key);
            if (it == a.fields.end()) { a.order.push_back(key); a.fields.emplace(key, f); }
            else if (f.observed > it->second.observed) it->second = f;
        }
        for (const auto& p : b.recent) a.recent.push_back(p);
        std::stable_sort(a.recent.begin(), a.recent.end(), [](const Packet& x, const Packet& y) { return x.serial < y.serial; });
        while (a.recent.size() > max_recent_packets) a.recent.pop_front();
        for (auto& p : a.recent) p.aircraft = a.id;
        if (a.model.empty()) a.model = b.model;
        if (a.session.empty()) a.session = b.session;
        if (b.aircraft_fix && (!a.aircraft_fix || b.aircraft_fix->observed > a.aircraft_fix->observed)) a.aircraft_fix = b.aircraft_fix;
        if (b.home_fix && (!a.home_fix || b.home_fix->observed > a.home_fix->observed)) a.home_fix = b.home_fix;
        for (auto& w : worker_to_host_) if (w.second == from) w.second = to;
        aircraft_.erase(src);
        ++a.version;
        ++version_;
    }

    std::map<int, std::unique_ptr<Aircraft>> aircraft_;
    std::map<int, int> worker_to_host_;
    int next_id_ = 0;
    uint64_t serial_ = 0, version_ = 0, packets_ = 0, rejected_ = 0;
};

}  // namespace rfmon::lightbridge
