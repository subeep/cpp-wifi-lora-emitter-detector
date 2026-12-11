#include "rf_workspace.hpp"

#include "gui/app_shell.hpp"
#include "imgui.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <map>
#include <string_view>

namespace rfmon::gui::rf {
namespace {

constexpr std::array protocols = {Protocol::Wifi, Protocol::Ble, Protocol::Zigbee, Protocol::Lora};
constexpr int64_t device_activity_seconds = 60;

const char* name(Protocol protocol) {
    switch (protocol) {
    case Protocol::Wifi: return "Wi-Fi";
    case Protocol::Ble: return "Bluetooth LE";
    case Protocol::Zigbee: return "Zigbee";
    case Protocol::Lora: return "LoRa";
    }
    return "";
}

std::string time_text(int64_t ns, const std::string& fallback = {}) {
    if (ns <= 0) return fallback.empty() ? "Unavailable" : fallback;
    std::time_t seconds = std::time_t(ns / 1000000000);
    std::tm local{};
    localtime_r(&seconds, &local);
    char text[32];
    std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
    return text;
}

std::string frequency(double mhz) {
    if (!std::isfinite(mhz) || mhz <= 0) return "-";
    char text[24];
    std::snprintf(text, sizeof(text), "%.6f", mhz);
    std::string result(text);
    result.erase(result.find_last_not_of('0') + 1);
    if (result.back() == '.') result.pop_back();
    return result;
}

bool matches(const char* query, const std::string& text) {
    if (!*query) return true;
    const std::string needle(query);
    return std::search(text.begin(), text.end(), needle.begin(), needle.end(), [](unsigned char a, unsigned char b) {
        return std::tolower(a) == std::tolower(b);
    }) != text.end();
}

bool fits_same_line(float width) {
    const float remaining = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x - ImGui::GetItemRectMax().x;
    return remaining >= width + ImGui::GetStyle().ItemSpacing.x;
}

bool fits_same_line(const char* label) {
    return fits_same_line(ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2);
}

bool choice(const char* label, bool selected) {
    if (selected) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_HeaderActive));
    const bool clicked = ImGui::Button(label);
    if (selected) ImGui::PopStyleColor();
    return clicked;
}

void protocol_filters(std::optional<Protocol>& selected, bool incidents = false) {
    if (choice("All", !selected)) selected.reset();
    for (auto protocol : protocols) {
        if (incidents && (protocol == Protocol::Ble || protocol == Protocol::Zigbee)) continue;
        const char* label = name(protocol);
        if (fits_same_line(protocol_button_width(label))) ImGui::SameLine();
        if (protocol_button(protocol, label, selected == protocol)) selected = protocol;
    }
}

void tool(const Actions& actions, const char* label, Tool destination, const std::string& key = {}, uint64_t id = 0) {
    if (!actions.tool) return;
    if (ImGui::SmallButton(label)) actions.tool(destination, key, id);
}

Tool device_tool(devices::Technology technology) {
    switch (technology) {
    case devices::Technology::Bluetooth:
    case devices::Technology::Zigbee: return Tool::ShortRange;
    case devices::Technology::Lora: return Tool::LoraDevices;
    default: return Tool::WifiIdentities;
    }
}

bool relates_to(const wifi_security::Incident& incident, const std::string& id) {
    return !id.empty() && (incident.claimed_source == id || incident.claimed_bssid == id || incident.target == id);
}

bool relates_to(const lora_rules::Incident& incident, const std::string& id) {
    return !id.empty() && (incident.subject == "DevAddr " + id || incident.subject == "DevEUI " + id);
}

bool has_incident(const Inputs& input, const devices::Device& device) {
    const auto protocol = protocol_for(device.technology);
    if (protocol == Protocol::Wifi)
        return std::any_of(input.wifi.incidents.begin(), input.wifi.incidents.end(),
                           [&](const auto& incident) { return relates_to(incident, device.identifier); });
    if (protocol == Protocol::Lora)
        return std::any_of(input.lora.incidents.begin(), input.lora.incidents.end(),
                           [&](const auto& incident) { return relates_to(incident, device.identifier); });
    return false;
}

void select_device(State& state, const devices::Device& device, bool focus_details = false) {
    state.devices.selected = device.key;
    state.devices.focus_details = focus_details;
    state.devices.filter = {};
    state.devices.search[0] = 0;
    state.devices.recency = 0;
    state.view = View::Devices;
}

struct Band {
    const char* label;
    double low, high;
    std::string_view mode;
};

constexpr std::array bands = {
    Band{"Sub-GHz", 863, 868, "sub_ghz_ism"}, Band{"2.4 GHz", 2400, 2483.5, "wifi_2g4"},
    Band{"5.2 GHz", 5180, 5240, "wifi_5g"}, Band{"5.8 GHz", 5745, 5825, "wifi_5g"}
};

bool in_band(const Band& band, double mhz) {
    return mhz >= band.low && mhz <= band.high;
}

bool in_scan_plan(const Band& band, const Inputs& input) {
    const auto& mode = input.scan_mode;
    const auto& receiver = input.receiver;
    if (!receiver.connected || receiver.rx_stalled) return false;
    if (mode == BAND_COORDINATED)
        return input.coordinated.conflict.empty() && input.coordinated.config_error.empty() &&
               std::any_of(input.coordinated.slots.begin(), input.coordinated.slots.end(),
                           [&](const auto& slot) { return slot.enabled && slot.band == band.mode; });
    if (receiver.wifi_fixed_channel && !receiver.wifi_fixed_channel_invalid &&
        (mode == BAND_WIFI_2G4 || mode == BAND_WIFI_5G)) {
        const auto& channels = mode == BAND_WIFI_5G ? wifi_5g_channels() : wifi_2g4_channels();
        const auto channel = channels.find(*receiver.wifi_fixed_channel);
        return channel != channels.end() && in_band(band, channel->second / 1e6);
    }
    return mode == band.mode || (mode == BAND_WIFI_BOTH && band.mode != BAND_SUB_GHZ);
}

void select_observation(State& state, const Observation& entry) {
    state.selected = entry;
    state.view = View::Activity;
}

std::string device_label(const devices::Device& device) {
    std::string label = device.name.empty() ? device.identifier : device.name;
    // Receiver-provided names are shown on one line and may contain ImGui label delimiters.
    for (auto& ch : label)
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    for (auto pos = label.find("##"); pos != std::string::npos; pos = label.find("##", pos + 2))
        label.insert(pos + 1, 1, ' ');
    return label;
}

void open_band_device(State& state, const Actions& actions, const devices::Device& device) {
    select_device(state, device, true);
    if (actions.open_page) actions.open_page(Page::RfMonitor);
}

using BandGroup = std::pair<int64_t, Protocol>;
using RecentDevices = std::vector<const devices::Device*>;

void band_device_list(State& state, const Inputs& input, const Actions& actions, const RecentDevices* recent) {
    if (!ImGui::BeginPopup("Recent devices")) return;
    if (!recent || recent->empty()) {
        ImGui::TextDisabled("No devices heard in the last minute");
        ImGui::EndPopup();
        return;
    }
    if (state.band_device_group) {
        const auto [hz, protocol] = *state.band_device_group;
        ImGui::SeparatorText((std::string(name(protocol)) + " · " + frequency(hz / 1e6) + " MHz").c_str());
    }
    const float scale = ImGui::GetStyle().FontScaleMain;
    const float width = std::min(450 * scale, ImGui::GetMainViewport()->WorkSize.x * .85f);
    const float height = std::min(260 * scale, recent->size() * ImGui::GetTextLineHeightWithSpacing() + 4 * scale);
    if (ImGui::BeginChild("Device list", {width, height})) {
        ImGuiListClipper clip;
        clip.Begin(int(recent->size()));
        while (clip.Step())
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                const auto& device = *(*recent)[size_t(i)];
                const auto& reception = *device.last_reception;
                auto text = device_label(device);
                if (!device.name.empty()) text += " (" + device.identifier + ")";
                text += "  " + frequency(reception.center_hz / 1e6) + " MHz  "
                      + std::to_string(input.unix_now - reception.unix_s) + "s ago###device";
                ImGui::PushID(device.key.c_str());
                if (protocol_selectable(protocol_for(device.technology), text.c_str(), state.devices.selected == device.key,
                                        ImGuiSelectableFlags_NoAutoClosePopups)) {
                    open_band_device(state, actions, device);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::PopID();
            }
    }
    ImGui::EndChild();
    ImGui::EndPopup();
}

void draw_band(State& state, const Inputs& input, const Actions& actions, const Band& band) {
    RecentDevices recent;
    for (const auto& device : input.devices) {
        const auto& rx = device.last_reception;
        if (rx && rx->unix_s > 0 && rx->unix_s <= input.unix_now &&
            input.unix_now - rx->unix_s <= device_activity_seconds && in_band(band, rx->center_hz / 1e6))
            recent.push_back(&device);
    }
    std::sort(recent.begin(), recent.end(), [](const auto* a, const auto* b) {
        const auto fa = a->last_reception->center_hz, fb = b->last_reception->center_hz;
        return fa != fb ? fa < fb : a->key < b->key;
    });
    std::map<BandGroup, RecentDevices> groups;
    for (const auto* device : recent) {
        // The MHz labels resolve to one Hz, so group at that resolution.
        const BandGroup key{std::llround(device->last_reception->center_hz), protocol_for(device->technology)};
        groups[key].push_back(device);
    }
    const bool enabled = in_scan_plan(band, input);
    const char* status = enabled ? "In scan plan" : "Outside scan plan";
    ImGui::TextUnformatted(band.label);
    if (!recent.empty()) {
        ImGui::SameLine();
        const auto label = std::to_string(recent.size()) + (recent.size() == 1 ? " device" : " devices") + "###band devices";
        if (ImGui::SmallButton(label.c_str())) {
            state.band_device_group.reset();
            ImGui::OpenPopup("Recent devices");
        }
    }
    if (fits_same_line(ImGui::CalcTextSize(status).x)) ImGui::SameLine();
    ImGui::TextDisabled("%s", status);

    const float scale = ImGui::GetStyle().FontScaleMain;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float width = std::max(1.f, ImGui::GetContentRegionAvail().x);
    const float line_height = ImGui::GetFrameHeight() + 2 * scale;
    const float track_top = origin.y + 3 * line_height + 4 * scale;
    const float track_bottom = track_top + band_track_height();
    const float labels_y = track_bottom + 3 * scale;
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled({origin.x, track_top}, {origin.x + width, track_bottom},
                        ImGui::GetColorU32(ImGuiCol_FrameBg), 2 * scale);
    const auto low = frequency(band.low);
    const auto high = frequency(band.high);
    draw->AddText({origin.x, labels_y}, ImGui::GetColorU32(ImGuiCol_TextDisabled), low.c_str());
    draw->AddText({origin.x + width - ImGui::CalcTextSize(high.c_str()).x, labels_y},
                  ImGui::GetColorU32(ImGuiCol_TextDisabled), high.c_str());

    // Reserve a few lanes for labels. The band list exposes every device even
    // when their labels overlap at the same or neighbouring frequencies.
    std::array<std::vector<std::pair<float, float>>, 3> occupied;
    struct Marker {
        BandGroup group;
        const RecentDevices* devices;
        std::string label;
        ImVec2 position;
    };
    std::vector<Marker> markers;
    for (const auto& [key, devices] : groups) {
        const auto [hz, protocol] = key;
        const double mhz = hz / 1e6;
        const float x = origin.x + float((mhz - band.low) / (band.high - band.low)) * width;
        const auto ink = ImGui::GetColorU32(protocol_colour(protocol));
        auto label = frequency(mhz);
        if (devices.size() > 1) label += " (" + std::to_string(devices.size()) + ")";
        const float button_width = protocol_button_width(label.c_str());
        if (button_width > width) continue;
        const float left = std::clamp(x - button_width / 2, origin.x, origin.x + width - button_width);
        for (size_t lane = 0; lane < occupied.size(); ++lane) {
            const auto gap = 3 * scale;
            if (std::any_of(occupied[lane].begin(), occupied[lane].end(), [&](const auto& span) {
                    return left < span.second + gap && left + button_width + gap > span.first;
                })) continue;
            occupied[lane].emplace_back(left, left + button_width);
            const float y = track_top - (lane + 1) * line_height;
            const ImVec2 end{std::clamp(x, left, left + button_width), y + ImGui::GetFrameHeight()};
            draw->AddLine({x, track_top}, end, ink);
            draw->AddLine({x, track_top - 2 * scale}, {x, track_bottom + 2 * scale}, ink, 2 * scale);
            markers.push_back({key, &devices, label + "###band marker", {left, y}});
            break;
        }
    }
    for (const auto& marker : markers) {
        const auto [hz, protocol] = marker.group;
        const auto& devices = *marker.devices;
        const auto mhz = frequency(hz / 1e6);
        ImGui::SetCursorScreenPos(marker.position);
        ImGui::PushID(int(protocol));
        ImGui::PushID(mhz.c_str());
        const bool selected = std::any_of(devices.begin(), devices.end(), [&](const auto* d) {
            return state.devices.selected == d->key;
        });
        const bool clicked = protocol_button(protocol, marker.label.c_str(), selected);
        if (ImGui::BeginItemTooltip()) {
            ImGui::Text("%s · %s MHz", name(protocol), mhz.c_str());
            constexpr size_t preview_limit = 8;
            for (size_t i = 0; i < std::min(preview_limit, devices.size()); ++i)
                ImGui::TextUnformatted(device_label(*devices[i]).c_str());
            if (devices.size() > preview_limit) ImGui::TextDisabled("+%zu more", devices.size() - preview_limit);
            ImGui::EndTooltip();
        }
        ImGui::PopID();
        ImGui::PopID();
        if (clicked) {
            if (devices.size() == 1) open_band_device(state, actions, *devices.front());
            else {
                state.band_device_group = marker.group;
                ImGui::OpenPopup("Recent devices");
            }
        }
    }
    if (recent.empty()) draw->AddText({origin.x, track_top - line_height}, ImGui::GetColorU32(ImGuiCol_TextDisabled),
                                     "No recent devices");
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy({width, labels_y - origin.y + ImGui::GetTextLineHeight()});
    const RecentDevices* listed = &recent;
    if (state.band_device_group) {
        const auto group = groups.find(*state.band_device_group);
        listed = group == groups.end() ? nullptr : &group->second;
    }
    band_device_list(state, input, actions, listed);
}

void draw_bands(State& state, const Inputs& input, const Actions& actions) {
    ImGui::SeparatorText("Band activity");
    ImGui::TextWrapped("Devices heard in the last %lld seconds. Markers show MHz and device counts.",
                       static_cast<long long>(device_activity_seconds));
    const float width = ImGui::GetContentRegionAvail().x / ImGui::GetStyle().FontScaleMain;
    const int columns = width > 840 ? 4 : width > 390 ? 2 : 1;
    if (ImGui::BeginTable("RF activity bands", columns, ImGuiTableFlags_SizingStretchSame)) {
        for (const auto& band : bands) {
            ImGui::TableNextColumn();
            ImGui::PushID(band.label);
            draw_band(state, input, actions, band);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

void activity(State& state, const Inputs& input, const Actions& actions) {
    protocol_filters(state.activity_source);
    ImGui::SetNextItemWidth(std::min(350.f, ImGui::GetContentRegionAvail().x));
    ImGui::InputTextWithHint("##RF activity search", "Search retained observations", state.activity_search, sizeof state.activity_search);
    if (fits_same_line("Follow live")) ImGui::SameLine();
    if (ImGui::Checkbox("Follow live", &state.follow)) {
        if (state.follow) state.paused.clear();
        else state.paused = input.observations;
    }
    if (!state.follow) ImGui::TextDisabled("Packet history paused.");
    if (!state.activity_subject.empty()) {
        ImGui::Text("Identifier: %s", state.activity_subject.c_str());
        if (fits_same_line("Clear device filter")) ImGui::SameLine();
        if (ImGui::SmallButton("Clear device filter")) state.activity_subject.clear();
    }
    const auto& rows = state.follow ? input.observations : state.paused;
    std::vector<const Observation*> visible;
    for (const auto& row : rows) {
        if (state.activity_source && row.protocol != *state.activity_source) continue;
        if (!state.activity_subject.empty() && state.activity_subject != row.subject) continue;
        if (matches(state.activity_search, row.subject + " " + row.summary + " " + name(row.protocol)
                    + " " + frequency(row.mhz))) visible.push_back(&row);
    }
    tool(actions, "Wi-Fi packet tools", Tool::WifiPackets);
    if (fits_same_line("LoRa packet tools")) ImGui::SameLine();
    tool(actions, "LoRa packet tools", Tool::LoraPackets);
    if (fits_same_line("Bluetooth & Zigbee tools")) ImGui::SameLine();
    tool(actions, "Bluetooth & Zigbee tools", Tool::ShortRange);
    if (fits_same_line("RF observations")) ImGui::SameLine();
    tool(actions, "RF observations", Tool::RfObservations);

    const float scale = ImGui::GetStyle().FontScaleMain;
    const auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY;
    const bool split = state.selected && ImGui::GetContentRegionAvail().x >= 1120 * scale &&
        ImGui::BeginTable("Activity list and details", 2, ImGuiTableFlags_SizingStretchProp);
    if (split) {
        ImGui::TableSetupColumn("List", ImGuiTableColumnFlags_WidthStretch, 2);
        ImGui::TableSetupColumn("Details", ImGuiTableColumnFlags_WidthStretch, 1);
        ImGui::TableNextColumn();
    }
    const float list_height = state.selected && !split ? 175.f : 300.f;
    if (ImGui::BeginTable("Activity observations", 5, flags, {0, list_height * scale})) {
        ImGui::TableSetupColumn("Protocol", ImGuiTableColumnFlags_WidthFixed, 122 * scale);
        ImGui::TableSetupColumn("Observation", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Identifier", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Center (MHz)", ImGuiTableColumnFlags_WidthFixed, 116 * scale);
        ImGui::TableSetupColumn("Host time", ImGuiTableColumnFlags_WidthFixed, 185 * scale);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        ImGuiListClipper clip;
        clip.Begin(int(visible.size()));
        while (clip.Step())
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                const auto& row = *visible[size_t(i)];
                ImGui::PushID(row.key.c_str());
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                if (protocol_selectable(row.protocol, name(row.protocol), state.selected && state.selected->key == row.key,
                                        ImGuiSelectableFlags_SpanAllColumns)) select_observation(state, row);
                ImGui::TableNextColumn(); ImGui::TextUnformatted(row.summary.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(row.subject.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(frequency(row.mhz).c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(time_text(row.host_ns, row.time).c_str());
                ImGui::PopID();
            }
        ImGui::EndTable();
    }
    ImGui::TextDisabled("%zu retained observations shown", visible.size());
    if (!state.selected) return;
    if (split) ImGui::TableNextColumn();
    const auto& row = *state.selected;
    ImGui::SeparatorText("Selected activity");
    protocol_text(row.protocol, name(row.protocol));
    ImGui::TextWrapped("%s", row.summary.c_str());
    const char* basis = row.protocol == Protocol::Lora ? "LoRa receive center" : "Channel center";
    ImGui::TextWrapped("%s MHz (%s) | %s%s", frequency(row.mhz).c_str(), basis,
                       time_text(row.host_ns, row.time).c_str(),
                       row.capture_time_only ? " (capture start)" : row.host_ns ? " (host estimate)" : "");
    if (!row.subject.empty()) ImGui::TextWrapped("Identifier: %s", row.subject.c_str());
    if (!row.note.empty()) ImGui::TextWrapped("%s", row.note.c_str());
    if (!row.raw.empty() && ImGui::TreeNode("Retained frame bytes")) {
        ImGui::TextWrapped("%s", row.raw.c_str());
        ImGui::TreePop();
    }
    const auto dev = std::find_if(input.devices.begin(), input.devices.end(), [&](const auto& d) {
        return !row.subject.empty() && d.identifier == row.subject && protocol_for(d.technology) == row.protocol;
    });
    if (dev != input.devices.end() && ImGui::SmallButton("View device")) select_device(state, *dev);
    if (ImGui::SmallButton("Close activity details")) state.selected.reset();
    if (split) ImGui::EndTable();
}

struct IncidentRow {
    Protocol protocol;
    uint64_t id;
    int64_t last_ns;
    bool open;
    std::string rule, subject;
    const wifi_security::Incident* wifi = nullptr;
    const lora_rules::Incident* lora = nullptr;
};

void incidents(State& state, const Inputs& input, const Actions& actions) {
    protocol_filters(state.incident_source, true);
    ImGui::SetNextItemWidth(std::min(350.f, ImGui::GetContentRegionAvail().x));
    ImGui::InputTextWithHint("##RF incident search", "Search suspected incidents", state.incident_search, sizeof state.incident_search);
    if (fits_same_line("Open only")) ImGui::SameLine();
    ImGui::Checkbox("Open only", &state.open_only);
    if (!state.incident_subject.empty()) {
        ImGui::Text("Identifier: %s", state.incident_subject.c_str());
        if (fits_same_line("Clear incident device filter")) ImGui::SameLine();
        if (ImGui::SmallButton("Clear incident device filter")) state.incident_subject.clear();
    }
    tool(actions, "Wi-Fi security tools", Tool::WifiSecurity);
    if (fits_same_line("LoRa security tools")) ImGui::SameLine();
    tool(actions, "LoRa security tools", Tool::LoraSecurity);
    if (input.wifi.queue_events_dropped || input.wifi.queue_captures_dropped || input.lora_coverage.input_loss)
        note("Queue loss limits incident coverage.", true);
    std::vector<IncidentRow> rows;
    for (const auto& i : input.wifi.incidents)
        rows.push_back({Protocol::Wifi, i.id, i.last_host_ns, i.open, i.rule, i.claimed_source, &i});
    for (const auto& i : input.lora.incidents)
        rows.push_back({Protocol::Lora, i.id, int64_t(i.last_ts * 1e9), i.open, i.rule, i.subject, nullptr, &i});
    std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.last_ns > b.last_ns; });
    const IncidentRow* selected = nullptr;
    const auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("Combined RF incidents", 5, flags, {0, 210 * ImGui::GetStyle().FontScaleMain})) {
        for (const auto* label : {"Rule", "Source", "Identifier", "State", "Last update"}) ImGui::TableSetupColumn(label);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        for (const auto& row : rows) {
            const auto key = std::pair{row.protocol, row.id};
            if ((state.incident_source && *state.incident_source != row.protocol) || (state.open_only && !row.open)
                || !matches(state.incident_search, row.rule + " " + row.subject)) continue;
            if (!state.incident_subject.empty() &&
                !(row.wifi ? relates_to(*row.wifi, state.incident_subject) : relates_to(*row.lora, state.incident_subject)))
                continue;
            if (state.incident == key) selected = &row;
            ImGui::PushID(int(row.protocol));
            const auto id = std::to_string(row.id);
            ImGui::PushID(id.c_str());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ImGui::Selectable(row.rule.c_str(), state.incident == key, ImGuiSelectableFlags_SpanAllColumns)) {
                state.incident = key;
                selected = &row;
            }
            ImGui::TableNextColumn(); protocol_text(row.protocol, name(row.protocol));
            ImGui::TableNextColumn(); ImGui::TextUnformatted(row.subject.c_str());
            ImGui::TableNextColumn(); ImGui::TextUnformatted(row.open ? "Open" : "Closed");
            ImGui::TableNextColumn(); ImGui::TextUnformatted(time_text(row.last_ns).c_str());
            ImGui::PopID();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (rows.empty()) note("No retained incidents. Check coverage and baseline status before drawing conclusions.");
    if (selected) {
        ImGui::SeparatorText("Selected suspected incident");
        ImGui::TextWrapped("%s | %s", selected->rule.c_str(), selected->subject.c_str());
        note("Impact unverified.");
        const auto device = std::find_if(input.devices.begin(), input.devices.end(), [&](const auto& row) {
            return protocol_for(row.technology) == selected->protocol &&
                (selected->wifi ? relates_to(*selected->wifi, row.identifier) : relates_to(*selected->lora, row.identifier));
        });
        if (device != input.devices.end() && ImGui::SmallButton("View related identifier")) select_device(state, *device);
        if (selected->wifi) {
            ImGui::TextWrapped("%s", selected->wifi->coverage_note.c_str());
            tool(actions, "Open Wi-Fi evidence", Tool::WifiSecurity, {}, selected->id);
        } else {
            ImGui::TextWrapped("%s", selected->lora->summary.c_str());
            ImGui::TextWrapped("%s", selected->lora->evidence.c_str());
            if (selected->open && actions.acknowledge_lora && ImGui::SmallButton("Acknowledge LoRa incident"))
                actions.acknowledge_lora(selected->id);
            tool(actions, "Open LoRa evidence and review tools", Tool::LoraSecurity);
        }
        if (actions.open_page && ImGui::SmallButton("View coverage")) actions.open_page(Page::RfCoverage);
    }
    if (actions.clear_closed_lora && std::any_of(input.lora.incidents.begin(), input.lora.incidents.end(),
                                                 [](const auto& i) { return !i.open; }))
        if (ImGui::SmallButton("Clear acknowledged LoRa incidents")) actions.clear_closed_lora();
}

void coverage(const Inputs& input, const Actions& actions) {
    note("The receiver visits bands and channels in turn. Activity and usable coverage are measured separately.");
    if (!input.coordinated.conflict.empty()) note(input.coordinated.conflict.c_str(), true);
    if (!input.coordinated.config_error.empty()) note(input.coordinated.config_error.c_str(), true);
    if (ImGui::BeginTable("Receiver band plan", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame)) {
        for (const auto* label : {"Band", "Plan"})
            ImGui::TableSetupColumn(label);
        ImGui::TableHeadersRow();
        for (const auto& band : bands) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::TextUnformatted(band.label);
            ImGui::TableNextColumn(); ImGui::TextUnformatted(in_scan_plan(band, input) ? "In scan plan" : "Outside active plan");
        }
        ImGui::EndTable();
    }
    if (!input.coordinated.slots.empty() &&
        ImGui::BeginTable("Coordinated slot coverage", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame)) {
        for (const auto* label : {"Coordinated slot", "Valid visits", "Analysed visits", "Last visit"})
            ImGui::TableSetupColumn(label);
        ImGui::TableHeadersRow();
        for (const auto& slot : input.coordinated.slots) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::TextUnformatted(slot.name.empty() ? band_label(slot.band).c_str() : slot.name.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%llu", static_cast<unsigned long long>(slot.valid_visits));
            ImGui::TableNextColumn(); ImGui::Text("%llu (%llu lost)", static_cast<unsigned long long>(slot.analysed_visits),
                                                  static_cast<unsigned long long>(slot.lane_drops));
            ImGui::TableNextColumn();
            if (slot.last_visit_end_s >= 0) ImGui::Text("%.1f s ago", std::max(0., input.steady_now - slot.last_visit_end_s));
            else ImGui::TextDisabled("No visit");
        }
        ImGui::EndTable();
    }
    ImGui::TextWrapped("Wi-Fi: %llu captures, %llu verified frames. Detailed coverage separates sampled and analysed airtime.",
        static_cast<unsigned long long>(input.wifi.captures_ingested), static_cast<unsigned long long>(input.wifi.frames_accepted));
    tool(actions, "Wi-Fi channel and security coverage", Tool::WifiCoverage);
    ImGui::TextWrapped("Bluetooth & Zigbee: %s | %llu decoded captures | %llu busy drops.",
        input.short_range.status.c_str(), static_cast<unsigned long long>(input.short_range.decoded_captures),
        static_cast<unsigned long long>(input.short_range.dropped_busy));
    tool(actions, "Bluetooth & Zigbee channel coverage", Tool::ShortRangeCoverage);
    ImGui::TextWrapped("LoRa: %s | %.2f sampled s | %.2f usable s", input.lora_coverage.health.c_str(),
                       input.lora_coverage.sampled_s, input.lora_coverage.usable_s);
    if (input.scan_mode == BAND_COORDINATED)
        note("A Sub-GHz visit can cut long LoRa packets, particularly slow spreading factors.", true);
    tool(actions, "LoRa receiver and listen plan", Tool::LoraReceiver);
    tool(actions, "Experimental link analysis", Tool::Experimental);
}

} // namespace

std::vector<Observation> observations(const std::vector<WifiPacketRow>& wifi,
                                      const std::vector<LoraPacketRow>& lora,
                                      const shortrange::Snapshot& short_range) {
    std::vector<Observation> result;
    result.reserve(wifi.size() + lora.size() + short_range.recent_ble.size() + short_range.recent_zigbee.size());
    for (const auto& row : wifi) {
        auto& entry = result.emplace_back();
        entry.protocol = Protocol::Wifi;
        entry.key = "wifi:" + row.enrolment_source;
        entry.subject = row.master_key;
        entry.summary = row.frame_type.empty() ? row.modulation + " burst" : row.frame_type;
        entry.note = row.decode_status;
        entry.mhz = row.freq_mhz;
        entry.channel = row.channel;
        entry.host_ns = row.host_time_ns;
        entry.capture_time_only = row.capture_time_only;
        entry.time = row.time;
    }
    for (const auto& row : lora) {
        auto& entry = result.emplace_back();
        entry.protocol = Protocol::Lora;
        entry.key = "lora:" + std::to_string(row.capture_seq) + ":" + frequency(row.freq_mhz) + ":" + std::to_string(row.capture_row);
        if (row.lorawan_device_id) entry.subject = *row.lorawan_device_id;
        entry.summary = row.status;
        entry.note = row.decoder + " | SF" + std::to_string(row.sf) + " | " + frequency(row.bandwidth_khz) + " kHz";
        if (!row.detail.empty()) entry.note += " | " + row.detail;
        entry.raw = row.payload_hex;
        entry.mhz = row.freq_mhz;
        entry.host_ns = row.host_time_ns;
        entry.capture_time_only = row.capture_time_only;
        entry.time = row.time;
    }
    auto append = [&](const auto& packets, Protocol protocol) {
        for (const auto& row : packets) {
            auto& entry = result.emplace_back();
            entry.protocol = protocol;
            entry.key = std::string(name(protocol)) + ":" + std::to_string(row.at.time_since_epoch().count())
                        + ":" + std::to_string(row.host_ns) + ":" + std::to_string(row.channel) + ":" + row.hex;
            entry.subject = row.source;
            entry.summary = row.summary;
            entry.raw = row.hex;
            entry.channel = row.channel;
            entry.mhz = (protocol == Protocol::Ble ? shortrange::ble::adv_channel_frequency(row.channel)
                                                 : shortrange::ieee802154::channel_frequency(row.channel)) / 1e6;
            entry.host_ns = row.host_ns;
            entry.note = "Channel " + std::to_string(row.channel) + " | CRC/FCS-valid decoder output";
        }
    };
    append(short_range.recent_ble, Protocol::Ble);
    append(short_range.recent_zigbee, Protocol::Zigbee);
    std::stable_sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.host_ns > b.host_ns; });
    return result;
}

void draw(State& state, const Inputs& input, const Actions& actions) {
    const size_t open = input.wifi.incidents_open + std::count_if(input.lora.incidents.begin(), input.lora.incidents.end(),
                                                                [](const auto& incident) { return incident.open; });
    const std::array<std::string, 3> labels = {"Devices", "Activity", "Incidents (" + std::to_string(open) + ")"};
    for (size_t i = 0; i < labels.size(); ++i) {
        if (i && fits_same_line(labels[i].c_str())) ImGui::SameLine();
        if (choice(labels[i].c_str(), state.view == View(i))) state.view = View(i);
    }
    if (actions.open_page) {
        if (fits_same_line("Advanced tools")) ImGui::SameLine();
        if (ImGui::Button("Advanced tools")) ImGui::OpenPopup("Advanced tools");
        if (ImGui::BeginPopup("Advanced tools")) {
            for (const auto page : advanced_pages) {
                if (ImGui::MenuItem(page_name(page))) actions.open_page(page);
            }
            ImGui::EndPopup();
        }
    }
    draw_bands(state, input, actions);
    switch (state.view) {
    case View::Devices:
        devices::draw_panel(state.devices, input.devices, input.unix_now, [&](const auto& device) {
            if (ImGui::SmallButton("View activity")) {
                state.activity_source = protocol_for(device.technology);
                state.activity_subject = device.identifier;
                state.activity_search[0] = 0;
                state.selected.reset();
                state.view = View::Activity;
            }
            tool(actions, "Open protocol details", device_tool(device.technology), device.identifier);
            if (has_incident(input, device) && ImGui::SmallButton("Related incidents")) {
                state.incident_source = protocol_for(device.technology);
                state.incident_subject = device.identifier;
                state.incident_search[0] = 0;
                state.incident.reset();
                state.open_only = false;
                state.view = View::Incidents;
            }
        });
        break;
    case View::Activity: activity(state, input, actions); break;
    case View::Incidents: incidents(state, input, actions); break;
    }
}

void draw_coverage(State& state, const Inputs& input, const Actions& actions) {
    draw_bands(state, input, actions);
    coverage(input, actions);
}

} // namespace rfmon::gui::rf
