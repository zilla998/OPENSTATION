#include "assistant/gpt_live_bridge.hpp"

#include <arpa/inet.h>
#include <charconv>
#include <chrono>

namespace openstation {
namespace {
using json::Value;
using Clock = std::chrono::steady_clock;

struct BridgeAddress {
    std::string host;
    int port = 443;
    bool tls = true;
};

bool parse_bridge_url(const std::string& url, BridgeAddress& address) {
    address.tls = url.compare(0, 6, "wss://") == 0;
    if (!address.tls && url.compare(0, 5, "ws://") != 0) return false;
    if (url.size() > 270) return false;
    std::string authority = url.substr(address.tls ? 6 : 5);
    if (authority == "/" || authority.empty()) return false;
    if (authority.back() == '/') authority.pop_back();
    const auto port_start = authority.find(':');
    address.host = authority.substr(0, port_start);
    if (address.host.empty() || address.host.size() > 253 ||
        address.host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos) {
        return false;
    }
    address.port = address.tls ? 443 : 80;
    if (port_start != std::string::npos) {
        const char* end = authority.data() + authority.size();
        const auto result = std::from_chars(authority.data() + port_start + 1, end, address.port);
        if (result.ec != std::errc{} || result.ptr != end || address.port < 1 || address.port > 65535) return false;
    }
    if (address.tls) return true;
    // Plain WebSockets are for explicit private IPv4 addresses on the local network.
    in_addr ip{};
    if (inet_pton(AF_INET, address.host.c_str(), &ip) != 1) return false;
    const auto host_ip = ntohl(ip.s_addr);
    return (host_ip >> 24) == 10 || (host_ip >> 24) == 127 ||
           (host_ip >> 20) == 0xAC1 || (host_ip >> 16) == 0xC0A8;
}

bool valid_gpt_live_bridge_token(const std::string& token) {
    return !token.empty() && token.size() <= 256 &&
        token.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~+/=") == std::string::npos;
}

bool open_bridge_socket(TlsWsClient& ws, const AssistantConfig& config,
                        const char* path, std::string& error) {
    BridgeAddress address;
    if (!parse_bridge_url(config.gpt_live_bridge_url, address) ||
        !valid_gpt_live_bridge_token(config.gpt_live_bridge_token)) {
        error = "Укажите адрес и токен моста GPT‑Live";
        return false;
    }
    std::string transport_error;
    if (!ws.connect(address.host, address.port, path, "/data/local/openstation/cacert.pem",
                    transport_error, 4000, "", false, config.gpt_live_bridge_token, address.tls)) {
        error = transport_error.find(" 401 ") != std::string::npos || transport_error.find(" 403 ") != std::string::npos
                ? "Мост GPT‑Live отклонил токен станции" : "Не удалось подключиться к мосту GPT‑Live";
        return false;
    }
    return true;
}

} // namespace

bool register_gpt_live_tools(TlsWsClient& ws, const AssistantConfig& config,
                             const std::string& instructions, Value schemas,
                             std::string& generation) {
    std::string error;
    if (!open_bridge_socket(ws, config, "/v1/openstation/tools", error)) return false;
    auto registration = Value::make_obj();
    registration["type"] = Value::make_str("register");
    registration["protocol_version"] = Value::make_int(1);
    registration["authority_id"] = Value::make_str("openstation");
    registration["language"] = Value::make_str("ru-RU");
    registration["instructions"] = Value::make_str(instructions);
    registration["tools"] = std::move(schemas);
    if (!ws.send_text(registration.dump(-1))) return false;
    auto deadline = Clock::now() + std::chrono::seconds(3);
    while (Clock::now() < deadline) {
        WsFrame frame;
        const auto status = ws.recv_frame(frame, 250, error);
        if (status == WsRecvStatus::Timeout) continue;
        if (status != WsRecvStatus::Frame) return false;
        if (frame.opcode == 0x09) { ws.send_pong(frame.payload); continue; }
        Value reply;
        if (frame.opcode != 0x01 || !json::Parser::parse(frame.payload, reply)) return false;
        if (reply["type"].as_str() != "registered" || reply["protocol_version"].as_int() != 1) return false;
        generation = reply["generation"].as_str();
        return !generation.empty();
    }
    return false;
}

bool connect_gpt_live_bridge(TlsWsClient& ws, const AssistantConfig& config, std::string& error,
                             std::string prompt, bool managed) {
    if (!open_bridge_socket(ws, config, "/v1/realtime", error)) return false;
    Value start = Value::make_obj();
    start["type"] = Value::make_str("start");
    start["protocol_version"] = Value::make_num(2);
    start["audio_transport"] = Value::make_str("binary");
    if (!managed) start["conversation_mode"] = Value::make_str("native");
    start["input_sample_rate"] = Value::make_num(16000);
    start["input_channels"] = Value::make_num(1);
    if (prompt.empty()) prompt = "Ты голосовой ассистент «" + config.name + "». Отвечай по-русски естественно и кратко.";
    utf8_truncate(prompt, 4096);
    start["prompt"] = Value::make_str(std::move(prompt));
    if (ws.send_text(start.dump(-1))) return true;
    error = "Не удалось начать голосовую сессию GPT‑Live";
    return false;
}

bool gpt_live_bridge_ready(const Value& reply, bool managed) {
    const auto text_is = [&reply](const char* key, const char* expected) {
        const auto* value = reply.get(key);
        return value && value->as_str() == expected;
    };
    const auto number_is = [&reply](const char* key, int expected) {
        const auto* value = reply.get(key);
        return value && value->as_int() == expected;
    };
    return text_is("type", "started") && number_is("protocol_version", 2) &&
        (managed ? !reply.get("conversation_mode") : text_is("conversation_mode", "native")) &&
        text_is("audio_transport", "binary") &&
        number_is("output_sample_rate", 24000) && number_is("output_channels", 1);
}

Value probe_gpt_live_bridge(const AssistantConfig& config) {
    auto began = Clock::now();
    Value result = Value::make_obj();
    result["ok"] = Value::make_bool(false);
    TlsWsClient ws;
    std::string error;
    if (connect_gpt_live_bridge(ws, config, error)) {
        auto deadline = Clock::now() + std::chrono::seconds(18);
        while (Clock::now() < deadline) {
            WsFrame frame;
            const auto status = ws.recv_frame(frame, 250, error);
            if (status == WsRecvStatus::Timeout) continue;
            if (status != WsRecvStatus::Frame) break;
            if (frame.opcode == 0x09) { ws.send_pong(frame.payload); continue; }
            Value reply;
            if (frame.opcode != 0x01 || !json::Parser::parse(frame.payload, reply)) break;
            if (gpt_live_bridge_ready(reply)) {
                ws.send_text(R"({"type":"stop"})");
                result["ok"] = Value::make_bool(true);
                result["latencyMs"] = Value::make_num(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count());
                return result;
            }
            break;
        }
        error = "Мост подключён, но голосовая сессия GPT‑Live не открылась";
    }
    result["error"] = Value::make_str(error);
    return result;
}

} // namespace openstation
