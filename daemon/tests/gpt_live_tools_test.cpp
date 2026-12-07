#include "assistant/gpt_live_tools.hpp"

#include <cassert>

int main() {
    using openstation::gpt_live_tool_allowed;
    using openstation::gpt_live_tool_schema;
    using openstation::json::Value;

    auto source = Value::make_arr();
    auto volume = Value::make_obj();
    volume["name"] = Value::make_str("set_volume");
    volume["parameters"]["type"] = Value::make_str("OBJECT");
    volume["parameters"]["properties"]["percent"]["type"] = Value::make_str("INTEGER");
    source.push(std::move(volume));
    auto shell = Value::make_obj();
    shell["name"] = Value::make_str("shell_exec");
    source.push(std::move(shell));
    auto power = Value::make_obj();
    power["name"] = Value::make_str("device_power");
    source.push(std::move(power));

    const auto tools = gpt_live_tool_schema(source);
    assert(tools.arr_val.size() == 2);
    const auto* params = tools.arr_val[0].get("parameters");
    assert(params->get("type")->as_str() == "object");
    assert(params->get("properties")->get("percent")->get("type")->as_str() == "integer");
    const auto* actions = tools.arr_val[1].get("parameters")->get("properties")->get("action")->get("enum");
    assert(actions->arr_val.size() == 2);

    auto arguments = Value::make_obj();
    assert(gpt_live_tool_allowed("set_volume", arguments));
    assert(!gpt_live_tool_allowed("shell_exec", arguments));
    assert(!gpt_live_tool_allowed("adb_exec", arguments));
    assert(!gpt_live_tool_allowed("http_request", arguments));
    assert(!gpt_live_tool_allowed("set_volume", Value::make_str("10")));
    arguments["action"] = Value::make_str("restart_daemon");
    assert(!gpt_live_tool_allowed("device_power", arguments));
    arguments["action"] = Value::make_str("screen_sleep");
    assert(gpt_live_tool_allowed("device_power", arguments));
    arguments["action"] = Value::make_str("open_url");
    assert(!gpt_live_tool_allowed("manage_apps", arguments));
    arguments["action"] = Value::make_str("launch");
    assert(gpt_live_tool_allowed("manage_apps", arguments));
}
