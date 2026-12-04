#pragma once

#include "imgui.h"

namespace rfmon::devices { enum class Technology; }

namespace rfmon::gui::rf {

enum class Protocol { Wifi, Ble, Zigbee, Lora };

Protocol protocol_for(devices::Technology technology);
ImVec4 protocol_colour(Protocol protocol);
float protocol_button_width(const char* label);
bool protocol_button(Protocol protocol, const char* label, bool selected, float opacity = 1.f);
bool protocol_checkbox(Protocol protocol, const char* label, bool* checked);
bool protocol_selectable(Protocol protocol, const char* label, bool selected, ImGuiSelectableFlags flags);
void protocol_text(Protocol protocol, const char* label);

} // namespace rfmon::gui::rf
