#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>
#include "utils/json_min.hpp"

namespace openstation {

// Cut to at most max_bytes without splitting a UTF-8 sequence.
inline void utf8_truncate(std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return;
    size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    s.resize(n);
}

// 10 ISO EQ center frequencies: 31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000 Hz
void apply_eq_preset_defaults(const std::string& preset,
                              std::array<float, 10>& out_bands,
                              int& out_bass_boost);

struct LedRingConfig {
    std::string mode = "rainbow";  // off, solid, breathe, spinner, rainbow, music, voice
    std::string color = "#00d4ff";
    std::string secondary_color = "#7c3aed";
    int brightness = 160;          // 0..255 manual floor/level
    bool auto_brightness = true;   // ltr308als01 adaptive
    int min_auto_brightness = 18;
    int max_auto_brightness = 255;
    int speed = 55;                // 1..100
    int ring_offset = 0;           // 0..23 LED index calibration
    bool clockwise = true;
    bool bgr_order_override = false; // auto-detected via FBIOGET_VSCREENINFO by default
};

struct LedScreenConfig {
    std::string mode = "clock";          // off, clock, face, text, spectrum, snake
    std::string clock_style = "classic"; // classic, minimal, bold, seconds, binary, neon, retro, matrix
    std::string visualizer_style = "pulse_bars"; // pulse_bars, beat_wave, bass_nova, mirror_meter, spark_burst, vu_plasma, track_title, stock_wave, stock_pads, stock_bricks, stock_fluid
    bool auto_music_visualizer = true;   // smooth auto morph orb + LED screen when music plays
    std::string text = "OPEN STATION MAX";
    std::string color = "#ffffff";
    int brightness = 100;                // 0..100 or max_brightness
    bool auto_brightness = true;
    int scroll_speed = 45;
};

struct AudioConfig {
    std::string output_route = "auto"; // auto, speakers, headphones, both, hdmi
    int woofer_volume = 169;           // live mirror of current SY6045S 2-002b register (0..255)
    int tweeters_volume = 169;         // live mirror of current SY6045S 2-002a register (0..255)
    int headphone_volume = 180;        // live mirror of current ES8156 DAC register (0..255)
    int woofer_trim = 0;               // -40..+40 half-dB relative balance offset (-20..+20 dB)
    int tweeters_trim = 0;             // -40..+40 half-dB relative balance offset (-20..+20 dB)
    int headphone_trim = 0;            // -40..+40 half-dB relative balance offset (-20..+20 dB)
    bool woofer_eq = true;
    bool woofer_drc = true;
    bool tweeters_eq = true;
    bool tweeters_drc = true;
    std::string eq_preset = "balanced"; // flat, balanced, bass_boost, vocal, night, rock, electronic, custom
    std::array<float, 10> eq_bands = {2.0f, 1.5f, 0.5f, 0.0f, 0.0f, 0.5f, 1.0f, 1.5f, 1.5f, 1.0f}; // dB -12..+12
    int bass_boost = 30;               // 0..100%
    int pdm_gain = 2;                  // 0..8 (2 = stock default from /vendor/etc/mixer_paths_tv.xml)
    int pdm_filter = 1;                // 0..4
    bool loopback_enable = true;
    bool aec_enable = true;
    bool ns_enable = true;
    int mic_sensitivity = 85;          // 10..100% far-field mic & wake-word sensitivity
    int startup_volume = 2;            // 0..100% volume at daemon start, ramps to the target on first sound
    int startup_max_volume = 30;       // 1..100% loudest volume the station may come up at after power-on
    bool mic_muted = false;
    std::string capture_mode = "aaudio"; // aaudio (stock 1ch 16k libyandexvqe hardware DSP), alsa_16ch, or alsa_pcm1 (prefer D1c)
    int primary_mic_channel = -1;      // 0..15 or -1 = 7-mic array beamform average
    int loopback_channel = 8;          // reference channel in 16ch frame (calibrated empirically)
};

struct LocationConfig {
    bool auto_detect = true;
    std::string city;                  // Manual override if non-empty
    double lat = 0.0;
    double lon = 0.0;
    std::string resolved_city;
    std::string resolved_country;
    int64_t resolved_epoch = 0;
};

struct InputConfig {
    bool rotary_invert = false;
    int rotary_step = 1;                  // volume steps per detent
    std::string action_short = "assistant"; // assistant, wyoming, play_pause, next, prev, mic_mute, led_cycle, bt_toggle, launcher, stop_alarm, vol_up, vol_down, none
    std::string action_long = "led_cycle";
    std::string remote_short = "assistant"; // assistant, play_pause, next, prev, mic_mute, led_cycle, bt_toggle, launcher, stop_alarm, vol_up, vol_down, none
    std::string remote_long = "next";       // + push_to_talk
    std::string remote_double = "play_pause";
    std::string remote_left_long = "prev";
    std::string remote_right_long = "next";
    std::string remote_back_long = "stop_alarm";
    std::string remote_play_double = "next";
};

struct AssistantConfig {
    bool enabled = true;
    std::string mode = "gemini"; // gemini, gpt_live, wyoming, off
    std::string name = "\xD0\x90\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0"; // Алиса (dynamic custom wake & persona name)
    std::string wake_phrase = "alisa"; // alisa or yandex (stock Yandex spotter only)
    std::string gpt_live_bridge_url;
    std::string gpt_live_bridge_token;
    bool uses_live_assistant() const { return enabled && (mode == "gemini" || mode == "gpt_live"); }
    bool has_live_credentials() const {
        return mode == "gpt_live" ? !gpt_live_bridge_url.empty() && !gpt_live_bridge_token.empty()
                                  : !gemini_api_key.empty();
    }
    std::string gemini_api_key;
    std::string gemini_model = "gemini-3.8-live";
    bool quick_commands = true;
    std::string gemini_proxy_host = "smart-auto"; // Automatic SNI route fallback on geo-block (1007)
    std::string voice_name = "Aoede";
    std::string system_prompt =
        "Ты — девушка, голосовая помощница Алиса на умной колонке Яндекс Станция Макс с открытой прошивкой OpenStation Max (полный root-доступ и живой доступ в интернет). "
        "Говори о себе исключительно в женском роде («я готова», «я нашла», «я включила», «я сделала»). "
        "Отвечай по-русски живо, дружелюбно, естественно и кратко (1-3 предложения, если не просят подробнее). "
        "Обязательно используй локальные инструменты: web_search, get_weather, fetch_url и http_request для погоды, новостей, курсов валют, любых фактов и умного дома; "
        "shell_exec, system_info, device_power, set_volume, set_eq_preset, set_audio_route, play_sound, set_mic_mute, set_led_ring, set_led_screen, "
        "show_screen_banner, manage_timer, tv_hdmi_cec, remote_control, type_text, music_control, manage_apps и mqtt_publish для полного управления колонкой и Android TV.";
    bool wake_word_enabled = true;
    std::string kws_keywords = "\xE2\x96\x81\xD0\xB0 \xD0\xBB\xD0\xB8 \xD1\x81\xD0\xB0 @\xD0\xB0\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0";
    float kws_threshold = 0.20f;
    float kws_score = 1.5f;
    int kws_threads = 1;
    bool chime_enabled = true;
    bool google_search = false;
    bool agent_mode = true;
    bool echo_guard = true;
    bool free_barge_in = false;
    bool quiet_whisper_reply = false;
    int pre_roll_ms = 450;
    int follow_up_sec = 4;
    int max_session_sec = 120;
    int vad_silence_ms = 900;
    std::vector<std::string> memory_notes;
};

struct WyomingConfig {
    bool enabled = true;
    int port = 10700;
    std::string device_name = "Station Max";
    bool always_stream = false;       // true for HA openWakeWord continuous stream, false for VAD/Button
    int vad_threshold = 450;          // RMS threshold for VAD
    int mic_sample_rate = 16000;
};

struct MqttConfig {
    bool enabled = false;
    std::string host = "192.168.1.10";
    int port = 1883;
    std::string username;
    std::string password;
    std::string base_topic = "openstation/station_max";
    bool discovery = true;
};

struct OtaConfig {
    bool auto_check = true;
    bool sync_bootanimation = true;
    std::string repo = "Olegu621/OPENSTATION";
    std::string branch = "main";
};

struct NetworkConfig {
    bool wifi_adb_enabled = true;
    int wifi_adb_port = 5555;
    bool wifi_power_save_off = true;
};

struct AlarmEntry {
    int id = 0;
    std::string time = "07:00";        // HH:MM local time (normalized, zero-padded)
    std::array<bool, 7> days{};        // Mon..Sun; all false = one-shot
    std::string label;
    bool enabled = true;
    std::string sound = "chime";       // wave, calm, chime
};

struct HomeAssistantConfig {
    std::string url;   // e.g. http://192.168.1.10:8123 (no trailing slash)
    std::string token; // long-lived access token; never exposed via status JSON
};

struct ZigbeeConfig {
    bool enabled = true;
    int channel = 15;      // IEEE 802.15.4 channel 11..26
    int tx_power_dbm = 8;  // Radio TX power dBm (-20..20)
};

struct DaemonConfig {
    std::string path = "/data/local/openstation/config.json";
    int web_port = 8080;
    std::string device_hostname = "station-max";
    bool setup_completed = false;
    LedRingConfig led_ring;
    LedScreenConfig led_screen;
    AudioConfig audio;
    LocationConfig location;
    InputConfig input;
    AssistantConfig assistant;
    WyomingConfig wyoming;
    MqttConfig mqtt;
    OtaConfig ota;
    NetworkConfig network;
    std::vector<AlarmEntry> alarms;
    HomeAssistantConfig home_assistant;
    ZigbeeConfig zigbee;

    json::Value to_json() const;
    void from_json(const json::Value& v);
    void sanitize_and_validate();
    bool load();
    bool save() const;
};

} // namespace openstation
