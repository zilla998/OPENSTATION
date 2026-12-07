#pragma once

#include "config.hpp"
#include "assistant/tls_ws_client.hpp"

namespace openstation {

bool connect_gpt_live_bridge(TlsWsClient& ws, const AssistantConfig& config, std::string& error,
                             std::string prompt = "", bool managed = false);
bool gpt_live_bridge_ready(const json::Value& reply, bool managed = false);
bool register_gpt_live_tools(TlsWsClient& ws, const AssistantConfig& config,
                             const std::string& instructions, json::Value schemas,
                             std::string& generation);
json::Value probe_gpt_live_bridge(const AssistantConfig& config);

} // namespace openstation
