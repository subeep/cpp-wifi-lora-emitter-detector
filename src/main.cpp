#include "drones/drone_tracks_panel.hpp"
#include "drones/drone_track_log.hpp"
#include "drones/evidence_remote_id.hpp"
#include "drones/classifier_hint.hpp"
#include "drones/universal_claim.hpp"
#include "drones/labelled_recorder.hpp"
#include "drones/model_verdict.hpp"
#include "drones/evidence_log.hpp"
#include "drones/evidence_packet.hpp"
#include "drones/offset_log.hpp"
#include "drones/symbol_timing_monitor.hpp"
#ifdef RFMON_ENABLE_DJI_DRONEID
#include "drones/droneid_followup_wiring.hpp"
#include "drones/lightbridge_followup_wiring.hpp"
#endif
// rf_monitor_gui - live B210 LoRa/Wi-Fi(2.4/5GHz) emitter monitor, ImGui UI.
//
// Native display workspace. Navigation and display state are independent of
// explicit acquisition commands; existing Scanner and add-on ownership is retained.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <GLFW/glfw3.h>

#include "imgui.h"
#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl3.h"

#ifdef RFMON_ENABLE_DJI_DRONEID
#include "coordinated_panel.hpp"
#include "drones_page.hpp"
#include "drones/panel.hpp"
#endif
#include "config.hpp"
#include "gui/app_shell.hpp"
#include "gui/rf_workspace.hpp"
#include "ml_panel.hpp"
#include "fingerprint.hpp"
#include "lora_master.hpp"
#include "lora_gui.hpp"
#include "registry.hpp"
#include "scanner.hpp"
#include "four_band_schedule.hpp"
#include "wifi_master.hpp"
#include "wifi_gui.hpp"
#include "security_gui.hpp"
#include "shortrange/panel.hpp"
#include "device_inventory_panel.hpp"
#ifdef RFMON_ENABLE_WIFI_CYCLO_SHADOW
#include "cyclostationary/panel.hpp"
#endif

using namespace rfmon;

namespace {

void GlfwErrorCallback(int error, const char* description) {
    std::fprintf(stderr, "GLFW error %d: %s\n", error, description);
}

// LoRa-like -> orange, a decoded Wi-Fi AP with a known name (scanner.cpp's
// `"WiFi AP " + bssid + " \"" + ssid + "\""` label, built only when a
// beacon's SSID actually decoded - see run()'s decoded_beacons loop) ->
// green, everything else Wi-Fi (WiFi-like energy-only guess, or a
// decoded AP with a hidden/absent SSID - no name to show) -> white,
// narrowband guess -> yellow, else grey.
ImVec4 category_color(const std::string& protocol) {
    if (protocol.rfind("LoRa-like", 0) == 0) return ImVec4(0.94f, 0.55f, 0.24f, 1.0f);
    if (protocol.rfind("WiFi AP ", 0) == 0 && protocol.find('"') != std::string::npos)
        return ImVec4(0.25f, 0.73f, 0.31f, 1.0f);
    if (protocol.rfind("WiFi-like", 0) == 0 || protocol.rfind("WiFi AP ", 0) == 0)
        return ImVec4(0.92f, 0.92f, 0.94f, 1.0f);
    if (protocol.find("narrowband") != std::string::npos) return ImVec4(0.82f, 0.60f, 0.13f, 1.0f);
    return ImVec4(0.55f, 0.55f, 0.58f, 1.0f);
}

struct BandRange {
    std::string label;
    double lo_mhz;
    double hi_mhz;
};

std::vector<BandRange> track_ranges_for_band(const std::string& band) {
    if (band == BAND_SUB_GHZ) return {{"Sub-GHz ISM (LoRa/IN865): 863-868 MHz", 863.0, 868.0}};
    if (band == BAND_WIFI_2G4) return {{"2.4GHz ISM (Wi-Fi): 2401-2484 MHz", 2401.0, 2484.0}};
    return {
        {"5GHz UNII-1 (ch 36-48): 5170-5250 MHz", 5170.0, 5250.0},
        {"5GHz UNII-3 (ch 149-165): 5735-5845 MHz", 5735.0, 5845.0},
    };
}

void draw_frequency_track(const BandRange& range, const std::vector<DeviceRow>& devices) {
    ImGui::TextUnformatted(range.label.c_str());
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    float width = ImGui::GetContentRegionAvail().x;
    float height = 30.0f;
    draw_list->AddRectFilled(p0, ImVec2(p0.x + width, p0.y + height), IM_COL32(26, 34, 51, 255),
                              4.0f);

    double span = range.hi_mhz - range.lo_mhz;
    for (const auto& d : devices) {
        if (d.freq_mhz < range.lo_mhz || d.freq_mhz > range.hi_mhz) continue;
        float frac = float((d.freq_mhz - range.lo_mhz) / span);
        float x = p0.x + frac * width;
        ImVec4 c = category_color(d.protocol_guess);
        ImU32 col = ImGui::ColorConvertFloat4ToU32(c);
        draw_list->AddRectFilled(ImVec2(x - 4, p0.y + 2), ImVec2(x + 4, p0.y + height - 2), col,
                                  2.0f);
    }
    ImGui::Dummy(ImVec2(width, height + 6));
}

// Nearest numbered Wi-Fi channel, or 0 for bands that have no channel
// numbering (sub-GHz), where the column renders as "--".
int device_row_channel(const DeviceRow& d) {
    if (d.band != BAND_WIFI_2G4 && d.band != BAND_WIFI_5G) return 0;
    const auto& channels = (d.band == BAND_WIFI_2G4) ? wifi_2g4_channels() : wifi_5g_channels();
    double freq_hz = d.freq_mhz * 1e6;
    int best_ch = channels.begin()->first;
    double best_dist = std::abs(channels.begin()->second - freq_hz);
    for (const auto& [ch, f] : channels) {
        double dist = std::abs(f - freq_hz);
        if (dist < best_dist) {
            best_dist = dist;
            best_ch = ch;
        }
    }
    return best_ch;
}

void draw_device_table(const std::vector<DeviceRow>& devices, float height,
                        const std::map<int, int>& source_counts) {
    if (devices.empty()) {
        ImGui::TextDisabled("No retained RF observations for this band. This does not establish absence of signals.");
        return;
    }

    static ImGuiTableFlags flags = ImGuiTableFlags_Sortable | ImGuiTableFlags_RowBg |
                                   ImGuiTableFlags_Hideable | ImGuiTableFlags_Reorderable | ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV |
                                   ImGuiTableFlags_ScrollY;
    ImVec2 outer_size(0.0f, height);
    if (!ImGui::BeginTable("devices", 10, flags, outer_size)) return;

    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Freq (MHz)",
                            ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_WidthFixed,
                            100.0f);
    ImGui::TableSetupColumn("Ch", ImGuiTableColumnFlags_WidthFixed, 40.0f);
    ImGui::TableSetupColumn("BW (kHz)", ImGuiTableColumnFlags_WidthFixed, 90.0f);
    ImGui::TableSetupColumn("Protocol guess", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("Sources", ImGuiTableColumnFlags_WidthFixed, 70.0f);
    ImGui::TableSetupColumn("Power (dB, rel.)", ImGuiTableColumnFlags_WidthFixed, 120.0f);
    ImGui::TableSetupColumn("Cycles seen", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_DefaultHide, 90.0f);
    ImGui::TableSetupColumn("Age (s)", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_DefaultHide, 80.0f);
    ImGui::TableSetupColumn("Last seen (s ago)", ImGuiTableColumnFlags_WidthFixed, 130.0f);
    ImGui::TableSetupColumn("Band", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_DefaultHide, 110.0f);
    ImGui::TableHeadersRow();

    std::vector<DeviceRow> rows = devices;
    if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs()) {
        if (specs->SpecsCount > 0) {
            int col = specs->Specs[0].ColumnIndex;
            bool asc = specs->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
            std::sort(rows.begin(), rows.end(), [&](const DeviceRow& a, const DeviceRow& b) {
                bool less;
                switch (col) {
                    case 0: less = a.freq_mhz < b.freq_mhz; break;
                    case 1: less = device_row_channel(a) < device_row_channel(b); break;
                    case 2: less = a.bandwidth_khz < b.bandwidth_khz; break;
                    case 3: less = a.protocol_guess < b.protocol_guess; break;
                    case 4: less = a.freq_mhz < b.freq_mhz; break;  // Sources: no stable key, fall back
                    case 5: less = a.power_db < b.power_db; break;
                    case 6: less = a.hit_count < b.hit_count; break;
                    case 7: less = a.age_s < b.age_s; break;
                    case 8: less = a.last_seen_s_ago < b.last_seen_s_ago; break;
                    default: less = a.band < b.band; break;
                }
                if (asc) return less;
                switch(col) {
                    case 0:case 4:return a.freq_mhz>b.freq_mhz;
                    case 1:return device_row_channel(a)>device_row_channel(b);
                    case 2:return a.bandwidth_khz>b.bandwidth_khz;
                    case 3:return a.protocol_guess>b.protocol_guess;
                    case 5:return a.power_db>b.power_db;
                    case 6:return a.hit_count>b.hit_count;
                    case 7:return a.age_s>b.age_s;
                    case 8:return a.last_seen_s_ago>b.last_seen_s_ago;
                    default:return a.band>b.band;
                }
            });
            specs->SpecsDirty = false;
        }
    }

    for (const auto& d : rows) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text("%.4f", d.freq_mhz);
        ImGui::TableNextColumn();
        {
            int ch = device_row_channel(d);
            if (ch > 0) ImGui::Text("%d", ch);
            else ImGui::TextDisabled("--");
        }
        ImGui::TableNextColumn();
        ImGui::Text("%.1f", d.bandwidth_khz);
        ImGui::TableNextColumn();
        ImGui::TextColored(category_color(d.protocol_guess), "%s", d.protocol_guess.c_str());
        ImGui::TableNextColumn();
        {
            // Inferred lower bound from beacon-cadence clustering, not a
            // decoded device count - see Scanner::wifi_source_counts().
            int ch = device_row_channel(d);
            auto it = source_counts.find(ch);
            if (ch > 0 && it != source_counts.end() && it->second > 0) {
                ImGui::Text(">=%d", it->second);
            } else {
                ImGui::TextDisabled("--");
            }
        }
        ImGui::TableNextColumn();
        ImGui::Text("%.1f", d.power_db);
        ImGui::TableNextColumn();
        ImGui::Text("%d", d.hit_count);
        ImGui::TableNextColumn();
        ImGui::Text("%.1f", d.age_s);
        ImGui::TableNextColumn();
        ImGui::Text("%.1f", d.last_seen_s_ago);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(d.band == BAND_SUB_GHZ    ? "Sub-GHz ISM"
                                : d.band == BAND_WIFI_2G4 ? "2.4GHz Wi-Fi"
                                                          : "5GHz Wi-Fi");
    }
    ImGui::EndTable();
}

}  // namespace

int main() {
    const char* data_dir = std::getenv("RF_MONITOR_DATA_DIR");
    const std::filesystem::path data_root = data_dir && *data_dir ? std::filesystem::path(data_dir)
                                                                 : std::filesystem::path(PROJECT_ROOT_DIR) / "data";
    glfwSetErrorCallback(GlfwErrorCallback);
    if (!glfwInit()) {
        std::fprintf(stderr, "Failed to initialize GLFW\n");
        return 1;
    }

    const char* glsl_version = "#version 130";
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);

    GLFWwindow* window = glfwCreateWindow(1280, 800, std::getenv("RFMON_GUI_TEST_LOG") ? "RF Monitor - Live Test" : "RF Monitor", nullptr, nullptr);
    if (window == nullptr) {
        std::fprintf(stderr, "Failed to create GLFW window\n");
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // nothing worth persisting across runs yet
    gui::configure_font();
    gui::apply_theme();

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init(glsl_version);

    // Deliberately not auto-started here - the user picks a device and
    // clicks Connect in the UI (see the device selector below) rather
    // than the app silently connecting to whatever the default happens
    // to be the instant the window appears.
    ml::Inference model_inference; // Outlives scanner; disabled until explicitly started.
    // Bluetooth LE / Zigbee decoding of the 2.4 GHz captures; outlives scanner, off until started.
#ifdef RFMON_ENABLE_DJI_DRONEID
    shortrange::Monitor shortrange_monitor([](const uint8_t* m) {
        const auto j = drone::parse_odid_message(m);
        return j.is_null() ? std::string() : j.dump();
    });
#else
    shortrange::Monitor shortrange_monitor;
#endif
    // On by default: decodes the 2.4 GHz captures the Wi-Fi scan already makes.
    shortrange_monitor.enable(true);
    rfmon::symbol_timing::Monitor symbol_timing;
    symbol_timing.start();
    rfmon::drone_claims::Store drone_evidence;
    rfmon::drone_claims::DetectionLog drone_log(data_root / "drone_detections.jsonl");
    std::map<std::string, rfmon::drone_claims::Detection> drone_rows;
    // Carrier-offset measurements, one line each (checking them before they are used).
    rfmon::drone_claims::OffsetLog drone_offset_log(data_root / "drone_offsets.jsonl");
    rfmon::drone_claims::DroneTracks drone_tracks;
    rfmon::drone_claims::DroneTrackLog drone_track_log(data_root / "drone_tracks.jsonl");
    rfmon::drone_claims::Clock::time_point last_drone_refresh{};
    std::set<std::string> unmapped_hint_candidates;
    rfmon::drone_claims::ClassifierSightings classifier_sightings;
    // Off until the 3 h no-drone background shows <= 1 false row per hour (scorecard 2026-11-14).
    bool classifier_only_rows = false;
    shortrange::PanelState shortrange_panel;
    devices::PanelState devices_panel;
    shortrange_panel.export_dir = (data_root / "shortrange").string();
#ifdef RFMON_ENABLE_DJI_DRONEID
    drone::Addon drones; // Outlives scanner and its processing lane.
    // Extra DroneID-channel visits after a drone-link sighting (coordinated mode). Declared
    // before the scanner so it outlives it.
    rfmon::droneid_followup::Followup droneid_followup;
    rfmon::droneid_followup::connect(droneid_followup, symbol_timing, drones);
    // Lightbridge downlink telemetry (worker process) and its follow-up visits; both outlive the scanner.
    rfmon::lightbridge::Config lightbridge_config;
#ifdef RFMON_LIGHTBRIDGE_WORKER
    lightbridge_config.worker = RFMON_LIGHTBRIDGE_WORKER;
    lightbridge_config.maps = RFMON_LIGHTBRIDGE_MAPS;
    lightbridge_config.manifest = RFMON_LIGHTBRIDGE_MANIFEST;
#endif
    rfmon::lightbridge::Monitor lightbridge_monitor(lightbridge_config);
    rfmon::lightbridge_followup::Followup lightbridge_followup;
    rfmon::lightbridge_followup::connect(lightbridge_followup, symbol_timing, lightbridge_monitor);
    // Universal classifier package (plan stage D): type, and models inside the measured family.
    // Chosen in the Drones page's Diagnostics tab; v6 by default (25 Nov: the first package that
    // types the user's X310 Phantom 4, via the Lightbridge symbol lag; v3-v5 stay in the picker).
    const std::string default_classifier_package=std::string(PROJECT_ROOT_DIR)+"/data/drone_ml/2026-11-24/universal_package/universal_v6.pt";
    std::string classifier_package=default_classifier_package;
    const auto classifier_options=[&] {
        ml::Options options;
        options.model=classifier_package;
        options.python=std::string(PROJECT_ROOT_DIR)+"/data/drone_ml/runtime-2026-10-14/bin/python";
        options.script=std::string(PROJECT_ROOT_DIR)+"/tools/drone_ml/universal_worker.py";
        return options;
    };
    drones.start_classifier=[&] {
        if(model_inference.snapshot().enabled)return false;
        return model_inference.start(classifier_options());
    };
    drones.stop_classifier=[&]{model_inference.stop();};
    drones.classifier_state=[&] {
        const auto s=model_inference.snapshot();
        drone::Addon::ClassifierState state;state.enabled=s.enabled;state.ready=s.ready;
        state.detail=s.state+" | processed "+std::to_string(s.processed)+" | dropped "+std::to_string(s.dropped)+
            " | invalid "+std::to_string(s.invalid)+" | selected samples "+std::to_string(s.submitted_samples)+
            " / offered "+std::to_string(s.offered_samples);
        if(!s.error.empty())state.detail+=" | "+s.error;
        if(!s.model_hash.empty())state.detail+=" | model "+s.model_hash.substr(0,12)+" / "+s.architecture;
        return state;
    };
    Scanner scanner(data_root.string(), [&](const auto& iq, const auto& record) {
                        drones.observe(iq, record); lightbridge_monitor.observe(iq, record); model_inference.observe(iq, record); shortrange_monitor.observe(iq, record); symbol_timing.observe(iq, record); },
                    [&](const auto& frame) { drones.remote_id.submit(frame); });
    scanner.set_droneid_followup(&droneid_followup);
    scanner.set_lightbridge_followup(&lightbridge_followup);
    coordinated::PanelState coordinated_panel;
    rfmon::drones_page::State drones_page_state;
    // Training recorder: captures DroneID names, saved with that model as the label. While it
    // records it raises the scanner's IQ retention so the captures are still in memory when the
    // DroneID packet arrives; the previous retention comes back when it stops.
    rfmon::drone_claims::LabelledRecorder labelled_recorder;
    size_t retention_before_recording = 0;
    bool recorder_owns_retention = false;
    const std::string recorder_default_dir = std::filesystem::exists("/media/sudeep/Storage")
        ? std::string("/media/sudeep/Storage/drone_universal_classifier/own_x310_labelled")
        : std::string(PROJECT_ROOT_DIR) + "/data/labelled_captures";
    coordinated_panel.export_dir = (data_root / "drone_evidence").string();
#else
    Scanner scanner(data_root.string(), [&](const auto& iq, const auto& record) { model_inference.observe(iq, record); shortrange_monitor.observe(iq, record); symbol_timing.observe(iq, record); });
#endif
    bool scanner_started = false;
    const bool live_log = std::getenv("RFMON_GUI_TEST_LOG") != nullptr;
    bool test_connect = live_log && std::getenv("RFMON_GUI_TEST_CONNECT") != nullptr;
    double next_log = 0, last_visit_end = -1;
    // Wi-Fi security monitor recording (opt-in). Applied on the next
    // Connect/Reconnect, because the monitor is configured before start().
    bool record_wifi_security = false;
    std::string wifi_security_recording;  // path in use, "" when off

    int selftest_frames = -1;
    if (const char* env = std::getenv("RF_MONITOR_GUI_SELFTEST_FRAMES")) {
        int parsed = std::atoi(env);
        if (parsed > 0) selftest_frames = parsed;
    }

    float threshold_db = float(DEFAULT_DETECTION_THRESHOLD_DB);
    bool agc = false;
    float gain_db = float(DEFAULT_GAIN_DB);
    int wifi_rate_msps = int(coord::gui_default_rate / 1e6);
    scanner.set_wifi_sample_rate(coord::gui_default_rate);
    scanner.set_active_band(BAND_COORDINATED);

    gui::State ui;
    if (test_connect) ui.page = gui::Page::Settings;
    gui::rf::State rf_workspace;
    gui::rf::Tool rf_tool = gui::rf::Tool::WifiPackets;
    std::string rf_tool_key;
    uint64_t rf_tool_incident = 0;
    bool rf_tool_entering = false;
    bool theme_dirty = false;
    SdrDeviceType selected_device = SdrDeviceType::B210;
    bool lora_laboratory_mode = false;
    int frame_count = 0;
#ifdef RFMON_ENABLE_DJI_DRONEID
    // The drone service is on by default: DJI DroneID (native and the older decoder), Wi-Fi
    // Remote ID and the universal classifier analyse every capture, whichever way the receiver
    // is started (Start detection, or a mode chosen in Monitoring setup). It can be turned off
    // in the Drones page's Diagnostics tab.
    drones.start_unified();
    lightbridge_monitor.start();  // no-op when the worker is not built
#endif
    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();

        if(theme_dirty){gui::apply_theme(ui.scale,ui.compact);theme_dirty=false;}
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        ScannerStatus status = scanner.status();
        std::string active_band = scanner.active_band();
        static std::string previous_model_source;
        // Coordinated visits change every ~0.5 s; the worker's own per-capture
        // source key already separates them, so only the mode is keyed here.
        const bool coordinated_mode=active_band==BAND_COORDINATED;
        const auto model_source=active_band+"/"+(coordinated_mode?std::string():status.active_step_label)+"/"+std::to_string(status.connected)+
            "/"+std::to_string(status.wifi_fixed_channel.value_or(-1));
#ifdef RFMON_ENABLE_DJI_DRONEID
        // Coordinated mode offers each whole visit to the native DJI/O4
        // backend as consecutive messages; band modes keep the 160 ms prefix.
        drones.native_max_capture_s=coordinated_mode?3600.0:0.160;
#endif
        if(model_source!=previous_model_source){model_inference.invalidate();previous_model_source=model_source;}
        DeviceProfile profile = device_profile(selected_device);
        const bool drones_available =
#ifdef RFMON_ENABLE_DJI_DRONEID
            true;
#else
            false;
#endif
        const bool cyclo_available =
#ifdef RFMON_ENABLE_WIFI_CYCLO_SHADOW
            true;
#else
            false;
#endif
        // UI snapshot cache only; receiver/analysis cadence is unchanged.
        static double last_snapshot = -1;
        static std::map<std::string, std::vector<DeviceRow>> rf_rows;
        static std::map<std::string, std::map<int,int>> source_counts;
        static std::vector<WifiPacketRow> wifi_rows;
        static std::vector<wifi_master::WifiMasterRow> wifi_identities;
        static std::vector<LoraPacketRow> lora_rows;
        static std::vector<lora_master::LoraMasterRow> lora_identities;
        static std::vector<LoraDeviceRow> lora_devices;
        static lora_rules::Snapshot lora_incidents;
        static std::vector<devices::Device> inventory;
        static shortrange::Snapshot short_range;
        static std::vector<gui::rf::Observation> rf_observations;
        if(last_snapshot < 0 || ImGui::GetTime()-last_snapshot >= .2) {
            for(const auto& band : {BAND_SUB_GHZ,BAND_WIFI_2G4,BAND_WIFI_5G}) {
                rf_rows[band]=scanner.snapshot(band);source_counts[band]=scanner.wifi_source_counts(band);
            }
            wifi_rows=scanner.wifi_packets();wifi_identities=scanner.wifi_master_snapshot();
            const auto incident_snapshot=scanner.wifi_security_snapshot();
            for(auto& r:wifi_identities)for(const auto& incident:incident_snapshot->incidents)
                if(r.key_is_mac && (incident.claimed_source==r.device_key || incident.claimed_bssid==r.device_key || incident.target==r.device_key))
                    r.related_incidents.push_back("#"+std::to_string(incident.id)+" "+incident.rule+(incident.open?" (open)":" (closed)"));
            lora_rows=scanner.lora_packets();lora_identities=scanner.lora_master_snapshot();
            lora_devices=scanner.lora_devices();lora_incidents=scanner.lora_incidents();
            {   // Combined device list: one builder per source.
                short_range=shortrange_monitor.snapshot();
                const auto now_steady=std::chrono::steady_clock::now();
                const int64_t now_unix=int64_t(std::time(nullptr));
                inventory=devices::from_wifi(wifi_identities);
                auto add=[&](std::vector<devices::Device> part){inventory.insert(inventory.end(),part.begin(),part.end());};
                add(devices::from_bluetooth(short_range,now_steady,now_unix));
                add(devices::from_zigbee(short_range,now_steady,now_unix));
                add(devices::from_lora(lora_devices));
                rf_observations = gui::rf::observations(wifi_rows, lora_rows, short_range);
            }
            last_snapshot=ImGui::GetTime();
        }
        if (live_log && ImGui::GetTime() >= next_log) {
            next_log = ImGui::GetTime() + 1;
            const auto cs = scanner.coordinated_status();
            for (const auto& v : scanner.coordinated_visits()) {
                if (v.in_progress || v.end_s <= last_visit_end) continue;
                last_visit_end = v.end_s;
                std::fprintf(stderr,"VISIT %llu %llu %.3f %.3f %.6f %.6f %d %d\n",
                    (unsigned long long)v.cycle,(unsigned long long)v.visit_seq,v.center_hz/1e6,
                    v.rate_hz/1e6,v.acquired_s,v.end_s-v.start_s,int(v.valid),int(v.analysed));
            }
            std::fprintf(stderr,"LIVE %.1f %s connected=%d cycles=%llu cycle_s=%.3f overflows=%llu empty=%llu wifi_rows=%zu lora_rows=%zu ble=%llu zigbee=%llu busy=%llu rf=%zu",
                ImGui::GetTime(),active_band.c_str(),int(status.connected),(unsigned long long)cs.cycle,cs.last_cycle_s,
                (unsigned long long)cs.overflows,(unsigned long long)cs.empty_captures,wifi_rows.size(),lora_rows.size(),
                (unsigned long long)short_range.ble_packets,(unsigned long long)short_range.zigbee_frames,
                (unsigned long long)short_range.dropped_busy,rf_observations.size());
#ifdef RFMON_ENABLE_DJI_DRONEID
            const auto n = drones.native.snapshot();
            std::fprintf(stderr," native_samples=%llu drops=%llu errors=%llu o4_windows=%llu candidates=%llu packets=%llu",
                (unsigned long long)n.samples,(unsigned long long)n.dropped,(unsigned long long)n.analysis_errors,
                (unsigned long long)n.o4_windows,(unsigned long long)n.o4_candidates,(unsigned long long)n.native_packet_count);
            std::fprintf(stderr," queue_depth=%zu oldest_ms=%.1f latency_ms=%.1f full_chunks=%llu busy_chunks=%llu invalid_chunks=%llu displaced_chunks=%llu",
                n.queue_depth,n.oldest_queue_ms,n.end_to_end_ms,(unsigned long long)n.dropped_full,
                (unsigned long long)n.dropped_busy,(unsigned long long)n.dropped_invalid,(unsigned long long)n.displaced_chunks);
#endif
            std::fprintf(stderr," error=%s\n",status.error.c_str());
            std::fflush(stderr);
        }
        const auto security=scanner.wifi_security_snapshot();
        const auto security_queue=scanner.wifi_security_queue_stats();
        const auto run=scanner.wifi_security_run_id();
        const auto new_wifi_count=std::count_if(wifi_identities.begin(),wifi_identities.end(),[](const auto& r){return r.enrolment && r.enrolment->policy=="unreviewed"&&!r.enrolment->imported;});
        auto draw_setup = [&] {
            ImGui::SeparatorText("Monitoring setup — explicit controls");
            gui::note("Choose the receiver and acquisition settings here. Display navigation does not apply settings.");
        // --- SDR device selector ---
        // Picking a device only changes which radio button is
        // highlighted - it does NOT connect by itself. Switching means
        // physically different hardware (USB vs Ethernet, different
        // daughterboard/gain range - see config.hpp's DeviceProfile),
        // so this fully restarts the scan thread, and doing that
        // silently the instant a radio button is clicked was a bit
        // surprising - Connect is a separate, explicit action.
        static const std::vector<std::pair<const char*, SdrDeviceType>> devices = {
            {"USRP B210", SdrDeviceType::B210},
            {"USRP X310", SdrDeviceType::X310},
        };
        for (size_t i = 0; i < devices.size(); ++i) {
            bool selected = selected_device == devices[i].second;
            if (i > 0) ImGui::SameLine();
            if (ImGui::RadioButton(devices[i].first, selected)) {
                selected_device = devices[i].second;
            }
        }
        bool is_connected_to_selected = scanner_started && scanner.device_type() == selected_device;
        ImGui::TextUnformatted("Coordinated and Wi-Fi receive rate");
        ImGui::RadioButton("50 MS/s (default)", &wifi_rate_msps, 50);
        ImGui::SameLine();
        ImGui::RadioButton("20 MS/s", &wifi_rate_msps, 20);
        const double staged_wifi_rate = wifi_rate_msps * 1e6;
        ImGui::TextWrapped("Apply with Connect / Reconnect. Changing rate resets schedule edits. "
                           "50 MS/s requires USB 3 or 10 GbE. LoRa stays at 5 MS/s in coordinated mode.");
        if (scanner_started && staged_wifi_rate != scanner.wifi_sample_rate())
            gui::note("Pending rate change. Reconnect to apply.", true);
        ImGui::BeginDisabled(!Scanner::valid_wifi_sample_rate(staged_wifi_rate));
        if (ImGui::Button(scanner_started ? "Reconnect" : "Connect") || test_connect) {
            test_connect = false;
            if (scanner_started) scanner.stop();
            scanner_started = false;
            if (scanner.wifi_sample_rate() != staged_wifi_rate) {
                scanner.set_coordinated_schedule(std::nullopt);
#ifdef RFMON_ENABLE_DJI_DRONEID
                coordinated_panel.editor_loaded = false;
                coordinated_panel.editor_message.clear();
#endif
            }
            scanner.set_device_type(selected_device);
            if (!scanner.set_wifi_sample_rate(staged_wifi_rate)) {
                ImGui::EndDisabled();
                return;
            }
            DeviceProfile new_profile = device_profile(selected_device);
            agc = false;
            gain_db = float(new_profile.default_gain_db);
            scanner.set_gain(gain_db);
            wifi_security_recording.clear();
            if (record_wifi_security) {
                // One file per connection under data/wifi_security/, bounded
                // to ~64 MB (current + one rotated file). Replay it with
                // build/wifi_security_replay.
                const std::filesystem::path dir = data_root / "wifi_security";
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                std::time_t now = std::time(nullptr);
                std::tm tm{};
                localtime_r(&now, &tm);
                char name[64];
                std::strftime(name, sizeof(name), "wifi-security-%Y%m%d-%H%M%S.ndjson", &tm);
                wifi_security_recording = (dir / name).string();
            }
            scanner.set_wifi_security_recording(wifi_security_recording);
            scanner.start();
            scanner_started = true;
        }
        ImGui::EndDisabled();
        if (scanner_started) {
            ImGui::SameLine();
            if (ImGui::Button("Disconnect")) {
                scanner.stop();
                scanner_started = false;
            }
        }
        if (is_connected_to_selected) {
            ImGui::SameLine();
            ImGui::TextDisabled("(currently running)");
        }
        ImGui::SameLine();
        ImGui::Checkbox("Record Wi-Fi security events", &record_wifi_security);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Writes every capture's coverage record and every FCS-valid frame to "
                              "data/wifi_security/ (bounded to ~64 MB). Takes effect on the next Connect.");
        if (scanner_started && record_wifi_security != !wifi_security_recording.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.95f, 0.65f, 0.2f, 1), "(applies on Reconnect)");
        }
        profile = device_profile(selected_device);
        // --- Band mode selector ---
        static const std::vector<std::pair<const char*, std::string>> modes = {
            {"LoRa (Sub-GHz)", BAND_SUB_GHZ},
            {"Wi-Fi 2.4GHz", BAND_WIFI_2G4},
            {"Wi-Fi 5GHz", BAND_WIFI_5G},
            {"Wi-Fi both bands", BAND_WIFI_BOTH},
            {"Coordinated (Sub-GHz > 2.4 > 5 GHz)", BAND_COORDINATED},
        };
        for (size_t i = 0; i < modes.size(); ++i) {
            bool selected = active_band == modes[i].second;
            if (i > 0) ImGui::SameLine();
            if (ImGui::RadioButton(modes[i].first, selected)) {
                if (active_band != modes[i].second) scanner.set_wifi_fixed_channel(std::nullopt);
                scanner.set_active_band(modes[i].second);
                active_band = modes[i].second;
            }
        }

        // --- Wi-Fi channel: sweep, or stay on one channel ---
        // Fixed-channel monitoring observes one channel near-continuously
        // (security plan, package B) instead of ~4 s per sweep.
        if (active_band == BAND_WIFI_2G4 || active_band == BAND_WIFI_5G) {
            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();
            const auto& channels = active_band == BAND_WIFI_2G4 ? wifi_2g4_channels() : wifi_5g_channels();
            const std::optional<int> fixed = scanner.wifi_fixed_channel();
            const std::string preview = fixed ? "Channel " + std::to_string(*fixed) : std::string("Sweep all channels");
            ImGui::SetNextItemWidth(190.0f);
            if (ImGui::BeginCombo("Wi-Fi channel", preview.c_str())) {
                if (ImGui::Selectable("Sweep all channels", !fixed)) scanner.set_wifi_fixed_channel(std::nullopt);
                for (const auto& [ch, hz] : channels) {
                    char label[48];
                    std::snprintf(label, sizeof(label), "Channel %d (%.0f MHz)", ch, hz / 1e6);
                    if (ImGui::Selectable(label, fixed && *fixed == ch)) scanner.set_wifi_fixed_channel(ch);
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Stay on one channel: consecutive captures skip the retune, so far more of that "
                                  "channel's air is sampled. Other channels are not heard at all meanwhile.");
        }

        if (scanner_started && status.wifi_requested_rate_hz > 0) {
            if (status.wifi_actual_rate_hz)
                ImGui::Text("Latest Wi-Fi capture: requested %.6f MSps | actual %.6f MSps",
                            status.wifi_requested_rate_hz / 1e6, *status.wifi_actual_rate_hz / 1e6);
            else
                ImGui::Text("Latest Wi-Fi capture: requested %.6f MSps | actual rate unavailable (no samples)",
                            status.wifi_requested_rate_hz / 1e6);
        }

        // --- LoRa frequency lock (only meaningful in Sub-GHz mode) ---
        // Overrides the LoRa tab's channel plan (Receiver view): every
        // cycle listens on one exact frequency, for watching one known
        // device continuously (see newrocktest/TARANGMINI_LORA_FINDINGS.md).
        static bool lora_lock_enabled = false;
        static float lora_lock_mhz = 866.9f;
        if (active_band == BAND_SUB_GHZ) {
            ImGui::Spacing();
            if (ImGui::Checkbox("Lock to frequency", &lora_lock_enabled)) {
                scanner.set_lora_lock_freq(lora_lock_enabled
                                                ? std::optional<double>(double(lora_lock_mhz) * 1e6)
                                                : std::optional<double>());
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(120);
            if (ImGui::InputFloat("MHz##lora_lock", &lora_lock_mhz, 0.0f, 0.0f, "%.4f") &&
                lora_lock_enabled) {
                scanner.set_lora_lock_freq(double(lora_lock_mhz) * 1e6);
            }
            if (lora_lock_enabled) {
                ImGui::SameLine();
                ImGui::TextDisabled("(listening only here instead of the LoRa channel plan)");
            }

            static float lora_capture_seconds = float(LORA_LISTEN_DURATION_S);
            ImGui::SetNextItemWidth(160.0f);
            if (ImGui::InputFloat("LoRa capture seconds (1-30)", &lora_capture_seconds, 1.0f)) {
                scanner.set_lora_capture_seconds(lora_capture_seconds);
                lora_capture_seconds = float(scanner.lora_capture_seconds());
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip(
                "Choose a window longer than the expected packet, including its preamble. "
                "Reception pauses during processing/retuning; boundary packets can still be truncated.");
                if (ImGui::Checkbox("Legacy laboratory codecs (nonstandard)", &lora_laboratory_mode)) {
                scanner.set_lora_laboratory_mode(lora_laboratory_mode);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Experimental legacy codecs only. Disable for standard over-the-air decoding. "
                                  "Production derives timing, header and sync observations from IQ.");
            }
        }

        // --- Controls ---
        if (ImGui::SliderFloat("Threshold (dB above noise floor)", &threshold_db, 3.0f, 30.0f,
                                "%.1f")) {
            scanner.set_threshold_db(threshold_db);
        }
        if (profile.supports_agc) {
            if (ImGui::Checkbox("AGC", &agc)) {
                scanner.set_gain(agc ? std::optional<double>() : std::optional<double>(gain_db));
            }
        } else {
            ImGui::BeginDisabled();
            bool agc_unavailable = false;
            ImGui::Checkbox("AGC (not supported on this radio)", &agc_unavailable);
            ImGui::EndDisabled();
        }
        if (!agc) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(160);
            if (ImGui::SliderFloat("Gain (dB)", &gain_db, 0.0f, float(profile.max_gain_db),
                                    "%.1f")) {
                scanner.set_gain(gain_db);
            }
        }

        ImGui::Separator();


        };
        auto monitor_band = [&](const std::string& band) {
            if(active_band!=band) scanner.set_wifi_fixed_channel(std::nullopt);
            scanner.set_active_band(band);active_band=band;
        };
        auto draw_rf = [&](const std::string& band) {
            gui::note("Retained RF groups are observations, not physical devices. Power is relative, not calibrated dBm.");
            if(band==BAND_SUB_GHZ && scanner.lora_lock_freq())
                gui::note("Frequency lock active: the wideband map is retained; the wideband energy scan is skipped.",true);
            for(const auto& range:track_ranges_for_band(band))draw_frequency_track(range,rf_rows[band]);
            if(band==BAND_SUB_GHZ) {
                auto locked=scanner.lora_lock_freq();
                if(locked && std::isfinite(*locked) && (*locked<863e6 || *locked>868e6)) {
                    const double mhz=*locked/1e6;
                    draw_frequency_track({"Additional view around locked receive frequency",mhz-.5,mhz+.5},rf_rows[band]);
                }
                // The LoRa wideband capture's own usable span, when it reaches beyond 863-868 MHz.
                if(!locked&&scanner.lora_wideband_listen()) for(const auto& c:scanner.lora_listen_plan()) if(c.wideband) {
                    const double h=lora_plan::usable_half_span(c.rate_hz),lo=(c.center_hz-h)/1e6,hi=(c.center_hz+h)/1e6;
                    if(lo<863.0||hi>868.0){
                        char label[96];std::snprintf(label,sizeof label,"LoRa wideband capture: %.2f-%.2f MHz",lo,hi);
                        draw_frequency_track({label,lo,hi},rf_rows[band]);
                    }
                }
            }
            gui::note("Orange: LoRa-like | Named green row: decoded Wi-Fi AP | Narrowband: unverified BLE/Zigbee hint | Grey: unknown");
            draw_device_table(rf_rows[band],std::max(180.f,ImGui::GetContentRegionAvail().y-50),source_counts[band]);
        };
        auto draw_security = [&](const char* requested_tab = nullptr, uint64_t incident = 0) {
            gui::note("Coverage and incidents span the current monitor run and retained store; they are not limited to the viewed Wi-Fi page.");
            draw_wifi_security_panel(*security,security_queue,run,wifi_security_recording,
                std::max(360.f,ImGui::GetContentRegionAvail().y-30),
                requested_tab ? requested_tab : ui.security_first ? "Incidents" : nullptr,
                [&](const std::string& action,const std::string& key){scanner.wifi_security_command(action,key);},true,incident);
            ui.security_first=false;
        };
        auto draw_cyclo = [&](const std::string& band) {
#ifdef RFMON_ENABLE_WIFI_CYCLO_SHADOW
            bool enabled=scanner.wifi_cyclo_stats().enabled;
            if(ImGui::Checkbox("Enable optional DSP analysis",&enabled))scanner.set_wifi_cyclo_enabled(enabled);
            gui::note("Experimental; sampled independent windows, not full-channel coverage. Named identity remains unvalidated.",true);
            cyclo::draw_shadow_panel(scanner.wifi_cyclo_snapshot(),scanner.wifi_cyclo_stats(),band==BAND_WIFI_BOTH?0:band==BAND_WIFI_2G4?2:5);
#else
            gui::note("Experimental cyclostationary analysis is not compiled in this build.");
#endif
        };
        auto draw_wifi_identities = [&](const std::string& key = std::string{}) {
            gui::note("Persistent identities across bands. BSSIDs are claimed interfaces; clusters are provisional.");
            const auto error = scanner.wifi_storage_error();
            if (!error.empty()) gui::note(error.c_str(), true);
            const auto health = scanner.wifi_enrolment_health();
            if (health.dropped_batches)
                gui::note(("INVENTORY INCOMPLETE: " + std::to_string(health.dropped_batches) + " enrolment batches dropped").c_str(), true);
            ImGui::Text("Enrolment queue: %zu | %s", health.queued, health.command_result.c_str());
            draw_wifi_master_table(wifi_identities, std::max(180.f, ImGui::GetContentRegionAvail().y - 100), true,
                [&](wifi_master::EnrolmentCommand command) { return scanner.wifi_enrolment_command(std::move(command)); }, 0, key);
        };
        auto draw_wifi = [&](const std::string&) {
            static std::string wifi_mode = BAND_WIFI_2G4;
            if(active_band==BAND_WIFI_2G4 || active_band==BAND_WIFI_5G || active_band==BAND_WIFI_BOTH)wifi_mode=active_band;
            ImGui::PushID("unified_wifi");
            ImGui::TextUnformatted("Receive mode");ImGui::SameLine();
            for(const auto& mode : std::vector<std::pair<const char*,std::string>>{{"2.4 GHz only",BAND_WIFI_2G4},{"5 GHz only",BAND_WIFI_5G},{"Both bands",BAND_WIFI_BOTH}}){
                if(ImGui::RadioButton(mode.first,wifi_mode==mode.second)){wifi_mode=mode.second;scanner.set_wifi_fixed_channel(std::nullopt);monitor_band(wifi_mode);}
                ImGui::SameLine();
            }
            ImGui::NewLine();
            const std::string band=wifi_mode;
            if(band==BAND_WIFI_BOTH)gui::note("Sequential sweeps: 2.4 GHz then 5 GHz; not simultaneous reception. 5 GHz plan: 5.18-5.24 and 5.745-5.825 GHz.");
            if(band!=active_band) {
                gui::note(("Viewing retained "+gui::band_label(band)+" observations; the receiver is monitoring "+gui::band_label(active_band)+".").c_str(),true);
                if(ImGui::Button("Monitor this band"))monitor_band(band);
            }
            if(ImGui::Button("Security workspace")){ui.page=gui::Page::Security;ui.security_first=true;}
            ImGui::SameLine();gui::note("Security uses the complete run, not this filtered view.");
            if(ImGui::BeginTabBar("Wi-Fi views")) {
                if(ImGui::BeginTabItem("RF observations")){
                    // Both bands side by side in every receive mode (display only);
                    // a band not being received shows its retained (possibly empty) list.
                    const float width=std::max(250.f,(ImGui::GetContentRegionAvail().x-12)/2);
                    for(const auto& b:{BAND_WIFI_2G4,BAND_WIFI_5G}){
                        if(b==BAND_WIFI_5G)ImGui::SameLine();
                        ImGui::BeginChild(b,ImVec2(width,0),ImGuiChildFlags_Borders);
                        const bool receiving=active_band==b || active_band==BAND_WIFI_BOTH || active_band==BAND_COORDINATED;
                        ImGui::Text("%s%s",gui::band_label(b).c_str(),receiving?"":" (retained; not currently received)");
                        draw_rf(b);ImGui::EndChild();
                    }
                    ImGui::EndTabItem();}
                if(ImGui::BeginTabItem("Packets")){
                    std::vector<WifiPacketRow> viewed;
                    for(const auto& row:wifi_rows)if(band==BAND_WIFI_BOTH || (band==BAND_WIFI_2G4 && row.freq_mhz>=2400 && row.freq_mhz<2500)||
                        (band==BAND_WIFI_5G && row.freq_mhz>=5000 && row.freq_mhz<6000))viewed.push_back(row);
                    gui::note("Search retained rows only. Maximum 1,000 rows across the packet tail; not exhaustive RF coverage.");
                    {
                        // OFDM formats seen this session (all bands).
                        std::string formats;
                        for(const auto& [name,count]:scanner.wifi_phy_format_counts())formats+=(formats.empty()?"":" | ")+name+" "+std::to_string(count);
                        if(!formats.empty())gui::note(("OFDM PPDUs this session: "+formats+". 802.11n/ac payloads are decoded at 20 MHz with one spatial stream, BCC or LDPC (STBC included), and "
                            "802.11ax single-user payloads at 20 MHz with one stream (2x HE-LTF); other PPDUs: header (MCS, width, streams, "
                            "BSS colour / partial AID) only.").c_str());
                    }
                    draw_wifi_packet_table(viewed,std::max(180.f,ImGui::GetContentRegionAvail().y-110));ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Master list & enrolment")){
                    draw_wifi_identities();ImGui::EndTabItem();
                }
                if(ImGui::BeginTabItem("Experimental link analysis")){draw_cyclo(band);ImGui::EndTabItem();}
                if(ImGui::BeginTabItem("Coverage & limits")){gui::draw_capabilities(drones_available,cyclo_available);ImGui::EndTabItem();}
                ImGui::EndTabBar();
            }ImGui::PopID();
        };
        const LoraTabActions lora_actions {
            [&](std::vector<double> c){scanner.set_lora_channels(std::move(c));},
            [&](bool on){scanner.set_lora_wideband_listen(on);},
            [&](std::optional<double> r){scanner.set_lora_wideband_rate(r);},
            [&](int id,const std::string& p,const std::string& a,const std::string& n){return scanner.set_lora_enrolment(id,p,a,n);},
            [&](int into,int from){const bool ok=scanner.merge_lora_emitters(into,from);if(ok)lora_identities=scanner.lora_master_snapshot();return ok;},
            [&](int id){return scanner.lora_emitter_history(id);},
            [&](uint64_t id){const bool ok=scanner.acknowledge_lora_incident(id);lora_incidents=scanner.lora_incidents();return ok;},
            [&]{scanner.clear_closed_lora_incidents();lora_incidents=scanner.lora_incidents();}
        };
        auto draw_lora_receiver = [&] {
            LoraReceiverView view;
            view.channels = scanner.lora_channels();
            view.wideband = scanner.lora_wideband_listen();
            view.wideband_rate_hz = scanner.lora_wideband_rate();
            view.replaces_energy_scan = scanner.lora_capture_replaces_energy_scan();
            view.locked_hz = scanner.lora_lock_freq();
            view.capture_seconds = scanner.lora_capture_seconds();
            view.plan = scanner.lora_listen_plan();
            view.stats = scanner.lora_listen_stats();
            view.now_steady_s = Scanner::now_steady_s();
            std::vector<lora_plan::Observation> energy;
            for (const auto& row : rf_rows[BAND_SUB_GHZ])
                energy.push_back({row.freq_mhz * 1e6, row.bandwidth_khz * 1e3, row.power_db, row.hit_count,
                                  row.protocol_guess.rfind("LoRa", 0) == 0});
            view.suggestions = lora_plan::suggest(energy, view.channels);
            draw_lora_receiver_panel(view, lora_actions);
        };
        auto draw_lora = [&] {
            // State warnings stay visible; standing caveats live in one collapsible block.
            if(active_band==BAND_COORDINATED)gui::note("Coordinated mode: LoRa is decoded from each sub-GHz visit on derived channels; packets longer than a visit (slow SF11-12) can be cut.",true);
            else if(active_band!=BAND_SUB_GHZ){gui::note("Viewing retained LoRa data; receiver is monitoring another band.",true);
                if(ImGui::Button("Monitor LoRa band"))monitor_band(BAND_SUB_GHZ);}
            if(scanner.lora_laboratory_mode())gui::note("Nonstandard laboratory mode is active.",true);
            size_t open_incidents=0;for(const auto& i:lora_incidents.incidents)open_incidents+=i.open;
            if(open_incidents)gui::note(("LoRa security: "+std::to_string(open_incidents)+" open incident(s) - see the Security tab.").c_str(),true);
            draw_lora_interpretation_limits();
            if(ImGui::BeginTabBar("LoRa views")) {
                if(ImGui::BeginTabItem("Packets")){
                    draw_lora_packet_table(lora_rows,std::max(180.f,ImGui::GetContentRegionAvail().y-150));ImGui::EndTabItem();}
                if(ImGui::BeginTabItem("LoRaWAN devices")){
                    draw_lora_device_table(lora_devices,lora_incidents,lora_identities,std::max(180.f,ImGui::GetContentRegionAvail().y-40));ImGui::EndTabItem();}
                if(ImGui::BeginTabItem("RF emitters")){
                    draw_lora_master_table(lora_identities,lora_devices,lora_actions,std::max(180.f,ImGui::GetContentRegionAvail().y-40),
                                           scanner.lora_master_storage_error());ImGui::EndTabItem();}
                const std::string security_tab=open_incidents?"Security ("+std::to_string(open_incidents)+")###lora_security":"Security###lora_security";
                if(ImGui::BeginTabItem(security_tab.c_str())){
                    draw_lora_incidents(lora_incidents,lora_actions,std::max(160.f,ImGui::GetContentRegionAvail().y*0.45f));
                    draw_lora_security_panel(*scanner.lora_security_snapshot());ImGui::EndTabItem();}
                if(ImGui::BeginTabItem("Receiver")){
                    draw_lora_receiver();ImGui::EndTabItem();}
                if(ImGui::BeginTabItem("RF observations")){draw_rf(BAND_SUB_GHZ);ImGui::EndTabItem();}
                if(ImGui::BeginTabItem("Coverage & limits")){gui::draw_capabilities(drones_available,cyclo_available);ImGui::EndTabItem();}
                ImGui::EndTabBar();
            }
            if(ImGui::Button("Save / offline review"))ui.page=gui::Page::Captures;
        };
        auto draw_captures = [&] {
            gui::note("LIVE save and OFFLINE results are separate. Source files remain read-only during review.");
            if (ImGui::CollapsingHeader("Save a LoRa IQ capture")) {
                static std::array<char, 1024> save_directory = [&] {
                    std::array<char, 1024> path{};
                    std::snprintf(path.data(), path.size(), "%s", (data_root / "lora_captures").c_str());
                    return path;
                }();
                ImGui::InputText("Save under", save_directory.data(), save_directory.size());
                ImGui::BeginDisabled(active_band != BAND_SUB_GHZ || !status.connected || scanner.lora_capture_pending() || !save_directory[0]);
                if (ImGui::Button("Save next completed capture")) scanner.request_lora_capture_save(save_directory.data());
                ImGui::EndDisabled();
                ImGui::TextWrapped("One capture per click, including recordings with no detections. IQ and settings are saved together. Requires a connected receiver.");
                auto message = scanner.lora_capture_message();
                if (!message.empty()) ImGui::TextWrapped("%s", message.c_str());
            }

            if(active_band!=BAND_SUB_GHZ)gui::note("Save next LoRa capture requires LoRa acquisition. Change it explicitly in Monitoring setup.");
            draw_lora_replay_panel();
#ifdef RFMON_ENABLE_DJI_DRONEID
            ImGui::SeparatorText("Offline DJI interval review");
            gui::note("Use the existing bounded DJI decoder: raw cf32, explicit rate/centre/offset. No Wi-Fi Remote ID IQ replay.");
            if(ImGui::Button("Open DJI offline review")){ui.page=gui::Page::Drones;ui.drones_offline=true;}
#endif
            if(gui::section("Unsupported investigation workflows"))gui::note("Wi-Fi IQ/event replay adapters, a disk capture catalogue and evidence-bundle export are not implemented in this workspace.");
        };
        gui::Context context;
        context.radio=scanner.device_type()==SdrDeviceType::B210?"USRP B210":"USRP X310";
        context.band=active_band;context.step=status.active_step_label;context.error=status.error;
        if(status.wifi_fixed_channel)context.step+=" | fixed channel "+std::to_string(*status.wifi_fixed_channel);
        if(status.wifi_fixed_channel_invalid)context.error+=" Requested fixed channel is invalid for the active band; sweeping.";
        if(security_queue.events_dropped||security_queue.captures_dropped)context.error+=" Security queue loss reported.";
        const auto identity_error=scanner.wifi_storage_error();if(!identity_error.empty())context.error+=" Wi-Fi identity storage: "+identity_error;
        const auto lora_health=scanner.lora_security_snapshot();if(!lora_health->recording_error.empty())context.error+=" LoRa recording: "+lora_health->recording_error;
        context.started=scanner_started;context.connected=status.connected;context.stalled=status.rx_stalled;
        context.overflow=status.last_overflow;context.cycles=status.cycle_count;context.incidents=security->incidents_open;
        context.incidents += std::count_if(lora_incidents.incidents.begin(), lora_incidents.incidents.end(),
                                           [](const auto& incident) { return incident.open; });
        context.recording=wifi_security_recording;context.run=run;
        context.recording_pending=scanner_started && record_wifi_security!=!wifi_security_recording.empty();
        context.laboratory=scanner.lora_laboratory_mode();
        if(!security->storage_error.empty())context.error+=" Recording: "+security->storage_error;
        if(!security->persist_error.empty())context.error+=" Persistence: "+security->persist_error;
        auto draw_overview = [&] {
            if(new_wifi_count){ImGui::TextColored(ImVec4(1,.35f,.35f,1),"NEW WI-FI DEVICES: %zu awaiting review",size_t(new_wifi_count));
                if(ImGui::Button("Review Wi-Fi master list")){
                    const auto first=std::find_if(wifi_identities.begin(),wifi_identities.end(),[](const auto& r){return r.enrolment&&r.enrolment->policy=="unreviewed"&&!r.enrolment->imported;});
                    ui.page=gui::Page::Wifi24;
                }}
            const auto enrollment_health=scanner.wifi_enrolment_health();
            if(enrollment_health.dropped_batches)gui::note("Wi-Fi inventory input was dropped; coverage is incomplete.",true);
            gui::Overview data;
            // Coordinated mode feeds all three band registries; show them all.
            const std::vector<std::string> overview_bands=active_band==BAND_COORDINATED?
                std::vector<std::string>{BAND_SUB_GHZ,BAND_WIFI_2G4,BAND_WIFI_5G}:std::vector<std::string>{active_band};
            data.captures=security->captures_ingested;data.groups=0;
            for(const auto& b:overview_bands)data.groups+=rf_rows[b].size();
            data.queue_depth=security_queue.depth;data.queue_peak=security_queue.high_water;
            data.queue_loss=security->queue_events_dropped||security->queue_captures_dropped;
            data.lane_enabled=status.wifi_lane_enabled;data.lane_wait=status.wifi_lane_wait_s;data.lane_peak=status.wifi_lane_high_water;
#ifdef RFMON_ENABLE_DJI_DRONEID
            data.dji_enabled=drones.live.running();data.rid_enabled=drones.remote_id.enabled();
#endif
            gui::draw_overview(ui,context,data,drones_available,[&]{
                if(active_band==BAND_SUB_GHZ && scanner.lora_lock_freq())gui::note("Frequency lock active: wideband map is retained; wideband scan is skipped.",true);
                for(const auto& b:overview_bands)for(const auto& range:track_ranges_for_band(b))draw_frequency_track(range,rf_rows[b]);
            },[&]{devices::draw_panel(devices_panel,inventory,int64_t(std::time(nullptr)));});
        };
        const auto now = rfmon::drone_claims::Clock::now();
#ifdef RFMON_ENABLE_DJI_DRONEID
        // The recorder stopped (by the user, or at a disk / size limit): give back the retention.
        if (recorder_owns_retention && !labelled_recorder.recording()) {
            labelled_recorder.stop();
            scanner.set_iq_retention(retention_before_recording);
            recorder_owns_retention = false;
        }
#endif
        if (now - last_drone_refresh >= std::chrono::milliseconds(200)) {
            using namespace rfmon::drone_claims;
            last_drone_refresh = now;
            if (status.connected) {
                drone_evidence.expire(now);
                const auto timing = symbol_timing.snapshot();
                for (auto it = timing.history.rbegin(); it != timing.history.rend(); ++it)
                    if (now - it->observed <= lifetime) {
                        drone_evidence.timing(*it);
                        drone_offset_log.link(*it);
                    }
#ifdef RFMON_ENABLE_DJI_DRONEID
                for (const auto& packet : drones.native.snapshot().native_packets)
                    if (const auto added = ingest_native_packet(drone_evidence, packet, now))
                        drone_offset_log.packet(added->first, added->second);
#endif
#ifdef RFMON_ENABLE_DJI_DRONEID
                drone_rows = detections(drone_evidence, now, remote_id_sightings(drones.remote_id.snapshot(), now),
                                        lightbridge_monitor.aircraft());
#else
                drone_rows = detections(drone_evidence, now);
#endif
                const auto classifier_snapshot = model_inference.snapshot();
                add_classifier_hints(drone_rows, classifier_snapshot, unmapped_hint_candidates);
                add_universal_claims(drone_rows, classifier_snapshot);
                classifier_sightings.ingest(classifier_snapshot, now);
                classifier_sightings.add_rows(drone_rows, classifier_snapshot, now, classifier_only_rows);
#ifdef RFMON_ENABLE_DJI_DRONEID
                if (labelled_recorder.recording())
                    labelled_recorder.offer(drone_rows, [&](uint64_t seq) -> std::optional<rfmon::drone_claims::LabelledRecorder::Retained> {
                        auto r = scanner.retained_capture(seq);
                        if (!r) return std::nullopt;
                        return rfmon::drone_claims::LabelledRecorder::Retained{r->record, r->iq};
                    });
#endif
            } else {
                drone_rows.clear();
                drone_evidence = Store{};
#ifdef RFMON_ENABLE_DJI_DRONEID
                lightbridge_monitor.clear();
#endif
            }
            drone_log.record(drone_rows);
            drone_track_log.record(drone_tracks.update(drone_rows, now));
        }
        gui::draw_workspace(ui,context,drones_available,[&](gui::Page page){
            if(page==gui::Page::Settings || ui.legacy)draw_setup();
            const auto draw_symbol_timing = [&] {
                using namespace rfmon::drone_claims;
                ImGui::SeparatorText("Current drone detections");
                ImGui::Checkbox("Show classifier-only rows (development; background false-row rate not yet established)",
                                &classifier_only_rows);
                if (!status.connected) ImGui::TextUnformatted("Receiver disconnected");
                else if (drone_rows.empty())
                    ImGui::TextUnformatted("No drone detected in recent evidence");
                else if (ImGui::BeginTable("drone_detection_rows", 6, ImGuiTableFlags_RowBg)) {
                    for (const auto* heading : {"Band / link centres", "Model", "Identity / evidence", "Timing group", "Compatible models", "Evidence"})
                        ImGui::TableSetupColumn(heading);
                    ImGui::TableHeadersRow();
                    for (const auto& [id, row] : drone_rows) {
                        ImGui::PushID(id.c_str());
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn(); ImGui::TextUnformatted(row.band.c_str());
                        if (row.timing) {
                            if (row.link_low_hz == row.link_high_hz)
                                ImGui::Text("%.1f MHz", row.link_low_hz / 1e6);
                            else ImGui::Text("%.1f–%.1f MHz", row.link_low_hz / 1e6, row.link_high_hz / 1e6);
                        } else if (row.universal && row.universal->classifier_only) {
                            ImGui::Text("%.0f MHz (classifier slot)", row.link_low_hz / 1e6);
                        }
                        {
                            // The one answer to "which model": name, list or family, with its basis.
                            const auto answer = verdict(row);
                            ImGui::TableNextColumn(); ImGui::TextWrapped("%s", answer.model.c_str());
                            ImGui::TextWrapped("%s: %s", tier_name(answer.tier), answer.basis.c_str());
                            if (!answer.detail.empty()) ImGui::TextWrapped("%s", answer.detail.c_str());
                        }
                        ImGui::TableNextColumn(); ImGui::TextWrapped("%s", display_identity(row).c_str());
                        if (row.packet && row.packet->readable && !row.packet->serial.empty())
                            ImGui::TextWrapped("%s (self-reported)", row.packet->serial.c_str());
                        for (const auto& rid : row.remote_id)
                            ImGui::TextWrapped("%s", remote_id_identity(rid).c_str());
                        if (row.conflict) ImGui::TextWrapped("Possible conflict between timing and reported identity");
                        ImGui::TableNextColumn(); ImGui::TextUnformatted(row.group.empty() ? "unresolved" : row.group.c_str());
                        ImGui::TableNextColumn(); ImGui::TextWrapped("%s", row.candidates.empty() ? "unresolved" : row.candidates.c_str());
                        if (row.classifier_hint) {
                            const auto& hint = *row.classifier_hint;
                            ImGui::TextWrapped("Classifier hint: %s (%zu of %zu voting link captures)",
                                               hint.model.c_str(), hint.votes, hint.voting_captures);
                        }
                        if (!row.only_classifier_class.empty())
                            ImGui::TextWrapped("Only classifier class available: %s", row.only_classifier_class.c_str());
                        ImGui::TableNextColumn(); ImGui::TextWrapped("%s", evidence_sources(row).c_str());
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                draw_drone_history(drone_tracks, now);
                if (drone_track_log.failed()) ImGui::TextUnformatted("Could not write drone track log");
                const auto timing = symbol_timing.snapshot();
                ImGui::Text("Timing drops | full %llu | busy %llu | invalid %llu | unavailable %llu",
                    (unsigned long long)timing.full, (unsigned long long)timing.contention,
                    (unsigned long long)timing.invalid, (unsigned long long)timing.unavailable);
                if (!unmapped_hint_candidates.empty())
                    ImGui::Text("Distinct unmapped classifier classes since start: %zu", unmapped_hint_candidates.size());
                if (drone_log.failed()) ImGui::TextUnformatted("Could not write drone detection log");
#ifdef RFMON_ENABLE_DJI_DRONEID
                {
                    const auto followup = droneid_followup.status();
                    for (size_t i = 0; i < followup.bands.size(); ++i) {
                        const auto& b = followup.bands[i];
                        if (!b.requests) continue;
                        const char* band = rfmon::droneid_followup::band_name(rfmon::droneid_followup::Band(i));
                        if (b.open) ImGui::Text("%s: looking for DroneID (%s link), %llu extra visits", band, b.group.c_str(),
                                                (unsigned long long)b.visits);
                        else ImGui::Text("%s: DroneID search ended (%s), %llu extra visits, %llu packets", band,
                                         b.last_outcome.c_str(), (unsigned long long)b.visits, (unsigned long long)b.packets);
                    }
                }
#endif
            };
            if(ui.legacy){
                if(ImGui::BeginTabBar("Legacy monitoring views")){
                    if(ImGui::BeginTabItem("Monitoring")){if(active_band==BAND_SUB_GHZ)draw_lora();else draw_wifi(active_band);ImGui::EndTabItem();}
                    if(ImGui::BeginTabItem("Security")){draw_security();ImGui::EndTabItem();}
                    if(ImGui::BeginTabItem("Captures")){draw_captures();ImGui::EndTabItem();}
                    if(ImGui::BeginTabItem("Model Inference")){ml::draw_panel(model_inference,status.connected,active_band);ImGui::EndTabItem();}
                    if(ImGui::BeginTabItem("Bluetooth & Zigbee")){shortrange::draw_page(shortrange_panel,shortrange_monitor,active_band,status.connected);ImGui::EndTabItem();}
#ifdef RFMON_ENABLE_DJI_DRONEID
                    if(ImGui::BeginTabItem("Drones")){draw_symbol_timing();coordinated::draw_section(coordinated_panel,scanner,drones,model_inference,status.connected,&shortrange_monitor);drone::draw_panel(drones,gui::band_label(active_band),status.connected);ImGui::EndTabItem();}
#endif
                    if(ImGui::BeginTabItem("Display")){if(ImGui::Button("Return to modern workspace"))ui.legacy=false;ImGui::EndTabItem();}
                    ImGui::EndTabBar();
                }return;
            }
            using gui::rf::Tool;
            switch(page){
            case gui::Page::RfMonitor:
            case gui::Page::RfCoverage: {
                const gui::rf::Actions actions {
                    [&](Tool tool, const std::string& key, uint64_t incident) {
                        rf_tool = tool;
                        rf_tool_key = key;
                        rf_tool_incident = incident;
                        rf_tool_entering = true;
                        ui.page = gui::Page::RfTool;
                    },
                    [&](uint64_t id) { lora_actions.acknowledge(id); },
                    lora_actions.clear_closed,
                    [&](gui::Page destination) {
                        ui.page = destination;
                        if (destination == gui::Page::Security) ui.security_first = true;
                    }
                };
                const auto coordinated = scanner.coordinated_status();
                const gui::rf::Inputs inputs {inventory, rf_observations, *security, lora_incidents,
                    *lora_health, short_range, coordinated, status, active_band, Scanner::now_steady_s(),
                    int64_t(std::time(nullptr))};
                if (page == gui::Page::RfCoverage) gui::rf::draw_coverage(rf_workspace, inputs, actions);
                else gui::rf::draw(rf_workspace, inputs, actions);
                break;
            }
            case gui::Page::RfTool: {
                ImGui::PushID(int(rf_tool));
                const float height = std::max(180.f, ImGui::GetContentRegionAvail().y - 70);
                switch (rf_tool) {
                case Tool::WifiIdentities:
                    ImGui::SeparatorText("Wi-Fi enrolment");
                    draw_wifi_identities(rf_tool_entering ? rf_tool_key : std::string{});
                    break;
                case Tool::ShortRange:
                case Tool::ShortRangeCoverage:
                    if (rf_tool_entering && !rf_tool_key.empty()) {
                        const auto& ble = shortrange_panel.merge_rotating ? short_range.ble_grouped : short_range.ble;
                        for (const auto& device : ble)
                            if (device.address == rf_tool_key) {
                                shortrange_panel.selected_ble = device.key;
                                shortrange_panel.ble_filter[0] = 0;
                                break;
                            }
                        for (const auto& device : short_range.zigbee)
                            if (device.address == rf_tool_key) {
                                shortrange_panel.selected_zigbee = device.key;
                                shortrange_panel.zigbee_filter[0] = 0;
                                break;
                            }
                    }
                    ImGui::SeparatorText("Bluetooth & Zigbee");
                    shortrange::draw_page(shortrange_panel, shortrange_monitor, active_band, status.connected,
                                          rf_tool_entering && rf_tool == Tool::ShortRangeCoverage);
                    break;
                case Tool::LoraDevices:
                    ImGui::SeparatorText("LoRaWAN devices");
                    draw_lora_device_table(lora_devices, lora_incidents, lora_identities, height,
                                           rf_tool_entering ? rf_tool_key : std::string{});
                    break;
                case Tool::WifiPackets:
                    ImGui::SeparatorText("Wi-Fi packets");
                    draw_wifi_packet_table(wifi_rows, height);
                    break;
                case Tool::LoraPackets:
                    ImGui::SeparatorText("LoRa packets");
                    draw_lora_packet_table(lora_rows, height);
                    break;
                case Tool::RfObservations: {
                    ImGui::SeparatorText("RF observations");
                    static int band = 0;
                    ImGui::Combo("Display band", &band, "2.4 GHz\0" "5 GHz\0" "Sub-GHz\0");
                    const std::string bands[] = {BAND_WIFI_2G4, BAND_WIFI_5G, BAND_SUB_GHZ};
                    draw_rf(bands[band]);
                    break;
                }
                case Tool::WifiSecurity:
                case Tool::WifiCoverage:
                    ImGui::SeparatorText("Wi-Fi security");
                    draw_security(rf_tool_entering ? (rf_tool == Tool::WifiCoverage ? "Coverage" : "Incidents") : nullptr,
                                  rf_tool_entering ? rf_tool_incident : 0);
                    break;
                case Tool::LoraSecurity:
                    ImGui::SeparatorText("LoRa security");
                    draw_lora_incidents(lora_incidents, lora_actions, std::max(160.f, height * .45f));
                    draw_lora_security_panel(*lora_health);
                    break;
                case Tool::LoraReceiver:
                    ImGui::SeparatorText("LoRa receiver");
                    draw_lora_interpretation_limits();
                    draw_lora_receiver();
                    break;
                case Tool::Experimental:
                    ImGui::SeparatorText("Experimental link analysis");
                    draw_cyclo(active_band);
                    break;
                }
                rf_tool_entering = false;
                ImGui::PopID();
                break;
            }
            case gui::Page::Overview:draw_overview();break;
            case gui::Page::Wifi24:draw_wifi(BAND_WIFI_2G4);break;
            case gui::Page::Wifi5:draw_wifi(BAND_WIFI_5G);break;
            case gui::Page::ShortRange:shortrange::draw_page(shortrange_panel,shortrange_monitor,active_band,status.connected);break;
            case gui::Page::Lora:draw_lora();break;
            case gui::Page::Security:draw_security();break;
            case gui::Page::Captures:draw_captures();break;
            case gui::Page::ModelInference:ml::draw_panel(model_inference,status.connected,active_band);break;
            case gui::Page::Count:break;
            case gui::Page::Drones:
#ifdef RFMON_ENABLE_DJI_DRONEID
            {
                // One status strip, one row per drone with details, then tabs (drones_page.hpp).
                // The previous layout is still drawn in the legacy presentation.
                rfmon::drones_page::Inputs in;
                in.rows=&drone_rows; in.tracks=&drone_tracks; in.now=rfmon::drone_claims::Clock::now();
                in.radio=context.radio; in.started=scanner_started; in.connected=status.connected;
                in.classifier_only_rows=&classifier_only_rows; in.select_offline=ui.drones_offline;
                const auto timing=symbol_timing.snapshot();
                char line[256];
                if (!timing.history.empty()) {
                    const auto& last = timing.history.front();
                    std::snprintf(line,sizeof line,"Timing completed %llu | latest %.3f MS/s | %zu blocks | %.1f ms processing",
                        (unsigned long long)timing.completed, last.rate/1e6, last.blocks, last.processing_ms);
                    in.diagnostics.push_back(line);
                }
                std::snprintf(line,sizeof line,"Link timing drops: full %llu | busy %llu | invalid %llu | unavailable %llu",
                    (unsigned long long)timing.full,(unsigned long long)timing.contention,
                    (unsigned long long)timing.invalid,(unsigned long long)timing.unavailable);
                in.diagnostics.push_back(line);
                if(!unmapped_hint_candidates.empty())
                    in.diagnostics.push_back("Distinct unmapped classifier classes since start: "+std::to_string(unmapped_hint_candidates.size()));
                const auto followup=droneid_followup.status();
                for(size_t i=0;i<followup.bands.size();++i){
                    const auto& b=followup.bands[i];
                    if(!b.requests)continue;
                    const char* band=rfmon::droneid_followup::band_name(rfmon::droneid_followup::Band(i));
                    if(b.open)std::snprintf(line,sizeof line,"DroneID follow-up, %s: looking for DroneID (%s link), %llu extra visits",
                        band,b.group.c_str(),(unsigned long long)b.visits);
                    else std::snprintf(line,sizeof line,"DroneID follow-up, %s: search ended (%s), %llu extra visits, %llu packets",
                        band,b.last_outcome.c_str(),(unsigned long long)b.visits,(unsigned long long)b.packets);
                    in.diagnostics.push_back(line);
                }
                {
                    const auto lb=lightbridge_monitor.stats();
                    if(lb.built){
                        std::snprintf(line,sizeof line,"Lightbridge downlink: %s | visits decoded %llu, skipped busy %llu, too long %llu, other band/rate %llu | packets %llu | %.0f ms last visit",
                            lb.status.c_str(),(unsigned long long)lb.visits_decoded,(unsigned long long)lb.skipped_busy,
                            (unsigned long long)lb.skipped_long,(unsigned long long)(lb.skipped_band+lb.skipped_rate),
                            (unsigned long long)lb.packets,lb.last_visit_ms);
                        in.diagnostics.push_back(line);
                        if(!lb.maps.empty())in.diagnostics.push_back("Lightbridge maps: "+lb.maps);
                        const auto f=lightbridge_followup.status();
                        std::snprintf(line,sizeof line,"Lightbridge follow-up: %zu target(s)%s | %llu extra visits | %llu link-only searches gave up",
                            f.targets.size(),f.focus_hz>0?" (following one)":"",(unsigned long long)f.visits,(unsigned long long)f.gave_up);
                        in.diagnostics.push_back(line);
                        if(lb.running&&!lb.ready)in.problems.push_back(lb.status);
                    }
                }
                in.lightbridge_following_hz=lightbridge_followup.focus_hz();
                if(drone_log.failed())in.problems.push_back("Could not write the drone detection log.");
                if(drone_track_log.failed())in.problems.push_back("Could not write the drone track log.");
                if(drone_offset_log.failed())in.problems.push_back("Could not write the carrier offset log.");
                rfmon::drones_page::Actions act;
                act.open_setup=[&]{ui.page=gui::Page::Settings;};
                act.open_model_inference=[&]{ui.page=gui::Page::ModelInference;};
                act.start_recording=[&](const std::string& dir){
                    if(!labelled_recorder.start(dir))return;
                    if(!recorder_owns_retention)retention_before_recording=scanner.iq_retention();
                    scanner.set_iq_retention(std::max<size_t>(retention_before_recording,24));
                    recorder_owns_retention=true;
                };
                act.stop_recording=[&]{labelled_recorder.stop();};
                if(lightbridge_monitor.built()){
                    act.follow_lightbridge=[&](double hz){lightbridge_followup.focus(hz,Scanner::now_steady_s());};
                    act.stop_following_lightbridge=[&]{lightbridge_followup.clear_focus();};
                }
                in.recorder=&labelled_recorder; in.recorder_default_dir=recorder_default_dir;
                act.reload_classifier=[&]{
                    if(!model_inference.snapshot().enabled)return;   // used when the classifier next starts
                    model_inference.stop();
                    model_inference.start(classifier_options());
                };
                in.classifier_package=&classifier_package; in.default_package=default_classifier_package;
                in.packages_root=std::string(PROJECT_ROOT_DIR)+"/data/drone_ml";
                rfmon::drones_page::draw(drones_page_state,coordinated_panel,scanner,drones,model_inference,&shortrange_monitor,in,act);
                ui.drones_offline=false;
            }
#else
                draw_symbol_timing();
#endif
                break;
            case gui::Page::Settings:
                if(gui::section("Display preferences",true)){
                    bool changed=ImGui::SliderFloat("UI scale",&ui.scale,1,2,"%.2fx");
                    changed=ImGui::Checkbox("Compact table density",&ui.compact)||changed;
                    if(changed)theme_dirty=true;
                    ImGui::Checkbox("Legacy presentation",&ui.legacy);
                    gui::note("Display preferences are session-only and never start acquisition or analysis.");
                }
                if(gui::section("Capabilities",true))gui::draw_capabilities(drones_available,cyclo_available);break;
            }
        });
        ImGui::Render();

        int display_w, display_h;
        glfwGetFramebufferSize(window, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glClearColor(0.043f, 0.059f, 0.078f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        glfwSwapBuffers(window);

        ++frame_count;
        if (selftest_frames > 0 && frame_count >= selftest_frames) break;
    }

    scanner.stop();

    ml::release_preview_texture();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();

    drone_track_log.record(drone_tracks.finish(rfmon::drone_claims::Clock::now()));
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
