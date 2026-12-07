#include "config.hpp"
#include "utils/logger.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <sys/stat.h>
#include <unistd.h>

namespace openstation {

void apply_eq_preset_defaults(const std::string& preset,
                              std::array<float, 10>& out_bands,
                              int& out_bass_boost) {
    if (preset == "flat") {
        out_bands = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        out_bass_boost = 0;
    } else if (preset == "bass_boost") {
        out_bands = {7.5f, 6.0f, 4.0f, 1.5f, 0.0f, 0.0f, 0.5f, 1.5f, 2.0f, 1.5f};
        out_bass_boost = 80;
    } else if (preset == "vocal") {
        out_bands = {-3.0f, -2.0f, 0.0f, 1.5f, 3.0f, 4.5f, 4.0f, 2.0f, 0.5f, -1.0f};
        out_bass_boost = 10;
    } else if (preset == "night") {
        out_bands = {-6.0f, -4.5f, -1.5f, 0.5f, 1.5f, 2.0f, 1.5f, 0.5f, -1.0f, -2.0f};
        out_bass_boost = 5;
    } else if (preset == "rock") {
        out_bands = {4.5f, 3.5f, 1.5f, -1.0f, -1.5f, 0.5f, 2.5f, 3.5f, 4.0f, 3.5f};
        out_bass_boost = 55;
    } else if (preset == "electronic") {
        out_bands = {5.5f, 4.5f, 2.0f, 0.0f, -1.0f, 1.0f, 2.5f, 4.0f, 5.0f, 4.5f};
        out_bass_boost = 70;
    } else {
        // balanced (default)
        out_bands = {2.0f, 1.5f, 0.5f, 0.0f, 0.0f, 0.5f, 1.0f, 1.5f, 1.5f, 1.0f};
        out_bass_boost = 30;
    }
}

namespace {

bool is_one_of(const std::string& val, std::initializer_list<const char*> choices) {
    for (const char* c : choices) {
        if (val == c) return true;
    }
    return false;
}

std::string sanitize_hostname(const std::string& raw) {
    std::string out;
    out.reserve(64);
    for (unsigned char uc : raw) {
        char lc = static_cast<char>(std::tolower(uc));
        if ((lc >= 'a' && lc <= 'z') || (lc >= '0' && lc <= '9') || lc == '-') {
            out.push_back(lc);
        } else if (lc == ' ' || lc == '_') {
            out.push_back('-');
        }
        if (out.size() >= 63) break;
    }
    while (!out.empty() && out.front() == '-') out.erase(out.begin());
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out.empty() ? std::string("station-max") : out;
}

std::string sanitize_topic(const std::string& raw) {
    std::string out;
    out.reserve(128);
    for (unsigned char uc : raw) {
        if (uc <= 0x20 || uc >= 0x7F) continue;
        char c = static_cast<char>(uc);
        if (c == '#' || c == '+') continue;
        out.push_back(c);
        if (out.size() >= 128) break;
    }
    while (!out.empty() && out.front() == '/') out.erase(out.begin());
    while (!out.empty() && out.back() == '/') out.pop_back();
    return out.empty() ? std::string("openstation/station_max") : out;
}

std::string sanitize_github_repo(const std::string& raw) {
    std::string s;
    s.reserve(raw.size());
    for (unsigned char uc : raw) {
        if (uc <= 0x20 || uc >= 0x7F) continue;
        s.push_back(static_cast<char>(uc));
    }
    const std::string p1 = "https://github.com/";
    const std::string p2 = "http://github.com/";
    if (s.rfind(p1, 0) == 0) s = s.substr(p1.size());
    else if (s.rfind(p2, 0) == 0) s = s.substr(p2.size());
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    while (!s.empty() && s.back() == '/') s.pop_back();
    if (s.size() > 4 && s.substr(s.size() - 4) == ".git") s.resize(s.size() - 4);
    size_t slash = s.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= s.size() ||
        s.find('/', slash + 1) != std::string::npos || s.find("..") != std::string::npos ||
        s.size() > 128) {
        return "Olegu621/OPENSTATION";
    }
    std::string owner = s.substr(0, slash);
    std::string repo = s.substr(slash + 1);
    auto valid_part = [](const std::string& p) {
        if (p.empty() || p == "." || p == "..") return false;
        for (unsigned char c : p) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
                return false;
            }
        }
        return true;
    };
    if (!valid_part(owner) || !valid_part(repo)) return "Olegu621/OPENSTATION";
    return s;
}

std::string sanitize_git_branch(const std::string& raw) {
    std::string s;
    s.reserve(raw.size());
    for (unsigned char uc : raw) {
        if (uc <= 0x20 || uc >= 0x7F) continue;
        char c = static_cast<char>(uc);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == '/') {
            s.push_back(c);
        }
        if (s.size() >= 96) break;
    }
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    while (!s.empty() && s.back() == '/') s.pop_back();
    if (s.empty() || s == "." || s == ".." || s.find("..") != std::string::npos ||
        s.find("//") != std::string::npos) {
        return "main";
    }
    return s;
}

} // namespace

void DaemonConfig::sanitize_and_validate() {
    web_port = (web_port >= 1 && web_port <= 65535) ? web_port : 8080;
    device_hostname = sanitize_hostname(device_hostname);

    if (led_ring.mode == "spectrum") {
        led_ring.mode = "music";
    }
    if (!is_one_of(led_ring.mode, {"off", "solid", "breathe", "spinner", "rainbow", "music", "voice"})) {
        led_ring.mode = "rainbow";
    }
    if (led_ring.color.empty()) led_ring.color = "#00d4ff";
    if (led_ring.secondary_color.empty()) led_ring.secondary_color = "#7c3aed";
    led_ring.brightness = std::clamp(led_ring.brightness, 0, 255);
    led_ring.min_auto_brightness = std::clamp(led_ring.min_auto_brightness, 0, 255);
    led_ring.max_auto_brightness = std::clamp(led_ring.max_auto_brightness, 0, 255);
    if (led_ring.min_auto_brightness > led_ring.max_auto_brightness) {
        std::swap(led_ring.min_auto_brightness, led_ring.max_auto_brightness);
    }
    led_ring.speed = std::clamp(led_ring.speed, 1, 100);
    led_ring.ring_offset = std::clamp(led_ring.ring_offset, 0, 23);

    if (!is_one_of(led_screen.mode, {"off", "clock", "face", "text", "spectrum", "snake"})) {
        led_screen.mode = "clock";
    }
    if (!is_one_of(led_screen.clock_style, {"classic", "minimal", "bold", "seconds", "binary", "neon", "retro", "matrix", "yandex1", "yandex2", "yandex3"})) {
        led_screen.clock_style = "classic";
    }
    if (!is_one_of(led_screen.visualizer_style, {"pulse_bars", "beat_wave", "bass_nova", "mirror_meter", "spark_burst", "vu_plasma", "track_title", "stock_wave", "stock_pads", "stock_bricks", "stock_fluid"})) {
        led_screen.visualizer_style = "pulse_bars";
    }
    if (led_screen.text.size() > 256) led_screen.text.resize(256);
    if (led_screen.color.empty()) led_screen.color = "#ffffff";
    led_screen.brightness = std::clamp(led_screen.brightness, 0, 100);
    led_screen.scroll_speed = std::clamp(led_screen.scroll_speed, 1, 100);

    if (!is_one_of(audio.output_route, {"auto", "speakers", "headphones", "both", "hdmi"})) {
        audio.output_route = "auto";
    }
    audio.woofer_volume = std::clamp(audio.woofer_volume, 0, 255);
    audio.tweeters_volume = std::clamp(audio.tweeters_volume, 0, 255);
    audio.headphone_volume = std::clamp(audio.headphone_volume, 0, 255);
    audio.woofer_trim = std::clamp(audio.woofer_trim, -40, 40);
    audio.tweeters_trim = std::clamp(audio.tweeters_trim, -40, 40);
    audio.headphone_trim = std::clamp(audio.headphone_trim, -40, 40);
    if (!is_one_of(audio.eq_preset, {"flat", "balanced", "bass_boost", "vocal", "night", "rock", "electronic", "custom"})) {
        audio.eq_preset = "balanced";
    }
    for (float& g : audio.eq_bands) {
        if (!std::isfinite(g)) g = 0.0f;
        g = std::clamp(g, -12.0f, 12.0f);
    }
    audio.bass_boost = std::clamp(audio.bass_boost, 0, 100);

    if (location.city.size() > 128) location.city.resize(128);
    if (location.resolved_city.size() > 128) location.resolved_city.resize(128);
    if (location.resolved_country.size() > 128) location.resolved_country.resize(128);
    if (!std::isfinite(location.lat)) location.lat = 0.0;
    if (!std::isfinite(location.lon)) location.lon = 0.0;
    location.lat = std::clamp(location.lat, -90.0, 90.0);
    location.lon = std::clamp(location.lon, -180.0, 180.0);
    audio.pdm_gain = std::clamp(audio.pdm_gain, 0, 8);
    audio.pdm_filter = std::clamp(audio.pdm_filter, 0, 4);
    audio.mic_sensitivity = std::clamp(audio.mic_sensitivity, 10, 100);
    audio.startup_volume = std::clamp(audio.startup_volume, 0, 100);
    audio.startup_max_volume = std::clamp(audio.startup_max_volume, 1, 100);
    if (audio.capture_mode == "alsa" || audio.capture_mode == "alsa16") {
        audio.capture_mode = "alsa_16ch";
    } else if (audio.capture_mode == "pcm1" || audio.capture_mode == "d1c") {
        audio.capture_mode = "alsa_pcm1";
    }
    if (!is_one_of(audio.capture_mode, {"aaudio", "alsa_16ch", "alsa_pcm1"})) {
        audio.capture_mode = "aaudio";
    }
    audio.primary_mic_channel = std::clamp(audio.primary_mic_channel, -1, 15);
    audio.loopback_channel = std::clamp(audio.loopback_channel, 0, 15);

    auto norm_action = [](std::string& v, const char* def, bool allow_wyoming, bool allow_ptt) {
        if (is_one_of(v, {"assistant", "play_pause", "next", "prev", "mic_mute",
                          "led_cycle", "bt_toggle", "launcher", "stop_alarm",
                          "vol_up", "vol_down", "none"})) {
            return;
        }
        if (allow_wyoming && v == "wyoming") return;
        if (allow_ptt && v == "push_to_talk") return;
        v = def;
    };

    input.rotary_step = std::clamp(input.rotary_step, 1, 5);
    norm_action(input.action_short, "assistant", true, false);
    norm_action(input.action_long, "led_cycle", true, false);
    norm_action(input.remote_short, "assistant", true, false);
    norm_action(input.remote_long, "next", true, true);
    norm_action(input.remote_double, "play_pause", true, false);
    norm_action(input.remote_left_long, "prev", true, false);
    norm_action(input.remote_right_long, "next", true, false);
    norm_action(input.remote_back_long, "stop_alarm", true, false);
    norm_action(input.remote_play_double, "next", true, false);

    if (!is_one_of(assistant.mode, {"gemini", "gpt_live", "wyoming", "off"})) {
        assistant.mode = "gemini";
    }
    {
        auto& nm = assistant.name;
        while (!nm.empty() && std::isspace(static_cast<unsigned char>(nm.front()))) nm.erase(nm.begin());
        while (!nm.empty() && std::isspace(static_cast<unsigned char>(nm.back()))) nm.pop_back();
        utf8_truncate(nm, 48);
        if (nm.empty()) nm = "\xD0\x90\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0";
    }
    if (!is_one_of(assistant.wake_phrase, {"alisa", "yandex"})) {
        assistant.wake_phrase = "alisa";
    }
    if (assistant.gpt_live_bridge_url.size() > 270) assistant.gpt_live_bridge_url.clear();
    if (assistant.gpt_live_bridge_token.size() > 256) assistant.gpt_live_bridge_token.clear();
    if (assistant.gemini_api_key.size() > 256) assistant.gemini_api_key.resize(256);
    while (!assistant.gemini_api_key.empty() &&
           (assistant.gemini_api_key.back() == '\n' || assistant.gemini_api_key.back() == '\r' || assistant.gemini_api_key.back() == ' ')) {
        assistant.gemini_api_key.pop_back();
    }
    // Default to gemini-3.8-live if unset, while preserving explicit overrides.
    if (assistant.gemini_model.empty()) {
        assistant.gemini_model = "gemini-3.8-live";
    }
    utf8_truncate(assistant.gemini_model, 96);
    {
        std::string clean_proxy;
        clean_proxy.reserve(assistant.gemini_proxy_host.size());
        for (unsigned char uc : assistant.gemini_proxy_host) {
            if (uc <= 0x20 || uc >= 0x7F) continue;
            clean_proxy.push_back(static_cast<char>(uc));
            if (clean_proxy.size() >= 128) break;
        }
        assistant.gemini_proxy_host = std::move(clean_proxy);
    }
    if (assistant.voice_name.empty() || assistant.voice_name.size() > 32) {
        assistant.voice_name = "Aoede";
    }
    if (assistant.system_prompt.empty()) {
        assistant.system_prompt = DaemonConfig().assistant.system_prompt;
    }
    utf8_truncate(assistant.system_prompt, 40960);
    if (assistant.kws_keywords.empty() || assistant.kws_keywords.size() > 2048) {
        assistant.kws_keywords = "\xE2\x96\x81\xD0\xB0 \xD0\xBB\xD0\xB8 \xD1\x81\xD0\xB0 @\xD0\xB0\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0";
    }
    if (!std::isfinite(assistant.kws_threshold)) assistant.kws_threshold = 0.20f;
    assistant.kws_threshold = std::clamp(assistant.kws_threshold, 0.01f, 0.99f);
    if (!std::isfinite(assistant.kws_score)) assistant.kws_score = 1.5f;
    assistant.kws_score = std::clamp(assistant.kws_score, 0.1f, 10.0f);
    assistant.kws_threads = std::clamp(assistant.kws_threads, 1, 4);
    assistant.pre_roll_ms = std::clamp(assistant.pre_roll_ms, 0, 2000);
    assistant.follow_up_sec = std::clamp(assistant.follow_up_sec, 0, 30);
    assistant.max_session_sec = std::clamp(assistant.max_session_sec, 15, 600);
    assistant.vad_silence_ms = std::clamp(assistant.vad_silence_ms, 300, 3000);
    {
        std::vector<std::string> clean_notes;
        clean_notes.reserve(assistant.memory_notes.size());
        for (std::string n : assistant.memory_notes) {
            while (!n.empty() && (n.front() == ' ' || n.front() == '\t' || n.front() == '\r' || n.front() == '\n')) n.erase(n.begin());
            while (!n.empty() && (n.back() == ' ' || n.back() == '\t' || n.back() == '\r' || n.back() == '\n')) n.pop_back();
            if (n.empty()) continue;
            if (n.size() > 240) n.resize(240);
            if (std::find(clean_notes.begin(), clean_notes.end(), n) == clean_notes.end()) {
                clean_notes.push_back(std::move(n));
                if (clean_notes.size() >= 25) break;
            }
        }
        assistant.memory_notes = std::move(clean_notes);
    }

    wyoming.port = (wyoming.port >= 1 && wyoming.port <= 65535) ? wyoming.port : 10700;
    wyoming.vad_threshold = std::clamp(wyoming.vad_threshold, 0, 32767);
    wyoming.mic_sample_rate = std::clamp(wyoming.mic_sample_rate, 8000, 48000);

    mqtt.port = (mqtt.port >= 1 && mqtt.port <= 65535) ? mqtt.port : 1883;
    mqtt.base_topic = sanitize_topic(mqtt.base_topic);

    ota.repo = sanitize_github_repo(ota.repo);
    ota.branch = sanitize_git_branch(ota.branch);

    if (network.wifi_adb_port < 1024 || network.wifi_adb_port > 65535) {
        network.wifi_adb_port = 5555;
    }

    {
        std::vector<AlarmEntry> clean;
        int max_id = 0;
        for (const auto& a : alarms) max_id = std::max(max_id, a.id);
        for (AlarmEntry a : alarms) {
            const std::string& t = a.time;
            size_t colon = t.find(':');
            bool ok = (t.size() == 4 || t.size() == 5) && colon == t.size() - 3;
            for (size_t i = 0; ok && i < t.size(); ++i) {
                if (i != colon && !std::isdigit(static_cast<unsigned char>(t[i]))) ok = false;
            }
            int h = ok ? atoi(t.substr(0, colon).c_str()) : -1;
            int m = ok ? atoi(t.substr(colon + 1).c_str()) : -1;
            if (h < 0 || h > 23 || m < 0 || m > 59) continue;
            char buf[8];
            snprintf(buf, sizeof(buf), "%02d:%02d", h, m);
            a.time = buf;
            utf8_truncate(a.label, 64);
            if (!is_one_of(a.sound, {"wave", "calm", "chime"})) a.sound = "chime";
            bool dup = std::any_of(clean.begin(), clean.end(), [&](const AlarmEntry& c) { return c.id == a.id; });
            if (a.id <= 0 || dup) a.id = ++max_id;
            clean.push_back(std::move(a));
            if (clean.size() >= 20) break;
        }
        alarms = std::move(clean);
    }

    {
        auto strip_ascii = [](const std::string& s, size_t max_len) {
            std::string out;
            out.reserve(std::min(s.size(), max_len));
            for (unsigned char uc : s) {
                if (uc <= 0x20 || uc >= 0x7F) continue;
                out.push_back(static_cast<char>(uc));
                if (out.size() >= max_len) break;
            }
            return out;
        };
        home_assistant.url = strip_ascii(home_assistant.url, 256);
        while (!home_assistant.url.empty() && home_assistant.url.back() == '/') home_assistant.url.pop_back();
        home_assistant.token = strip_ascii(home_assistant.token, 2048);
    }

    zigbee.channel = std::clamp(zigbee.channel, 11, 26);
    zigbee.tx_power_dbm = std::clamp(zigbee.tx_power_dbm, -20, 20);
}

json::Value DaemonConfig::to_json() const {
    using json::Value;
    Value root = Value::make_obj();
    root["webPort"] = Value::make_int(web_port);
    root["deviceHostname"] = Value::make_str(device_hostname);
    root["setupCompleted"] = Value::make_bool(setup_completed);

    Value lr = Value::make_obj();
    lr["mode"] = Value::make_str(led_ring.mode);
    lr["color"] = Value::make_str(led_ring.color);
    lr["secondaryColor"] = Value::make_str(led_ring.secondary_color);
    lr["brightness"] = Value::make_int(led_ring.brightness);
    lr["autoBrightness"] = Value::make_bool(led_ring.auto_brightness);
    lr["minAutoBrightness"] = Value::make_int(led_ring.min_auto_brightness);
    lr["maxAutoBrightness"] = Value::make_int(led_ring.max_auto_brightness);
    lr["speed"] = Value::make_int(led_ring.speed);
    lr["ringOffset"] = Value::make_int(led_ring.ring_offset);
    lr["clockwise"] = Value::make_bool(led_ring.clockwise);
    lr["bgrOrderOverride"] = Value::make_bool(led_ring.bgr_order_override);
    root["ledRing"] = std::move(lr);

    Value ls = Value::make_obj();
    ls["mode"] = Value::make_str(led_screen.mode);
    ls["clockStyle"] = Value::make_str(led_screen.clock_style);
    ls["visualizerStyle"] = Value::make_str(led_screen.visualizer_style);
    ls["autoMusicVisualizer"] = Value::make_bool(led_screen.auto_music_visualizer);
    ls["text"] = Value::make_str(led_screen.text);
    ls["color"] = Value::make_str(led_screen.color);
    ls["brightness"] = Value::make_int(led_screen.brightness);
    ls["autoBrightness"] = Value::make_bool(led_screen.auto_brightness);
    ls["scrollSpeed"] = Value::make_int(led_screen.scroll_speed);
    root["ledScreen"] = std::move(ls);

    Value au = Value::make_obj();
    au["outputRoute"] = Value::make_str(audio.output_route);
    au["wooferVolume"] = Value::make_int(audio.woofer_volume);
    au["tweetersVolume"] = Value::make_int(audio.tweeters_volume);
    au["headphoneVolume"] = Value::make_int(audio.headphone_volume);
    au["wooferTrim"] = Value::make_int(audio.woofer_trim);
    au["tweetersTrim"] = Value::make_int(audio.tweeters_trim);
    au["headphoneTrim"] = Value::make_int(audio.headphone_trim);
    au["wooferEq"] = Value::make_bool(audio.woofer_eq);
    au["wooferDrc"] = Value::make_bool(audio.woofer_drc);
    au["tweetersEq"] = Value::make_bool(audio.tweeters_eq);
    au["tweetersDrc"] = Value::make_bool(audio.tweeters_drc);
    au["eqPreset"] = Value::make_str(audio.eq_preset);
    {
        Value eb = Value::make_arr();
        for (float g : audio.eq_bands) eb.push(Value::make_num(g));
        au["eqBands"] = std::move(eb);
    }
    au["bassBoost"] = Value::make_int(audio.bass_boost);
    au["pdmGain"] = Value::make_int(audio.pdm_gain);
    au["pdmFilter"] = Value::make_int(audio.pdm_filter);
    au["loopbackEnable"] = Value::make_bool(audio.loopback_enable);
    au["aecEnable"] = Value::make_bool(audio.aec_enable);
    au["nsEnable"] = Value::make_bool(audio.ns_enable);
    au["micSensitivity"] = Value::make_int(audio.mic_sensitivity);
    au["startupVolume"] = Value::make_int(audio.startup_volume);
    au["startupMaxVolume"] = Value::make_int(audio.startup_max_volume);
    au["micMuted"] = Value::make_bool(audio.mic_muted);
    au["captureMode"] = Value::make_str(audio.capture_mode);
    au["primaryMicChannel"] = Value::make_int(audio.primary_mic_channel);
    au["loopbackChannel"] = Value::make_int(audio.loopback_channel);
    root["audio"] = std::move(au);

    Value loc = Value::make_obj();
    loc["autoDetect"] = Value::make_bool(location.auto_detect);
    loc["city"] = Value::make_str(location.city);
    loc["lat"] = Value::make_num(location.lat);
    loc["lon"] = Value::make_num(location.lon);
    loc["resolvedCity"] = Value::make_str(location.resolved_city);
    loc["resolvedCountry"] = Value::make_str(location.resolved_country);
    loc["resolvedEpoch"] = Value::make_int(location.resolved_epoch);
    root["location"] = std::move(loc);

    Value in = Value::make_obj();
    in["rotaryInvert"] = Value::make_bool(input.rotary_invert);
    in["rotaryStep"] = Value::make_int(input.rotary_step);
    in["actionShort"] = Value::make_str(input.action_short);
    in["actionLong"] = Value::make_str(input.action_long);
    in["remoteShort"] = Value::make_str(input.remote_short);
    in["remoteLong"] = Value::make_str(input.remote_long);
    in["remoteDouble"] = Value::make_str(input.remote_double);
    in["remoteLeftLong"] = Value::make_str(input.remote_left_long);
    in["remoteRightLong"] = Value::make_str(input.remote_right_long);
    in["remoteBackLong"] = Value::make_str(input.remote_back_long);
    in["remotePlayDouble"] = Value::make_str(input.remote_play_double);
    root["input"] = std::move(in);

    Value ast = Value::make_obj();
    ast["enabled"] = Value::make_bool(assistant.enabled);
    ast["mode"] = Value::make_str(assistant.mode);
    ast["name"] = Value::make_str(assistant.name);
    ast["wakePhrase"] = Value::make_str(assistant.wake_phrase);
    ast["gptLiveBridgeUrl"] = Value::make_str(assistant.gpt_live_bridge_url);
    ast["gptLiveBridgeToken"] = Value::make_str(assistant.gpt_live_bridge_token);
    ast["geminiApiKey"] = Value::make_str(assistant.gemini_api_key);
    ast["geminiModel"] = Value::make_str(assistant.gemini_model);
    ast["quickCommands"] = Value::make_bool(assistant.quick_commands);
    ast["geminiProxyHost"] = Value::make_str(assistant.gemini_proxy_host);
    ast["voiceName"] = Value::make_str(assistant.voice_name);
    ast["systemPrompt"] = Value::make_str(assistant.system_prompt);
    ast["wakeWordEnabled"] = Value::make_bool(assistant.wake_word_enabled);
    ast["kwsKeywords"] = Value::make_str(assistant.kws_keywords);
    ast["kwsThreshold"] = Value::make_num(assistant.kws_threshold);
    ast["kwsScore"] = Value::make_num(assistant.kws_score);
    ast["kwsThreads"] = Value::make_int(assistant.kws_threads);
    ast["chimeEnabled"] = Value::make_bool(assistant.chime_enabled);
    ast["googleSearch"] = Value::make_bool(assistant.google_search);
    ast["agentMode"] = Value::make_bool(assistant.agent_mode);
    ast["echoGuard"] = Value::make_bool(assistant.echo_guard);
    ast["freeBargeIn"] = Value::make_bool(assistant.free_barge_in);
    ast["quietWhisperReply"] = Value::make_bool(assistant.quiet_whisper_reply);
    ast["preRollMs"] = Value::make_int(assistant.pre_roll_ms);
    ast["followUpSec"] = Value::make_int(assistant.follow_up_sec);
    ast["maxSessionSec"] = Value::make_int(assistant.max_session_sec);
    ast["vadSilenceMs"] = Value::make_int(assistant.vad_silence_ms);
    {
        Value mn = Value::make_arr();
        for (const auto& s : assistant.memory_notes) mn.push(Value::make_str(s));
        ast["memoryNotes"] = std::move(mn);
    }
    root["assistant"] = std::move(ast);

    Value wy = Value::make_obj();
    wy["enabled"] = Value::make_bool(wyoming.enabled);
    wy["port"] = Value::make_int(wyoming.port);
    wy["deviceName"] = Value::make_str(wyoming.device_name);
    wy["alwaysStream"] = Value::make_bool(wyoming.always_stream);
    wy["vadThreshold"] = Value::make_int(wyoming.vad_threshold);
    wy["micSampleRate"] = Value::make_int(wyoming.mic_sample_rate);
    root["wyoming"] = std::move(wy);

    Value mq = Value::make_obj();
    mq["enabled"] = Value::make_bool(mqtt.enabled);
    mq["host"] = Value::make_str(mqtt.host);
    mq["port"] = Value::make_int(mqtt.port);
    mq["username"] = Value::make_str(mqtt.username);
    mq["password"] = Value::make_str(mqtt.password);
    mq["baseTopic"] = Value::make_str(mqtt.base_topic);
    mq["discovery"] = Value::make_bool(mqtt.discovery);
    root["mqtt"] = std::move(mq);

    Value ot = Value::make_obj();
    ot["autoCheck"] = Value::make_bool(ota.auto_check);
    ot["syncBootanimation"] = Value::make_bool(ota.sync_bootanimation);
    ot["repo"] = Value::make_str(ota.repo);
    ot["branch"] = Value::make_str(ota.branch);
    root["ota"] = std::move(ot);

    Value nw = Value::make_obj();
    nw["wifiAdbEnabled"] = Value::make_bool(network.wifi_adb_enabled);
    nw["wifiAdbPort"] = Value::make_int(network.wifi_adb_port);
    nw["wifiPowerSaveOff"] = Value::make_bool(network.wifi_power_save_off);
    root["network"] = std::move(nw);

    Value al = Value::make_arr();
    for (const auto& a : alarms) {
        Value o = Value::make_obj();
        o["id"] = Value::make_int(a.id);
        o["time"] = Value::make_str(a.time);
        Value d = Value::make_arr();
        for (bool b : a.days) d.push(Value::make_bool(b));
        o["days"] = std::move(d);
        o["label"] = Value::make_str(a.label);
        o["enabled"] = Value::make_bool(a.enabled);
        o["sound"] = Value::make_str(a.sound);
        al.push(std::move(o));
    }
    root["alarms"] = std::move(al);

    Value ha = Value::make_obj();
    ha["url"] = Value::make_str(home_assistant.url);
    ha["token"] = Value::make_str(home_assistant.token);
    root["homeAssistant"] = std::move(ha);

    Value zb = Value::make_obj();
    zb["enabled"] = Value::make_bool(zigbee.enabled);
    zb["channel"] = Value::make_int(zigbee.channel);
    zb["txPowerDbm"] = Value::make_int(zigbee.tx_power_dbm);
    root["zigbee"] = std::move(zb);

    return root;
}

void DaemonConfig::from_json(const json::Value& v) {
    if (!v.is_obj()) return;
    if (auto* x = v.get("webPort"); x && x->is_num()) web_port = x->as_int(web_port);
    if (auto* x = v.get("deviceHostname"); x && x->is_str()) device_hostname = x->as_str(device_hostname);
    if (auto* x = v.get("setupCompleted"); x && x->is_bool()) setup_completed = x->as_bool(setup_completed);

    if (auto* lr = v.get("ledRing"); lr && lr->is_obj()) {
        if (auto* x = lr->get("mode"); x && x->is_str()) led_ring.mode = x->as_str();
        if (auto* x = lr->get("color"); x && x->is_str()) led_ring.color = x->as_str();
        if (auto* x = lr->get("secondaryColor"); x && x->is_str()) led_ring.secondary_color = x->as_str();
        if (auto* x = lr->get("brightness"); x && x->is_num()) led_ring.brightness = x->as_int();
        if (auto* x = lr->get("autoBrightness"); x && x->is_bool()) led_ring.auto_brightness = x->as_bool();
        if (auto* x = lr->get("minAutoBrightness"); x && x->is_num()) led_ring.min_auto_brightness = x->as_int();
        if (auto* x = lr->get("maxAutoBrightness"); x && x->is_num()) led_ring.max_auto_brightness = x->as_int();
        if (auto* x = lr->get("speed"); x && x->is_num()) led_ring.speed = x->as_int();
        if (auto* x = lr->get("ringOffset"); x && x->is_num()) led_ring.ring_offset = x->as_int();
        if (auto* x = lr->get("clockwise"); x && x->is_bool()) led_ring.clockwise = x->as_bool();
        if (auto* x = lr->get("bgrOrderOverride"); x && x->is_bool()) led_ring.bgr_order_override = x->as_bool();
    }

    if (auto* ls = v.get("ledScreen"); ls && ls->is_obj()) {
        if (auto* x = ls->get("mode"); x && x->is_str()) led_screen.mode = x->as_str();
        if (auto* x = ls->get("clockStyle"); x && x->is_str()) led_screen.clock_style = x->as_str();
        if (auto* x = ls->get("visualizerStyle"); x && x->is_str()) led_screen.visualizer_style = x->as_str();
        if (auto* x = ls->get("autoMusicVisualizer"); x && x->is_bool()) led_screen.auto_music_visualizer = x->as_bool();
        if (auto* x = ls->get("text"); x && x->is_str()) led_screen.text = x->as_str();
        if (auto* x = ls->get("color"); x && x->is_str()) led_screen.color = x->as_str();
        if (auto* x = ls->get("brightness"); x && x->is_num()) led_screen.brightness = x->as_int();
        if (auto* x = ls->get("autoBrightness"); x && x->is_bool()) led_screen.auto_brightness = x->as_bool();
        if (auto* x = ls->get("scrollSpeed"); x && x->is_num()) led_screen.scroll_speed = x->as_int();
    }

    if (auto* au = v.get("audio"); au && au->is_obj()) {
        if (auto* x = au->get("outputRoute"); x && x->is_str()) audio.output_route = x->as_str();
        if (auto* x = au->get("wooferVolume"); x && x->is_num()) audio.woofer_volume = x->as_int();
        if (auto* x = au->get("tweetersVolume"); x && x->is_num()) audio.tweeters_volume = x->as_int();
        if (auto* x = au->get("headphoneVolume"); x && x->is_num()) audio.headphone_volume = x->as_int();
        if (auto* x = au->get("wooferTrim"); x && x->is_num()) audio.woofer_trim = x->as_int();
        if (auto* x = au->get("tweetersTrim"); x && x->is_num()) audio.tweeters_trim = x->as_int();
        if (auto* x = au->get("headphoneTrim"); x && x->is_num()) audio.headphone_trim = x->as_int();
        if (auto* x = au->get("wooferEq"); x && x->is_bool()) audio.woofer_eq = x->as_bool();
        if (auto* x = au->get("wooferDrc"); x && x->is_bool()) audio.woofer_drc = x->as_bool();
        if (auto* x = au->get("tweetersEq"); x && x->is_bool()) audio.tweeters_eq = x->as_bool();
        if (auto* x = au->get("tweetersDrc"); x && x->is_bool()) audio.tweeters_drc = x->as_bool();
        bool preset_sent = false;
        std::string prev_preset = audio.eq_preset;
        if (auto* x = au->get("eqPreset"); x && x->is_str()) {
            audio.eq_preset = x->as_str();
            preset_sent = true;
        }
        bool bands_sent = false;
        if (auto* eb = au->get("eqBands"); eb && eb->is_arr() && !eb->arr_val.empty()) {
            for (size_t i = 0; i < 10 && i < eb->arr_val.size(); ++i) {
                audio.eq_bands[i] = static_cast<float>(eb->arr_val[i].as_double(0.0));
            }
            bands_sent = true;
        }
        bool bass_sent = false;
        if (auto* x = au->get("bassBoost"); x && x->is_num()) {
            audio.bass_boost = x->as_int();
            bass_sent = true;
        }
        if (preset_sent && audio.eq_preset != "custom" && !bands_sent &&
            (audio.eq_preset != prev_preset || !bass_sent)) {
            int p_bass = audio.bass_boost;
            apply_eq_preset_defaults(audio.eq_preset, audio.eq_bands, p_bass);
            if (!bass_sent) audio.bass_boost = p_bass;
        }
        if (auto* x = au->get("pdmGain"); x && x->is_num()) audio.pdm_gain = x->as_int();
        if (auto* x = au->get("pdmFilter"); x && x->is_num()) audio.pdm_filter = x->as_int();
        if (auto* x = au->get("loopbackEnable"); x && x->is_bool()) audio.loopback_enable = x->as_bool();
        if (auto* x = au->get("aecEnable"); x && x->is_bool()) audio.aec_enable = x->as_bool();
        if (auto* x = au->get("nsEnable"); x && x->is_bool()) audio.ns_enable = x->as_bool();
        bool has_mic_sens = false;
        if (auto* x = au->get("micSensitivity"); x && x->is_num()) {
            audio.mic_sensitivity = x->as_int();
            has_mic_sens = true;
        }
        if (auto* x = au->get("startupVolume"); x && x->is_num()) audio.startup_volume = x->as_int();
        if (auto* x = au->get("startupMaxVolume"); x && x->is_num()) audio.startup_max_volume = x->as_int();
        if (auto* x = au->get("micMuted"); x && x->is_bool()) audio.mic_muted = x->as_bool();
        if (auto* x = au->get("captureMode"); x && x->is_str()) audio.capture_mode = x->as_str();
        if (auto* x = au->get("primaryMicChannel"); x && x->is_num()) {
            audio.primary_mic_channel = x->as_int();
            // One-time upgrade for pre-v1.3 configs stuck on single perimeter ch 1 -> full 7-mic array
            if (!has_mic_sens && !au->get("eqBands") && audio.primary_mic_channel == 1) {
                audio.primary_mic_channel = -1;
            }
        }
        if (auto* x = au->get("loopbackChannel"); x && x->is_num()) audio.loopback_channel = x->as_int();
    }

    if (auto* loc = v.get("location"); loc && loc->is_obj()) {
        if (auto* x = loc->get("autoDetect"); x && x->is_bool()) location.auto_detect = x->as_bool();
        if (auto* x = loc->get("city"); x && x->is_str()) location.city = x->as_str();
        if (auto* x = loc->get("lat"); x && x->is_num()) location.lat = x->as_double();
        if (auto* x = loc->get("lon"); x && x->is_num()) location.lon = x->as_double();
        if (auto* x = loc->get("resolvedCity"); x && x->is_str()) location.resolved_city = x->as_str();
        if (auto* x = loc->get("resolvedCountry"); x && x->is_str()) location.resolved_country = x->as_str();
        if (auto* x = loc->get("resolvedEpoch"); x && x->is_num()) location.resolved_epoch = x->as_i64();
    }

    if (auto* in = v.get("input"); in && in->is_obj()) {
        if (auto* x = in->get("rotaryInvert"); x && x->is_bool()) input.rotary_invert = x->as_bool();
        if (auto* x = in->get("rotaryStep"); x && x->is_num()) input.rotary_step = x->as_int();
        if (auto* x = in->get("actionShort"); x && x->is_str()) input.action_short = x->as_str();
        if (auto* x = in->get("actionLong"); x && x->is_str()) input.action_long = x->as_str();
        if (auto* x = in->get("remoteShort"); x && x->is_str()) input.remote_short = x->as_str();
        if (auto* x = in->get("remoteLong"); x && x->is_str()) input.remote_long = x->as_str();
        if (auto* x = in->get("remoteDouble"); x && x->is_str()) input.remote_double = x->as_str();
        if (auto* x = in->get("remoteLeftLong"); x && x->is_str()) input.remote_left_long = x->as_str();
        if (auto* x = in->get("remoteRightLong"); x && x->is_str()) input.remote_right_long = x->as_str();
        if (auto* x = in->get("remoteBackLong"); x && x->is_str()) input.remote_back_long = x->as_str();
        if (auto* x = in->get("remotePlayDouble"); x && x->is_str()) input.remote_play_double = x->as_str();
    }

    if (auto* ast = v.get("assistant"); ast && ast->is_obj()) {
        if (auto* x = ast->get("enabled"); x && x->is_bool()) assistant.enabled = x->as_bool();
        if (auto* x = ast->get("mode"); x && x->is_str()) assistant.mode = x->as_str();
        if (auto* x = ast->get("quickCommands"); x && x->is_bool()) assistant.quick_commands = x->as_bool();
        if (auto* x = ast->get("name"); x && x->is_str()) assistant.name = x->as_str();
        if (auto* x = ast->get("wakePhrase"); x && x->is_str()) assistant.wake_phrase = x->as_str();
        // Empty = preserve stored secret because status JSON masks secrets.
        if (auto* x = ast->get("gptLiveBridgeUrl"); x && x->is_str()) assistant.gpt_live_bridge_url = x->as_str();
        if (auto* x = ast->get("gptLiveBridgeToken"); x && x->is_str() && !x->as_str().empty()) assistant.gpt_live_bridge_token = x->as_str();
        if (auto* x = ast->get("geminiApiKey"); x && x->is_str() && !x->as_str().empty()) assistant.gemini_api_key = x->as_str();
        if (auto* x = ast->get("geminiModel"); x && x->is_str() && !x->as_str().empty()) assistant.gemini_model = x->as_str();
        if (auto* x = ast->get("geminiProxyHost"); x && x->is_str()) assistant.gemini_proxy_host = x->as_str();
        if (auto* x = ast->get("voiceName"); x && x->is_str()) assistant.voice_name = x->as_str();
        if (auto* x = ast->get("systemPrompt"); x && x->is_str()) assistant.system_prompt = x->as_str();
        if (auto* x = ast->get("wakeWordEnabled"); x && x->is_bool()) assistant.wake_word_enabled = x->as_bool();
        if (auto* x = ast->get("kwsKeywords"); x && x->is_str()) assistant.kws_keywords = x->as_str();
        if (auto* x = ast->get("kwsThreshold"); x && x->is_num()) assistant.kws_threshold = static_cast<float>(x->as_double());
        if (auto* x = ast->get("kwsScore"); x && x->is_num()) assistant.kws_score = static_cast<float>(x->as_double());
        if (auto* x = ast->get("kwsThreads"); x && x->is_num()) assistant.kws_threads = x->as_int();
        if (auto* x = ast->get("chimeEnabled"); x && x->is_bool()) assistant.chime_enabled = x->as_bool();
        if (auto* x = ast->get("googleSearch"); x && x->is_bool()) assistant.google_search = x->as_bool();
        if (auto* x = ast->get("agentMode"); x && x->is_bool()) assistant.agent_mode = x->as_bool();
        if (auto* x = ast->get("echoGuard"); x && x->is_bool()) assistant.echo_guard = x->as_bool();
        if (auto* x = ast->get("freeBargeIn"); x && x->is_bool()) assistant.free_barge_in = x->as_bool();
        if (auto* x = ast->get("quietWhisperReply"); x && x->is_bool()) assistant.quiet_whisper_reply = x->as_bool();
        if (auto* x = ast->get("preRollMs"); x && x->is_num()) assistant.pre_roll_ms = x->as_int();
        if (auto* x = ast->get("followUpSec"); x && x->is_num()) assistant.follow_up_sec = x->as_int();
        if (auto* x = ast->get("maxSessionSec"); x && x->is_num()) assistant.max_session_sec = x->as_int();
        if (auto* x = ast->get("vadSilenceMs"); x && x->is_num()) assistant.vad_silence_ms = x->as_int();
        if (auto* mn = ast->get("memoryNotes"); mn && mn->is_arr()) {
            assistant.memory_notes.clear();
            for (const auto& item : mn->arr_val) {
                if (item.is_str()) assistant.memory_notes.push_back(item.as_str());
            }
        }
    }

    if (auto* wy = v.get("wyoming"); wy && wy->is_obj()) {
        if (auto* x = wy->get("enabled"); x && x->is_bool()) wyoming.enabled = x->as_bool();
        if (auto* x = wy->get("port"); x && x->is_num()) wyoming.port = x->as_int();
        if (auto* x = wy->get("deviceName"); x && x->is_str()) wyoming.device_name = x->as_str();
        if (auto* x = wy->get("alwaysStream"); x && x->is_bool()) wyoming.always_stream = x->as_bool();
        if (auto* x = wy->get("vadThreshold"); x && x->is_num()) wyoming.vad_threshold = x->as_int();
        if (auto* x = wy->get("micSampleRate"); x && x->is_num()) wyoming.mic_sample_rate = x->as_int();
    }

    if (auto* mq = v.get("mqtt"); mq && mq->is_obj()) {
        if (auto* x = mq->get("enabled"); x && x->is_bool()) mqtt.enabled = x->as_bool();
        if (auto* x = mq->get("host"); x && x->is_str()) mqtt.host = x->as_str();
        if (auto* x = mq->get("port"); x && x->is_num()) mqtt.port = x->as_int();
        if (auto* x = mq->get("username"); x && x->is_str()) mqtt.username = x->as_str();
        if (auto* x = mq->get("password"); x && x->is_str() && !x->as_str().empty()) mqtt.password = x->as_str();
        if (auto* x = mq->get("baseTopic"); x && x->is_str()) mqtt.base_topic = x->as_str();
        if (auto* x = mq->get("discovery"); x && x->is_bool()) mqtt.discovery = x->as_bool();
    }

    if (auto* ot = v.get("ota"); ot && ot->is_obj()) {
        if (auto* x = ot->get("autoCheck"); x && x->is_bool()) ota.auto_check = x->as_bool();
        if (auto* x = ot->get("syncBootanimation"); x && x->is_bool()) ota.sync_bootanimation = x->as_bool();
        if (auto* x = ot->get("repo"); x && x->is_str()) ota.repo = x->as_str();
        if (auto* x = ot->get("branch"); x && x->is_str()) ota.branch = x->as_str();
    }

    if (auto* x = v.get("wifiAdbEnabled"); x && x->is_bool()) network.wifi_adb_enabled = x->as_bool();
    if (auto* x = v.get("wifiAdbPort"); x && x->is_num()) network.wifi_adb_port = x->as_int();
    if (auto* x = v.get("wifiPowerSaveOff"); x && x->is_bool()) network.wifi_power_save_off = x->as_bool();
    if (auto* nw = v.get("network"); nw && nw->is_obj()) {
        if (auto* x = nw->get("wifiAdbEnabled"); x && x->is_bool()) network.wifi_adb_enabled = x->as_bool();
        if (auto* x = nw->get("wifiAdbPort"); x && x->is_num()) network.wifi_adb_port = x->as_int();
        if (auto* x = nw->get("wifiPowerSaveOff"); x && x->is_bool()) network.wifi_power_save_off = x->as_bool();
    }

    if (auto* al = v.get("alarms"); al && al->is_arr()) {
        alarms.clear();
        for (const auto& item : al->arr_val) {
            AlarmEntry a;
            a.time.clear();
            if (item.is_obj()) {
                if (auto* x = item.get("id"); x && x->is_num()) a.id = x->as_int();
                if (auto* x = item.get("time"); x && x->is_str()) a.time = x->as_str();
                if (auto* d = item.get("days"); d && d->is_arr()) {
                    for (size_t i = 0; i < 7 && i < d->arr_val.size(); ++i) a.days[i] = d->arr_val[i].as_bool(false);
                }
                if (auto* x = item.get("label"); x && x->is_str()) a.label = x->as_str();
                if (auto* x = item.get("enabled"); x && x->is_bool()) a.enabled = x->as_bool();
                if (auto* x = item.get("sound"); x && x->is_str()) a.sound = x->as_str();
            }
            alarms.push_back(std::move(a));
        }
    }

    if (auto* ha = v.get("homeAssistant"); ha && ha->is_obj()) {
        if (auto* x = ha->get("url"); x && x->is_str()) home_assistant.url = x->as_str();
        if (auto* clr = ha->get("clearToken"); clr && clr->is_bool() && clr->as_bool()) {
            home_assistant.token.clear();
        } else if (auto* x = ha->get("token"); x && x->is_str() && !x->as_str().empty()) {
            home_assistant.token = x->as_str();
        }
    }

    if (auto* zb = v.get("zigbee"); zb && zb->is_obj()) {
        if (auto* x = zb->get("enabled"); x && x->is_bool()) zigbee.enabled = x->as_bool();
        if (auto* x = zb->get("channel"); x && x->is_num()) zigbee.channel = x->as_int();
        if (auto* x = zb->get("txPowerDbm"); x && x->is_num()) zigbee.tx_power_dbm = x->as_int();
    }

    sanitize_and_validate();
}

bool DaemonConfig::load() {
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) {
        LOGI("Config", "No existing config at %s, using defaults", path.c_str());
        return false;
    }
    std::string data;
    char buf[4096];
    while (size_t n = fread(buf, 1, sizeof(buf), fp)) {
        data.append(buf, n);
    }
    fclose(fp);
    json::Value v;
    if (!json::Parser::parse(data, v)) {
        LOGW("Config", "Failed to parse %s, using defaults", path.c_str());
        return false;
    }
    from_json(v);
    LOGI("Config", "Loaded config from %s", path.c_str());
    return true;
}

bool DaemonConfig::save() const {
    auto slash = path.find_last_of('/');
    if (slash != std::string::npos) {
        std::string dir = path.substr(0, slash);
        mkdir(dir.c_str(), 0755);
    }
    std::string tmp = path + ".tmp";
    FILE* fp = fopen(tmp.c_str(), "wb");
    if (!fp) {
        LOGE("Config", "Failed to open %s for writing: %s", tmp.c_str(), strerror(errno));
        return false;
    }
    std::string body = to_json().dump(2) + "\n";
    size_t written = fwrite(body.data(), 1, body.size(), fp);
    // Buffered write errors (e.g. ENOSPC) only surface at fflush/fclose; never rename a truncated file over the good config.
    bool ok = (written == body.size());
    if (fflush(fp) != 0) ok = false;
    fsync(fileno(fp));
    if (fclose(fp) != 0) ok = false;
    if (!ok) {
        LOGE("Config", "Failed to write %s: %s", tmp.c_str(), strerror(errno));
        unlink(tmp.c_str());
        return false;
    }
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        LOGE("Config", "Failed to rename %s -> %s: %s", tmp.c_str(), path.c_str(), strerror(errno));
        return false;
    }
    return true;
}

} // namespace openstation
