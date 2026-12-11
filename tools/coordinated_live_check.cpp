#include "drones/drone_track_log.hpp"
#include "drones/evidence_remote_id.hpp"
#include "drones/universal_claim.hpp"
// Receive-only live check of coordinated mode on the real receiver
// (upgradedplan.md P5 exit evidence). Drives the production Scanner in
// BAND_COORDINATED with the production drone add-on (native DJI/O4 backend,
// Wi-Fi Remote ID) and, optionally, the production ML worker attached
// exactly as the GUI attaches them. Every persistent store is rooted in a
// temporary directory, so the project's Wi-Fi/LoRa/security data is never
// modified. Prints progress every 5 s and a JSON summary at the end.
//
// The drone chain is attached as in the GUI: symbol-timing link detector, DroneID follow-up
// visits (--no-followup leaves them off for an A/B run), and the merged detection rows with
// their log (--detection-log PATH keeps the log outside the temporary root). --offset-log PATH
// writes the GUI's carrier-offset log there, for drone_log_replay.
//
//   coordinated_live_check [--seconds N] [--device x310|b210] [--rate SPS] [--ml] [--classifier-rows] [--json PATH] [--mode BAND]
//                          [--channel N] [--security-record PATH]
// --mode runs a band mode instead (e.g. wifi_both) for an A/B comparison.
// --channel N holds a Wi-Fi band mode on one channel. --security-record
// writes the Wi-Fi security monitor's NDJSON (frames with RF features) to
// PATH, outside the temporary root, for wifi_security_replay.
// --retain N keeps the last N Wi-Fi/drone captures' IQ; with --ml and
// --export-dir, the latest model result's capture is exported as evidence.
#include <atomic>
#include <set>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <unistd.h>

#include <nlohmann/json.hpp>

#include "drone_evidence.hpp"
#include "drones/addon.hpp"
#include "drones/droneid_followup_wiring.hpp"
#include "drones/lightbridge_followup_wiring.hpp"
#include "drones/evidence_log.hpp"
#include "drones/offset_log.hpp"
#include "drones/evidence_packet.hpp"
#include "ml_inference.hpp"
#include "scanner.hpp"
#include "shortrange/monitor.hpp"

using namespace rfmon;
using json = nlohmann::json;

namespace {
long vm_hwm_kb() {
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line))
        if (line.rfind("VmHWM:", 0) == 0) return std::atol(line.c_str() + 6);
    return -1;
}
const char* slot_name(const std::string& b) {
    return b == BAND_SUB_GHZ ? "sub-GHz" : b == BAND_WIFI_2G4 ? "2.4 GHz" : b == BAND_WIFI_5G ? "5 GHz" : b.c_str();
}
}  // namespace

int main(int argc, char** argv) {
    double seconds = 120;
    bool with_ml = false;
    std::string json_path;
    std::string mode = BAND_COORDINATED;  // or a band mode, for A/B comparison
    size_t retain = 0;                    // captures of IQ kept for evidence export
    std::string export_dir;               // with --ml: export the latest model result's evidence here
    SdrDeviceType device = SdrDeviceType::X310;
    std::optional<int> channel;
    std::optional<double> rate;  // Wi-Fi capture rate override (as the GUI's custom rate)
    std::string security_record, detection_log, offset_log_path;
    bool with_followup = true;
    bool with_lightbridge = true, lightbridge_followups = true, follow_lightbridge = false;
    std::string lightbridge_log;
    double simulate_link_hz = 0;  // test hook: report a link sighting here from 15 s to 75 s
    bool classifier_rows = false;  // with --ml: also open classifier-only rows (off in the app by default)
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (a == "--ml") with_ml = true;
        else if (a == "--no-followup") with_followup = false;
        else if (a == "--classifier-rows") classifier_rows = true;
        else if (a == "--simulate-link" && i + 1 < argc) simulate_link_hz = std::atof(argv[++i]) * 1e6;
        else if (a == "--detection-log" && i + 1 < argc) detection_log = std::filesystem::absolute(argv[++i]).string();
        else if (a == "--offset-log" && i + 1 < argc) offset_log_path = std::filesystem::absolute(argv[++i]).string();
        else if (a == "--json" && i + 1 < argc) json_path = argv[++i];
        else if (a == "--mode" && i + 1 < argc) mode = argv[++i];
        else if (a == "--retain" && i + 1 < argc) retain = size_t(std::atoi(argv[++i]));
        else if (a == "--export-dir" && i + 1 < argc) export_dir = argv[++i];
        else if (a == "--channel" && i + 1 < argc) channel = std::atoi(argv[++i]);
        else if (a == "--security-record" && i + 1 < argc) security_record = std::filesystem::absolute(argv[++i]).string();
        else if (a == "--device" && i + 1 < argc) device = std::string(argv[++i]) == "b210" ? SdrDeviceType::B210 : SdrDeviceType::X310;
        else if (a == "--rate" && i + 1 < argc) rate = std::atof(argv[++i]);
        else if (a == "--no-lightbridge") with_lightbridge = false;
        else if (a == "--no-lightbridge-followup") lightbridge_followups = false;
        else if (a == "--follow-lightbridge") follow_lightbridge = true;
        else if (a == "--lightbridge-log" && i + 1 < argc) lightbridge_log = std::filesystem::absolute(argv[++i]).string();
        else { std::fprintf(stderr, "usage: %s [--seconds N] [--device x310|b210] [--rate SPS] [--ml] [--classifier-rows] [--json PATH] [--mode BAND] [--channel N] [--security-record PATH] [--retain N] [--export-dir PATH] [--detection-log PATH] [--offset-log PATH]\n", argv[0]); return 2; }
    }
    // Lightbridge downlink (when built): --no-lightbridge for an A/B run, --no-lightbridge-followup
    // keeps its extra visits off, --follow-lightbridge follows the first decoded aircraft (as the
    // Drones page button), --lightbridge-log PATH writes every decoded packet as one JSON line.
    char tmp[] = "/tmp/rfmon-coordinated-live-XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    const auto cwd = std::filesystem::current_path();
    std::filesystem::current_path(tmp);  // relative logs (LoRa fingerprints) stay in the temporary root

    shortrange::Monitor short_range;
    short_range.enable(true);
    ml::Inference model;
    drone::Addon drones;
    symbol_timing::Monitor timing_monitor;
    timing_monitor.start();
    droneid_followup::Followup followup;
    droneid_followup::connect(followup, timing_monitor, drones);
    followup.set_enabled(with_followup);
    lightbridge::Config lb_config;
#ifdef RFMON_LIGHTBRIDGE_WORKER
    lb_config.worker = RFMON_LIGHTBRIDGE_WORKER;
    lb_config.maps = RFMON_LIGHTBRIDGE_MAPS;
    lb_config.manifest = RFMON_LIGHTBRIDGE_MANIFEST;
#endif
    lightbridge::Monitor lb_monitor(lb_config);
    lightbridge_followup::Followup lb_followup;
    lightbridge_followup::connect(lb_followup, timing_monitor, lb_monitor);
    lb_followup.set_enabled(with_lightbridge && lightbridge_followups);
    std::optional<std::ofstream> lb_log;
    if (!lightbridge_log.empty()) lb_log.emplace(lightbridge_log);
    std::set<uint64_t> lb_logged;
    // Per aircraft: how often its telemetry refreshed (OSD / battery / gimbal) on the app's clock.
    std::map<int, std::map<std::string, std::vector<double>>> lb_updates;
    drone_claims::Store drone_store;
    // The GUI's carrier-offset log (data/drone_offsets.jsonl), written where asked so
    // drone_log_replay can replay the run through the Drones page's grouping.
    std::optional<drone_claims::OffsetLog> offset_log;
    if (!offset_log_path.empty()) offset_log.emplace(offset_log_path);
    drone_claims::DetectionLog drone_log(detection_log.empty() ? std::string(tmp) + "/drone_detections.jsonl" : detection_log);
    std::map<std::string, drone_claims::Detection> drone_rows;
    drone_claims::DroneTracks drone_tracks;
    std::map<std::string, std::string> rows_seen;       // row id -> last identity text
    drone_claims::ClassifierSightings classifier_sightings;
    // Universal classifier capture decisions, each counted once: type (or "none"), named, refusal reason.
    std::map<std::string, uint64_t> classifier_types, classifier_reasons;
    uint64_t classifier_named = 0;
    std::set<std::string> classifier_counted;
    std::map<std::string, uint64_t> timing_groups;      // group (or "none") -> captures
    std::map<std::string, uint64_t> group_centres;      // "group @ MHz" -> captures
    uint64_t timing_counted = 0, row_refreshes = 0, refreshes_with_rows = 0;
    std::mutex mu;
    std::map<std::string, uint64_t> observed_by_band, frames_by_band, fcs_by_band;
    uint64_t observer_calls = 0, observer_mismatch = 0;
    double last_center = 0;
    std::string last_band;
    {
        Scanner scanner(
            tmp,
            [&](const std::vector<std::complex<float>>& iq, const wifi_security::CaptureRecord& r) {
                {
                    std::lock_guard<std::mutex> l(mu);
                    ++observer_calls;
                    ++observed_by_band[r.band];
                    // A record must describe its own samples: size and a centre in its band.
                    const bool band_ok = (r.band == BAND_WIFI_2G4 && r.capture_center_hz > 2.3e9 && r.capture_center_hz < 2.6e9) ||
                                         (r.band == BAND_WIFI_5G && r.capture_center_hz > 5e9 && r.capture_center_hz < 6e9);
                    if (!band_ok || r.samples_received != iq.size()) ++observer_mismatch;
                    last_center = r.capture_center_hz;
                    last_band = r.band;
                }
                drones.observe(iq, r);
                lb_monitor.observe(iq, r);
                model.observe(iq, r);
                short_range.observe(iq, r);
                timing_monitor.observe(iq, r);
            },
            [&](const wifi_security::FrameEvent& f) {
                {
                    std::lock_guard<std::mutex> l(mu);
                    ++frames_by_band[f.band];
                    if (f.fcs_valid) ++fcs_by_band[f.band];
                }
                drones.remote_id.submit(f);
            });
        scanner.set_device_type(device);
        if (rate && !scanner.set_wifi_sample_rate(rate)) { std::fprintf(stderr, "rate rejected\n"); return 2; }
        scanner.set_iq_retention(retain);
        drones.native_max_capture_s = mode == BAND_COORDINATED ? 3600 : 0.160;
        drones.native.start(true, true);  // as Addon::start_unified does
        scanner.set_droneid_followup(&followup);
        scanner.set_lightbridge_followup(&lb_followup);
        if (with_lightbridge) lb_monitor.start();
        drones.remote_id.enable(true);
        if (with_ml) {
            ml::Options o;
            o.model = std::string(PROJECT_ROOT_DIR) + "/data/drone_ml/2026-11-14/universal_package/universal_v3.pt";
            o.python = std::string(PROJECT_ROOT_DIR) + "/data/drone_ml/runtime-2026-10-14/bin/python";
            o.script = std::string(PROJECT_ROOT_DIR) + "/tools/drone_ml/universal_worker.py";
            model.start(o);
        }
        scanner.set_active_band(mode);
        if (channel) scanner.set_wifi_fixed_channel(channel);
        if (!security_record.empty() && !scanner.set_wifi_security_recording(security_record, uint64_t(4) << 30))
            std::fprintf(stderr, "security recording could not start: %s\n", security_record.c_str());
        const auto t0 = std::chrono::steady_clock::now();
        scanner.start();
        std::vector<double> cycle_times;
        uint64_t last_cycle = 0;
        double next_print = 5;
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            const auto st = scanner.coordinated_status();
            if (st.cycle != last_cycle) { last_cycle = st.cycle; cycle_times.push_back(st.last_cycle_s); }
            // No drone available: a made-up link sighting exercises the follow-up visits on the
            // real radio. It goes to the follow-up queue only, never to the detection rows.
            if (simulate_link_hz > 0 && el >= 15 && el < 75)
                followup.link_seen({simulate_link_hz, Scanner::now_steady_s(), "simulated"});
            {   // The GUI's 200 ms row refresh (here every 100 ms).
                using namespace drone_claims;
                const auto now = Clock::now();
                drone_store.expire(now);
                const auto timing = timing_monitor.snapshot();
                for (auto it = timing.history.rbegin(); it != timing.history.rend(); ++it)
                    if (now - it->observed <= lifetime) {
                        drone_store.timing(*it);
                        if (offset_log) offset_log->link(*it);
                    }
                // Tally each completed timing result once (history is newest first, bounded).
                const uint64_t fresh = std::min<uint64_t>(timing.completed - timing_counted, timing.history.size());
                for (uint64_t k = 0; k < fresh; ++k) {
                    const auto& r = timing.history[k];
                    const std::string g = r.timing_group ? r.timing_group : "none";
                    ++timing_groups[g];
                    if (r.timing_group) ++group_centres[g + " @ " + std::to_string(int(std::lround(r.center / 1e6))) + " MHz"];
                }
                timing_counted = timing.completed;
                for (const auto& packet : drones.native.snapshot().native_packets)
                    if (const auto added = ingest_native_packet(drone_store, packet, now); added && offset_log)
                        offset_log->packet(added->first, added->second);
                const auto lb_aircraft = lb_monitor.aircraft();
                drone_rows = detections(drone_store, now, remote_id_sightings(drones.remote_id.snapshot(), now), lb_aircraft);
                for (const auto& a : lb_aircraft) {
                    if (follow_lightbridge && lb_followup.focus_hz() == 0 && a->channel_hz > 0)
                        lb_followup.focus(a->channel_hz, Scanner::now_steady_s());
                    for (const auto& p : a->recent) {
                        if (!lb_logged.insert(p.serial).second) continue;
                        const double t = std::chrono::duration<double>(p.observed - t0).count();
                        for (const char* msg : {"GPS / attitude (OSD general)", "Battery", "Gimbal attitude", "Home point"})
                            if (p.label == msg) lb_updates[a->id][msg].push_back(t);
                        if (lb_log) {
                            json fields = json::object();
                            for (const auto& f : p.fields) fields[f.name] = f.text;
                            *lb_log << json{{"t_s", t}, {"aircraft", a->id}, {"model", a->model}, {"label", p.label},
                                            {"channel_hz", p.channel_hz}, {"rx_center_hz", p.rx_center_hz},
                                            {"modulation", p.modulation}, {"key", p.key}, {"sequence", p.sequence},
                                            {"summary", p.summary}, {"fields", fields}}.dump() << "\n";
                        }
                    }
                }
                const auto classifier = model.snapshot();
                add_universal_claims(drone_rows, classifier);
                classifier_sightings.ingest(classifier, now);
                classifier_sightings.add_rows(drone_rows, classifier, now, classifier_rows);
                for (const auto& r : classifier.history) {
                    if (!r.universal || !r.capture_decision.present) continue;
                    if (!classifier_counted.insert(drone_claims::capture_id(r)).second) continue;
                    const auto& d = r.capture_decision;
                    ++classifier_types[d.type.empty() ? "none" : d.type];
                    if (!d.type.empty()) { if (d.named) ++classifier_named; else ++classifier_reasons[d.reason]; }
                }
                drone_log.record(drone_rows);
                drone_tracks.update(drone_rows, now);
                ++row_refreshes;
                refreshes_with_rows += !drone_rows.empty();
                for (const auto& [id, row] : drone_rows) { const auto answer = drone_claims::verdict(row);
                    rows_seen[id] = display_identity(row) + " | " + drone_claims::tier_name(answer.tier) + ": " + answer.model; }
            }
            if (el >= next_print || el >= seconds) {
                next_print += 5;
                const auto s = scanner.status();
                const auto n = drones.native.snapshot();
                const auto m = model.snapshot();
                std::printf("[%6.1fs] connected=%d cycle=%llu last=%.2fs cfg=%.2fs %s | ", el, int(s.connected),
                            static_cast<unsigned long long>(st.cycle), st.last_cycle_s, st.estimate.cycle_s,
                            st.current ? st.current->label.c_str() : "-");
                for (const auto& sl : st.slots)
                    std::printf("%s v=%llu ok=%llu an=%llu drop=%llu | ", slot_name(sl.band), static_cast<unsigned long long>(sl.visits),
                                static_cast<unsigned long long>(sl.valid_visits), static_cast<unsigned long long>(sl.analysed_visits),
                                static_cast<unsigned long long>(sl.lane_drops));
                std::printf("ovf=%llu empty=%llu | native samples=%llu drop=%llu disc=%llu pkts=%llu o4win=%llu | ml proc=%llu drop=%llu stale=%llu%s%s\n",
                            static_cast<unsigned long long>(st.overflows), static_cast<unsigned long long>(st.empty_captures),
                            static_cast<unsigned long long>(n.samples), static_cast<unsigned long long>(n.dropped),
                            static_cast<unsigned long long>(n.discontinuities), static_cast<unsigned long long>(n.native_packet_count),
                            static_cast<unsigned long long>(n.o4_windows), static_cast<unsigned long long>(m.processed),
                            static_cast<unsigned long long>(m.dropped), static_cast<unsigned long long>(m.stale),
                            s.error.empty() ? "" : " ERROR: ", s.error.c_str());
                if (lb_monitor.running()) {
                    const auto lbs = lb_monitor.stats();
                    const auto lbf = lb_followup.status();
                    std::printf("          lightbridge: %s | visits %llu decoded, busy %llu, long %llu, band/rate %llu | packets %llu | %.0f ms last visit, copy %.1f ms | follow-up targets %zu visits %llu gave up %llu%s\n",
                                lbs.status.c_str(), (unsigned long long)lbs.visits_decoded, (unsigned long long)lbs.skipped_busy,
                                (unsigned long long)lbs.skipped_long, (unsigned long long)(lbs.skipped_band + lbs.skipped_rate),
                                (unsigned long long)lbs.packets, lbs.last_visit_ms, lbs.copy_ms, lbf.targets.size(),
                                (unsigned long long)lbf.visits, (unsigned long long)lbf.gave_up, lbf.focus_hz > 0 ? " FOLLOWING" : "");
                }
                const auto fs = followup.status();
                std::printf("          rows=%zu followup visits=%llu open24=%d open58=%d | priority chunks=%llu displaced=%llu\n", drone_rows.size(),
                            static_cast<unsigned long long>(st.followup_visits), int(fs.bands[0].open), int(fs.bands[1].open),
                            static_cast<unsigned long long>(n.priority_chunks), static_cast<unsigned long long>(n.displaced_chunks));
                for (const auto& [id, row] : drone_rows) {
                    const auto answer = drone_claims::verdict(row);
                    std::printf("          row %s | %s | %s | %s | %s: %s\n", id.c_str(), row.band.c_str(),
                                drone_claims::display_identity(row).c_str(), drone_claims::evidence_sources(row).c_str(),
                                drone_claims::tier_name(answer.tier), answer.model.c_str());
                }
                if (m.universal) {
                    std::printf("          classifier captures:");
                    for (const auto& [type, count] : classifier_types) std::printf(" %s=%llu", type.c_str(), (unsigned long long)count);
                    std::printf(" | named=%llu | refused:", (unsigned long long)classifier_named);
                    for (const auto& [why, count] : classifier_reasons) std::printf(" [%s]=%llu", why.c_str(), (unsigned long long)count);
                    std::printf("\n");
                }
                std::fflush(stdout);
            }
            if (el >= seconds) break;
        }
        const auto st = scanner.coordinated_status();
        const auto visits = scanner.coordinated_visits();
        const auto status = scanner.status();
        const auto security = scanner.wifi_security_snapshot();
        const auto lora = scanner.lora_security_snapshot();
        const auto lora_rows = scanner.lora_packets();
        const auto wifi_rows = scanner.wifi_packets();
        const auto native = drones.native.snapshot();
        const auto ml_state = model.snapshot();
        const auto rid = drones.remote_id.snapshot();
        // Live evidence export: the latest model result references the exact
        // capture it analysed; export +/-50 ms around its interval.
        json export_info = nullptr;
        if (!export_dir.empty() && !ml_state.history.empty()) {
            const auto& r = ml_state.history.front();
            const auto capture = scanner.retained_capture(r.capture);
            evidence::Entry e;
            e.source = "Model (diagnostic)";
            e.key = "model/latest";
            e.evidence = ml::observation_decision(r);
            e.identity = r.candidate.empty() ? "no candidate" : "candidate " + r.candidate + " (not accepted)";
            e.frequency_hz = r.center;
            e.capture_seq = r.capture;
            e.raw_json = r.raw;
            if (capture && capture->record.sample_rate_hz > 0)
                e.event_device_time_s = capture->record.device_time_ns * 1e-9 + double(r.offset_samples) / capture->record.sample_rate_hz;
            try {
                const auto dir = std::filesystem::absolute(std::filesystem::path(cwd) / export_dir).string();
                const auto path = evidence::export_entry(dir, e, visits, st.config_hash, capture, Scanner::now_steady_s());
                export_info = {{"path", path}, {"capture_seq", r.capture}, {"capture_retained", capture.has_value()},
                               {"iq_bytes", std::filesystem::exists(path + "/iq.cf32_le") ? std::filesystem::file_size(path + "/iq.cf32_le") : 0}};
            } catch (const std::exception& ex) {
                export_info = {{"error", ex.what()}};
            }
        }
        const auto retained_seqs = scanner.retained_capture_seqs();
        scanner.stop();
        scanner.set_droneid_followup(nullptr);
        scanner.set_lightbridge_followup(nullptr);
        const auto lb_stats = lb_monitor.stats();
        const auto lb_final = lb_monitor.aircraft();
        const auto lb_follow = lb_followup.status();
        lb_monitor.stop();
        timing_monitor.stop();
        drones.native.stop();
        drones.remote_id.enable(false);
        model.stop();

        json out;
        const auto sr = short_range.snapshot();
        out["short_range"] = {{"offered", sr.offered}, {"decoded", sr.decoded_captures},
            {"busy", sr.dropped_busy}, {"unsupported", sr.unsupported}, {"ble_packets", sr.ble_packets},
            {"zigbee_frames", sr.zigbee_frames}};
        for (const auto& v : visits)
            if (!v.in_progress) out["completed_visits"].push_back({{"cycle", v.cycle}, {"center_hz", v.center_hz},
                {"rate_hz", v.rate_hz}, {"valid", v.valid}, {"admitted", v.analysed}, {"acquired_s", v.acquired_s}});
        out["device"] = device == SdrDeviceType::X310 ? "X310" : "B210";
        out["wifi_rate_override_hz"] = rate ? json(*rate) : json(nullptr);
        out["mode"] = mode;
        out["seconds"] = seconds;
        out["connected"] = status.connected;
        out["error"] = status.error;
        out["config_hash"] = st.config_hash;
        out["configured_cycle_s"] = st.estimate.cycle_s;
        out["configured_valid_s"] = st.estimate.valid_s;
        out["cycles"] = st.cycle;
        out["measured_cycle_s"] = cycle_times;
        out["overflows"] = st.overflows;
        out["empty_captures"] = st.empty_captures;
        for (size_t i = 0; i < st.slots.size(); ++i) {
            const auto& sl = st.slots[i];
            out["slots"].push_back({{"name", sl.name}, {"band", sl.band}, {"visits", sl.visits}, {"valid", sl.valid_visits},
                                    {"analysed", sl.analysed_visits}, {"lane_drops", sl.lane_drops},
                                    {"acquired_s", sl.acquired_s}, {"analysed_s", sl.analysed_s},
                                    {"configured_sweep_s", i < st.estimate.slots.size() ? st.estimate.slots[i].sweep_s : 0},
                                    {"measured_sweep_s", sl.last_sweep_s}});
        }
        // Order check over retained visits: within a cycle, slots in order.
        uint64_t order_violations = 0;
        auto rank = [&](const coord::VisitRecord& v) {
            if (v.band == BAND_SUB_GHZ) return 0;
            if (v.band == BAND_WIFI_2G4) return 1;
            return st.slots.size() == 4 && v.center_hz > 5.5e9 ? 3 : 2;
        };
        for (size_t i = 1; i < visits.size(); ++i)
            if (visits[i].cycle == visits[i - 1].cycle && rank(visits[i]) < rank(visits[i - 1])) ++order_violations;
        out["visit_order_violations"] = order_violations;
        double max_overrun = 0;
        for (const auto& v : visits)
            if (!v.in_progress) max_overrun = std::max(max_overrun, (v.end_s - v.start_s) - (v.acquired_s));
        out["max_visit_overhead_s"] = max_overrun;  // settle + transport/host overhead per visit
        {
            std::lock_guard<std::mutex> l(mu);
            out["observer_calls"] = observer_calls;
            out["observer_record_mismatch"] = observer_mismatch;
            out["observer_by_band"] = observed_by_band;
            out["frames_by_band"] = frames_by_band;
            out["fcs_valid_frames_by_band"] = fcs_by_band;
        }
        out["wifi_security_captures"] = security->captures_ingested;
        out["rf_identity"] = {{"frames", security->rf_identity_frames}, {"judged", security->rf_identity_judged},
                              {"unverifiable", security->rf_identity_unverifiable}, {"inconsistent", security->rf_identity_inconsistent},
                              {"excluded_frames", security->rf_identity_excluded}, {"tracked", security->rf_identity_tracked},
                              {"accepted_frames", security->frames_accepted}};
        {
            nlohmann::json incidents = nlohmann::json::array();
            for (const auto& i : security->incidents)
                incidents.push_back({{"rule", i.rule}, {"band", i.band}, {"channel", i.channel}, {"source", i.claimed_source},
                                     {"target", i.target}, {"observations", i.observations}, {"measures", i.measures},
                                     {"confidence", int(i.confidence)}, {"open", i.open}});
            out["wifi_security_incidents"] = incidents;
        }
        out["wifi_packet_rows"] = wifi_rows.size();
        out["lora_capture_records"] = lora->captures;
        size_t lora_decoded = 0;
        for (const auto& r : lora_rows) lora_decoded += r.header_valid ? 1 : 0;
        out["lora_rows"] = lora_rows.size();
        out["lora_header_valid_rows"] = lora_decoded;
        out["subghz_energy_groups"] = scanner.snapshot(BAND_SUB_GHZ).size();
        out["wifi24_groups"] = scanner.snapshot(BAND_WIFI_2G4).size();
        out["wifi5_groups"] = scanner.snapshot(BAND_WIFI_5G).size();
        out["native"] = {{"messages", drones.native_chunks.load()}, {"offered", drones.native_offered.load()},
                         {"omitted", drones.native_omitted.load()}, {"unhealthy", drones.native_unhealthy.load()},
                         {"dropped_invalid", native.dropped_invalid}, {"dropped_busy", native.dropped_busy},
                         {"dropped_full", native.dropped_full}, {"displaced_chunks", native.displaced_chunks},
                         {"samples", native.samples}, {"dropped", native.dropped}, {"discontinuities", native.discontinuities},
                         {"packets", native.native_packet_count}, {"o4_windows", native.o4_windows},
                         {"o4_candidates", native.o4_candidates}, {"errors", native.analysis_errors}, {"status", native.status},
                         {"max_observer_ms", drones.native_max_observer_ns.load() * 1e-6}};
        {
            const auto timing = timing_monitor.snapshot();
            out["symbol_timing"] = {{"completed", timing.completed}, {"dropped_full", timing.full}, {"dropped_busy", timing.contention},
                                    {"invalid", timing.invalid}, {"unavailable", timing.unavailable},
                                    {"max_handoff_ms", timing.max_handoff_ms}, {"groups", timing_groups}, {"group_centres", group_centres}};
            double worst_ms = 0;
            for (const auto& r : timing.history) worst_ms = std::max(worst_ms, r.processing_ms);
            out["symbol_timing"]["max_processing_ms_recent"] = worst_ms;
            const auto fs = followup.status();
            nlohmann::json bands = nlohmann::json::array();
            for (size_t i = 0; i < fs.bands.size(); ++i) {
                const auto& b = fs.bands[i];
                bands.push_back({{"band", droneid_followup::band_name(droneid_followup::Band(i))}, {"requests", b.requests},
                                 {"visits", b.visits}, {"valid_visits", b.valid_visits}, {"packets", b.packets},
                                 {"timeouts", b.timeouts}, {"link_lost", b.link_lost}, {"suppressed", b.suppressed},
                                 {"open_at_end", b.open}, {"group", b.group}, {"last_outcome", b.last_outcome}});
            }
            out["followup"] = {{"enabled", with_followup}, {"simulated_link_hz", simulate_link_hz}, {"planned", fs.planned}, {"visits", st.followup_visits},
                               {"valid", st.followup_valid}, {"analysed", st.followup_analysed},
                               {"acquired_s", st.followup_acquired_s}, {"bands", bands}};
            out["drone_rows"] = {{"refreshes", row_refreshes}, {"refreshes_with_rows", refreshes_with_rows}, {"rows_seen", rows_seen},
                                 {"log_failed", drone_log.failed()}};
            out["native"]["priority_chunks"] = native.priority_chunks;
            out["native"]["end_to_end_ms_last"] = native.end_to_end_ms;
        }
        out["drone_tracks"] = nlohmann::json::array();
        for (const auto& [key, track] : drone_tracks.tracks())
            out["drone_tracks"].push_back(drone_claims::track_json(track));
        out["remote_id_tracks"] = rid.contains("tracks") ? rid["tracks"].size() : 0;
        out["ml"] = {{"enabled", with_ml}, {"state", ml_state.state}, {"processed", ml_state.processed},
                     {"dropped", ml_state.dropped}, {"stale", ml_state.stale}, {"invalid", ml_state.invalid},
                     {"error", ml_state.error}, {"universal", ml_state.universal},
                     {"classifier_captures", classifier_types}, {"classifier_named", classifier_named},
                     {"classifier_refused", classifier_reasons}, {"classifier_only_rows", classifier_rows}};
        {
            json aircraft = json::array();
            for (const auto& a : lb_final) {
                json telemetry = json::object();
                for (const auto& key : a->order) {
                    const auto& f = a->fields.at(key);
                    if (f.confidence != "raw") telemetry[f.name] = f.text + (f.unit.empty() ? "" : " " + f.unit);
                }
                json intervals = json::object();
                for (const auto& [msg, times] : lb_updates[a->id]) {
                    std::vector<double> gaps;
                    for (std::size_t i = 1; i < times.size(); ++i) if (times[i] - times[i - 1] > 0.05) gaps.push_back(times[i] - times[i - 1]);
                    std::sort(gaps.begin(), gaps.end());
                    intervals[msg] = {{"packets", times.size()}, {"refreshes", gaps.size() + (times.empty() ? 0 : 1)},
                                      {"median_gap_s", gaps.empty() ? 0 : gaps[gaps.size() / 2]},
                                      {"p90_gap_s", gaps.empty() ? 0 : gaps[gaps.size() * 9 / 10]}};
                }
                const auto row = drone_rows.find(lightbridge::row_id(a->id));
                aircraft.push_back({{"id", a->id}, {"model", a->model}, {"label", a->label}, {"session", a->session},
                                    {"key", a->key}, {"channel_hz", a->channel_hz}, {"modulation", a->modulation},
                                    {"packets", a->packets}, {"fields", a->fields.size()},
                                    {"tier", row == drone_rows.end() ? "no row at end" : drone_claims::tier_name(drone_claims::verdict(row->second).tier)},
                                    {"telemetry", telemetry}, {"refresh", intervals}});
            }
            json targets = json::array();
            for (const auto& t : lb_follow.targets) targets.push_back({{"hz", t.hz}, {"exact", t.exact}, {"visits", t.visits}});
            out["lightbridge"] = {{"enabled", with_lightbridge}, {"built", lb_stats.built}, {"status", lb_stats.status},
                                  {"maps", lb_stats.maps}, {"offered", lb_stats.offered}, {"accepted", lb_stats.accepted},
                                  {"priority", lb_stats.priority}, {"skipped_busy", lb_stats.skipped_busy},
                                  {"skipped_long", lb_stats.skipped_long}, {"skipped_band", lb_stats.skipped_band},
                                  {"skipped_rate", lb_stats.skipped_rate}, {"skipped_unhealthy", lb_stats.skipped_unhealthy},
                                  {"displaced", lb_stats.displaced}, {"visits_decoded", lb_stats.visits_decoded},
                                  {"samples_decoded", lb_stats.samples_decoded}, {"packets", lb_stats.packets},
                                  {"unmapped", lb_stats.unmapped}, {"worker_errors", lb_stats.worker_errors},
                                  {"restarts", lb_stats.restarts}, {"max_visit_ms", lb_stats.max_visit_ms},
                                  {"max_copy_ms", lb_stats.max_copy_ms}, {"bursts_read", lb_stats.bursts_read}, {"worker_peak_mb", lb_stats.worker_peak_mb},
                                  {"aircraft", aircraft},
                                  {"followup", {{"enabled", with_lightbridge && lightbridge_followups}, {"planned", lb_follow.planned},
                                                {"visits", lb_follow.visits}, {"valid", lb_follow.valid_visits},
                                                {"requests", lb_follow.requests}, {"gave_up", lb_follow.gave_up},
                                                {"suppressed", lb_follow.suppressed}, {"expired", lb_follow.expired},
                                                {"focus_hz_at_end", lb_follow.focus_hz}, {"targets_at_end", targets}}}};
        }
        out["vm_hwm_mb"] = vm_hwm_kb() / 1024.0;
        out["retained_captures"] = retained_seqs.size();
        out["evidence_export"] = export_info;
        const std::string text = out.dump(2);
        std::printf("%s\n", text.c_str());
        if (!json_path.empty()) {
            std::filesystem::current_path(cwd);
            std::ofstream(json_path) << text << "\n";
        }
    }
    std::filesystem::current_path(cwd);
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
    return 0;
}
