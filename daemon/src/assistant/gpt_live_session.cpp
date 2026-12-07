#include "assistant/assistant_manager.hpp"
#include "assistant/gpt_live_bridge.hpp"
#include "assistant/gpt_live_tools.hpp"
#include "utils/logger.hpp"
#include "assistant/listening_deadline.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <set>

namespace openstation {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr size_t kAudioChunk = 1600; // 100 ms of 16 kHz microphone PCM

std::string value_text(const json::Value& object, const char* key) {
    const auto* value = object.get(key);
    return value ? value->as_str() : "";
}

int value_int(const json::Value& object, const char* key) {
    const auto* value = object.get(key);
    return value ? value->as_int() : 0;
}

bool send_prompt(TlsWsClient& ws, const std::string& text) {
    auto message = json::Value::make_obj();
    message["type"] = json::Value::make_str("text");
    message["text"] = json::Value::make_str(text);
    return ws.send_text(message.dump(-1));
}

} // namespace

void AssistantManager::gpt_live_session_worker(TriggerSource src, AssistantConfig config, bool announcement) {
    TlsWsClient ws;
    TlsWsClient tools_ws;
    std::thread tools_thread;
    std::atomic<bool> tool_executing{false};
    std::atomic<bool> stop_after_reply{false};
    std::string error;
    const auto active = [&] { return running_.load() && !session_abort_.load(); };
    std::atomic<bool> done{false};
    std::thread abort_watcher([&] {
        while (!done.load() && active()) std::this_thread::sleep_for(20ms);
        if (!done.load()) {
            ws.request_abort();
            tools_ws.request_abort();
        }
    });

    std::string instructions = "Ты голосовой ассистент «" + config.name + "». Отвечай по-русски, "
        "если пользователь не попросил другой язык. Выполняй команды через доступные инструменты, "
        "подтверждай только фактический результат. Если инструмента нет, прямо скажи об этом.\n\n";
    instructions += personalize_system_prompt(config.system_prompt, config.name, is_male_voice_name(config.voice_name));
    if (!config.memory_notes.empty()) {
        instructions += "\n\nЗаметки пользователя:\n";
        for (const auto& note : config.memory_notes) instructions += "- " + note + "\n";
    }
    instructions.erase(std::remove_if(instructions.begin(), instructions.end(), [](unsigned char ch) {
        return ch < 32 && ch != '\n' && ch != '\t';
    }), instructions.end());
    utf8_truncate(instructions, 64 * 1024);

    std::string tools_generation;
    const bool managed = active() && !announcement && cb_.execute_tool &&
        register_gpt_live_tools(tools_ws, config, instructions,
                                 gpt_live_tool_schema(build_tool_declarations(config, false)), tools_generation);
    if (managed) {
        tools_thread = std::thread([&] {
            using json::Value;
            std::set<std::string> completed;
            while (!done.load() && active()) {
                WsFrame frame;
                std::string ignored;
                const auto status = tools_ws.recv_frame(frame, 100, ignored);
                if (status == WsRecvStatus::Timeout) continue;
                if (status != WsRecvStatus::Frame) break;
                if (frame.opcode == 0x09) { tools_ws.send_pong(frame.payload); continue; }
                Value call;
                if (frame.opcode != 0x01 || !json::Parser::parse(frame.payload, call)) continue;
                if (value_text(call, "type") != "tool_call" || value_text(call, "generation") != tools_generation) continue;
                const auto name = value_text(call, "name");
                const auto id = value_text(call, "call_id");
                if (id.empty() || completed.size() >= 128 || !completed.insert(id).second) break;
                const auto* args = call.get("arguments");
                Value result = Value::make_obj();
                result["ok"] = Value::make_bool(false);
                result["error"] = Value::make_str("Эта команда недоступна для GPT‑Live");
                if (args && gpt_live_tool_allowed(name, *args) && active()) {
                    tool_executing.store(true);
                    LOGI("Assistant", "GPT-Live executing station tool %s", name.c_str());
                    emit_event("tool_call", "tool", name);
                    try {
                        result = cb_.execute_tool(name, *args);
                    } catch (...) {
                        result["ok"] = Value::make_bool(false);
                        result["error"] = Value::make_str("Ошибка выполнения команды станции");
                    }
                    tool_executing.store(false);
                }
                // Keep the GPT-Live conversation open after adjusting volume.
                if (const auto* stop = result.get("stopSession");
                    name != "set_volume" && stop && stop->as_bool()) {
                    stop_after_reply.store(true);
                }
                const auto* ok = result.get("ok");
                const bool success = ok ? ok->as_bool() : result.is_obj() && !result.get("error");
                Value response = Value::make_obj();
                response["type"] = Value::make_str("tool_result");
                response["generation"] = Value::make_str(tools_generation);
                response["call_id"] = Value::make_str(id);
                response["success"] = Value::make_bool(success);
                if (result.dump(-1).size() > 60 * 1024) {
                    result = Value::make_obj();
                    result["ok"] = Value::make_bool(success);
                    result["message"] = Value::make_str("Подробности результата превышают лимит голосовой сессии");
                }
                response["result"] = std::move(result);
                if (!tools_ws.send_text(response.dump(-1))) break;
            }
            tools_ws.close();
        });
    } else {
        tools_ws.close();
    }

    const std::string frontend_prompt = managed
        ? "Ты голосовой ассистент «" + config.name + "». Озвучивай ответы на русском естественно и кратко."
        : instructions;
    if (active() && connect_gpt_live_bridge(ws, config, error, frontend_prompt, managed)) {
        const auto began = Clock::now();
        auto listen_since = began;
        auto wait_for_reply_since = began;
        auto next_pcm = began;
        int64_t last_local_speech = last_speech_ms_.load();
        bool ready = false;
        bool had_reply = false;
        bool input_speaking = false;
        bool interrupting = false;
        int output_epoch = 0;
        int last_output_epoch = 0;
        size_t remote_silence = 0;
        std::vector<int16_t> pcm;
        std::vector<int16_t> playback;

        while (active()) {
            auto now = Clock::now();
            if (!ready && now - began >= 18s) {
                error = "Мост подключён, но голосовая сессия GPT‑Live не открылась";
                break;
            }
            if (now - began >= std::chrono::seconds(config.max_session_sec) && ready) break;
            if (ready) {
                if (gpt_live_interrupt_.exchange(false) && output_epoch != 0 && !interrupting) {
                    output_epoch = 0;
                    interrupting = true;
                    if (!ws.send_text(R"({"type":"interrupt"})")) {
                        error = "Связь с GPT‑Live прервана";
                        break;
                    }
                }
                std::string text;
                if (now >= next_pcm && !interrupting) {
                    std::lock_guard<std::mutex> lock(tx_mu_);
                    if (!tx_texts_.empty()) {
                        text = std::move(tx_texts_.front());
                        tx_texts_.pop_front();
                    }
                    const size_t count = std::min(tx_pcm_.size(), kAudioChunk);
                    if (count) {
                        pcm.assign(tx_pcm_.begin(), tx_pcm_.begin() + count);
                        tx_pcm_.erase(tx_pcm_.begin(), tx_pcm_.begin() + count);
                        next_pcm = now + (tx_pcm_.size() >= kAudioChunk ? 50ms : 100ms);
                    } else if (remote_end_pending_.exchange(false)) {
                        remote_silence = 10;
                    }
                }
                if (!text.empty()) {
                    if (!send_prompt(ws, text)) {
                        error = "Не удалось отправить текст в GPT‑Live";
                        break;
                    }
                    wait_for_reply_since = now;
                    set_state(AssistantState::Thinking);
                }
                if (remote_silence && pcm.empty() && now >= next_pcm) {
                    pcm.assign(kAudioChunk, 0);
                    --remote_silence;
                    next_pcm = now + 100ms;
                }
                if (!pcm.empty()) {
                    const bool allow_mic = src != TriggerSource::Text;
                    if (allow_mic && !interrupting &&
                        !ws.send_binary(reinterpret_cast<const uint8_t*>(pcm.data()), pcm.size() * sizeof(int16_t))) {
                        error = "Не удалось передать звук в GPT‑Live";
                        break;
                    }
                    pcm.clear();
                }
                if (state_.load() == AssistantState::Listening) {
                    const auto speech = last_speech_ms_.load();
                    if (speech > last_local_speech) {
                        last_local_speech = speech;
                        listen_since = now;
                    }
                    if (!remote_recording_.load() && !input_speaking &&
                        listening_deadline_expired(now - listen_since, now - wait_for_reply_since,
                                                   config.follow_up_sec, had_reply)) break;
                } else if (state_.load() == AssistantState::Thinking && !tool_executing.load() &&
                           now - wait_for_reply_since >= 35s) {
                    error = "GPT‑Live не ответил вовремя";
                    break;
                }
            }

            WsFrame frame;
            std::string transport_error;
            const auto status = ws.recv_frame(frame, 20, transport_error);
            if (status == WsRecvStatus::Timeout) continue;
            if (status != WsRecvStatus::Frame) {
                if (status == WsRecvStatus::Error || !ready) error = "Связь с GPT‑Live прервана";
                break;
            }
            if (frame.opcode == 0x09) {
                ws.send_pong(frame.payload);
                continue;
            }
            if (frame.opcode == 0x02) {
                if (output_epoch != 0 && !interrupting && cb_.play_pcm &&
                    !frame.payload.empty() && frame.payload.size() <= 65536 && frame.payload.size() % 2 == 0) {
                    playback.resize(frame.payload.size() / sizeof(int16_t));
                    std::memcpy(playback.data(), frame.payload.data(), frame.payload.size());
                    cb_.play_pcm(playback.data(), playback.size(), 24000, 1);
                }
                continue;
            }
            json::Value event;
            if (frame.opcode != 0x01 || !json::Parser::parse(frame.payload, event)) continue;
            const auto type = value_text(event, "type");
            if (!ready) {
                if (!gpt_live_bridge_ready(event, managed)) {
                    error = "Мост GPT‑Live не подтвердил голосовую сессию";
                    break;
                }
                ready = true;
                listen_since = wait_for_reply_since = Clock::now();
                set_state(AssistantState::Listening);
            } else if (type == "error") {
                error = "Мост GPT‑Live завершил голосовую сессию с ошибкой";
                break;
            } else if (type == "stopped") {
                const auto* fresh = event.get("fresh_session_required");
                if (value_text(event, "reason") != "interrupt" || !fresh || fresh->as_bool(true)) break;
                interrupting = false;
                listen_since = wait_for_reply_since = Clock::now();
            } else if (type == "control") {
                const auto name = value_text(event, "event_type");
                const auto epoch = value_int(event, "output_epoch");
                if (name == "speaking.started" && epoch > last_output_epoch && !interrupting) {
                    output_epoch = last_output_epoch = epoch;
                    had_reply = true;
                    input_speaking = false;
                    set_state(AssistantState::Speaking);
                } else if (name == "speaking.stopped" && epoch != 0 && epoch == output_epoch) {
                    output_epoch = 0;
                    if (stop_after_reply.load() || src == TriggerSource::Text || src == TriggerSource::Remote || config.follow_up_sec == 0) break;
                    listen_since = wait_for_reply_since = Clock::now();
                    set_state(AssistantState::Listening);
                } else if (name == "input_audio_buffer.speech_started") {
                    input_speaking = true;
                    listen_since = wait_for_reply_since = Clock::now();
                } else if (name == "input_audio_buffer.speech_stopped") {
                    input_speaking = false;
                    wait_for_reply_since = Clock::now();
                    if (output_epoch == 0) set_state(AssistantState::Thinking);
                }
            }
        }
        if (active() && ws.is_connected()) ws.send_text(R"({"type":"stop"})");
    }

    done.store(true);
    tools_ws.request_abort();
    if (tools_thread.joinable()) tools_thread.join();
    abort_watcher.join();
    ws.close();
    remote_recording_.store(false);
    remote_end_pending_.store(false);
    remote_turn_.store(false);
    wake_suppress_until_ms_.store(std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now().time_since_epoch()).count() + 800);
    wake_word_.set_paused(mic_muted_.load());
    if (!running_.load()) return;
    if (session_abort_.load()) {
        // A stopped session must release the listening state. Preserve a
        // microphone error already reported by the remote-control callback.
        if (state_.load() != AssistantState::Error) set_state(AssistantState::Idle);
        return;
    }
    if (error.empty()) set_state(AssistantState::Idle);
    else set_error(error, src != TriggerSource::Text);
}

} // namespace openstation
