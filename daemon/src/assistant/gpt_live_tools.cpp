#include "assistant/gpt_live_tools.hpp"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <string_view>

namespace openstation {
namespace {
using json::Value;

// Keep the authority on the station. A request from the bridge can only call a
// typed station control, including when a prompt requests more capabilities.
constexpr std::string_view kStationTools[] = {
    "get_weather", "get_device_status", "system_info", "device_power",
    "bluetooth_control", "set_volume", "set_eq_preset", "set_assistant_name",
    "set_styles", "set_location", "manage_memory", "set_audio_route", "play_sound",
    "set_mic_sensitivity", "set_led_ring", "set_led_screen", "show_screen_banner",
    "manage_timer", "tv_hdmi_cec", "remote_control", "find_remote", "setup_remote",
    "type_text", "music_control", "radio_control", "manage_apps", "ha_get_states",
    "zigbee_list_devices", "zigbee_control", "draw_led_icon", "stop_assistant",
    "plugin_dsp", "plugin_volume_curve"
};

bool is_station_tool(const std::string& name) {
    return std::find(std::begin(kStationTools), std::end(kStationTools), name) != std::end(kStationTools);
}

std::string field(const Value& object, const char* key) {
    const auto* value = object.get(key);
    return value ? value->as_str() : "";
}

void normalize_schema_type(Value& schema) {
    const auto type_entry = schema.obj_val.find("type");
    if (type_entry != schema.obj_val.end() && type_entry->second.is_str()) {
        auto& type = type_entry->second.str_val;
        std::transform(type.begin(), type.end(), type.begin(), [](unsigned char ch) { return std::tolower(ch); });
    }
    if (const auto properties = schema.obj_val.find("properties"); properties != schema.obj_val.end()) {
        for (auto& entry : properties->second.obj_val) normalize_schema_type(entry.second);
    }
    if (const auto items = schema.obj_val.find("items"); items != schema.obj_val.end()) {
        normalize_schema_type(items->second);
    }
}

void restrict_actions(Value& declaration, std::initializer_list<const char*> actions,
                      const char* description) {
    auto choices = Value::make_arr();
    for (const char* action : actions) choices.push(Value::make_str(action));
    declaration["parameters"]["properties"]["action"]["enum"] = std::move(choices);
    declaration["description"] = Value::make_str(description);
}
} // namespace

Value gpt_live_tool_schema(const Value& declarations) {
    auto result = Value::make_arr();
    for (const auto& source : declarations.arr_val) {
        const auto name = field(source, "name");
        if (!is_station_tool(name)) continue;
        auto tool = Value::make_obj();
        tool["name"] = Value::make_str(name);
        tool["description"] = Value::make_str(field(source, "description"));
        auto& parameters = tool["parameters"];
        const auto* schema = source.get("parameters");
        if (!schema || !schema->is_obj()) {
            parameters = Value::make_obj();
            parameters["type"] = Value::make_str("object");
            parameters["properties"] = Value::make_obj();
        } else {
            parameters = *schema;
            normalize_schema_type(parameters);
        }
        if (name == "device_power") {
            restrict_actions(tool, {"screen_wake", "screen_sleep"}, "Wake or sleep the station display.");
        } else if (name == "manage_apps") {
            restrict_actions(tool, {"list", "launch", "close"}, "List, launch or close installed TV apps.");
            tool["parameters"]["properties"].obj_val.erase("url");
        }
        result.push(std::move(tool));
    }
    return result;
}

bool gpt_live_tool_allowed(const std::string& name, const Value& arguments) {
    if (!is_station_tool(name) || !arguments.is_obj()) return false;
    if (name == "device_power") {
        const auto action = field(arguments, "action");
        return action == "screen_wake" || action == "screen_sleep";
    }
    if (name == "manage_apps") {
        const auto action = field(arguments, "action");
        return action == "list" || action == "launch" || action == "close";
    }
    return true;
}

} // namespace openstation
