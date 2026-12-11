#include "protocol_icon.hpp"

#include "device_inventory.hpp"
#include <algorithm>
#include <cmath>
#include <string>

namespace rfmon::gui::rf {
namespace {

float icon_size() { return ImGui::GetFontSize(); }
float icon_gap() { return ImGui::GetStyle().ItemInnerSpacing.x * .75f; }
float prefix_width() { return icon_size() + icon_gap(); }

std::string padded(const char* label) {
    const auto count = size_t(std::ceil(prefix_width() / ImGui::CalcTextSize(" ").x));
    return std::string(count, ' ') + label;
}

void draw_icon(Protocol protocol, ImVec2 center, float opacity = 1.f) {
    auto* draw = ImGui::GetWindowDrawList();
    const float size = icon_size();
    const float thickness = std::max(1.15f, size * .09f);
    constexpr float pi = 3.14159265359f;
    auto color = protocol_colour(protocol);
    color.w *= opacity;
    const auto ink = ImGui::GetColorU32(color);
    auto point = [&](float x, float y) {
        return ImVec2(center.x + x * size, center.y + y * size);
    };
    auto arc = [&](ImVec2 at, float radius, float start, float end) {
        draw->PathArcTo(at, size * radius, start * pi / 180, end * pi / 180, 10);
        draw->PathStroke(ink, thickness);
    };
    switch (protocol) {
    case Protocol::Wifi: {
        const auto base = point(0, .33f);
        for (const float radius : {.21f, .38f, .55f}) arc(base, radius, 225, 315);
        draw->AddCircleFilled(base, size * .058f, ink);
        break;
    }
    case Protocol::Ble:
        draw->PathLineTo(point(-.24f, -.23f));
        draw->PathLineTo(point(.24f, .20f));
        draw->PathLineTo(point(0, .41f));
        draw->PathLineTo(point(0, -.41f));
        draw->PathLineTo(point(.24f, -.20f));
        draw->PathLineTo(point(-.24f, .23f));
        draw->PathStroke(ink, thickness);
        break;
    case Protocol::Zigbee: {
        const float x = .35f, y = .39f;
        const ImVec2 points[] = {point(0,-y), point(x,-y/2), point(x,y/2),
                                 point(0,y), point(-x,y/2), point(-x,-y/2)};
        draw->AddPolyline(points, 6, ink, thickness, ImDrawFlags_Closed);
        break;
    }
    case Protocol::Lora: {
        const auto emitter = point(0, -.16f);
        for (const float radius : {.25f, .40f}) {
            arc(emitter, radius, -46, 46);
            arc(emitter, radius, 134, 226);
        }
        draw->AddCircleFilled(emitter, size * .061f, ink);
        draw->AddLine(point(0, -.06f), point(0, .37f), ink, thickness);
        break;
    }
    }
}

} // namespace

Protocol protocol_for(devices::Technology technology) {
    switch (technology) {
    case devices::Technology::Bluetooth: return Protocol::Ble;
    case devices::Technology::Zigbee: return Protocol::Zigbee;
    case devices::Technology::Lora: return Protocol::Lora;
    default: return Protocol::Wifi;
    }
}

ImVec4 protocol_colour(Protocol protocol) {
    switch (protocol) {
    case Protocol::Wifi: return {.51f, .83f, .94f, 1.f};
    case Protocol::Ble: return {.73f, .66f, 1.f, 1.f};
    case Protocol::Zigbee: return {1.f, .67f, .55f, 1.f};
    case Protocol::Lora: return {.51f, .84f, .68f, 1.f};
    }
    return {1.f, 1.f, 1.f, 1.f};
}

float protocol_button_width(const char* label) {
    return ImGui::CalcTextSize(label, nullptr, true).x + 2 * ImGui::GetStyle().FramePadding.x + prefix_width();
}

bool protocol_button(Protocol protocol, const char* label, bool selected, float opacity) {
    const float inset = ImGui::GetStyle().FramePadding.x;
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(1.f, .5f));
    if (selected) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_HeaderActive));
    const bool clicked = ImGui::Button(label, {protocol_button_width(label), 0});
    if (selected) ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (ImGui::IsItemVisible()) {
        const auto min = ImGui::GetItemRectMin();
        const auto max = ImGui::GetItemRectMax();
        draw_icon(protocol, {min.x + inset + icon_size() / 2, (min.y + max.y) / 2}, opacity);
    }
    return clicked;
}

bool protocol_checkbox(Protocol protocol, const char* label, bool* checked) {
    const auto start = ImGui::GetCursorScreenPos();
    const float box = ImGui::GetFrameHeight();
    const bool changed = ImGui::Checkbox(padded(label).c_str(), checked);
    if (ImGui::IsItemVisible())
        draw_icon(protocol, {start.x + box + ImGui::GetStyle().ItemInnerSpacing.x + icon_size() / 2,
                             start.y + box / 2});
    return changed;
}

bool protocol_selectable(Protocol protocol, const char* label, bool selected, ImGuiSelectableFlags flags) {
    const auto start = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::Selectable(padded(label).c_str(), selected, flags);
    if (ImGui::IsItemVisible())
        draw_icon(protocol, {start.x + icon_size() / 2, start.y + ImGui::GetTextLineHeight() / 2});
    return clicked;
}

void protocol_text(Protocol protocol, const char* label) {
    const auto start = ImGui::GetCursorScreenPos();
    ImGui::TextUnformatted(padded(label).c_str());
    if (ImGui::IsItemVisible())
        draw_icon(protocol, {start.x + icon_size() / 2, start.y + ImGui::GetTextLineHeight() / 2});
}

} // namespace rfmon::gui::rf
