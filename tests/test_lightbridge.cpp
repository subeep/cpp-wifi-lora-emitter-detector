// Lightbridge downlink in the app, without the decoder (docs/LIGHTBRIDGE_UI_INTEGRATION_PLAN.md):
// worker events -> aircraft state, aircraft -> Drones-page rows and their evidence level, the band
// bar mark, and the follow-up queue's planning. Packets are real worker output from a recorded
// Phantom 4 (tests/fixtures/lightbridge/p4_packets.json).
#include "drones/band_bar.hpp"
#include "drones/drone_tracks.hpp"
#include "drones/evidence_remote_id.hpp"
#include "drones/lightbridge_followup.hpp"
#include "drones/lightbridge_state.hpp"
#include "drones/model_verdict.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace rfmon;
namespace lb = rfmon::lightbridge;
namespace dc = rfmon::drone_claims;
using lb::Json;

namespace {
int checks = 0;
void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
    ++checks;
}
Json fixture() {
    std::ifstream f(std::string(PROJECT_ROOT_DIR) + "/tests/fixtures/lightbridge/p4_packets.json");
    if (!f) throw std::runtime_error("fixture missing");
    Json j;
    f >> j;
    return j["packets"];
}
Json by_label(const Json& packets, const std::string& label, std::size_t nth = 0) {
    for (const auto& p : packets)
        if (p.value("command_label", std::string()) == label && nth-- == 0) return p;
    throw std::runtime_error("no fixture packet " + label);
}
void set_field(Json& p, const std::string& name, const Json& value) {
    for (auto& f : p["fields"])
        if (f["name"] == name) f["value"] = value;
}
}  // namespace

int main() try {
    const auto packets = fixture();
    const auto t0 = lb::Clock::now();
    const auto at = [&](double s) { return t0 + std::chrono::duration_cast<lb::Clock::duration>(std::chrono::duration<double>(s)); };

    // ------------------------------------------------------------ state from worker events
    {
        lb::Packet p;
        require(lb::parse_packet(by_label(packets, "Battery"), p) && p.command_set == 5 && p.key == 0 &&
                    p.modulation == "qam16" && p.channel_hz > 2.46e9 && !p.fields.empty(),
                "a worker packet parses with its radio block and fields");
        Json bad = by_label(packets, "Battery");
        bad["packet_crc_valid"] = false;
        require(!lb::parse_packet(bad, p), "a packet without both CRCs is refused");
    }
    lb::State state;
    for (std::size_t i = 0; i < packets.size(); ++i) state.packet(packets[i], at(packets[i].value("device_time_s", 0.0)));
    state.aircraft(Json::array({{{"id", 1}, {"label", "Phantom 4"}, {"model", "Phantom 4"}, {"session", ""}}}));
    auto snap = state.snapshot();
    require(snap.size() == 1, "one aircraft from one worker aircraft id");
    {
        const auto& a = *snap.front();
        require(a.model == "Phantom 4" && a.product_code == 11 && a.key == 0 && a.modulation == "qam16",
                "model, product code, key and modulation from the packets");
        require(a.session.rfind("17d18364a6ab3503", 0) == 0, "session ID from the HD-link session message");
        require(a.packets == packets.size() && a.recent.size() == packets.size(), "every packet counted and kept");
        require(a.field("Charge") && a.field("Charge")->text == "43" && a.field("Pack voltage") &&
                    a.field("Gimbal yaw") && a.number("Gimbal yaw").value() < -11,
                "latest field values, text and number");
        require(!a.aircraft_fix && !a.home_fix, "no position: the recording has no GPS fix and no home point");
        require(lb::row_id(a.id) == "lightbridge:1", "row id");
    }
    {
        // A GPS fix and a home point, then an older packet released late: the newer values stay.
        Json osd = by_label(packets, "GPS / attitude (OSD general)");
        set_field(osd, "Latitude", 61.4981);
        set_field(osd, "Longitude", 23.7610);
        set_field(osd, "Height", 42.5);
        set_field(osd, "Velocity x", 3.0);
        set_field(osd, "Velocity y", 4.0);
        state.packet(osd, at(30));
        Json home = by_label(packets, "Home point");
        home["fields"] = Json::array({{{"name", "Home point set"}, {"value", true}, {"unit", ""}, {"confidence", "plausible"}},
                                      {{"name", "Home latitude"}, {"value", 61.4979}, {"unit", "°"}, {"confidence", "plausible"}},
                                      {{"name", "Home longitude"}, {"value", 23.7605}, {"unit", "°"}, {"confidence", "plausible"}}});
        state.packet(home, at(31));
        Json late = by_label(packets, "GPS / attitude (OSD general)", 0);
        set_field(late, "Height", 1.0);
        state.packet(late, at(29));
        const auto a = state.snapshot().front();
        require(a->aircraft_fix && std::abs(a->aircraft_fix->latitude - 61.4981) < 1e-9 && a->aircraft_fix->height_m == 42.5 &&
                    std::abs(*a->aircraft_fix->speed_m_s - 5.0) < 1e-9,
                "aircraft position, height and ground speed from the OSD message");
        require(a->home_fix && std::abs(a->home_fix->longitude - 23.7605) < 1e-9, "home point");
        require(a->number("Height").value() == 42.5, "a late older packet does not overwrite a newer field");
        require(a->field("Latitude")->text == "61.4981000", "latitude shown with seven decimals");
    }
    {
        // Worker restart: ids start at 1 again; the same key and channel continue the same row.
        const auto before = state.snapshot().front()->id;
        state.new_worker();
        Json p = by_label(packets, "Battery");
        p["aircraft_id"] = 7;
        state.packet(p, at(40));
        require(state.size() == 1 && state.snapshot().front()->id == before, "a worker restart keeps the aircraft's row");
        // A second aircraft (another key and channel), then the worker merges it into the first.
        Json q = by_label(packets, "Battery");
        q["aircraft_id"] = 8;
        q["radio"]["telemetry_key"] = 0xd3;
        q["radio"]["channel_hz"] = 5820e6;
        state.packet(q, at(41));
        require(state.size() == 2, "a different key and channel is another aircraft");
        state.merge(8, 7);
        require(state.size() == 1 && state.snapshot().front()->packets == packets.size() + 5,
                "a session merge folds the rows and their packets");
        state.expire(at(41) + lb::aircraft_lifetime + std::chrono::seconds(1));
        require(state.size() == 0, "an aircraft expires after its lifetime");
    }
    {
        lb::State capped;
        Json p = by_label(packets, "Battery");
        for (int i = 0; i < 250; ++i) capped.packet(p, at(i * 0.01));
        require(capped.snapshot().front()->recent.size() == lb::max_recent_packets && capped.snapshot().front()->packets == 250,
                "recent packets are capped, the count is not");
    }

    // ------------------------------------------------------------ rows and evidence level
    lb::State live;
    const auto now = at(20);
    for (const auto& p : packets) live.packet(p, at(p.value("device_time_s", 0.0)));
    const auto aircraft = live.snapshot();
    dc::Store store;
    auto rows = dc::detections(store, now, {}, aircraft);
    require(rows.size() == 1 && rows.count("lightbridge:1"), "a decoded aircraft is a row by itself");
    {
        const auto& row = rows.at("lightbridge:1");
        const auto v = dc::verdict(row);
        require(v.tier == dc::Tier::Confirmed && v.model == "Phantom 4" && v.link == "Lightbridge" &&
                    dc::model_and_link(v) == "Phantom 4 · Lightbridge",
                "Confirmed: the downlink's OSD message names the model");
        require(row.group == "32.8kHz" && row.band == "2.4 GHz" && dc::evidence_sources(row) == "Lightbridge telemetry",
                "Lightbridge group, band and evidence source");
        require(dc::display_identity(row).find("plaintext") != std::string::npos, "identity names the telemetry key");
        require(dc::row_observed(row, now) == aircraft.front()->last && dc::row_first_observed(row, now) == aircraft.front()->first,
                "the row's times are the packets' times");
        const auto marks = band_bar::marks(row, now);
        require(marks.size() == 1 && marks[0].kind == band_bar::Kind::Lightbridge && marks[0].point() &&
                    std::abs(marks[0].centre() - aircraft.front()->channel_hz) < 1,
                "band bar: a point at the decoded channel");
    }
    {
        // Packets but no OSD message yet (the P4 Pro recordings): Confirmed, model pending.
        auto a = std::make_shared<lb::Aircraft>(*aircraft.front());
        a->model.clear();
        a->product_code = -1;
        auto r = dc::detections(store, now, {}, {a});
        auto v = dc::verdict(r.begin()->second);
        require(v.tier == dc::Tier::Confirmed && v.model == "DJI Lightbridge aircraft (model pending)",
                "Confirmed before the model message arrives");
        a->model = "Unknown product 99";
        a->product_code = 99;
        r = dc::detections(store, now, {}, {a});
        v = dc::verdict(r.begin()->second);
        require(v.tier == dc::Tier::Unknown && v.model.find("99") != std::string::npos, "a product code not in the table");
        r = dc::detections(store, aircraft.front()->last + lb::aircraft_lifetime + std::chrono::seconds(2), {}, aircraft);
        require(r.empty(), "the row goes once the packets are older than the lifetime");
    }
    {
        // A Lightbridge link-only row in the same band folds into the aircraft's row; one in the
        // other band stays its own.
        dc::Store s;
        rfmon::symbol_timing::Result link;
        link.run_id = "run";
        link.radio_session = 1;
        link.observed = now - std::chrono::seconds(2);
        link.timing_group = "32.8kHz";
        link.link_clock = rfmon::link_clock::Estimate{rfmon::link_clock::Link::lightbridge, -4.0, 1.0, 24};
        int seq = 10;
        for (double ppm : {-4.0, -3.6, -4.3}) {
            link.capture_seq = ++seq;
            link.center = 2465.5e6;
            link.link_clock->ppm = ppm;
            s.timing(link);
        }
        for (double ppm : {-4.1, -3.9, -4.2}) {
            link.capture_seq = ++seq;
            link.center = 5806e6;
            link.link_clock->ppm = ppm;
            s.timing(link);
        }
        require(dc::detections(s, now).size() == 2, "two confirmed Lightbridge link rows without the decoder");
        auto r = dc::detections(s, now, {}, aircraft);
        require(r.size() == 2 && r.count("lightbridge:1") && r.at("lightbridge:1").timing && !r.at("lightbridge:1").link_id.empty(),
                "the 2.4 GHz link folds into the decoded aircraft's row");
        require(dc::verdict(r.at("lightbridge:1")).detail.find("fits") != std::string::npos, "the folded link is mentioned");
    }
    {
        dc::DroneTracks tracks;
        const auto events = tracks.update(rows, now);
        require(!events.empty() && events.front().event == "opened" && events.front().track.best.tier == dc::Tier::Confirmed,
                "a decoded Lightbridge aircraft opens a drone track at the Confirmed level");
    }

    // ------------------------------------------------------------ follow-up planning
    {
        lightbridge_followup::Followup f;
        double t = 1000;
        require(f.plan(t, 1.1, 0.028, 50e6).empty(), "nothing to follow, no visits");
        f.seen({2442.5e6, t, false});  // link heard in the 2442.5 MHz capture
        std::vector<lightbridge_followup::Visit> v;
        for (int c = 0; c < 3 && v.empty(); ++c) v = f.plan(t + c * 1.1, 1.1, 0.028, 50e6);  // credit builds over cycles
        require(v.size() == 1 && v[0].center_hz == 2442.5e6 && v[0].dwell_s == 0.5,
                "a Lightbridge link asks for a 500 ms visit where it was heard");
        f.seen({2426.5e6, t + 1, true});  // the decoder reads its channel
        v = f.plan(t + 2, 1.1, 0.028, 50e6);
        auto st = f.status();
        require(st.targets.size() == 1 && st.targets[0].exact && st.targets[0].hz == 2426.5e6,
                "a packet turns the link target into its exact channel");
        // Share: over many cycles the visits stay within 25 % of the scanner's time.
        double ordinary = 0, extra = 0;
        for (int c = 0; c < 200; ++c) {
            t += 1.1;
            f.seen({2426.5e6, t, true});
            for (const auto& x : f.plan(t, 1.1, 0.028, 50e6)) {
                extra += x.dwell_s + 0.028;
                require(x.center_hz == 2426.5e6 + 5e6, "the capture sits 5 MHz off the channel at 50 MS/s");
            }
            ordinary += 1.1;
        }
        require(extra / (ordinary + extra) <= 0.26 && extra / (ordinary + extra) > 0.2, "follow-ups take about 25 % at most");
        f.focus(2426.5e6, t);
        int focused = 0;
        for (int c = 0; c < 20; ++c) {
            t += 1.1;
            f.seen({2426.5e6, t, true});
            focused += int(f.plan(t, 1.1, 0.028, 50e6).size());
        }
        require(focused >= 17 && f.focus_hz() == 2426.5e6, "following an aircraft visits it nearly every cycle");
        t += 31;
        f.plan(t, 1.1, 0.028, 50e6);
        require(f.focus_hz() == 0 && f.status().targets.empty(), "following ends 30 s after the aircraft was last heard");
        // 20 MS/s: the decoder reaches only +-3 MHz, so a link-only target is searched around.
        f.seen({5775e6, t, false});
        std::set<double> centres;
        for (int c = 0; c < 6; ++c) {
            t += 3;
            f.seen({5775e6, t, false});
            for (const auto& x : f.plan(t, 1.1, 0.028, 20e6)) centres.insert(x.center_hz);
        }
        require(centres.count(5775e6) && centres.count(5769e6) && centres.count(5781e6), "20 MS/s steps around the link");
        // A link-only target that never yields a packet gives up and rests that part of the band.
        for (int c = 0; c < 40; ++c) { t += 1.1; f.seen({5775e6, t, false}); f.plan(t, 1.1, 0.028, 20e6); }
        st = f.status();
        require(st.gave_up >= 1 && st.targets.empty() && st.suppressed > 0, "a link-only search gives up and cools down");
        f.seen({5190e6, t, false});
        require(f.status().targets.empty(), "5.1 GHz is not a Lightbridge band");
        f.set_enabled(false);
        f.seen({2426.5e6, t, true});
        require(f.plan(t, 1.1, 0.028, 50e6).empty(), "disabled: no visits");
    }
    std::cout << "test_lightbridge: " << checks << " checks passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
}
