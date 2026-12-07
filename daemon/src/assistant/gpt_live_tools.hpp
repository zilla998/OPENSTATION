#pragma once

#include "utils/json_min.hpp"

namespace openstation {

json::Value gpt_live_tool_schema(const json::Value& declarations);
bool gpt_live_tool_allowed(const std::string& name, const json::Value& arguments);

} // namespace openstation
