#pragma once

#include "device_inventory_panel.hpp"
#include "gui/protocol_icon.hpp"
#include "scanner.hpp"
#include "shortrange/monitor.hpp"
#include <functional>

namespace rfmon::gui { enum class Page; }

namespace rfmon::gui::rf {

enum class View { Devices, Activity, Incidents };
enum class Tool {
    WifiIdentities, ShortRange, LoraDevices,
    WifiPackets, LoraPackets, RfObservations, WifiSecurity, LoraSecurity,
    WifiCoverage, ShortRangeCoverage, LoraReceiver, Experimental
};

struct Observation {
    Protocol protocol = Protocol::Wifi;
    std::string key, subject, summary, note, raw, time;
    double mhz = 0;
    int channel = 0;
    int64_t host_ns = 0;
    bool capture_time_only = false;
};

struct State {
    View view = View::Devices;
    devices::PanelState devices;
    std::optional<Protocol> activity_source, incident_source;
    std::string activity_subject, incident_subject;
    char activity_search[128] = {}, incident_search[128] = {};
    bool follow = true, open_only = true;
    std::vector<Observation> paused;
    std::optional<Observation> selected;
    std::optional<std::pair<int64_t, Protocol>> band_device_group; // receive center in Hz
    std::optional<std::pair<Protocol, uint64_t>> incident;
};

struct Inputs {
    const std::vector<devices::Device>& devices;
    const std::vector<Observation>& observations;
    const wifi_security::SecuritySnapshot& wifi;
    const lora_rules::Snapshot& lora;
    const lora_security::Snapshot& lora_coverage;
    const shortrange::Snapshot& short_range;
    const CoordinatedStatus& coordinated;
    const ScannerStatus& receiver;
    const std::string& scan_mode;
    double steady_now;
    int64_t unix_now;
};

struct Actions {
    std::function<void(Tool, const std::string&, uint64_t)> tool;
    std::function<void(uint64_t)> acknowledge_lora;
    std::function<void()> clear_closed_lora;
    std::function<void(Page)> open_page;
};

std::vector<Observation> observations(const std::vector<WifiPacketRow>& wifi,
                                      const std::vector<LoraPacketRow>& lora,
                                      const shortrange::Snapshot& short_range);
void draw(State& state, const Inputs& inputs, const Actions& actions);
void draw_coverage(State& state, const Inputs& inputs, const Actions& actions);

} // namespace rfmon::gui::rf
