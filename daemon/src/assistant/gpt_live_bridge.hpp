#pragma once

#include "config.hpp"
#include "assistant/tls_ws_client.hpp"

namespace openstation {

bool connect_gpt_live_bridge(TlsWsClient& ws, const AssistantConfig& config, std::string& error);
bool gpt_live_bridge_ready(const json::Value& reply);
json::Value probe_gpt_live_bridge(const AssistantConfig& config);

} // namespace openstation
