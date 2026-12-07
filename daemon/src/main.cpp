#include "assistant/assistant_intents.hpp"
#include "assistant/assistant_manager.hpp"
#include "assistant/dictation_manager.hpp"
#include "assistant/focus_helper_dex.hpp"
#include "assistant/gpt_live_bridge.hpp"
#include "assistant/timer_manager.hpp"
#include "assistant/tls_ws_client.hpp"
#include "assistant/proxy_selector.hpp"
#include "config.hpp"
#include "hw/alsa_card_discovery.hpp"
#include "hw/alsa_mixer.hpp"
#include "hw/audio_engine.hpp"
#include "hw/hdmi_route_worker.hpp"
#include "hw/framebuffer_hw.hpp"
#include "hw/hardvol_policy.hpp"
#include "hw/input_monitor.hpp"
#include "hw/misc_repair.hpp"
#include "hw/uinput_keys.hpp"
#include "net/adb_manager.hpp"
#include "net/ha_client.hpp"
#include "net/http_client.hpp"
#include "net/internet_radio.hpp"
#include "net/mdns_responder.hpp"
#include "net/media_receivers.hpp"
#include "net/mqtt_client.hpp"
#include "net/spotify_music.hpp"
#include "net/timezone_db.hpp"
#include "net/web_tools.hpp"
#include "ota/ota_health.hpp"
#include "ota/ota_manager.hpp"
#include "plugins/dsp_plugin.hpp"
#include "plugins/volume_curve_plugin.hpp"
#include "system/startup_volume_policy.hpp"
#include "plugins/plugin_manager.hpp"
#include "system/apps_catalog_policy.hpp"
#include "system/station_helpers.hpp"
#include "utils/json_min.hpp"
#include "utils/logger.hpp"
#include "web/http_ws_server.hpp"
#include "wyoming/wyoming_server.hpp"
#include "zigbee/zigbee_manager.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <malloc.h>
#include <mbedtls/sha256.h>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/system_properties.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char* kFirmwareVersion = "1.6.69";
constexpr const char* kPostOtaWizardPath = "/data/local/openstation/post_ota_wizard.ver";
constexpr const char* kLastBootedFwPath = "/data/local/openstation/.last_booted_fw_ver";
constexpr const char* kVolumeTargetPath = "/data/local/openstation/volume_target";
constexpr const char* kStockAgentMigratedPath = "/data/local/openstation/.stock_agent_162";
constexpr const char* kVoiceTimeoutMigratedPath = "/data/local/openstation/.voice_timeout_164";
constexpr const char* kSmartProxyMigratedPath = "/data/local/openstation/.smart_proxy_1625";
constexpr const char* kVqeInputMigratedPath = "/data/local/openstation/.vqe_input_1627";
constexpr const char* kDspRestoredPath = "/data/local/openstation/.dsp_restored_1638";

using openstation::g_stop;
using openstation::on_signal;
using openstation::is_udp_port_bound;
using openstation::send_udp_json;
using openstation::ensure_launcher_service_udp;
using openstation::MusicPlaybackState;
using openstation::write_cec_hex;
using openstation::is_valid_output_route;
using openstation::is_valid_ring_mode;
using openstation::is_valid_screen_mode;
using openstation::contains_case_insensitive;
using openstation::is_valid_package_name;
using openstation::spawn_detached;
using openstation::file_exists_plain;
using openstation::write_text_file_atomic;
using openstation::schedule_daemon_restart;
using openstation::MiscRepairUiState;
using openstation::g_misc_repair_state;
using openstation::refresh_misc_repair_status;
using openstation::build_misc_repair_json;
using openstation::startup_misc_and_wireless_hardware;
using openstation::normalize_cec_action;
using openstation::exec_hdmi_cec_action;
using openstation::get_query_param;
using openstation::is_valid_eq_preset;
using openstation::is_valid_clock_style;
using openstation::is_valid_visualizer_style;
using openstation::url_decode_str;
using openstation::normalize_voice_name;
using openstation::find_nearest_eq_band;
using openstation::parse_hex_rgb;
using openstation::dispatch_remote_text;
using openstation::read_first_line;
using openstation::ShellResult;
using openstation::run_argv_with_timeout;
using openstation::run_shell_with_timeout;
using openstation::run_cmd_capture;
using openstation::ensure_hardvol_passthrough_active;
using openstation::trim_ws_copy;
using openstation::is_valid_dns_host;
using openstation::probe_gemini_live_json;
using openstation::compute_amp_curve;
using openstation::probe_android_stream_music;

} // namespace

int main(int argc, char** argv) {
    // Enable jemalloc 10s dirty-page decay on Android Bionic so periodic ONNX Runtime inference
    // reuses heap pages instead of churning madvise/minor page faults on every audio chunk.
    mallopt(M_DECAY_TIME, 1);

    // A launcher may leave SIGCHLD ignored (dispositions are inherited across fork/exec);
    // under SIG_IGN waitpid() fails with ECHILD and every child status check below would
    // report a successful command as failed. The daemon reaps all of its children itself.
    signal(SIGCHLD, SIG_DFL);

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("openstationd %s\n", kFirmwareVersion);
            return 0;
        }
        if (strcmp(argv[i], "--probe-audio") == 0) {
            openstation::AudioEngine::run_cli_probe();
            return 0;
        }
        if (strcmp(argv[i], "--probe-timezone") == 0) {
            const std::string zone = openstation::detect_timezone_by_ip(&g_stop);
            if (!openstation::timezone_available(zone)) {
                printf("Timezone detection unavailable or unsupported by Android timezone database\n");
                return 1;
            }
            printf("Detected timezone: %s\n", zone.c_str());
            return 0;
        }
        if (strcmp(argv[i], "--probe-gemini") == 0) {
            using namespace openstation;
            std::string key = (i + 1 < argc) ? argv[i + 1] : "";
            std::string path = "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=" + key;
            std::vector<std::string> targets;
            for (int j = i + 2; j < argc; ++j) targets.emplace_back(argv[j]);
            if (targets.empty()) targets.push_back("");
            for (const auto& t : targets) {
                TlsWsClient ws;
                std::string err;
                const char* label = t.empty() ? "(system DNS)" : t.c_str();
                if (!ws.connect("generativelanguage.googleapis.com", 443, path, "/data/local/openstation/cacert.pem", err, 6000, t)) {
                    printf("PROBE [%s]: connect FAIL -> %s\n", label, err.c_str());
                    continue;
                }
                const char* setup_s = "{\"setup\":{\"model\":\"models/gemini-3.8-live\",\"generationConfig\":{\"responseModalities\":[\"AUDIO\"]}}}";
                if (!ws.send_text(setup_s)) {
                    printf("PROBE [%s]: send setup FAIL\n", label);
                    continue;
                }
                WsFrame fr;
                std::string rerr;
                WsRecvStatus st = ws.recv_frame(fr, 5000, rerr);
                if (st == WsRecvStatus::Frame) {
                    printf("PROBE [%s]: FRAME op=%u payload=%s\n", label, fr.opcode, fr.payload.c_str());
                } else if (st == WsRecvStatus::Closed) {
                    std::string reason = fr.payload.size() > 2 ? fr.payload.substr(2) : rerr;
                    printf("PROBE [%s]: CLOSED code=%u reason=%s\n", label, fr.close_code, reason.c_str());
                } else {
                    printf("PROBE [%s]: STATUS %d err=%s\n", label, static_cast<int>(st), rerr.c_str());
                }
                ws.close();
            }
            return 0;
        }
        if (strcmp(argv[i], "--probe-http") == 0) {
            using namespace openstation;
            for (int j = i + 1; j < argc; ++j) {
                HttpClientRequest req;
                req.url = argv[j];
                req.timeout_ms = 8000;
                HttpClientResponse r = http_perform(req);
                printf("HTTP [%s] -> ok=%d status=%d ct=%s final=%s err=%s len=%zu\n",
                       argv[j], r.ok ? 1 : 0, r.status_code, r.content_type.c_str(),
                       r.final_url.c_str(), r.error.c_str(), r.body.size());
                std::string preview = ensure_utf8_and_truncate(r.body, 400, r.content_type);
                printf("BODY: %s\n---\n", preview.c_str());
            }
            return 0;
        }
        if (strcmp(argv[i], "--probe-web") == 0) {
            using namespace openstation;
            std::string city = (i + 1 < argc) ? argv[i + 1] : "Москва";
            std::string query = (i + 2 < argc) ? argv[i + 2] : "курс доллара ЦБ";
            printf("=== WEATHER(%s) ===\n%s\n", city.c_str(), tool_get_weather(city, 2).dump(2).c_str());
            printf("=== SEARCH(%s) ===\n%s\n", query.c_str(), tool_web_search(query, 4).dump(2).c_str());
            return 0;
        }
        if (strcmp(argv[i], "--daemon") == 0) {
            pid_t p1 = fork();
            if (p1 < 0) return 1;
            if (p1 > 0) _exit(0);
            setsid();
            pid_t p2 = fork();
            if (p2 < 0) _exit(1);
            if (p2 > 0) _exit(0);
            int fd_in = open("/dev/null", O_RDONLY);
            if (fd_in >= 0) {
                dup2(fd_in, STDIN_FILENO);
                if (fd_in > 2) ::close(fd_in);
            }
            int fd_out = open("/data/local/openstation/boot.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (fd_out >= 0) {
                dup2(fd_out, STDOUT_FILENO);
                dup2(fd_out, STDERR_FILENO);
                if (fd_out > 2) ::close(fd_out);
            }
            for (int fd = 3; fd < 1024; ++fd) ::close(fd);
            break;
        }
    }

    tzset();
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    using namespace openstation;
    Logger::instance().init("/data/local/openstation/openstationd.log");
    LOGI("Main", "=== OpenStation Max Daemon v%s starting ===", kFirmwareVersion);
    std::thread misc_startup_thread(startup_misc_and_wireless_hardware);
    std::thread remove_test_tts([] {
        constexpr char marker[] = "/data/local/openstation/.legacy_test_tts_removed";
        constexpr char package[] = "com.k2fsa.sherpa.onnx.tts.engine";
        if (file_exists_plain(marker)) return;
        for (int attempt = 0; attempt < 30 && !g_stop.load(); ++attempt) {
            char boot[PROP_VALUE_MAX] {};
            __system_property_get("sys.boot_completed", boot);
            if (strcmp(boot, "1") == 0) {
                const auto packages = run_argv_with_timeout(
                    {"/system/bin/pm", "list", "packages", "--user", "0", package}, 5);
                if (packages.exit_code == 0) {
                    const std::string exact = std::string("package:") + package;
                    const std::string listed = "\n" + trim_ws_copy(packages.output) + "\n";
                    if (listed.find("\n" + exact + "\n") == std::string::npos) {
                        write_text_file_atomic(marker, "1\n");
                        return;
                    }
                    const auto path = run_argv_with_timeout(
                        {"/system/bin/pm", "path", "--user", "0", package}, 5);
                    if (path.exit_code == 0 && path.output.rfind("package:/data/app/", 0) == 0) {
                        const auto result = run_argv_with_timeout(
                            {"/system/bin/pm", "uninstall", "--user", "0", package}, 15);
                        if (result.exit_code == 0 && trim_ws_copy(result.output) == "Success") {
                            write_text_file_atomic(marker, "1\n");
                            LOGI("Main", "Removed the legacy Sherpa test TTS app");
                            return;
                        }
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    });

    std::thread ensure_launcher_ble_perms([] {
        for (int attempt = 0; attempt < 30 && !g_stop.load(); ++attempt) {
            char boot[PROP_VALUE_MAX] {};
            __system_property_get("sys.boot_completed", boot);
            if (strcmp(boot, "1") == 0) {
                grant_post_install_app_permissions("com.openstation.launcher", false);
                ensure_openstation_ime_active(false, 8);
                ShellResult fz = run_argv_with_timeout(
                    {"/system/bin/pm", "path", "--user", "0", "cf.playhi.freezeyou"}, 5);
                if (fz.exit_code == 0 && fz.output.find("package:") != std::string::npos) {
                    grant_post_install_app_permissions("cf.playhi.freezeyou", false);
                }
                return;
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    });

    DaemonConfig cfg;
    const bool loaded_cfg = cfg.load();
    if (loaded_cfg && !file_exists_plain(kVqeInputMigratedPath)) {
        // Older installers seeded direct ALSA. Prefer the stock VQE input
        // once on upgrade. Explicit changes after this migration are retained.
        bool saved = true;
        if (cfg.audio.capture_mode == "alsa_16ch") {
            cfg.audio.capture_mode = "aaudio";
            saved = cfg.save();
            LOGI("Main", "Switched legacy microphone configuration to the automatic VQE input");
        }
        if (saved) write_text_file_atomic(kVqeInputMigratedPath, "1\n");
    }
    if (!file_exists_plain(kSmartProxyMigratedPath)) {
        bool saved = true;
        if (cfg.assistant.gemini_proxy_host == "ai-pool.comss.one") {
            cfg.assistant.gemini_proxy_host = "smart-auto";
            saved = cfg.save();
            LOGI("Main", "Enabled automatic Smart DNS route for the previous default proxy");
        }
        if (saved) write_text_file_atomic(kSmartProxyMigratedPath, "1\n");
    }
    if (!file_exists_plain(kVoiceTimeoutMigratedPath)) {
        bool saved = true;
        if (cfg.assistant.follow_up_sec == 8) {
            cfg.assistant.follow_up_sec = 4;
            saved = cfg.save();
            LOGI("Main", "Updated the default assistant follow-up timeout to 4 seconds");
        }
        if (saved) write_text_file_atomic(kVoiceTimeoutMigratedPath, "1\n");
    }
    if (!file_exists_plain(kStockAgentMigratedPath)) {
        if (!cfg.assistant.agent_mode) {
            cfg.assistant.agent_mode = true;
            cfg.save();
            LOGI("Main", "Activated stock ADB Agent mode (agent_mode=true) for v%s", kFirmwareVersion);
        }
        write_text_file_atomic(kStockAgentMigratedPath, std::string(kFirmwareVersion) + "\n");
    }
    {
        const std::string prev_booted_fw = read_first_line(kLastBootedFwPath);
        if (prev_booted_fw != kFirmwareVersion) {
            LOGI("Main", "Firmware version changed (%s -> %s)",
                 prev_booted_fw.empty() ? "legacy" : prev_booted_fw.c_str(), kFirmwareVersion);
            write_text_file_atomic(kLastBootedFwPath, std::string(kFirmwareVersion) + "\n");
        }
    }
    std::mutex cfg_mu;
    std::mutex save_mu;
    auto save_cfg = [&](const DaemonConfig& c) {
        std::lock_guard<std::mutex> lk(save_mu);
        c.save();
    };

    // Cache of launchable apps pushed by OpenStationLauncher (or fallback pm list)
    std::mutex apps_mu;
    json::Value apps_cache = json::Value::make_arr();

    // Android audio-focus helper paths (see FocusHelper.java). The helper holds
    // AUDIOFOCUS_GAIN_TRANSIENT_MAY_DUCK while the assistant is active so that
    // other players (Bluetooth A2DP sink, Yandex Music) duck themselves without
    // touching the amplifier or the TTS.
    static constexpr const char* kFocusDex = "/data/local/openstation/focus.dex";
    static constexpr const char* kFocusFlag = "/data/local/openstation/assistant_duck";
    static constexpr const char* kFocusPid = "/data/local/openstation/focus_helper.pid";

    auto focus_helper_alive = [&]() -> bool {
        FILE* f = fopen(kFocusPid, "r");
        if (!f) return false;
        long pid = 0;
        const bool ok = (fscanf(f, "%ld", &pid) == 1);
        fclose(f);
        if (!ok || pid <= 0) return false;
        return ::kill(static_cast<pid_t>(pid), 0) == 0;
    };
    auto install_focus_dex = [&]() {
        struct stat st {};
        if (stat(kFocusDex, &st) == 0 && st.st_size == static_cast<off_t>(kFocusHelperDexSize)) {
            return;
        }
        if (FILE* f = fopen(kFocusDex, "wb")) {
            const size_t n = fwrite(kFocusHelperDex, 1, kFocusHelperDexSize, f);
            fclose(f);
            if (n == kFocusHelperDexSize) {
                chmod(kFocusDex, 0644);
            } else {
                LOGW("Main", "Focus helper dex write failed: %zu/%zu", n, kFocusHelperDexSize);
            }
        }
    };
    auto ensure_focus_helper = [&]() {
        if (focus_helper_alive()) return;
        install_focus_dex();
        if (access(kFocusDex, R_OK) != 0) return;
        char cmd[512];
        snprintf(cmd, sizeof(cmd),
                 "env -u LD_LIBRARY_PATH CLASSPATH=%s nohup /system/bin/app_process "
                 "/system/bin FocusHelper %s </dev/null >/data/local/openstation/focus.log 2>&1 &",
                 kFocusDex, kFocusFlag);
        int rc = std::system(cmd);
        if (rc != 0) {
            LOGW("Main", "Focus helper start rc=%d", rc);
        }
    };

    // Live native Yandex Music state pushed by StationAudioService (/api/music/state)
    std::mutex music_mu;
    MusicPlaybackState music_state;
    std::string last_announced_music_banner;
    std::atomic<bool> music_duck_active{false};
    std::atomic<bool> music_duck_udp_active{false};
    auto set_music_duck = [&](bool duck) {
        music_duck_active.store(duck);
        if (FILE* f = fopen(kFocusFlag, "w")) {
            fputs(duck ? "1\n" : "0\n", f);
            fclose(f);
        }
        const bool helper_ok = focus_helper_alive();
        const bool want_udp = duck && !helper_ok;
        if (music_duck_udp_active.exchange(want_udp) != want_udp) {
            if (is_udp_port_bound(8086)) {
                json::Value dcmd = json::Value::make_obj();
                dcmd["cmd"] = json::Value::make_str("music_duck");
                dcmd["duck"] = json::Value::make_bool(want_udp);
                send_udp_json(8086, dcmd.dump(-1));
            }
        }
    };
    set_music_duck(false);
    ensure_focus_helper();

    auto get_music_json = [&]() -> json::Value {
        std::lock_guard<std::mutex> lk(music_mu);
        json::Value j = music_state.to_json();
        if (music_duck_active.load()) {
            j["ducked"] = json::Value::make_bool(true);
        }
        return j;
    };

    // System Android STREAM_MUSIC volume percentage (synced with Android settings/StationAudioService)
    std::atomic<int> volume_osd_pct{10};
    std::atomic<int> android_vol_max{100};
    std::atomic<int64_t> last_daemon_vol_cmd_ms{0};
    // Startup volume: the daemon starts at audio.startup_volume and ramps to the
    // last user volume (target) on the first sound. The target is persisted because
    // Android's own volume is overwritten by the startup value.
    std::atomic<int> startup_volume_target{-1};
    // Loudest volume allowed while the station comes up (audio.startup_max_volume on power-on, else 100).
    std::atomic<int> startup_max_pct{100};
    std::atomic<bool> startup_ramp_pending{false};
    std::atomic<bool> startup_ramp_cancel{false};
    std::mutex startup_ramp_mu;
    std::thread startup_ramp_thread;
    std::function<void()> startup_ramp_trigger;
    auto steady_ms_now = []() -> int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    };
    auto start_tp = std::chrono::steady_clock::now();

    std::mutex dns_mu;
    std::string private_dns_mode_cache;
    std::string private_dns_host_cache;
    bool dns_late_probed = false;
    auto refresh_private_dns_cache = [&]() {
        std::string m = trim_ws_copy(run_cmd_capture("/system/bin/settings get global private_dns_mode 2>/dev/null"));
        std::string h = trim_ws_copy(run_cmd_capture("/system/bin/settings get global private_dns_specifier 2>/dev/null"));
        if (m == "null") m.clear();
        if (h == "null") h.clear();
        std::lock_guard<std::mutex> lk(dns_mu);
        private_dns_mode_cache = std::move(m);
        private_dns_host_cache = std::move(h);
    };
    std::thread dns_init_thread;

    AlsaMixer mixer;
    FramebufferHw leds;
    UinputKeys uinput;
    InputMonitor inputs;
    AudioEngine audio;
    AssistantManager assistant;
    DictationManager dictation(OfflineAsr::shared());
    TimerManager timers;
    WyomingServer wyoming;
    MdnsResponder mdns;
    AdbManager adb_mgr;
    MqttClient mqtt;
    ZigbeeManager zigbee;
    OtaManager ota;
    PluginManager plugins;
    HttpWsServer http;

    std::atomic<bool> bluetooth_enabled{false};          // A2DP speaker mode enabled/active
    std::atomic<bool> bluetooth_adapter_enabled{false};  // Physical BT/BLE radio state
    std::atomic<bool> bluetooth_discoverable{false};
    std::atomic<bool> bluetooth_a2dp_connected{false};
    std::atomic<int64_t> bt_discoverable_until_ms{0};
    std::mutex bt_meta_mu;
    std::string bt_a2dp_device;

    auto apply_bluetooth_mode = [&](bool enable, bool discoverable, int duration_sec = 300, bool full_adapter_off = false) {
        bluetooth_enabled.store(enable);
        bluetooth_discoverable.store(enable && discoverable);
        if (enable && discoverable) {
            bt_discoverable_until_ms.store(steady_ms_now() + duration_sec * 1000);
        } else {
            bt_discoverable_until_ms.store(0);
        }

        if (enable) {
            bluetooth_adapter_enabled.store(true);
            LOGI("Main", "Enabling Bluetooth A2DP Sink (discoverable=%d, duration=%ds)...", discoverable, duration_sec);
            spawn_detached({"/system/bin/svc", "bluetooth", "enable"});
            spawn_detached({"/system/bin/settings", "put", "global", "bluetooth_on", "1"});
            if (discoverable) {
                spawn_detached({"/system/bin/settings", "put", "global", "bluetooth_discoverable", "1"});
                spawn_detached({"/system/bin/settings", "put", "global", "bluetooth_discoverable_timeout", std::to_string(duration_sec)});
                spawn_detached({"/system/bin/am", "broadcast", "-a", "android.bluetooth.adapter.action.REQUEST_DISCOVERABLE",
                                "--ei", "android.bluetooth.adapter.extra.DISCOVERABLE_DURATION", std::to_string(duration_sec)});
            }
            if (is_udp_port_bound(8086)) {
                json::Value bcmd = json::Value::make_obj();
                bcmd["cmd"] = json::Value::make_str("bluetooth");
                bcmd["action"] = json::Value::make_str(discoverable ? "discoverable" : "enable");
                bcmd["duration"] = json::Value::make_int(duration_sec);
                bcmd["name"] = json::Value::make_str("OpenStation Max");
                send_udp_json(8086, bcmd.dump(-1));
            }
            leds.trigger_bluetooth_visual(discoverable ? "discoverable" : "connected", discoverable ? 12000 : 5000);
            leds.trigger_flash(0, 185, 255, 1100);
            audio.play_bt_chime(discoverable ? "discoverable" : "connected");
        } else {
            bluetooth_a2dp_connected.store(false);
            {
                std::lock_guard<std::mutex> lk(bt_meta_mu);
                bt_a2dp_device.clear();
            }
            spawn_detached({"/system/bin/settings", "put", "global", "bluetooth_discoverable", "0"});
            if (full_adapter_off) {
                LOGI("Main", "Disabling entire Bluetooth adapter on explicit request...");
                bluetooth_adapter_enabled.store(false);
                spawn_detached({"/system/bin/svc", "bluetooth", "disable"});
                spawn_detached({"/system/bin/settings", "put", "global", "bluetooth_on", "0"});
            } else {
                LOGI("Main", "Disabling Bluetooth A2DP Sink only (keeping BT/BLE adapter active for remote)...");
            }
            if (is_udp_port_bound(8086)) {
                json::Value bcmd = json::Value::make_obj();
                bcmd["cmd"] = json::Value::make_str("bluetooth");
                bcmd["action"] = json::Value::make_str(full_adapter_off ? "disable_adapter" : "disable");
                send_udp_json(8086, bcmd.dump(-1));
            }
            leds.trigger_bluetooth_visual("off", 3500);
            leds.trigger_flash(255, 85, 85, 800);
            audio.play_bt_chime("off");
        }
    };

    auto toggle_bluetooth_mode = [&]() {
        bool current = bluetooth_enabled.load();
        apply_bluetooth_mode(!current, !current, 300);
    };

    std::mutex power_mu;
    openstation::RemotePowerStateTracker power_tracker(true);

    auto apply_power_sleep_mode = [&](bool asleep, bool send_cec, bool update_tracker) {
        const int64_t now_ms = steady_ms_now();
        {
            std::lock_guard<std::mutex> lk(power_mu);
            if (update_tracker) power_tracker.set_explicit_awake(!asleep, now_ms);
            if (send_cec) power_tracker.note_cec_power_tx(now_ms);
        }
        if (asleep) {
            LOGI("Power", "Entering sleep mode (send_cec=%d)", send_cec ? 1 : 0);
            if (assistant.is_active()) assistant.stop_session();
            if (wyoming.is_streaming()) wyoming.stop_session();
            if (is_udp_port_bound(8086)) {
                json::Value cmd = json::Value::make_obj();
                cmd["cmd"] = json::Value::make_str("sleep_state");
                cmd["asleep"] = json::Value::make_bool(true);
                send_udp_json(8086, cmd.dump(-1));
            }
            leds.set_sleep_mode(true);
            uinput.send_key(142); // KEY_SLEEP
            if (send_cec) {
                std::thread([] { exec_hdmi_cec_action("standby"); }).detach();
            }
        } else {
            LOGI("Power", "Waking from sleep mode (send_cec=%d)", send_cec ? 1 : 0);
            leds.set_sleep_mode(false);
            leds.trigger_flash(0, 212, 255, 320);
            if (is_udp_port_bound(8086)) {
                json::Value cmd = json::Value::make_obj();
                cmd["cmd"] = json::Value::make_str("sleep_state");
                cmd["asleep"] = json::Value::make_bool(false);
                send_udp_json(8086, cmd.dump(-1));
            }
            uinput.send_key(143); // KEY_WAKEUP
            if (send_cec) {
                std::thread([] { exec_hdmi_cec_action("wake"); }).detach();
            }
        }
    };

    auto handle_remote_power_toggle = [&](bool from_cec) {
        const int64_t now_ms = steady_ms_now();
        openstation::RemotePowerStateTracker::Decision dec;
        {
            std::lock_guard<std::mutex> lk(power_mu);
            dec = power_tracker.on_remote_power_press(from_cec, now_ms);
        }
        if (dec == openstation::RemotePowerStateTracker::Decision::EnterSleep) {
            apply_power_sleep_mode(true, !from_cec, false);
        } else if (dec == openstation::RemotePowerStateTracker::Decision::CompleteWake) {
            apply_power_sleep_mode(false, !from_cec, false);
        }
    };

    auto trigger_go_home = [&]() {
        {
            std::lock_guard<std::mutex> lk(power_mu);
            power_tracker.note_other_wake(steady_ms_now());
        }
        leds.set_sleep_mode(false);
        LOGI("Main", "Returning to Home screen (Alice orb)...");
        if (is_udp_port_bound(8086)) {
            json::Value hcmd = json::Value::make_obj();
            hcmd["cmd"] = json::Value::make_str("go_home");
            send_udp_json(8086, hcmd.dump(-1));
        }
        uinput.send_android_action("home");
        spawn_detached({
            "/system/bin/am", "start",
            "-a", "android.intent.action.MAIN",
            "-c", "android.intent.category.HOME",
            "-n", "com.openstation.launcher/.MainActivity",
            "--ez", "go_home", "true"
        });
    };

    repair_jtag_audio_conflict_if_needed();
    for (int attempt = 0; attempt < 25 && !g_stop.load(); ++attempt) {
        if (mixer.init(-1)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    if (!mixer.is_open()) {
        LOGW("AlsaMixer",
             "AMLAUGESOUND card unavailable after boot wait (cards=%s); audio hardware or DTB/misc may be mismatched",
             mixer.cards_summary().c_str());
    }
    ensure_hardvol_passthrough_active(mixer);
    // SY6045S channel gain depends on whether Android still applies its stock -4.25 dB speaker curve.
    std::atomic<int> sy_channel_reg{openstation::sy6045s_channel_reg_for_volume_tables(
        openstation::android_flat_volume_curve_active())};
    bool hp_init = false;
    mixer.get_bool("Headphones Jack", hp_init);
    {
        int init_pct = 10;
        int init_max = 100;
        probe_android_stream_music(cfg.audio.output_route, hp_init, init_pct, init_max);
        volume_osd_pct.store(init_pct);
        android_vol_max.store(init_max);
        // The target is the last user volume: what the daemon persisted, or what
        // Android still holds when there is no record yet.
        int target_pct = init_pct;
        if (int saved_pct = std::atoi(read_first_line(kVolumeTargetPath).c_str());
            saved_pct >= 1 && saved_pct <= 100) {
            target_pct = saved_pct;
        } else if (init_pct >= 1) {
            write_text_file_atomic(kVolumeTargetPath, std::to_string(init_pct) + "\n");
        }
        startup_volume_target.store(target_pct);
        LOGI("Audio", "Initial Android volume probe: %d%% (maxSteps=%d, hp=%d), target %d%%",
             init_pct, init_max, hp_init ? 1 : 0, target_pct);
    }

    uinput.init();
    leds.start(cfg.led_ring, cfg.led_screen);
    if (!read_first_line(kPostOtaWizardPath).empty()) {
        leds.trigger_task_icon("check", 255, 255, 255, 6500);
    }

    std::mutex vol_apply_mu;
    int last_applied_woo = -1;
    int last_applied_twe = -1;
    int last_applied_hp = -1;
    int last_applied_sy_ch = -1;
    bool has_last_mute_state = false;
    bool last_applied_muted = false;
    std::atomic<bool> first_vol_state_seen{false};
    std::atomic<int> hdmi_policy_state{-1};
    std::atomic<int> hdmi_requested_state{-1};
    std::atomic<bool> hdmi_policy_failed{false};
    std::atomic<bool> first_route_push_seen{false};
    std::string cached_audioserver_pid;

    auto push_hdmi_route_to_launcher = [&](const std::string& route, int pct, bool sync_vol = true) {
        if (!is_udp_port_bound(8086)) return;
        const int clamped = std::clamp(pct, 0, 100);
        json::Value rcmd = json::Value::make_obj();
        rcmd["cmd"] = json::Value::make_str("audio_route");
        rcmd["route"] = json::Value::make_str(route);
        rcmd["percent"] = json::Value::make_int(clamped);
        send_udp_json(8086, rcmd.dump(-1));

        if (sync_vol) {
            json::Value vcmd = json::Value::make_obj();
            vcmd["cmd"] = json::Value::make_str("volume_set");
            vcmd["percent"] = json::Value::make_int(clamped);
            vcmd["muted"] = json::Value::make_bool(clamped <= 0);
            vcmd["showUi"] = json::Value::make_bool(false);
            vcmd["showOsd"] = json::Value::make_bool(false);
            send_udp_json(8086, vcmd.dump(-1));
        }
    };

    // Android 9 AudioPolicy only opens the HDMI tunnel_pcm output (subMixers[1] -> hw:0,3)
    // after a wired-device connection event for AUDIO_DEVICE_OUT_AUX_DIGITAL (0x400 = 1024).
    // Keep Binder calls serialized off the audio thread and reapply if audioserver restarts.
    HdmiRouteWorker hdmi_route_worker(
        [&](bool enabled) {
            char sdk[PROP_VALUE_MAX]{};
            __system_property_get("ro.build.version.sdk", sdk);
            if (std::string(sdk) != "28") {
                LOGW("Audio", "HDMI AudioPolicy route requires Android 9 (SDK 28, got '%s')", sdk);
                hdmi_policy_failed.store(true);
                return false;
            }
            ShellResult result = run_argv_with_timeout({
                "/system/bin/service", "call", "audio", "52",
                "i32", "1024", "i32", enabled ? "1" : "0",
                "s16", "", "s16", "hdmi", "s16", "openstationd"
            }, 5, 512);
            const bool ok = !result.timed_out && result.exit_code == 0 &&
                            result.output.find("Parcel(00000000") != std::string::npos;
            hdmi_policy_failed.store(!ok);
            if (ok) {
                hdmi_policy_state.store(enabled ? 1 : 0);
                LOGI("Audio", "Android AudioPolicy HDMI out (0x400) -> %s", enabled ? "connected" : "disconnected");
            } else {
                LOGW("Audio", "Android HDMI routing failed (rc=%d): %s",
                     result.exit_code, result.output.c_str());
            }
            return ok;
        },
        [&]() {
            if (!cached_audioserver_pid.empty()) {
                std::string comm_path = "/proc/" + cached_audioserver_pid + "/comm";
                if (read_first_line(comm_path.c_str()) == "audioserver") {
                    return cached_audioserver_pid;
                }
                cached_audioserver_pid.clear();
            }
            ShellResult result = run_argv_with_timeout({"/system/bin/pidof", "audioserver"}, 2, 128);
            if (result.exit_code == 0) {
                std::string out = trim_ws_copy(result.output);
                auto sp = out.find(' ');
                if (sp != std::string::npos) out.resize(sp);
                if (!out.empty()) {
                    cached_audioserver_pid = out;
                    return cached_audioserver_pid;
                }
            }
            return std::string();
        },
        [&](bool enabled) {
            for (int i = 0; i < 8 && !g_stop.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (g_stop.load()) return;
            std::string route_now;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                if ((cfg.audio.output_route == "hdmi") != enabled) return;
                route_now = cfg.audio.output_route;
            }
            // On the first pass only announce the route: pushing the just-probed
            // volume back to the launcher overwrites the value Android may still
            // be restoring (or a stale settings key).
            const bool first_push = !first_route_push_seen.exchange(true);
            push_hdmi_route_to_launcher(route_now, volume_osd_pct.load(), !first_push);
        });

    auto request_hdmi_route = [&](bool enabled) {
        const int desired = enabled ? 1 : 0;
        if (hdmi_requested_state.exchange(desired) != desired) {
            hdmi_policy_failed.store(false);
        }
        hdmi_route_worker.request(enabled);
    };
    {
        std::lock_guard<std::mutex> lk(cfg_mu);
        request_hdmi_route(cfg.audio.output_route == "hdmi");
    }

    // Must hold vol_apply_mu; preserves lock order vol_apply_mu -> cfg_mu -> mixer::mu_.
    auto apply_curve_unlocked = [&](int pct,
                                    bool force = false,
                                    bool manage_route_switches = true,
                                    bool force_route_apply = false,
                                    int* out_woo = nullptr,
                                    int* out_twe = nullptr,
                                    int* out_hp = nullptr) {
        int p = std::clamp(pct, 0, 100);
        int woo = 3, twe = 3, hp = 0;
        std::string route_snap;
        const bool ti_codec = (mixer.codec_family() == "ti_tas5825");
        {
            std::lock_guard<std::mutex> clk(cfg_mu);
            compute_amp_curve(p, cfg.audio, woo, twe, hp, /*split_to_channels=*/!ti_codec);
            cfg.audio.woofer_volume = woo;
            cfg.audio.tweeters_volume = twe;
            cfg.audio.headphone_volume = hp;
            route_snap = cfg.audio.output_route;
        }
        request_hdmi_route(route_snap == "hdmi");
        bool hp_plugged = inputs.headphone_plugged();
        bool want_muted = (p <= 0);
        auto set_amp_vols = [&](int w, int t, int h, bool force_w, bool force_t, bool force_h) {
            if (ti_codec) {
                if (force_w || force_t) {
                    mixer.set_int("Woofer Analog Playback Volume", kTas5825mAnalogUnityReg, -1);
                    mixer.set_int("Tweeters Analog Playback Volume", kTas5825mAnalogUnityReg, -1);
                    mixer.set_int("Woofer Digital Playback Volume", kTas5825mDigitalUnityReg, -1);
                    mixer.set_int("Tweeters Digital Playback Volume", kTas5825mDigitalUnityReg, -1);
                }
                if (force_w || w != last_applied_woo) {
                    if (mixer.set_int("Woofer DSP Playback Volume", w, -1)) {
                        last_applied_woo = w;
                    }
                }
                if (force_t || t != last_applied_twe) {
                    if (mixer.set_int("Tweeters DSP Playback Volume", t, -1)) {
                        last_applied_twe = t;
                    }
                }
                if (force_h || h != last_applied_hp) {
                    int ti_hp = (h <= 0) ? 0 : std::clamp((h * 63 + 127) / 255, 1, 63);
                    if (mixer.set_int("Headphone HPA Volume", ti_hp, -1)) {
                        last_applied_hp = h;
                    }
                }
                return;
            }
            const int sy_ch = openstation::sy6045s_channel_reg_for_pct(sy_channel_reg.load(), p);
            if (force_w || force_t || last_applied_woo < 0 || sy_ch != last_applied_sy_ch) {
                mixer.set_int("Woofer Ch1 Playback Volume", sy_ch, -1);
                mixer.set_int("Woofer Ch2 Playback Volume", sy_ch, -1);
                mixer.set_int("Tweeters Ch1 Playback Volume", sy_ch, -1);
                mixer.set_int("Tweeters Ch2 Playback Volume", sy_ch, -1);
                last_applied_sy_ch = sy_ch;
            }
            if (force_w || w != last_applied_woo) {
                if (mixer.set_int("Woofer Master Playback Volume", w, -1)) {
                    last_applied_woo = w;
                }
            }
            if (force_t || t != last_applied_twe) {
                if (mixer.set_int("Tweeters Master Playback Volume", t, -1)) {
                    last_applied_twe = t;
                }
            }
            if (force_h || h != last_applied_hp) {
                if (mixer.set_int("Headphone DAC Playback Volume", h, -1)) {
                    last_applied_hp = h;
                }
            }
        };
        if (want_muted) {
            if (force_route_apply) {
                mixer.apply_output_route(route_snap, hp_plugged, true);
                last_applied_muted = true;
                has_last_mute_state = true;
            } else if (manage_route_switches && (force || !has_last_mute_state || !last_applied_muted)) {
                mixer.set_bool("Woofer Master Playback Switch", false);
                mixer.set_bool("Tweeters Master Playback Switch", false);
                mixer.set_bool("Headphone Headphone Switch", false);
                bool hpa_mute_cur = false;
                if (mixer.get_bool("Headphone HPA Mute Switch", hpa_mute_cur)) {
                    mixer.set_bool("Headphone HPA Mute Switch", true);
                }
                bool hdmi_mute_cur = false;
                if (route_snap == "hdmi" && mixer.get_bool("Audio hdmi-out mute", hdmi_mute_cur)) {
                    mixer.set_bool("Audio hdmi-out mute", true);
                }
                last_applied_muted = true;
                has_last_mute_state = true;
            } else if (!manage_route_switches) {
                last_applied_muted = true;
                has_last_mute_state = true;
            }
            set_amp_vols(woo, twe, hp, force, force, force);
        } else {
            set_amp_vols(woo, twe, hp, force, force, force);
            if (force_route_apply || (manage_route_switches && (!has_last_mute_state || last_applied_muted))) {
                mixer.apply_output_route(route_snap, hp_plugged, false);
                last_applied_muted = false;
                has_last_mute_state = true;
            } else if (!manage_route_switches) {
                last_applied_muted = false;
                has_last_mute_state = true;
            }
        }
        if (out_woo) *out_woo = woo;
        if (out_twe) *out_twe = twe;
        if (out_hp) *out_hp = hp;
    };

    auto reapply_current_volume_and_route = [&](bool force_vol = true, bool apply_route_now = true) {
        int cur_pct = 0;
        {
            std::lock_guard<std::mutex> lk(vol_apply_mu);
            cur_pct = volume_osd_pct.load();
            apply_curve_unlocked(cur_pct, force_vol, apply_route_now, apply_route_now);
        }
        if (apply_route_now) {
            std::string route_now;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                route_now = cfg.audio.output_route;
            }
            if (route_now != "hdmi") {
                push_hdmi_route_to_launcher(route_now, cur_pct, false);
            }
        }
    };

    auto reconcile_unlocked = [&]() {
        if (last_applied_woo < 0 || last_applied_twe < 0 || last_applied_hp < 0) {
            return;
        }
        int cur_pct = volume_osd_pct.load();
        int exp_woo = 3, exp_twe = 3, exp_hp = 0;
        std::string route_snap;
        const bool ti_codec = (mixer.codec_family() == "ti_tas5825");
        {
            std::lock_guard<std::mutex> clk(cfg_mu);
            compute_amp_curve(cur_pct, cfg.audio, exp_woo, exp_twe, exp_hp, /*split_to_channels=*/!ti_codec);
            cfg.audio.woofer_volume = exp_woo;
            cfg.audio.tweeters_volume = exp_twe;
            cfg.audio.headphone_volume = exp_hp;
            route_snap = cfg.audio.output_route;
        }
        const bool want_hdmi = (route_snap == "hdmi");
        request_hdmi_route(want_hdmi);
        bool hp_plugged = inputs.headphone_plugged();
        bool want_muted = (cur_pct <= 0);
        bool want_spk = !want_muted &&
                        (route_snap == "speakers" || route_snap == "both" ||
                         (route_snap == "auto" && !hp_plugged));
        bool want_hp = !want_muted &&
                       (route_snap == "headphones" || route_snap == "both" ||
                        (route_snap == "auto" && hp_plugged));
        const char* kWooVolCtrl = ti_codec ? "Woofer DSP Playback Volume" : "Woofer Master Playback Volume";
        const char* kTweVolCtrl = ti_codec ? "Tweeters DSP Playback Volume" : "Tweeters Master Playback Volume";
        const char* kHpVolCtrl = ti_codec ? "Headphone HPA Volume" : "Headphone DAC Playback Volume";
        const int exp_hw_hp = ti_codec
            ? ((exp_hp <= 0) ? 0 : std::clamp((exp_hp * 63 + 127) / 255, 1, 63))
            : exp_hp;

        long hw_w = -1, hw_t = -1, hw_h = -1;
        if (!mixer.get_int(kWooVolCtrl, hw_w) ||
            !mixer.get_int(kTweVolCtrl, hw_t) ||
            !mixer.get_int(kHpVolCtrl, hw_h)) {
            return;
        }
        bool sw_w = want_spk, sw_t = want_spk, sw_h = want_hp;
        if (!ti_codec) {
            mixer.get_bool("Woofer Master Playback Switch", sw_w);
            mixer.get_bool("Tweeters Master Playback Switch", sw_t);
            mixer.get_bool("Headphone Headphone Switch", sw_h);
        } else {
            bool hpa_muted = !want_hp;
            if (mixer.get_bool("Headphone HPA Mute Switch", hpa_muted)) {
                sw_h = !hpa_muted;
            }
        }
        bool hdmi_mute = !want_hdmi || want_muted;
        const bool has_hdmi_mute = mixer.get_bool("Audio hdmi-out mute", hdmi_mute);
        std::string loopback_source;
        const bool has_loopback = mixer.get_enum("Loopback tmdin lb source", loopback_source);
        const char* want_lb = openstation::loopback_source_for_revision(want_hdmi, mixer.hw_revision());
        const bool route_drift = (has_hdmi_mute && hdmi_mute != (!want_hdmi || want_muted)) ||
                                 (has_loopback && loopback_source != want_lb);
        bool ch_drift = false;
        const int sy_ch = openstation::sy6045s_channel_reg_for_pct(sy_channel_reg.load(), cur_pct);
        if (!ti_codec) {
            long cw1 = -1, ct1 = -1;
            if ((mixer.get_int("Woofer Ch1 Playback Volume", cw1) && cw1 != sy_ch) ||
                (mixer.get_int("Tweeters Ch1 Playback Volume", ct1) && ct1 != sy_ch)) {
                ch_drift = true;
            }
        }
        if (hw_w != exp_woo || hw_t != exp_twe || hw_h != exp_hw_hp ||
            sw_w != want_spk || sw_t != want_spk || sw_h != want_hp || route_drift || ch_drift) {
            static auto last_drift_log = std::chrono::steady_clock::time_point::min();
            const auto log_now = std::chrono::steady_clock::now();
            if (log_now - last_drift_log >= std::chrono::seconds(5)) {
                last_drift_log = log_now;
                LOGW("Audio", "Reconciling external ALSA drift (vol %ld/%ld/%ld -> %d/%d/%d, sw %d/%d/%d -> %d/%d/%d, route_drift=%d, ch_drift=%d)",
                     hw_w, hw_t, hw_h, exp_woo, exp_twe, exp_hw_hp,
                     sw_w ? 1 : 0, sw_t ? 1 : 0, sw_h ? 1 : 0,
                     want_spk ? 1 : 0, want_spk ? 1 : 0, want_hp ? 1 : 0,
                     route_drift ? 1 : 0, ch_drift ? 1 : 0);
            }
            if (!ti_codec) {
                mixer.set_int("Woofer Ch1 Playback Volume", sy_ch, -1);
                mixer.set_int("Woofer Ch2 Playback Volume", sy_ch, -1);
                mixer.set_int("Tweeters Ch1 Playback Volume", sy_ch, -1);
                mixer.set_int("Tweeters Ch2 Playback Volume", sy_ch, -1);
            } else {
                mixer.set_int("Woofer Analog Playback Volume", kTas5825mAnalogUnityReg, -1);
                mixer.set_int("Tweeters Analog Playback Volume", kTas5825mAnalogUnityReg, -1);
                mixer.set_int("Woofer Digital Playback Volume", kTas5825mDigitalUnityReg, -1);
                mixer.set_int("Tweeters Digital Playback Volume", kTas5825mDigitalUnityReg, -1);
            }
            mixer.set_int(kWooVolCtrl, exp_woo, -1);
            mixer.set_int(kTweVolCtrl, exp_twe, -1);
            mixer.set_int(kHpVolCtrl, exp_hw_hp, -1);
            mixer.apply_output_route(route_snap, hp_plugged, want_muted);
        }
        last_applied_woo = exp_woo;
        last_applied_twe = exp_twe;
        last_applied_hp = exp_hp;
        if (!ti_codec) last_applied_sy_ch = sy_ch;
        last_applied_muted = want_muted;
        has_last_mute_state = true;
    };

    auto reconcile_volume_if_drifted = [&]() {
        if (!mixer.is_open()) {
            const auto probe = openstation::hw::probe_live_asound();
            if (probe.has_hw_card() && mixer.init(-1)) {
                LOGI("AlsaMixer", "Hardware card '%s' (card %d) appeared; initializing mixer and routes",
                     mixer.card_id().c_str(), mixer.card_index());
                ensure_hardvol_passthrough_active(mixer);
                sy_channel_reg.store(openstation::sy6045s_channel_reg_for_volume_tables(
                    openstation::android_flat_volume_curve_active()));
                reapply_current_volume_and_route(true, true);
                return;
            }
        }
        std::lock_guard<std::mutex> lk(vol_apply_mu);
        reconcile_unlocked();
    };

    std::atomic<bool> ext_music_playing{false};
    auto update_led_music_playing = [&]() {
        bool ym_playing = false;
        {
            std::lock_guard<std::mutex> lk(music_mu);
            ym_playing = music_state.playing && !music_state.paused;
        }
        leds.set_music_playing(ym_playing || ext_music_playing.load());
        // Playback started by the launcher is a "first sound" too.
        if ((ym_playing || ext_music_playing.load()) && startup_ramp_trigger) startup_ramp_trigger();
    };

    auto push_eq_to_launcher = [&](const DaemonConfig& c) {
        if (!is_udp_port_bound(8086)) return;
        json::Value lcmd = json::Value::make_obj();
        lcmd["cmd"] = json::Value::make_str("eq");
        lcmd["preset"] = json::Value::make_str(c.audio.eq_preset);
        lcmd["bassBoost"] = json::Value::make_int(c.audio.bass_boost);
        json::Value bands = json::Value::make_arr();
        for (float g : c.audio.eq_bands) {
            bands.push(json::Value::make_num(g));
        }
        lcmd["bands"] = std::move(bands);
        send_udp_json(8086, lcmd.dump(-1));
    };

    auto push_style_sync_to_launcher = [&](const DaemonConfig& c) {
        if (!is_udp_port_bound(8086)) return;
        json::Value scmd = json::Value::make_obj();
        scmd["cmd"] = json::Value::make_str("style_sync");
        scmd["clockStyle"] = json::Value::make_str(c.led_screen.clock_style);
        scmd["visualizerStyle"] = json::Value::make_str(c.led_screen.visualizer_style);
        scmd["autoMusicVisualizer"] = json::Value::make_bool(c.led_screen.auto_music_visualizer);
        scmd["eqPreset"] = json::Value::make_str(c.audio.eq_preset);
        scmd["bassBoost"] = json::Value::make_int(c.audio.bass_boost);
        json::Value bands = json::Value::make_arr();
        for (float g : c.audio.eq_bands) {
            bands.push(json::Value::make_num(g));
        }
        scmd["eqBands"] = std::move(bands);
        std::string loc_city = !c.location.city.empty() ? c.location.city : c.location.resolved_city;
        scmd["locationCity"] = json::Value::make_str(loc_city);
        scmd["assistantName"] = json::Value::make_str(c.assistant.name);
        scmd["voiceName"] = json::Value::make_str(c.assistant.voice_name);
        send_udp_json(8086, scmd.dump(-1));
    };

    std::mutex last_weather_mu;
    json::Value last_weather_json = json::Value::make_obj();
    bool has_last_weather = false;
    auto trigger_weather_visuals = [&](const json::Value& w, bool show_visuals = true) {
        if (!w.get("ok") || !w.get("ok")->as_bool(false)) return;
        const json::Value* cur = w.get("current");
        if (!cur || !cur->is_obj()) cur = &w;

        int temp_i = 0;
        if (const auto* tn = cur->get("tempNum"); tn && tn->is_num()) {
            temp_i = static_cast<int>(std::lround(tn->as_double(0.0)));
        } else if (const auto* tc = cur->get("tempC"); tc && tc->is_str()) {
            temp_i = static_cast<int>(std::lround(std::atof(tc->as_str().c_str())));
        }
        std::string cond_code = cur->get("conditionCode") ? cur->get("conditionCode")->as_str("clear") : "clear";
        std::string cond_str = cur->get("condition") ? cur->get("condition")->as_str() : "";
        std::string city_str = w.get("city") ? w.get("city")->as_str() : "";

        json::Value flat = json::Value::make_obj();
        flat["ok"] = json::Value::make_bool(true);
        flat["city"] = json::Value::make_str(city_str);
        if (const auto* sc = w.get("country")) flat["country"] = *sc;
        if (const auto* sl = w.get("stationLocation")) flat["stationLocation"] = *sl;
        if (const auto* pv = w.get("provider")) flat["provider"] = *pv;
        flat["tempNum"] = json::Value::make_int(temp_i);
        flat["tempC"] = cur->get("tempC") ? *cur->get("tempC") : json::Value::make_str(std::to_string(temp_i));
        if (const auto* fln = cur->get("feelsLikeNum")) flat["feelsLikeNum"] = *fln;
        if (const auto* flc = cur->get("feelsLikeC")) flat["feelsLikeC"] = *flc;
        flat["conditionCode"] = json::Value::make_str(cond_code);
        flat["condition"] = json::Value::make_str(cond_str);
        if (const auto* hm = cur->get("humidityPct")) flat["humidityPct"] = *hm;
        if (const auto* wm = cur->get("windMs")) flat["windMs"] = *wm;
        if (const auto* fc = w.get("forecast")) flat["forecast"] = *fc;
        flat["current"] = *cur;
        flat["updatedEpoch"] = json::Value::make_int(static_cast<int64_t>(std::time(nullptr)));

        {
            std::lock_guard<std::mutex> lk(last_weather_mu);
            last_weather_json = flat;
            has_last_weather = true;
        }
        if (show_visuals) {
            leds.trigger_weather(temp_i, cond_code, 12000);
            json::Value u = flat;
            u["cmd"] = json::Value::make_str("weather_event");
            u["durationMs"] = json::Value::make_int(15000);
            send_udp_json(8086, u.dump(-1));
            if (http.ws_client_count() > 0) {
                json::Value ws_evt = json::Value::make_obj();
                ws_evt["type"] = json::Value::make_str("weather_event");
                ws_evt["data"] = flat;
                http.broadcast_ws_text(ws_evt.dump(-1));
            }
        }
    };

    std::mutex config_apply_mu;
    auto apply_hw_config = [&](const DaemonConfig& c, bool /*hp_plugged*/) {
        leds.update_config(c.led_ring, c.led_screen);
        leds.set_mic_muted(c.audio.mic_muted);

        mixer.set_bool("Woofer EQ Switch", c.audio.woofer_eq);
        mixer.set_bool("Woofer DRC Switch", c.audio.woofer_drc);
        mixer.set_bool("Tweeters EQ Switch", c.audio.tweeters_eq);
        mixer.set_bool("Tweeters DRC Switch", c.audio.tweeters_drc);
        mixer.set_int("PDM HCIC shift gain (~ 6dB * value)", c.audio.pdm_gain, 0);
        mixer.set_enum_idx("PDM Filter Mode", static_cast<unsigned int>(c.audio.pdm_filter));
        mixer.set_enum("Loopback Enable", c.audio.loopback_enable ? "Enable" : "Disable");
        reapply_current_volume_and_route(true, true);

        audio.update_config(c.audio);
        audio.set_mic_muted(c.audio.mic_muted);
        assistant.update_config(c.assistant);
        assistant.set_mic_muted(c.audio.mic_muted);
        assistant.set_mic_sensitivity(c.audio.mic_sensitivity);
        wyoming.update_config(c.wyoming);
        mdns.update_hostname(c.device_hostname);
        adb_mgr.update_config(c.network, c.device_hostname);
        mqtt.update_config(c.mqtt);
        zigbee.update_config(c.zigbee);
        ota.update_config(c.ota);

        push_eq_to_launcher(c);
        push_style_sync_to_launcher(c);
        plugins.sync_runtime_all();
        inputs.set_remote_assistant_double_enabled(c.input.remote_long != "push_to_talk");
    };

    // A real user change (ring, UI, API, remote) updates the persisted startup target; ramp steps do not.
    auto note_user_volume = [&](int pct, bool from_ramp) {
        if (from_ramp) return;
        const int clamped = std::clamp(pct, 0, 100);
        startup_ramp_cancel.store(true);
        startup_ramp_pending.store(false);
        if (startup_volume_target.exchange(clamped) != clamped) {
            write_text_file_atomic(kVolumeTargetPath, std::to_string(clamped) + "\n");
        }
    };

    auto set_android_volume_pct = [&](int pct,
                                      bool show_osd,
                                      int* out_woo = nullptr,
                                      int* out_twe = nullptr,
                                      int* out_hp = nullptr,
                                      bool from_ramp = false) {
        int clamped = std::clamp(pct, 0, 100);
        int prev = clamped;
        bool sent_udp = false;
        note_user_volume(clamped, from_ramp);
        {
            std::lock_guard<std::mutex> lk(vol_apply_mu);
            last_daemon_vol_cmd_ms.store(steady_ms_now());
            prev = volume_osd_pct.exchange(clamped);
            apply_curve_unlocked(clamped, true, true, false, out_woo, out_twe, out_hp);
            if (is_udp_port_bound(8086)) {
                json::Value vcmd = json::Value::make_obj();
                vcmd["cmd"] = json::Value::make_str("volume_set");
                vcmd["percent"] = json::Value::make_int(clamped);
                vcmd["showUi"] = json::Value::make_bool(false);
                vcmd["showOsd"] = json::Value::make_bool(show_osd);
                sent_udp = send_udp_json(8086, vcmd.dump(-1));
                last_daemon_vol_cmd_ms.store(steady_ms_now());
            }
        }
        if (show_osd) {
            leds.trigger_volume_osd(clamped);
        }
        if (!sent_udp) {
            int max_s = std::max(1, android_vol_max.load());
            int cur_step = (prev * max_s + 50) / 100;
            int tgt_step = (clamped * max_s + 50) / 100;
            int diff = tgt_step - cur_step;
            for (int s = 0; s < std::abs(diff); ++s) {
                uinput.send_key(diff > 0 ? 115 : 114);
            }
            last_daemon_vol_cmd_ms.store(steady_ms_now());
        }
        return clamped;
    };

    auto step_android_volume_pct = [&](int delta_pct,
                                       bool show_osd,
                                       int* out_woo = nullptr,
                                       int* out_twe = nullptr,
                                       int* out_hp = nullptr) {
        int clamped = 0;
        int prev = 0;
        bool sent_udp = false;
        {
            std::lock_guard<std::mutex> lk(vol_apply_mu);
            last_daemon_vol_cmd_ms.store(steady_ms_now());
            prev = volume_osd_pct.load();
            clamped = std::clamp(prev + delta_pct, 0, 100);
            volume_osd_pct.store(clamped);
            apply_curve_unlocked(clamped, true, true, false, out_woo, out_twe, out_hp);
            if (is_udp_port_bound(8086)) {
                json::Value vcmd = json::Value::make_obj();
                vcmd["cmd"] = json::Value::make_str("volume_set");
                vcmd["percent"] = json::Value::make_int(clamped);
                vcmd["showUi"] = json::Value::make_bool(false);
                vcmd["showOsd"] = json::Value::make_bool(show_osd);
                sent_udp = send_udp_json(8086, vcmd.dump(-1));
                last_daemon_vol_cmd_ms.store(steady_ms_now());
            }
        }
        note_user_volume(clamped, false);
        if (show_osd) {
            leds.trigger_volume_osd(clamped);
        }
        if (!sent_udp) {
            int max_s = std::max(1, android_vol_max.load());
            int cur_step = (prev * max_s + 50) / 100;
            int tgt_step = (clamped * max_s + 50) / 100;
            int diff = tgt_step - cur_step;
            for (int s = 0; s < std::abs(diff); ++s) {
                uinput.send_key(diff > 0 ? 115 : 114);
            }
            last_daemon_vol_cmd_ms.store(steady_ms_now());
        }
        return clamped;
    };

    // Smooth start: the daemon comes up at audio.startup_volume and ramps to the
    // remembered target on the first sound (TTS, chime or launcher playback).
    auto maybe_start_startup_ramp = [&]() {
        if (!startup_ramp_pending.exchange(false)) return;
        const int target = openstation::startup_boot_target(startup_volume_target.load(), startup_max_pct.load());
        const int from = volume_osd_pct.load();
        if (target <= from) return;
        std::lock_guard<std::mutex> rlk(startup_ramp_mu);
        if (startup_ramp_thread.joinable()) {
            startup_ramp_cancel.store(true);
            startup_ramp_thread.join();
        }
        startup_ramp_cancel.store(false);
        LOGI("Audio", "Startup ramp %d%% -> %d%%", from, target);
        startup_ramp_thread = std::thread([&, target, from]() {
            const int span = target - from;
            const int step = std::max(1, (span + 19) / 20); // ~20 steps over ~0.9 s
            for (int v = from + step; v < target && !g_stop.load(); v += step) {
                if (startup_ramp_cancel.load()) break;
                set_android_volume_pct(v, false, nullptr, nullptr, nullptr, /*from_ramp=*/true);
                std::this_thread::sleep_for(std::chrono::milliseconds(45));
            }
            if (!startup_ramp_cancel.load() && !g_stop.load()) {
                set_android_volume_pct(target, false, nullptr, nullptr, nullptr, /*from_ramp=*/true);
            }
            LOGI("Audio", "Startup ramp %s at %d%%", startup_ramp_cancel.load() ? "cancelled" : "done",
                 volume_osd_pct.load());
        });
    };
    startup_ramp_trigger = maybe_start_startup_ramp;
    audio.set_first_sound_cb(maybe_start_startup_ramp);
    {
        double uptime_s = -1.0;
        if (FILE* uf = fopen("/proc/uptime", "r")) {
            if (fscanf(uf, "%lf", &uptime_s) != 1) uptime_s = -1.0;
            fclose(uf);
        }
        const bool cold_boot = openstation::is_cold_boot(uptime_s);
        startup_max_pct.store(openstation::startup_cap_pct(cold_boot, cfg.audio.startup_max_volume));
        const int last = startup_volume_target.load();
        const int target = openstation::startup_boot_target(last, startup_max_pct.load());
        const int start = std::clamp(cfg.audio.startup_volume, 0, 100);
        if (start < target) {
            startup_ramp_pending.store(true);
            set_android_volume_pct(start, false, nullptr, nullptr, nullptr, /*from_ramp=*/true);
            LOGI("Audio", "Startup volume %d%%, will ramp to %d%% on first sound (last %d%%, power-on cap %d%%, uptime %.0fs)",
                 start, target, last, startup_max_pct.load(), uptime_s);
        } else if (target != volume_osd_pct.load()) {
            // No ramp needed: still pin the volume explicitly so Android's restored value is not kept.
            set_android_volume_pct(target, false, nullptr, nullptr, nullptr, /*from_ramp=*/true);
            LOGI("Audio", "Startup volume %d%% (last %d%%, power-on cap %d%%)", target, last, startup_max_pct.load());
        }
    }

    std::atomic<bool> remote_voice_available{false};
    std::atomic<int64_t> remote_voice_stop_deadline{0};
    std::thread remote_voice_thread([&]() {
        int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(8092);
        if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            LOGW("RemoteVoice", "Cannot bind local audio receiver: %s", strerror(errno));
            ::close(fd);
            return;
        }
        remote_voice_available.store(true);
        while (!g_stop.load()) {
            const int64_t deadline = remote_voice_stop_deadline.load();
            if (deadline > 0 && steady_ms_now() >= deadline) {
                remote_voice_stop_deadline.store(0);
                assistant.end_remote_turn(true);
            }
            pollfd pfd{fd, POLLIN, 0};
            if (poll(&pfd, 1, 250) <= 0 || !(pfd.revents & POLLIN)) continue;
            unsigned char buf[4096];
            const ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n == 3 && memcmp(buf, "END", 3) == 0) { remote_voice_stop_deadline.store(0); assistant.end_remote_turn(); }
            else if (n == 3 && memcmp(buf, "ERR", 3) == 0) { remote_voice_stop_deadline.store(0); assistant.end_remote_turn(true); }
            else if (n > 4 && n < 40 && memcmp(buf, "STS:", 4) == 0) {
                std::string status(reinterpret_cast<char*>(buf + 4), static_cast<size_t>(n - 4));
                if (std::all_of(status.begin(), status.end(), [](unsigned char c) { return std::islower(c) || c == '_'; }))
                    LOGI("RemoteVoice", "State %s", status.c_str());
            }
            else if (n > 4 && (n - 4) % 2 == 0 && memcmp(buf, "PCM:", 4) == 0) {
                std::vector<int16_t> samples(static_cast<size_t>((n - 4) / 2));
                memcpy(samples.data(), buf + 4, static_cast<size_t>(n - 4));
                assistant.feed_remote_audio_16k(samples.data(), samples.size());
            }
        }
        remote_voice_available.store(false);
        ::close(fd);
    });
    std::atomic<bool> remote_voice_held{false};
    std::atomic<bool> mic_muted_by_assistant{false};
    std::mutex alert_cb_mu;
    std::function<bool()> try_stop_ringing_alert_cb;
    auto invoke_try_stop_ringing_alert = [&]() -> bool {
        std::function<bool()> cb;
        {
            std::lock_guard<std::mutex> lk(alert_cb_mu);
            cb = try_stop_ringing_alert_cb;
        }
        return cb ? cb() : false;
    };
    auto send_music_action = [&](const char* ym_action, const char* fallback_key) {
        bool ym_active = false;
        {
            std::lock_guard<std::mutex> lk(music_mu);
            ym_active = music_state.playing || music_state.paused;
        }
        if (ym_active && is_udp_port_bound(8086)) {
            json::Value mcmd = json::Value::make_obj();
            mcmd["cmd"] = json::Value::make_str("music_action");
            mcmd["action"] = json::Value::make_str(ym_action);
            if (send_udp_json(8086, mcmd.dump(-1))) return;
        }
        uinput.send_android_action(fallback_key);
    };
    auto toggle_mic_mute_state = [&](bool by_assistant, const bool* explicit_state = nullptr) -> bool {
        DaemonConfig next_c;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            cfg.audio.mic_muted = explicit_state ? *explicit_state : !cfg.audio.mic_muted;
            cfg.sanitize_and_validate();
            next_c = cfg;
        }
        mic_muted_by_assistant.store(next_c.audio.mic_muted && by_assistant);
        audio.set_mic_muted(next_c.audio.mic_muted);
        assistant.set_mic_muted(next_c.audio.mic_muted);
        leds.set_mic_muted(next_c.audio.mic_muted);
        save_cfg(next_c);
        return next_c.audio.mic_muted;
    };
    auto execute_input_action = [&](const std::string& act, DaemonConfig& c) {
        if (act == "none" || act.empty()) return;
        if (act == "stop_alarm") {
            if (invoke_try_stop_ringing_alert()) {
                leds.trigger_flash(0, 212, 255, 350);
                leds.trigger_screen_text("СТОП", 0, 220, 255, 2000);
            }
            return;
        }
        if (act == "assistant") {
            if (c.audio.mic_muted) {
                if (mic_muted_by_assistant.load()) {
                    toggle_mic_mute_state(false);
                    c.audio.mic_muted = false;
                    leds.trigger_screen_text("МИКР: ВКЛ", 0, 230, 255, 2200);
                } else {
                    audio.play_error_chime();
                    leds.trigger_flash(255, 32, 32, 450);
                    leds.trigger_screen_text("МИКРОФОН ВЫКЛ", 255, 80, 80, 2600);
                    return;
                }
            }
            if (c.assistant.uses_live_assistant()) {
                assistant.toggle_session();
            } else if (c.wyoming.enabled) {
                if (wyoming.is_streaming()) wyoming.stop_session();
                else wyoming.trigger_button_session(6000);
            }
        } else if (act == "wyoming") {
            if (wyoming.is_streaming()) wyoming.stop_session();
            else wyoming.trigger_button_session(6000);
        } else if (act == "play_pause") {
            send_music_action("PLAY_PAUSE", "play_pause");
            leds.trigger_flash(0, 212, 255, 220);
        } else if (act == "next") {
            send_music_action("NEXT", "next");
            leds.trigger_flash(0, 212, 255, 200);
        } else if (act == "prev") {
            send_music_action("PREV", "prev");
            leds.trigger_flash(0, 212, 255, 200);
        } else if (act == "mic_mute") {
            bool muted_now = toggle_mic_mute_state(false);
            leds.trigger_screen_text(muted_now ? "МИКР: ВЫКЛ" : "МИКР: ВКЛ",
                                     muted_now ? 255 : 0, muted_now ? 70 : 225, muted_now ? 70 : 255, 2200);
            LOGI("Main", "Input mic mute toggled -> %s", muted_now ? "MUTED" : "LIVE");
        } else if (act == "led_cycle") {
            static const char* kModes[] = {"rainbow", "solid", "breathe", "spinner", "music", "off"};
            DaemonConfig next_c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                int next_i = 0;
                for (int i = 0; i < 6; ++i) {
                    if (cfg.led_ring.mode == kModes[i]) { next_i = (i + 1) % 6; break; }
                }
                cfg.led_ring.mode = kModes[next_i];
                next_c = cfg;
            }
            leds.update_config(next_c.led_ring, next_c.led_screen);
            leds.trigger_flash(124, 58, 237, 250);
            save_cfg(next_c);
        } else if (act == "bt_toggle") {
            toggle_bluetooth_mode();
        } else if (act == "launcher") {
            trigger_go_home();
        } else if (act == "vol_up") {
            step_android_volume_pct(6, true);
        } else if (act == "vol_down") {
            step_android_volume_pct(-6, true);
        }
    };
    // Remote voice key while the OpenStation keyboard is on screen: dictate into the text field
    // instead of starting the assistant (the keyboard owns the dictation state and the field).
    auto toggle_keyboard_dictation = [&]() -> bool {
        if (!dictation.keyboard_shown() || !is_udp_port_bound(8085)) return false;
        json::Value cmd = json::Value::make_obj();
        cmd["cmd"] = json::Value::make_str("dictation_toggle");
        if (!send_udp_json(8085, cmd.dump(-1))) return false;
        LOGI("Dictation", "Remote voice key -> keyboard dictation");
        return true;
    };
    inputs.start([&](HwEventType ev) {
        DaemonConfig c;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            c = cfg;
        }
        const bool is_passive_ev =
            (ev == HwEventType::RotaryUp || ev == HwEventType::RotaryDown ||
             ev == HwEventType::JackPlugged || ev == HwEventType::JackUnplugged ||
             ev == HwEventType::RemoteAssistantRelease);
        if (!is_passive_ev && invoke_try_stop_ringing_alert()) {
            leds.trigger_flash(0, 212, 255, 400);
            leds.trigger_screen_text("СТОП", 0, 220, 255, 2200);
            LOGI("Main", "Stopped ringing timer/alarm via hardware/remote button");
            return;
        }
        switch (ev) {
            case HwEventType::RotaryUp:
            case HwEventType::RotaryDown: {
                bool up = (ev == HwEventType::RotaryUp);
                if (c.input.rotary_invert) up = !up;
                int steps = std::max(1, std::min(5, c.input.rotary_step));
                int max_steps = std::max(1, android_vol_max.load());
                int delta_pct = std::max(1, (100 * steps + max_steps / 2) / max_steps);
                int v = 0;
                bool sent_udp = false;
                {
                    std::lock_guard<std::mutex> lk(vol_apply_mu);
                    last_daemon_vol_cmd_ms.store(steady_ms_now());
                    v = std::clamp(volume_osd_pct.load() + (up ? delta_pct : -delta_pct), 0, 100);
                    volume_osd_pct.store(v);
                    apply_curve_unlocked(v, false, true, false);
                    if (is_udp_port_bound(8086)) {
                        json::Value vcmd = json::Value::make_obj();
                        vcmd["cmd"] = json::Value::make_str("volume_step");
                        vcmd["dir"] = json::Value::make_int(up ? 1 : -1);
                        vcmd["steps"] = json::Value::make_int(steps);
                        vcmd["percent"] = json::Value::make_int(v);
                        vcmd["showUi"] = json::Value::make_bool(false);
                        vcmd["showOsd"] = json::Value::make_bool(true);
                        sent_udp = send_udp_json(8086, vcmd.dump(-1));
                        last_daemon_vol_cmd_ms.store(steady_ms_now());
                    }
                }
                note_user_volume(v, false);
                leds.trigger_volume_osd(v);
                if (!sent_udp) {
                    for (int s = 0; s < steps; ++s) {
                        uinput.send_key(up ? 115 : 114); // KEY_VOLUMEUP / KEY_VOLUMEDOWN
                    }
                    last_daemon_vol_cmd_ms.store(steady_ms_now());
                }
                break;
            }
            case HwEventType::MuteToggle: {
                const bool muted_now = toggle_mic_mute_state(false);
                leds.trigger_screen_text(muted_now ? "МИКР: ВЫКЛ" : "МИКР: ВКЛ",
                                         muted_now ? 255 : 0, muted_now ? 70 : 225, muted_now ? 70 : 255, 2200);
                LOGI("Main", "Mic mute toggled -> %s", muted_now ? "MUTED" : "LIVE");
                break;
            }
            case HwEventType::MuteOn:
            case HwEventType::MuteOff: {
                const bool want_muted = (ev == HwEventType::MuteOn);
                const bool muted_now = toggle_mic_mute_state(false, &want_muted);
                leds.trigger_screen_text(muted_now ? "МИКР: ВЫКЛ" : "МИКР: ВКЛ",
                                         muted_now ? 255 : 0, muted_now ? 70 : 225, muted_now ? 70 : 255, 2200);
                LOGI("Main", "Physical Mute switch -> %s", muted_now ? "MUTED" : "LIVE");
                break;
            }
            case HwEventType::MuteSyncOn:
            case HwEventType::MuteSyncOff: {
                const bool want_muted = (ev == HwEventType::MuteSyncOn);
                bool cur_muted = false;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cur_muted = cfg.audio.mic_muted;
                }
                if (cur_muted != want_muted) {
                    toggle_mic_mute_state(false, &want_muted);
                    LOGI("Main", "Initial physical Mute switch sync -> %s", want_muted ? "MUTED" : "LIVE");
                }
                break;
            }
            case HwEventType::BluetoothToggle: {
                LOGI("Main", "Hardware Mute button 5-tap -> toggling Bluetooth (A2DP Sink)!");
                toggle_bluetooth_mode();
                break;
            }
            case HwEventType::ActionShort:
            case HwEventType::ActionLong: {
                const std::string& act = (ev == HwEventType::ActionShort)
                                             ? c.input.action_short
                                             : c.input.action_long;
                execute_input_action(act, c);
                break;
            }
            case HwEventType::HomePress: {
                trigger_go_home();
                leds.trigger_flash(0, 212, 255, 220);
                break;
            }
            case HwEventType::RemoteAssistantDown: {
                if (c.input.remote_long == "push_to_talk" && !remote_voice_held.load() &&
                    toggle_keyboard_dictation()) {
                    break;
                }
                if (c.input.remote_long == "push_to_talk" && !remote_voice_held.load()) {
                    if (c.assistant.uses_live_assistant() && remote_voice_available.load() &&
                        ensure_launcher_service_udp(8086) && assistant.begin_remote_turn()) {
                        json::Value cmd = json::Value::make_obj();
                        cmd["cmd"] = json::Value::make_str("remote_voice_start");
                        if (send_udp_json(8086, cmd.dump(-1))) { remote_voice_stop_deadline.store(0); remote_voice_held.store(true); }
                        else assistant.end_remote_turn(true);
                    } else {
                        leds.trigger_screen_text("ПУЛЬТ: НЕТ МИКРОФОНА", 255, 80, 80, 3000);
                    }
                }
                break;
            }
            case HwEventType::RemoteAssistant: {
                if (c.input.remote_long == "push_to_talk" || remote_voice_held.load()) break;
                if (toggle_keyboard_dictation()) break;
                execute_input_action(c.input.remote_short, c);
                break;
            }
            case HwEventType::RemoteAssistantDouble: {
                if (c.input.remote_long == "push_to_talk" || remote_voice_held.load()) break;
                execute_input_action(c.input.remote_double, c);
                break;
            }
            case HwEventType::RemoteAssistantLong: {
                if (c.input.remote_long != "push_to_talk") {
                    execute_input_action(c.input.remote_long, c);
                }
                break;
            }
            case HwEventType::RemoteLeftLong: {
                execute_input_action(c.input.remote_left_long, c);
                break;
            }
            case HwEventType::RemoteRightLong: {
                execute_input_action(c.input.remote_right_long, c);
                break;
            }
            case HwEventType::RemoteBackLong: {
                execute_input_action(c.input.remote_back_long, c);
                break;
            }
            case HwEventType::RemotePlayDouble: {
                execute_input_action(c.input.remote_play_double, c);
                break;
            }
            case HwEventType::RemotePower: {
                handle_remote_power_toggle(false);
                break;
            }
            case HwEventType::RemoteCecPower: {
                handle_remote_power_toggle(true);
                break;
            }
            case HwEventType::RemoteAssistantRelease: {
                if (remote_voice_held.exchange(false)) {
                    remote_voice_stop_deadline.store(steady_ms_now() + 1500);
                    json::Value cmd = json::Value::make_obj();
                    cmd["cmd"] = json::Value::make_str("remote_voice_stop");
                    if (!send_udp_json(8086, cmd.dump(-1))) assistant.end_remote_turn(true);
                }
                break;
            }
            case HwEventType::JackPlugged:
            case HwEventType::JackUnplugged: {
                reapply_current_volume_and_route(true, c.audio.output_route == "auto");
                break;
            }
        }
    });

    // Apply loaded hardware configuration right away (snapshot: input/geo threads may already mutate cfg)
    {
        std::lock_guard<std::mutex> apply_lk(config_apply_mu);
        DaemonConfig boot_cfg;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            boot_cfg = cfg;
        }
        apply_hw_config(boot_cfg, inputs.headphone_plugged());
        if (!file_exists_plain(kDspRestoredPath)) {
            std::lock_guard<std::mutex> vol_lk(vol_apply_mu);
            if (mixer.reload_amp_defaults()) {
                mixer.set_bool("Woofer EQ Switch", boot_cfg.audio.woofer_eq);
                mixer.set_bool("Tweeters EQ Switch", boot_cfg.audio.tweeters_eq);
                mixer.set_bool("Woofer DRC Switch", true);
                mixer.set_bool("Tweeters DRC Switch", true);
                LOGI("Audio", "Restored stock SY6045S amplifier defaults on v%s upgrade", kFirmwareVersion);
            }
            write_text_file_atomic(kDspRestoredPath, "1\n");
        }
    }

    // Start the optional stock Yandex spotter bridges (glibc chroot helpers) on the active web port.
    // Both are no-ops when the corresponding script is absent.
    {
        int spotter_port = 8080;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            spotter_port = cfg.web_port;
        }
        const std::string port_str = std::to_string(spotter_port);
        for (const char* script : {"/data/local/spotter-root/run_spotter.sh",
                                   "/data/local/spotter-root/run_spotter_yandex.sh"}) {
            std::string cmd = "if [ -x " + std::string(script) +
                              " ]; then exec /system/bin/sh " + std::string(script) + " " + port_str + "; fi";
            spawn_detached({"/system/bin/sh", "-c", cmd});
        }
    }
    std::thread geo_thread([&]() {
        bool need_geo = false;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            int64_t age = static_cast<int64_t>(std::time(nullptr)) - cfg.location.resolved_epoch;
            need_geo = cfg.location.auto_detect &&
                       (cfg.location.resolved_city.empty() || age < 0 || age > 21600);
        }
        if (!need_geo) return;
        for (int i = 0; i < 10 && !g_stop.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        for (int attempt = 0; attempt < 3 && !g_stop.load(); ++attempt) {
            GeoLocationResult geo = detect_location_by_ip(&g_stop);
            if (geo.ok && !geo.city.empty()) {
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cfg.location.resolved_city = geo.city;
                    cfg.location.resolved_country = geo.country;
                    cfg.location.resolved_epoch = static_cast<int64_t>(std::time(nullptr));
                    if (cfg.location.city.empty()) {
                        cfg.location.lat = geo.lat;
                        cfg.location.lon = geo.lon;
                    }
                    cfg.sanitize_and_validate();
                    c = cfg;
                }
                save_cfg(c);
                push_style_sync_to_launcher(c);
                LOGI("Location", "Auto-detected station city: %s (%s, %.3f, %.3f)",
                     geo.city.c_str(), geo.country.c_str(), geo.lat, geo.lon);
                return;
            }
            for (int w = 0; w < 25 && !g_stop.load(); ++w) {
                std::this_thread::sleep_for(std::chrono::milliseconds(160));
            }
        }
    });

    std::thread timezone_thread([&]() {
        using Clock = std::chrono::steady_clock;
        auto next_check = Clock::now();
        bool previously_auto = false;
        int retry_seconds = 30;
        while (!g_stop.load()) {
            ShellResult setting = run_argv_with_timeout(
                {"/system/bin/settings", "get", "global", "auto_time_zone"}, 4, 64);
            const bool automatic = setting.exit_code == 0 && trim_ws_copy(setting.output) == "1";
            if (automatic && !previously_auto) {
                next_check = Clock::now();
                retry_seconds = 30;
            }
            previously_auto = automatic;
            if (automatic && Clock::now() >= next_check) {
                // Retry later after network, provider or system-service errors.
                next_check = Clock::now() + std::chrono::seconds(retry_seconds);
                retry_seconds = std::min(retry_seconds * 2, 900);
                const std::string zone = detect_timezone_by_ip(&g_stop);
                if (!g_stop.load() && timezone_available(zone)) {
                    // Respect a manual change made while the network request was in flight.
                    setting = run_argv_with_timeout(
                        {"/system/bin/settings", "get", "global", "auto_time_zone"}, 4, 64);
                    if (setting.exit_code == 0 && trim_ws_copy(setting.output) == "1") {
                        char current[PROP_VALUE_MAX]{};
                        __system_property_get("persist.sys.timezone", current);
                        if (zone == current) {
                            retry_seconds = 30;
                            next_check = Clock::now() + std::chrono::hours(6);
                        } else {
                            ShellResult applied = run_argv_with_timeout(
                                {"/system/bin/cmd", "alarm", "set-timezone", zone}, 5, 256);
                            __system_property_get("persist.sys.timezone", current);
                            if (applied.exit_code == 0 && zone == current) {
                                LOGI("Timezone", "Automatically selected %s", zone.c_str());
                                retry_seconds = 30;
                                next_check = Clock::now() + std::chrono::hours(6);
                            } else {
                                LOGW("Timezone", "Could not apply detected timezone");
                            }
                        }
                    }
                }
            }
            for (int i = 0; i < 30 && !g_stop.load(); ++i)
                std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    });

    // --- Wall-clock alarms & repeating timer alerts; ticked from the main loop below ---
    struct RingingAlarm {
        int id = 0;
        std::string label, time, sound;
        std::chrono::steady_clock::time_point started{}, next_beep{};
        bool is_timer = false;
    };
    struct SnoozedAlarm {
        AlarmEntry alarm;
        time_t fire_epoch = 0;
    };
    std::mutex alarm_mu;
    bool alarm_ringing = false;
    RingingAlarm ringing_alarm;
    std::vector<SnoozedAlarm> snoozed_alarms; // in-memory only
    int64_t last_alarm_minute = -1;

    auto ringing_alarm_json = [&]() -> json::Value {
        std::lock_guard<std::mutex> lk(alarm_mu);
        if (!alarm_ringing) return json::Value::make_null();
        json::Value o = json::Value::make_obj();
        o["id"] = json::Value::make_int(ringing_alarm.id);
        o["label"] = json::Value::make_str(ringing_alarm.label);
        o["time"] = json::Value::make_str(ringing_alarm.time);
        o["sound"] = json::Value::make_str(ringing_alarm.sound);
        o["isTimer"] = json::Value::make_bool(ringing_alarm.is_timer);
        o["ringingSec"] = json::Value::make_int(std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - ringing_alarm.started).count());
        return o;
    };

    timers.start([&](const TimerEntry& t) {
        auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(alarm_mu);
            alarm_ringing = true;
            ringing_alarm = RingingAlarm{t.id, t.label, "", "chime", now, now + std::chrono::seconds(3), true};
        }
        LOGI("Timer", "Timer #%d (%s) fired -> repeating alert active", t.id, t.label.c_str());
        leds.trigger_flash(255, 140, 0, 2200);
        leds.trigger_screen_text("ТАЙМЕР: " + t.label, 255, 165, 0, 6000);
        audio.play_timer_alarm();
        if (http.ws_client_count() > 0) {
            json::Value evt = json::Value::make_obj();
            evt["type"] = json::Value::make_str("timer_fired");
            evt["id"] = json::Value::make_int(t.id);
            evt["label"] = json::Value::make_str(t.label);
            evt["totalSec"] = json::Value::make_int(t.total_sec);
            http.broadcast_ws_text(evt.dump(-1));
        }
    });

    auto fire_alarm = [&](const AlarmEntry& a) {
        auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(alarm_mu);
            alarm_ringing = true;
            ringing_alarm = RingingAlarm{a.id, a.label, a.time, a.sound, now, now + std::chrono::seconds(4), false};
        }
        LOGI("Alarm", "Alarm %d (%s) fired: %s", a.id, a.time.c_str(), a.label.c_str());
        leds.trigger_flash(255, 140, 0, 2200);
        leds.trigger_screen_text("БУДИЛЬНИК " + a.time + (a.label.empty() ? "" : " " + a.label), 255, 165, 0, 8000);
        audio.play_timer_alarm();
        if (a.sound == "wave" || a.sound == "calm") {
            json::Value p = json::Value::make_obj();
            p["cmd"] = json::Value::make_str("play_my_wave");
            p["mood"] = json::Value::make_str(a.sound == "calm" ? "calm" : "any");
            p["openUi"] = json::Value::make_bool(false);
            std::string payload = p.dump(-1);
            if (is_udp_port_bound(8086)) {
                send_udp_json(8086, payload);
            } else {
                std::thread([payload]() {
                    if (ensure_launcher_service_udp(8086)) {
                        send_udp_json(8086, payload);
                    }
                }).detach();
            }
        }
        if (http.ws_client_count() > 0) {
            json::Value evt = json::Value::make_obj();
            evt["type"] = json::Value::make_str("alarm_fired");
            evt["id"] = json::Value::make_int(a.id);
            evt["label"] = json::Value::make_str(a.label);
            evt["time"] = json::Value::make_str(a.time);
            http.broadcast_ws_text(evt.dump(-1));
        }
    };

    // Stops the ringing alarm or timer; returns it via out param (false if nothing was ringing).
    auto stop_ringing_alarm = [&](RingingAlarm& out) -> bool {
        {
            std::lock_guard<std::mutex> lk(alarm_mu);
            if (!alarm_ringing) return false;
            alarm_ringing = false;
            out = ringing_alarm;
        }
        audio.clear_playback_queue();
        if (!out.is_timer && (out.sound == "wave" || out.sound == "calm")) {
            json::Value p = json::Value::make_obj();
            p["cmd"] = json::Value::make_str("music_action");
            p["action"] = json::Value::make_str("PAUSE");
            send_udp_json(8086, p.dump(-1));
        }
        return true;
    };
    {
        std::lock_guard<std::mutex> lk(alert_cb_mu);
        try_stop_ringing_alert_cb = [&]() -> bool {
            RingingAlarm stopped;
            return stop_ringing_alarm(stopped);
        };
    }

    auto alarm_tick = [&]() {
        auto steady_now = std::chrono::steady_clock::now();
        bool beep_now = false;
        bool is_timer_now = false;
        std::string timer_lbl;
        {
            // Repeating chime until stopped (timers every 3s, chime alarms every 4s); auto-stop after 10 min.
            std::lock_guard<std::mutex> lk(alarm_mu);
            if (alarm_ringing) {
                if (steady_now - ringing_alarm.started >= std::chrono::minutes(10)) {
                    alarm_ringing = false;
                } else if ((ringing_alarm.is_timer || ringing_alarm.sound == "chime") &&
                           steady_now >= ringing_alarm.next_beep) {
                    const int gap_sec = ringing_alarm.is_timer ? 3 : 4;
                    ringing_alarm.next_beep = steady_now + std::chrono::seconds(gap_sec);
                    beep_now = true;
                    is_timer_now = ringing_alarm.is_timer;
                    timer_lbl = ringing_alarm.label;
                }
                if (beep_now) {
                    audio.play_timer_alarm();
                    if (is_timer_now) {
                        leds.trigger_flash(255, 140, 0, 1600);
                        leds.trigger_screen_text("ТАЙМЕР: " + (timer_lbl.empty() ? std::string("ВРЕМЯ!") : timer_lbl),
                                                 255, 165, 0, 2600);
                    }
                }
                return;
            }
        }
        time_t now = std::time(nullptr);
        {
            AlarmEntry due;
            bool has_due = false;
            {
                std::lock_guard<std::mutex> lk(alarm_mu);
                for (auto it = snoozed_alarms.begin(); it != snoozed_alarms.end(); ++it) {
                    if (now >= it->fire_epoch) {
                        due = it->alarm;
                        has_due = true;
                        snoozed_alarms.erase(it);
                        break;
                    }
                }
            }
            if (has_due) {
                fire_alarm(due);
                return;
            }
        }
        int64_t minute = static_cast<int64_t>(now) / 60;
        if (minute == last_alarm_minute) return;
        last_alarm_minute = minute;
        struct tm lt {};
        localtime_r(&now, &lt);
        char hhmm[8];
        snprintf(hhmm, sizeof(hhmm), "%02d:%02d", lt.tm_hour, lt.tm_min);
        int dow = (lt.tm_wday + 6) % 7; // Mon=0..Sun=6
        AlarmEntry due;
        bool has_due = false;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            for (const auto& a : cfg.alarms) {
                if (!a.enabled || a.time != hhmm) continue;
                bool one_shot = std::none_of(a.days.begin(), a.days.end(), [](bool b) { return b; });
                if (!one_shot && !a.days[dow]) continue;
                due = a;
                has_due = true;
                break;
            }
        }
        if (!has_due) return;
        const bool due_one_shot = std::none_of(due.days.begin(), due.days.end(), [](bool b) { return b; });
        if (due_one_shot) {
            std::lock_guard<std::mutex> apply_lk(config_apply_mu);
            DaemonConfig c;
            bool disabled_one_shot = false;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                for (auto& a : cfg.alarms) {
                    if (a.id == due.id && a.enabled &&
                        std::none_of(a.days.begin(), a.days.end(), [](bool b) { return b; })) {
                        a.enabled = false;
                        disabled_one_shot = true;
                        break;
                    }
                }
                c = cfg;
            }
            if (disabled_one_shot) save_cfg(c);
        }
        fire_alarm(due);
    };

    auto list_apps_json_arr = [&]() -> json::Value {
        using json::Value;
        Value cached_copy = Value::make_arr();
        {
            std::lock_guard<std::mutex> lk(apps_mu);
            if (apps_cache.is_arr() && !apps_cache.arr_val.empty()) {
                cached_copy = apps_cache;
            }
        }
        if (cached_copy.arr_val.empty()) {
            std::string raw = run_cmd_capture("pm list packages -3");
            size_t p = 0;
            while (p < raw.size()) {
                size_t nl = raw.find('\n', p);
                if (nl == std::string::npos) nl = raw.size();
                std::string line = raw.substr(p, nl - p);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.rfind("package:", 0) == 0) {
                    std::string pkg = line.substr(8);
                    Value item = Value::make_obj();
                    item["package"] = Value::make_str(pkg);
                    item["label"] = Value::make_str(pkg);
                    cached_copy.push(std::move(item));
                }
                p = nl + 1;
            }
        }
        return openstation::merge_forced_station_apps(cached_copy);
    };

    auto launch_market_activity = [&]() {
        json::Value payload = json::Value::make_obj();
        payload["cmd"] = json::Value::make_str("launch_market");
        send_udp_json(8086, payload.dump(-1));
        if (!is_udp_port_bound(8086)) {
            spawn_detached({"/system/bin/am", "start", "-n", "com.openstation.launcher/.MarketActivity"});
        }
        leds.trigger_task_icon("apps", 76, 214, 255, 5200);
    };

    auto launch_music_activity = [&]() {
        json::Value payload = json::Value::make_obj();
        payload["cmd"] = json::Value::make_str("launch_music");
        send_udp_json(8086, payload.dump(-1));
        if (!is_udp_port_bound(8086)) {
            spawn_detached({"/system/bin/am", "start", "-n", "com.openstation.launcher/.YandexMusicActivity"});
        }
    };

    auto is_yandex_music_query = [&](const std::string& q) -> bool {
        return contains_case_insensitive(q, "yandex") ||
               contains_case_insensitive(q, "music") ||
               contains_case_insensitive(q, "яндекс") ||
               contains_case_insensitive(q, "музык") ||
               contains_case_insensitive(q, "xlam");
    };

    auto trigger_task_icon_for_app = [&](const std::string& pkg, const std::string& label) {
        std::string combined = pkg + " " + label;
        if (contains_case_insensitive(combined, "youtube") ||
            contains_case_insensitive(combined, "smarttube") ||
            contains_case_insensitive(combined, "tubenext") ||
            contains_case_insensitive(combined, "vanced")) {
            leds.trigger_task_icon("youtube", 255, 42, 42, 6000);
        } else if (contains_case_insensitive(combined, "telegram")) {
            leds.trigger_task_icon("telegram", 38, 178, 255, 6000);
        } else if (contains_case_insensitive(combined, "browser") ||
                   contains_case_insensitive(combined, "chrome") ||
                   contains_case_insensitive(combined, "tvbro") ||
                   contains_case_insensitive(combined, "firefox") ||
                   contains_case_insensitive(combined, "браузер")) {
            leds.trigger_task_icon("browser", 56, 208, 255, 5600);
        } else if (contains_case_insensitive(combined, "kinopoisk") ||
                   contains_case_insensitive(combined, "wink") ||
                   contains_case_insensitive(combined, "okko") ||
                   contains_case_insensitive(combined, "ivi") ||
                   contains_case_insensitive(combined, "kion") ||
                   contains_case_insensitive(combined, "plex") ||
                   contains_case_insensitive(combined, "kodi") ||
                   contains_case_insensitive(combined, "lampa") ||
                   contains_case_insensitive(combined, "rutube") ||
                   contains_case_insensitive(combined, "vk") ||
                   contains_case_insensitive(combined, "netflix") ||
                   contains_case_insensitive(combined, "tv")) {
            leds.trigger_task_icon("tv", 170, 130, 255, 5800);
        } else if (contains_case_insensitive(combined, "settings") ||
                   contains_case_insensitive(combined, "настрой")) {
            leds.trigger_task_icon("settings", 232, 198, 134, 5200);
        } else {
            leds.trigger_task_icon("apps", 76, 214, 255, 5200);
        }
    };

    auto is_startup_shown_flag = [&]() -> bool {
        struct stat st{};
        return ::stat("/dev/.openstation_startup_shown", &st) == 0;
    };

    auto mark_startup_shown_flag = [&]() {
        int fd = ::open("/dev/.openstation_startup_shown", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            static const char kOne[] = "1\n";
            (void)::write(fd, kOne, sizeof(kOne) - 1);
            ::close(fd);
        }
    };
    auto trigger_startup_presentation = [&](bool play_sound, bool send_launcher_udp) {
        mark_startup_shown_flag();
        if (!first_vol_state_seen.load()) {
            std::string route_snap;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                route_snap = cfg.audio.output_route;
            }
            int probe_pct = volume_osd_pct.load();
            int probe_max = android_vol_max.load();
            probe_android_stream_music(route_snap, inputs.headphone_plugged(), probe_pct, probe_max);
            // While a startup ramp is pending the daemon must stay at the startup
            // volume; the probed value is already preserved in startup_volume_target.
            if (!startup_ramp_pending.load()) volume_osd_pct.store(std::min(probe_pct, startup_max_pct.load()));
            android_vol_max.store(probe_max);
        }
        reapply_current_volume_and_route(true, true);
        if (play_sound) {
            // Let Android AudioHAL execute its initial mixer_paths route on silence, then lock ALSA gains.
            audio.warm_up_output(70);
            std::this_thread::sleep_for(std::chrono::milliseconds(90));
            reapply_current_volume_and_route(true, false);
            reconcile_volume_if_drifted();
        }
        leds.trigger_startup_show(5800);
        if (play_sound) {
            audio.play_startup_chime();
        }
        if (send_launcher_udp && is_udp_port_bound(8086)) {
            json::Value scmd = json::Value::make_obj();
            scmd["cmd"] = json::Value::make_str("startup_show");
            send_udp_json(8086, scmd.dump(-1));
        }
    };

    auto resolve_app_pkg = [&](const std::string& q, std::string& out_pkg, std::string& out_label) {
        out_pkg.clear();
        out_label.clear();
        {
            std::lock_guard<std::mutex> lk(apps_mu);
            for (const auto& a : apps_cache.arr_val) {
                std::string p = a.get("package") ? a.get("package")->as_str() : "";
                std::string l = a.get("label") ? a.get("label")->as_str() : "";
                if (p == q || contains_case_insensitive(l, q) || contains_case_insensitive(p, q)) {
                    out_pkg = p;
                    out_label = l.empty() ? p : l;
                    return;
                }
            }
        }
        std::string raw = run_cmd_capture("pm list packages -3");
        size_t pos = 0;
        while (pos < raw.size()) {
            size_t nl = raw.find('\n', pos);
            if (nl == std::string::npos) nl = raw.size();
            std::string line = raw.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("package:", 0) == 0) {
                std::string p = line.substr(8);
                if (p == q || contains_case_insensitive(p, q)) {
                    out_pkg = p;
                    out_label = p;
                    return;
                }
            }
            pos = nl + 1;
        }
        if (is_valid_package_name(q)) {
            out_pkg = q;
            out_label = q;
        }
    };

    SpotifyMusic spotify_music(g_stop);
    InternetRadio internet_radio(g_stop);

    auto current_radio_station_id = [&]() -> std::string {
        std::lock_guard<std::mutex> lk(music_mu);
        if (music_state.source == "radio" && music_state.track_id.rfind("radio:", 0) == 0) {
            return music_state.track_id.substr(6);
        }
        return internet_radio.last_station_id();
    };

    auto trigger_radio_station_play = [&](const RadioStation& st,
                                          bool open_ui,
                                          bool set_provider_flag,
                                          bool wait_ready,
                                          MusicPlaybackState* out_snap) -> bool {
        internet_radio.set_last_played(st);
        if (set_provider_flag) spotify_music.set_provider("radio");
        spotify_music.pause_if_playing();
        if (!ensure_launcher_service_udp(8086)) return false;

        uint64_t prev_seq = 0;
        std::string prev_tid;
        {
            std::lock_guard<std::mutex> lk(music_mu);
            prev_seq = music_state.seq;
            prev_tid = music_state.track_id;
        }

        json::Value payload = json::Value::make_obj();
        payload["cmd"] = json::Value::make_str("radio_play");
        payload["id"] = json::Value::make_str(st.id);
        payload["name"] = json::Value::make_str(st.name);
        payload["genre"] = json::Value::make_str(st.genre);
        payload["url"] = json::Value::make_str(st.url);
        payload["codec"] = json::Value::make_str(st.codec);
        payload["bitrate"] = json::Value::make_int(st.bitrate);
        payload["favorite"] = json::Value::make_bool(st.favorite);
        payload["openUi"] = json::Value::make_bool(open_ui);
        if (!send_udp_json(8086, payload.dump(-1))) return false;

        if (wait_ready) {
            const std::string expect_tid = "radio:" + st.id;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
            uint64_t seen_seq = prev_seq;
            bool saw_buf = false;
            while (!g_stop.load() && std::chrono::steady_clock::now() < deadline) {
                MusicPlaybackState cur;
                {
                    std::lock_guard<std::mutex> lk(music_mu);
                    cur = music_state;
                }
                if (cur.seq > seen_seq) {
                    seen_seq = cur.seq;
                    if (cur.source == "radio" && cur.buffering) {
                        saw_buf = true;
                    } else if (!cur.error.empty() && cur.source == "radio") {
                        break;
                    } else if (cur.source == "radio" && cur.playing &&
                               (saw_buf || cur.track_id == expect_tid || cur.track_id != prev_tid)) {
                        break;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
        }
        if (out_snap) {
            std::lock_guard<std::mutex> lk(music_mu);
            *out_snap = music_state;
        }
        return true;
    };

    auto resolve_radio_target = [&](const std::string& id,
                                    const std::string& url,
                                    const std::string& name,
                                    const std::string& genre,
                                    const std::string& query,
                                    bool allow_online_search,
                                    RadioStation& out_st,
                                    std::string& out_err) -> bool {
        if (!url.empty()) {
            if (!InternetRadio::is_valid_stream_url(url)) {
                out_err = "Некорректный URL потока (нужен http:// или https://)";
                return false;
            }
            if (auto known = internet_radio.find_by_url(url)) {
                out_st = *known;
                if (!name.empty()) out_st.name = name;
                if (!genre.empty()) out_st.genre = genre;
                return true;
            }
            out_st = RadioStation{};
            out_st.id = id.empty() ? "adhoc_url" : id;
            out_st.name = name.empty() ? "Интернет-радио" : name;
            out_st.genre = genre.empty() ? "Эфир" : genre;
            out_st.url = url;
            out_st.codec = "STREAM";
            return true;
        }
        if (!id.empty()) {
            if (auto found = internet_radio.get_station(id)) {
                out_st = *found;
                return true;
            }
            out_err = "Станция не найдена";
            return false;
        }
        if (!query.empty()) {
            if (auto local = internet_radio.match_local_station(query)) {
                out_st = *local;
                return true;
            }
            if (allow_online_search) {
                auto found = internet_radio.search_online(query, "", 8);
                if (!found.empty()) {
                    out_st = found.front();
                    return true;
                }
            }
            out_err = "Радиостанция по запросу не найдена";
            return false;
        }
        if (auto def = internet_radio.default_station()) {
            out_st = *def;
            return true;
        }
        out_err = "Нет доступных радиостанций";
        return false;
    };

    AssistantCallbacks acb;
    acb.quick_command = [&](const QuickAction& action) {
        const auto command = action.command;
        if (command == QuickCommand::Home) {
            uinput.send_android_action("home");
            return;
        }
        if (command == QuickCommand::RadioPlay) {
            RadioStation st;
            std::string err;
            if (resolve_radio_target("", "", "", "", action.query, true, st, err)) {
                trigger_radio_station_play(st, false, true, false, nullptr);
            }
            return;
        }
        if (command == QuickCommand::RadioNext || command == QuickCommand::RadioPrev) {
            const int delta = (command == QuickCommand::RadioNext) ? 1 : -1;
            if (auto next_st = internet_radio.adjacent_station(current_radio_station_id(), delta, false)) {
                trigger_radio_station_play(*next_st, false, true, false, nullptr);
            }
            return;
        }
        if (command == QuickCommand::RadioStop) {
            if (is_udp_port_bound(8086)) {
                auto payload = json::Value::make_obj();
                payload["cmd"] = json::Value::make_str("radio_action");
                payload["action"] = json::Value::make_str("STOP");
                send_udp_json(8086, payload.dump(-1));
            }
            return;
        }
        if (command == QuickCommand::YouTube || command == QuickCommand::YouTubeSearch) {
            auto payload = json::Value::make_obj();
            payload["cmd"] = json::Value::make_str("launch_youtube");
            payload["query"] = json::Value::make_str(action.query);
            payload["play"] = json::Value::make_bool(command == QuickCommand::YouTube);
            send_udp_json(8086, payload.dump());
            return;
        }
        if (command == QuickCommand::Louder || command == QuickCommand::Quieter) {
            step_android_volume_pct(command == QuickCommand::Louder ? 10 : -10, true);
            return;
        }
        const char* player_action = nullptr;
        const char* media_key = nullptr;
        switch (command) {
            case QuickCommand::Next: player_action = "NEXT"; media_key = "next"; break;
            case QuickCommand::Previous: player_action = "PREV"; media_key = "prev"; break;
            case QuickCommand::Play: player_action = "RESUME"; media_key = "play"; break;
            case QuickCommand::Pause: player_action = "PAUSE"; media_key = "pause"; break;
            case QuickCommand::Stop: {
                RingingAlarm stopped;
                if (stop_ringing_alarm(stopped)) {
                    leds.trigger_flash(0, 212, 255, 350);
                    return;
                }
                player_action = "STOP";
                media_key = "stop";
                break;
            }
            case QuickCommand::Seek: player_action = "SEEK_BY"; break;
            case QuickCommand::VideoNext: media_key = "next"; break;
            case QuickCommand::VideoPrevious: media_key = "prev"; break;
            case QuickCommand::VideoStop: media_key = "stop"; break;
            default: return;
        }
        bool use_music_player = false;
        {
            std::lock_guard<std::mutex> lock(music_mu);
            use_music_player = music_state.playing || music_state.paused;
        }
        if (player_action && use_music_player && is_udp_port_bound(8086)) {
            auto payload = json::Value::make_obj();
            payload["cmd"] = json::Value::make_str("music_action");
            payload["action"] = json::Value::make_str(player_action);
            if (command == QuickCommand::Seek) payload["seconds"] = json::Value::make_int(action.seconds);
            if (send_udp_json(8086, payload.dump())) return;
        }
        if (media_key) uinput.send_android_action(media_key);
    };
    acb.stop_remote_capture = [&]() {
        json::Value cmd = json::Value::make_obj();
        cmd["cmd"] = json::Value::make_str("remote_voice_stop");
        send_udp_json(8086, cmd.dump(-1));
    };
    acb.play_pcm = [&](const int16_t* samples, size_t frames, int rate, int ch) {
        audio.play_pcm(samples, frames, rate, ch);
    };
    acb.clear_playback = [&]() {
        audio.clear_playback_queue();
    };
    acb.is_playback_or_tail_active = [&]() -> bool {
        return audio.is_playback_or_tail_active();
    };
    acb.play_wake_chime = [&]() {
        audio.play_wake_chime();
    };
    acb.play_error_chime = [&]() {
        audio.play_error_chime();
    };
    acb.set_visual_state = [&](VoiceVisualState vst) {
        leds.set_voice_state(vst);
        bool should_duck = (vst == VoiceVisualState::Listening ||
                            vst == VoiceVisualState::Thinking ||
                            vst == VoiceVisualState::Speaking);
        set_music_duck(should_duck);
    };
    acb.show_screen_text = [&](const std::string& txt, uint8_t r, uint8_t g, uint8_t b, int dur) {
        leds.trigger_screen_text(txt, r, g, b, dur);
    };
    acb.broadcast_event = [&](const json::Value& evt) {
        if (http.ws_client_count() > 0) {
            http.broadcast_ws_text(evt.dump(-1));
        }
        json::Value u = evt;
        u["cmd"] = json::Value::make_str("assistant_event");
        send_udp_json(8086, u.dump(-1));
    };
    acb.get_runtime_context = [&]() -> std::string {
        DaemonConfig c;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            c = cfg;
        }
        MusicPlaybackState ms;
        {
            std::lock_guard<std::mutex> lk(music_mu);
            ms = music_state;
        }
        std::string weather_summary;
        {
            std::lock_guard<std::mutex> lk(last_weather_mu);
            if (has_last_weather) {
                std::string wcity = last_weather_json.get("city") ? last_weather_json.get("city")->as_str() : "";
                std::string wt = last_weather_json.get("tempC") ? last_weather_json.get("tempC")->as_str() : "";
                std::string wc = last_weather_json.get("condition") ? last_weather_json.get("condition")->as_str() : "";
                if (!wcity.empty() && !wt.empty()) {
                    weather_summary = wcity + ": " + wt + "°C" + (wc.empty() ? "" : ", " + wc);
                }
            }
        }
        std::string eff_city = !c.location.city.empty() ? c.location.city : c.location.resolved_city;
        if (eff_city.empty()) eff_city = "автоопределение";
        std::string ctx = "Текущее состояние колонки:\n";
        ctx += "- Местоположение: " + eff_city +
               (c.location.city.empty() ? " (авто по IP)" : " (указано вручную)") + "\n";
        ctx += "- Голос: " + c.assistant.voice_name +
               "; стиль часов: " + c.led_screen.clock_style +
               "; стиль визуализатора: " + c.led_screen.visualizer_style +
               "; авто-визуализатор музыки: " + std::string(c.led_screen.auto_music_visualizer ? "вкл" : "выкл") + "\n";
        ctx += "- Громкость: " + std::to_string(volume_osd_pct.load()) + "%" +
               "; выход: " + c.audio.output_route +
               "; эквалайзер: " + c.audio.eq_preset +
               " (Bass Boost " + std::to_string(c.audio.bass_boost) + "%)\n";
        ctx += "- LED-кольцо: " + c.led_ring.mode + " (" + c.led_ring.color + ")" +
               "; экран: " + c.led_screen.mode +
               "; микрофон: " + std::string(c.audio.mic_muted ? "выкл" : "вкл") +
               " (чувствительность " + std::to_string(c.audio.mic_sensitivity) + "%)\n";
        if (!c.home_assistant.url.empty() && !c.home_assistant.token.empty()) {
            ctx += "- Home Assistant подключён (" + c.home_assistant.url + "): для получения списка устройств/датчиков/сцен и их состояний ВСЕГДА вызывай ha_get_states, а для управления — ha_call_service.\n";
        } else {
            ctx += "- Home Assistant не настроен (URL/токен не заданы в разделе «Умный дом»).\n";
        }
        ctx += zigbee.get_assistant_summary();
        if (ms.playing && !ms.title.empty()) {
            ctx += "- Сейчас играет: " + ms.artist + " — " + ms.title + "\n";
        }
        if (!weather_summary.empty()) {
            ctx += "- Последняя погода: " + weather_summary + "\n";
        }
        return ctx;
    };
    acb.execute_tool = [&](const std::string& name, const json::Value& args) -> json::Value {
        using json::Value;
        Value res = Value::make_obj();

        // --- Live Internet Tools ---
        if (name == "web_search") {
            std::string query = args.get("query") ? args.get("query")->as_str() : "";
            int count = args.get("count") ? args.get("count")->as_int(5) : 5;
            leds.trigger_task_icon("search", 70, 210, 255, 5000);
            return tool_web_search(query, count, &g_stop);
        }

        if (name == "get_weather") {
            std::string city = args.get("city") ? args.get("city")->as_str() : "";
            int days = args.get("days") ? args.get("days")->as_int(3) : 3;
            std::string fb_city;
            double fb_lat = 0.0, fb_lon = 0.0;
            bool auto_det = true;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                auto_det = cfg.location.auto_detect;
                fb_city = !cfg.location.city.empty() ? cfg.location.city : cfg.location.resolved_city;
                if (cfg.location.city.empty()) {
                    fb_lat = cfg.location.lat;
                    fb_lon = cfg.location.lon;
                }
            }
            if (city.empty() && fb_city.empty() && fb_lat == 0.0 && fb_lon == 0.0 && auto_det) {
                GeoLocationResult geo = detect_location_by_ip(&g_stop);
                if (geo.ok) {
                    fb_city = geo.city;
                    fb_lat = geo.lat;
                    fb_lon = geo.lon;
                    DaemonConfig c;
                    {
                        std::lock_guard<std::mutex> lk(cfg_mu);
                        cfg.location.resolved_city = geo.city;
                        cfg.location.resolved_country = geo.country;
                        cfg.location.resolved_epoch = static_cast<int64_t>(std::time(nullptr));
                        if (cfg.location.city.empty()) {
                            cfg.location.lat = geo.lat;
                            cfg.location.lon = geo.lon;
                        }
                        cfg.sanitize_and_validate();
                        c = cfg;
                    }
                    save_cfg(c);
                    push_style_sync_to_launcher(c);
                }
            }
            Value wres = tool_get_weather(city, days, fb_lat, fb_lon, fb_city, &g_stop);
            if (wres.get("ok") && wres.get("ok")->as_bool(false)) {
                trigger_weather_visuals(wres, true);
            }
            return wres;
        }

        if (name == "fetch_url") {
            std::string url = args.get("url") ? args.get("url")->as_str() : "";
            bool raw = args.get("raw") ? args.get("raw")->as_bool(false) : false;
            int max_chars = args.get("max_chars") ? args.get("max_chars")->as_int(6000) : 6000;
            leds.trigger_task_icon("browser", 70, 210, 255, 4500);
            return tool_fetch_url(url, raw, max_chars, &g_stop);
        }

        if (name == "http_request") {
            std::string url = args.get("url") ? args.get("url")->as_str() : "";
            std::string method = args.get("method") ? args.get("method")->as_str("GET") : "GET";
            std::string body = args.get("body") ? args.get("body")->as_str() : "";
            std::string headers_json = args.get("headers_json") ? args.get("headers_json")->as_str() : "";
            bool insecure = args.get("insecure") ? args.get("insecure")->as_bool(false) : false;
            return tool_http_request(url, method, body, headers_json, insecure, &g_stop);
        }

        // --- System & Root Speaker Control ---
        if (name == "get_device_status") {
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                c = cfg;
            }
            res["ok"] = Value::make_bool(true);
            res["volumePercent"] = Value::make_int(volume_osd_pct.load());
            res["wooferVolume"] = Value::make_int(c.audio.woofer_volume);
            res["tweetersVolume"] = Value::make_int(c.audio.tweeters_volume);
            res["headphoneVolume"] = Value::make_int(c.audio.headphone_volume);
            res["eqPreset"] = Value::make_str(c.audio.eq_preset);
            res["bassBoost"] = Value::make_int(c.audio.bass_boost);
            {
                Value eb = Value::make_arr();
                for (float g : c.audio.eq_bands) eb.push(Value::make_num(g));
                res["eqBands"] = std::move(eb);
            }
            res["outputRoute"] = Value::make_str(c.audio.output_route);
            res["headphonePlugged"] = Value::make_bool(inputs.headphone_plugged());
            res["micMuted"] = Value::make_bool(c.audio.mic_muted);
            res["micSensitivity"] = Value::make_int(c.audio.mic_sensitivity);
            res["voiceName"] = Value::make_str(c.assistant.voice_name);
            res["clockStyle"] = Value::make_str(c.led_screen.clock_style);
            res["visualizerStyle"] = Value::make_str(c.led_screen.visualizer_style);
            res["autoMusicVisualizer"] = Value::make_bool(c.led_screen.auto_music_visualizer);
            res["locationAuto"] = Value::make_bool(c.location.auto_detect);
            res["locationCity"] = Value::make_str(!c.location.city.empty() ? c.location.city : c.location.resolved_city);
            res["memoryCount"] = Value::make_int(static_cast<int64_t>(c.assistant.memory_notes.size()));
            res["ledRingMode"] = Value::make_str(c.led_ring.mode);
            res["ledRingColor"] = Value::make_str(c.led_ring.color);
            res["ledRingBrightness"] = Value::make_int(leds.effective_brightness());
            res["ledScreenConnected"] = Value::make_bool(leds.screen_present());
            res["ledScreenMode"] = Value::make_str(c.led_screen.mode);
            res["lux"] = Value::make_num(leds.current_lux());
            json::Value hw_st = leds.get_status_json();
            if (const auto* t = hw_st.get("socTempC")) res["socTempC"] = *t;
            res["ip"] = Value::make_str(MdnsResponder::detect_local_ipv4());
            res["activeTimers"] = timers.list_timers_json();
            res["music"] = get_music_json();
            return res;
        }

        if (name == "system_info") {
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                c = cfg;
            }
            res["ok"] = Value::make_bool(true);
            res["device"] = Value::make_str("Yandex Station Max (yandexstation_2 / S905X2)");
            res["hostname"] = Value::make_str(c.device_hostname);
            res["ip"] = Value::make_str(MdnsResponder::detect_local_ipv4());
            auto daemon_up = std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::steady_clock::now() - start_tp)
                                 .count();
            res["daemonUptimeSec"] = Value::make_int(daemon_up);
            std::string up_str = read_first_line("/proc/uptime");
            if (!up_str.empty()) {
                res["osUptimeSec"] = Value::make_int(static_cast<int64_t>(std::atof(up_str.c_str())));
            }
            std::string load_str = read_first_line("/proc/loadavg");
            if (!load_str.empty()) res["loadAvg"] = Value::make_str(load_str);

            if (FILE* f = fopen("/proc/meminfo", "r")) {
                char line[256];
                long mem_tot_kb = 0, mem_avail_kb = 0;
                while (fgets(line, sizeof(line), f)) {
                    sscanf(line, "MemTotal: %ld kB", &mem_tot_kb);
                    sscanf(line, "MemAvailable: %ld kB", &mem_avail_kb);
                }
                fclose(f);
                if (mem_tot_kb > 0) res["ramTotalMb"] = Value::make_int(mem_tot_kb / 1024);
                if (mem_avail_kb > 0) res["ramAvailableMb"] = Value::make_int(mem_avail_kb / 1024);
            }
            struct statvfs vfs {};
            if (statvfs("/data", &vfs) == 0 && vfs.f_frsize > 0) {
                uint64_t tot_mb = (static_cast<uint64_t>(vfs.f_blocks) * vfs.f_frsize) / (1024ULL * 1024ULL);
                uint64_t free_mb = (static_cast<uint64_t>(vfs.f_bavail) * vfs.f_frsize) / (1024ULL * 1024ULL);
                res["dataTotalMb"] = Value::make_int(static_cast<int64_t>(tot_mb));
                res["dataFreeMb"] = Value::make_int(static_cast<int64_t>(free_mb));
            }
            res["volumePercent"] = Value::make_int(volume_osd_pct.load());
            res["eqPreset"] = Value::make_str(c.audio.eq_preset);
            res["lux"] = Value::make_num(leds.current_lux());
            json::Value hw_st = leds.get_status_json();
            if (const auto* t = hw_st.get("socTempC")) res["socTempC"] = *t;
            res["activeTimers"] = timers.list_timers_json();

            ShellResult sr = run_shell_with_timeout(
                "printf 'rel=%s\\nsdk=%s\\ndns1=%s\\npdns=%s\\nbt=%s\\n' "
                "\"$(getprop ro.build.version.release)\" "
                "\"$(getprop ro.build.version.sdk)\" "
                "\"$(getprop net.dns1)\" "
                "\"$(settings get global private_dns_specifier 2>/dev/null)\" "
                "\"$(settings get global bluetooth_on 2>/dev/null)\"; "
                "dumpsys wifi 2>/dev/null | grep -m1 'mWifiInfo'; "
                "dumpsys window windows 2>/dev/null | grep -E 'mCurrentFocus|mFocusedApp' | head -n1",
                4, 2048);
            if (!sr.output.empty()) {
                res["androidTelemetry"] = Value::make_str(sr.output);
            }
            return res;
        }

        if (name == "shell_exec") {
            bool agent_on = false;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                agent_on = cfg.assistant.agent_mode;
            }
            if (!agent_on) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str(
                    "Режим Агента выключен. Включите «Режим Агента (ADB и система)» в веб-интерфейсе на вкладке «Алиса».");
                return res;
            }
            std::string command = args.get("command") ? args.get("command")->as_str()
                                                      : (args.get("cmd") ? args.get("cmd")->as_str() : "");
            command = trim_ws_copy(command);
            if (command.empty()) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("command is required");
                return res;
            }
            int timeout_sec = args.get("timeout_sec") ? std::clamp(args.get("timeout_sec")->as_int(12), 1, 60) : 12;
            leds.trigger_task_icon("terminal", 72, 240, 165, 5500);
            LOGI("agent", "shell_exec (timeout=%ds): %s", timeout_sec, command.c_str());
            ShellResult sr = run_shell_with_timeout(command, timeout_sec, 16384);
            res["ok"] = Value::make_bool(!sr.timed_out && sr.exit_code == 0);
            res["exitCode"] = Value::make_int(sr.exit_code);
            res["timedOut"] = Value::make_bool(sr.timed_out);
            res["command"] = Value::make_str(command);
            res["output"] = Value::make_str(sr.output);
            return res;
        }

        if (name == "adb_exec") {
            bool agent_on = false;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                agent_on = cfg.assistant.agent_mode;
            }
            if (!agent_on) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str(
                    "Режим Агента выключен. Включите «Режим Агента (ADB и система)» в веб-интерфейсе на вкладке «Алиса».");
                return res;
            }
            std::string raw_cmd = args.get("command") ? args.get("command")->as_str()
                                                      : (args.get("cmd") ? args.get("cmd")->as_str() : "");
            std::string cmd = trim_ws_copy(raw_cmd);
            if (cmd.empty()) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("command is required");
                return res;
            }
            int timeout_sec = args.get("timeout_sec") ? std::clamp(args.get("timeout_sec")->as_int(15), 1, 60) : 15;
            if (cmd.rfind("adb ", 0) == 0 || cmd == "adb") {
                cmd = trim_ws_copy(cmd.size() > 3 ? cmd.substr(4) : "");
                if (cmd.rfind("-s ", 0) == 0) {
                    size_t sp = cmd.find(' ', 3);
                    cmd = (sp != std::string::npos) ? trim_ws_copy(cmd.substr(sp + 1)) : "";
                } else if (cmd.rfind("-d ", 0) == 0 || cmd.rfind("-e ", 0) == 0) {
                    cmd = trim_ws_copy(cmd.substr(3));
                }
            }
            leds.trigger_task_icon("terminal", 72, 240, 165, 5500);
            if (cmd == "devices" || cmd == "devices -l") {
                res["ok"] = Value::make_bool(true);
                res["exitCode"] = Value::make_int(0);
                res["command"] = Value::make_str(raw_cmd);
                res["output"] = Value::make_str("List of devices attached\nlocalhost:5555\tdevice product:yandexstation_2\n");
                return res;
            }
            std::string exec_cmd;
            if (cmd == "shell") {
                res["ok"] = Value::make_bool(true);
                res["exitCode"] = Value::make_int(0);
                res["output"] = Value::make_str("root@yandexstation_2 (uid=0, adbd active on tcp:5555)");
                return res;
            } else if (cmd.rfind("shell ", 0) == 0) {
                exec_cmd = trim_ws_copy(cmd.substr(6));
            } else if (cmd.rfind("install ", 0) == 0) {
                exec_cmd = "/system/bin/pm install " + trim_ws_copy(cmd.substr(8));
            } else if (cmd.rfind("uninstall ", 0) == 0) {
                exec_cmd = "/system/bin/pm uninstall " + trim_ws_copy(cmd.substr(10));
            } else if (cmd == "reboot" || cmd.rfind("reboot ", 0) == 0) {
                exec_cmd = "/system/bin/reboot" + (cmd.size() > 6 ? cmd.substr(6) : "");
            } else if (cmd == "logcat" || cmd.rfind("logcat ", 0) == 0) {
                exec_cmd = "/system/bin/logcat" + (cmd.size() > 6 ? cmd.substr(6) : " -d -t 80");
            } else {
                exec_cmd = cmd;
            }
            LOGI("agent", "adb_exec (timeout=%ds): %s", timeout_sec, exec_cmd.c_str());
            ShellResult sr = run_shell_with_timeout(exec_cmd, timeout_sec, 16384);
            res["ok"] = Value::make_bool(!sr.timed_out && sr.exit_code == 0);
            res["exitCode"] = Value::make_int(sr.exit_code);
            res["timedOut"] = Value::make_bool(sr.timed_out);
            res["command"] = Value::make_str(exec_cmd);
            res["output"] = Value::make_str(sr.output);
            return res;
        }

        if (name == "draw_led_icon") {
            std::string icon = args.get("icon") ? args.get("icon")->as_str("star") : "star";
            if (icon == "music") {
                res["ok"] = Value::make_bool(true);
                res["icon"] = Value::make_str(icon);
                res["skipped"] = Value::make_bool(true);
                return res;
            }
            std::string col = args.get("color") ? args.get("color")->as_str() : "";
            std::string pixels = args.get("pixels") ? args.get("pixels")->as_str() : "";
            int duration_ms = args.get("duration_ms") ? std::clamp(args.get("duration_ms")->as_int(5500), 1200, 15000) : 5500;
            uint8_t r = 0, g = 220, b = 255;
            if (icon == "youtube") { r = 255; g = 42; b = 42; }
            else if (icon == "telegram") { r = 38; g = 178; b = 255; }
            else if (icon == "browser" || icon == "search") { r = 56; g = 208; b = 255; }
            else if (icon == "tv") { r = 170; g = 130; b = 255; }
            else if (icon == "eq") { r = 86; g = 220; b = 255; }
            else if (icon == "timer") { r = 255; g = 185; b = 64; }
            else if (icon == "terminal") { r = 72; g = 240; b = 165; }
            else if (icon == "heart") { r = 255; g = 72; b = 110; }
            else if (icon == "star" || icon == "settings") { r = 232; g = 198; b = 134; }
            else if (icon == "check") { r = 72; g = 238; b = 145; }
            if (!col.empty()) parse_hex_rgb(col, r, g, b);
            leds.trigger_task_icon(icon, r, g, b, duration_ms, pixels);
            res["ok"] = Value::make_bool(true);
            res["icon"] = Value::make_str(icon);
            res["durationMs"] = Value::make_int(duration_ms);
            return res;
        }

        if (name == "device_power") {
            std::string act = normalize_device_power_action(
                args.get("action") ? args.get("action")->as_str() : "");
            if (act == "screen_wake") {
                apply_power_sleep_mode(false, true, true);
                res["ok"] = Value::make_bool(true);
                res["action"] = Value::make_str(act);
                return res;
            }
            if (act == "screen_sleep") {
                apply_power_sleep_mode(true, true, true);
                res["ok"] = Value::make_bool(true);
                res["action"] = Value::make_str(act);
                return res;
            }
            if (act == "restart_daemon") {
                leds.trigger_task_icon("terminal", 72, 240, 165, 4500);
                bool spawned = schedule_daemon_restart(4800);
                res["ok"] = Value::make_bool(spawned);
                res["action"] = Value::make_str(act);
                if (spawned) {
                    res["delayMs"] = Value::make_int(4800);
                    res["message"] = Value::make_str(
                        "Перезапуск openstationd запланирован. Кратко подтверди пользователю, что демон перезагружается.");
                    res["stopSession"] = Value::make_bool(true);
                }
                return res;
            }
            if (act == "reboot") {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("reboot requires direct user action and is disabled for assistant tools");
                return res;
            }
            res["ok"] = Value::make_bool(false);
            res["error"] = Value::make_str("unknown device_power action");
            return res;
        }

        // --- Audio, EQ & Sound Alerts ---
        if (name == "set_volume") {
            if (const auto* dir = args.get("direction"); dir && dir->is_str()) {
                std::string d = dir->as_str();
                int steps = args.get("steps") ? std::clamp(args.get("steps")->as_int(4), 1, 10) : 4;
                if (d == "mute") {
                    uinput.send_key(113); // KEY_MUTE
                    res["ok"] = Value::make_bool(true);
                    res["action"] = Value::make_str("mute");
                    res["stopSession"] = Value::make_bool(true);
                    return res;
                }
                if (d == "up" || d == "down") {
                    bool up = (d == "up");
                    int max_steps = std::max(1, android_vol_max.load());
                    int dpct = std::max(1, (100 * steps + max_steps / 2) / max_steps);
                    int next_p = step_android_volume_pct(up ? dpct : -dpct, true);
                    res["ok"] = Value::make_bool(true);
                    res["volumePercent"] = Value::make_int(next_p);
                    res["stopSession"] = Value::make_bool(true);
                    return res;
                }
            }
            if (const auto* pct_v = args.get("percent"); pct_v && pct_v->is_num()) {
                int pct = std::clamp(pct_v->as_int(50), 0, 100);
                std::string tgt = args.get("target") ? args.get("target")->as_str("all") : "all";
                if (tgt == "woofer" || tgt == "tweeters" || tgt == "headphones") {
                    int trim = std::clamp(static_cast<int>(std::lround((pct - 50) * 0.8)), -40, 40);
                    DaemonConfig c;
                    {
                        std::lock_guard<std::mutex> lk(cfg_mu);
                        if (tgt == "woofer") cfg.audio.woofer_trim = trim;
                        if (tgt == "tweeters") cfg.audio.tweeters_trim = trim;
                        if (tgt == "headphones") cfg.audio.headphone_trim = trim;
                        cfg.sanitize_and_validate();
                    }
                    reapply_current_volume_and_route(true, true);
                    {
                        std::lock_guard<std::mutex> lk(cfg_mu);
                        c = cfg;
                    }
                    int amp = (tgt == "woofer") ? c.audio.woofer_volume
                                                : ((tgt == "tweeters") ? c.audio.tweeters_volume
                                                                       : c.audio.headphone_volume);
                    leds.trigger_volume_osd(pct);
                    save_cfg(c);
                    res["ok"] = Value::make_bool(true);
                    res["target"] = Value::make_str(tgt);
                    res["trim"] = Value::make_int(trim);
                    res["trimDb"] = Value::make_num(trim * 0.5);
                    res["ampLevel"] = Value::make_int(amp);
                    res["percent"] = Value::make_int(pct);
                } else {
                    int applied = set_android_volume_pct(pct, true);
                    res["ok"] = Value::make_bool(true);
                    res["volumePercent"] = Value::make_int(applied);
                }
                res["stopSession"] = Value::make_bool(true);
                return res;
            }
            res["ok"] = Value::make_bool(false);
            res["error"] = Value::make_str("specify percent (0..100) or direction (up/down/mute)");
            return res;
        }

        if (name == "set_eq_preset") {
            std::lock_guard<std::mutex> apply_lock(config_apply_mu);
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                bool preset_given = false;
                bool bands_given = false;
                bool bass_given = false;
                std::string next_preset = cfg.audio.eq_preset;

                if (const auto* p = args.get("preset"); p && p->is_str()) {
                    if (!is_valid_eq_preset(p->as_str())) {
                        res["ok"] = Value::make_bool(false);
                        res["error"] = Value::make_str("invalid preset (balanced/flat/bass_boost/vocal/night/rock/electronic/custom)");
                        return res;
                    }
                    next_preset = p->as_str();
                    cfg.audio.eq_preset = next_preset;
                    preset_given = true;
                }
                if (const auto* bcsv = args.get("bands_csv"); bcsv && bcsv->is_str()) {
                    std::string s = bcsv->as_str();
                    std::array<float, 10> parsed = cfg.audio.eq_bands;
                    size_t idx = 0;
                    size_t pos = 0;
                    while (pos < s.size() && idx < 10) {
                        while (pos < s.size() && (s[pos] == ',' || s[pos] == ' ' || s[pos] == ';')) ++pos;
                        if (pos >= s.size()) break;
                        char* endp = nullptr;
                        double val = std::strtod(s.c_str() + pos, &endp);
                        if (endp == s.c_str() + pos) break;
                        parsed[idx++] = std::clamp(static_cast<float>(val), -12.0f, 12.0f);
                        pos = static_cast<size_t>(endp - s.c_str());
                    }
                    if (idx > 0) {
                        cfg.audio.eq_bands = parsed;
                        bands_given = true;
                    }
                }
                if (const auto* bhz = args.get("band_hz"); bhz && bhz->is_num()) {
                    double gdb = args.get("gain_db") ? args.get("gain_db")->as_double(0.0) : 0.0;
                    size_t idx = find_nearest_eq_band(bhz->as_int(1000));
                    cfg.audio.eq_bands[idx] = std::clamp(static_cast<float>(gdb), -12.0f, 12.0f);
                    bands_given = true;
                }
                if (const auto* bb = args.get("bass_boost"); bb && bb->is_num()) {
                    cfg.audio.bass_boost = std::clamp(bb->as_int(30), 0, 100);
                    bass_given = true;
                }
                if (preset_given && next_preset != "custom" && !bands_given) {
                    int def_bass = cfg.audio.bass_boost;
                    apply_eq_preset_defaults(next_preset, cfg.audio.eq_bands, def_bass);
                    if (!bass_given) cfg.audio.bass_boost = def_bass;
                } else if ((bands_given || bass_given) && !preset_given) {
                    cfg.audio.eq_preset = "custom";
                }
                if (const auto* x = args.get("woofer_eq"); x && x->is_bool()) cfg.audio.woofer_eq = x->as_bool(true);
                if (const auto* x = args.get("woofer_drc"); x && x->is_bool()) cfg.audio.woofer_drc = x->as_bool(true);
                if (const auto* x = args.get("tweeters_eq"); x && x->is_bool()) cfg.audio.tweeters_eq = x->as_bool(true);
                if (const auto* x = args.get("tweeters_drc"); x && x->is_bool()) cfg.audio.tweeters_drc = x->as_bool(true);
                if (const auto* x = args.get("loopback"); x && x->is_bool()) cfg.audio.loopback_enable = x->as_bool(true);
                cfg.sanitize_and_validate();
                c = cfg;
            }
            mixer.set_bool("Woofer EQ Switch", c.audio.woofer_eq);
            mixer.set_bool("Woofer DRC Switch", c.audio.woofer_drc);
            mixer.set_bool("Tweeters EQ Switch", c.audio.tweeters_eq);
            mixer.set_bool("Tweeters DRC Switch", c.audio.tweeters_drc);
            mixer.set_enum("Loopback Enable", c.audio.loopback_enable ? "Enable" : "Disable");
            audio.update_config(c.audio);
            push_eq_to_launcher(c);
            push_style_sync_to_launcher(c);
            save_cfg(c);
            leds.trigger_task_icon("eq", 86, 220, 255, 4800);
            res["ok"] = Value::make_bool(true);
            res["preset"] = Value::make_str(c.audio.eq_preset);
            res["bassBoost"] = Value::make_int(c.audio.bass_boost);
            {
                Value eb = Value::make_arr();
                for (float g : c.audio.eq_bands) eb.push(Value::make_num(g));
                res["eqBands"] = std::move(eb);
            }
            res["wooferEq"] = Value::make_bool(c.audio.woofer_eq);
            res["tweetersEq"] = Value::make_bool(c.audio.tweeters_eq);
            res["stopSession"] = Value::make_bool(true);
            return res;
        }

        if (name == "set_assistant_voice") {
            std::string req_voice;
            if (const auto* vp = args.get("voice"); vp && vp->is_str()) req_voice = vp->as_str();
            else if (const auto* vp2 = args.get("voice_name"); vp2 && vp2->is_str()) req_voice = vp2->as_str();

            DaemonConfig c;
            std::string chosen;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                chosen = normalize_voice_name(req_voice, cfg.assistant.voice_name);
                cfg.assistant.voice_name = chosen;
                cfg.sanitize_and_validate();
                c = cfg;
            }
            assistant.update_config(c.assistant);
            save_cfg(c);
            res["ok"] = Value::make_bool(true);
            res["voice"] = Value::make_str(c.assistant.voice_name);
            res["reloadVoice"] = Value::make_bool(true);
            return res;
        }

        if (name == "set_styles") {
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                const Value* cs = args.get("clock_style") ? args.get("clock_style") : args.get("clockStyle");
                if (cs && cs->is_str()) {
                    if (!is_valid_clock_style(cs->as_str())) {
                        res["ok"] = Value::make_bool(false);
                        res["error"] = Value::make_str("invalid clock_style");
                        return res;
                    }
                    cfg.led_screen.clock_style = cs->as_str();
                }
                const Value* vs = args.get("visualizer_style") ? args.get("visualizer_style") : args.get("visualizerStyle");
                if (vs && vs->is_str()) {
                    if (!is_valid_visualizer_style(vs->as_str())) {
                        res["ok"] = Value::make_bool(false);
                        res["error"] = Value::make_str("invalid visualizer_style");
                        return res;
                    }
                    cfg.led_screen.visualizer_style = vs->as_str();
                }
                const Value* amv = args.get("auto_music_visualizer")
                                       ? args.get("auto_music_visualizer")
                                       : args.get("autoMusicVisualizer");
                if (amv && amv->is_bool()) {
                    cfg.led_screen.auto_music_visualizer = amv->as_bool(true);
                }
                const Value* sc = args.get("screen_color") ? args.get("screen_color") : args.get("color");
                if (sc && sc->is_str() && !sc->as_str().empty()) {
                    cfg.led_screen.color = sc->as_str();
                }
                const Value* sm = args.get("screen_mode");
                if (sm && sm->is_str() && is_valid_screen_mode(sm->as_str())) {
                    cfg.led_screen.mode = sm->as_str();
                }
                cfg.sanitize_and_validate();
                c = cfg;
            }
            leds.update_config(c.led_ring, c.led_screen);
            push_style_sync_to_launcher(c);
            save_cfg(c);
            res["ok"] = Value::make_bool(true);
            res["clockStyle"] = Value::make_str(c.led_screen.clock_style);
            res["visualizerStyle"] = Value::make_str(c.led_screen.visualizer_style);
            res["autoMusicVisualizer"] = Value::make_bool(c.led_screen.auto_music_visualizer);
            res["screenColor"] = Value::make_str(c.led_screen.color);
            res["screenMode"] = Value::make_str(c.led_screen.mode);
            res["stopSession"] = Value::make_bool(true);
            return res;
        }

        if (name == "set_assistant_name") {
            std::string new_name = args.get("name") && args.get("name")->is_str()
                ? trim_ws_copy(args.get("name")->as_str()) : "";
            utf8_truncate(new_name, 48);
            new_name = trim_ws_copy(new_name);
            if (new_name.empty()) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("name is required");
                return res;
            }
            bool update_ww = args.get("update_wake_word") ? args.get("update_wake_word")->as_bool(true) : true;
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                cfg.assistant.name = new_name;
                if (update_ww) {
                    cfg.assistant.kws_keywords = new_name;
                }
                cfg.sanitize_and_validate();
                c = cfg;
            }
            assistant.update_config(c.assistant);
            push_style_sync_to_launcher(c);
            save_cfg(c);
            leds.trigger_screen_text(new_name, 0, 212, 255, 3600);
            res["ok"] = Value::make_bool(true);
            res["name"] = Value::make_str(c.assistant.name);
            res["kwsKeywords"] = Value::make_str(c.assistant.kws_keywords);
            res["reloadPersona"] = Value::make_bool(true);
            return res;
        }

        if (name == "set_location") {
            bool has_city = (args.get("city") && args.get("city")->is_str());
            std::string city_val = has_city ? trim_ws_copy(args.get("city")->as_str()) : "";
            bool run_auto = false;
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                if (const auto* ad = args.get("auto_detect"); ad && ad->is_bool()) {
                    cfg.location.auto_detect = ad->as_bool(true);
                } else if (!has_city || city_val.empty()) {
                    cfg.location.auto_detect = true;
                }
                if (has_city) {
                    cfg.location.city = city_val;
                    if (!city_val.empty()) {
                        cfg.location.lat = 0.0;
                        cfg.location.lon = 0.0;
                    }
                }
                run_auto = cfg.location.auto_detect && cfg.location.city.empty();
                cfg.sanitize_and_validate();
                c = cfg;
            }
            if (run_auto) {
                GeoLocationResult geo = detect_location_by_ip(&g_stop);
                if (geo.ok) {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cfg.location.resolved_city = geo.city;
                    cfg.location.resolved_country = geo.country;
                    cfg.location.resolved_epoch = static_cast<int64_t>(std::time(nullptr));
                    cfg.location.lat = geo.lat;
                    cfg.location.lon = geo.lon;
                    cfg.sanitize_and_validate();
                    c = cfg;
                }
            }
            save_cfg(c);
            push_style_sync_to_launcher(c);
            res["ok"] = Value::make_bool(true);
            res["autoDetect"] = Value::make_bool(c.location.auto_detect);
            res["city"] = Value::make_str(c.location.city);
            res["resolvedCity"] = Value::make_str(c.location.resolved_city);
            res["resolvedCountry"] = Value::make_str(c.location.resolved_country);
            return res;
        }

        if (name == "manage_memory") {
            std::string act = args.get("action") ? args.get("action")->as_str("list") : "list";
            std::string note = args.get("note") ? trim_ws_copy(args.get("note")->as_str()) : "";
            int idx_1b = args.get("index") ? args.get("index")->as_int(-1) : -1;
            bool dirty = false;
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                if (act == "add") {
                    if (note.empty()) {
                        res["ok"] = Value::make_bool(false);
                        res["error"] = Value::make_str("note is required for action='add'");
                        return res;
                    }
                    cfg.assistant.memory_notes.push_back(note);
                    dirty = true;
                } else if (act == "delete") {
                    if (idx_1b >= 1 && static_cast<size_t>(idx_1b) <= cfg.assistant.memory_notes.size()) {
                        cfg.assistant.memory_notes.erase(cfg.assistant.memory_notes.begin() + (idx_1b - 1));
                        dirty = true;
                    } else if (!note.empty()) {
                        auto& vec = cfg.assistant.memory_notes;
                        auto it = std::remove_if(vec.begin(), vec.end(), [&](const std::string& item) {
                            return contains_case_insensitive(item, note);
                        });
                        if (it != vec.end()) {
                            vec.erase(it, vec.end());
                            dirty = true;
                        }
                    }
                } else if (act == "clear") {
                    if (!cfg.assistant.memory_notes.empty()) {
                        cfg.assistant.memory_notes.clear();
                        dirty = true;
                    }
                }
                if (dirty) {
                    cfg.sanitize_and_validate();
                }
                c = cfg;
            }
            if (dirty) {
                assistant.update_config(c.assistant);
                save_cfg(c);
            }
            res["ok"] = Value::make_bool(true);
            res["action"] = Value::make_str(act);
            res["count"] = Value::make_int(static_cast<int64_t>(c.assistant.memory_notes.size()));
            Value notes = Value::make_arr();
            for (const auto& s : c.assistant.memory_notes) notes.push(Value::make_str(s));
            res["notes"] = std::move(notes);
            return res;
        }

        if (name == "set_audio_route") {
            std::string route = args.get("route") ? args.get("route")->as_str() : "";
            if (!is_valid_output_route(route)) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("invalid route");
                return res;
            }
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                cfg.audio.output_route = route;
                cfg.sanitize_and_validate();
            }
            reapply_current_volume_and_route(true, true);
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                c = cfg;
            }
            save_cfg(c);
            res["ok"] = Value::make_bool(true);
            res["route"] = Value::make_str(route);
            return res;
        }

        if (name == "bluetooth_control") {
            std::string act = args.get("action") ? args.get("action")->as_str() : "discoverable";
            int dur = args.get("duration_sec") ? args.get("duration_sec")->as_int(300) : 300;
            if (act == "enable" || act == "discoverable" || act == "on") {
                apply_bluetooth_mode(true, true, dur);
                res["ok"] = Value::make_bool(true);
                res["status"] = Value::make_str("discoverable");
                res["message"] = Value::make_str("Режим Bluetooth включён. Колонка видна для подключения как OpenStation Max.");
                res["stopSession"] = Value::make_bool(true);
                return res;
            } else if (act == "disable" || act == "off") {
                apply_bluetooth_mode(false, false, 0, false);
                res["ok"] = Value::make_bool(true);
                res["status"] = Value::make_str("disabled");
                res["message"] = Value::make_str("Режим Bluetooth-колонки (A2DP) выключен, пульт остаётся подключённым.");
                res["stopSession"] = Value::make_bool(true);
                return res;
            } else if (act == "toggle") {
                toggle_bluetooth_mode();
                bool now_on = bluetooth_enabled.load();
                res["ok"] = Value::make_bool(true);
                res["status"] = Value::make_str(now_on ? "discoverable" : "disabled");
                res["message"] = Value::make_str(now_on ? "Режим Bluetooth-колонки включён" : "Режим Bluetooth-колонки (A2DP) выключен");
                res["stopSession"] = Value::make_bool(true);
                return res;
            } else {
                res["ok"] = Value::make_bool(true);
                res["enabled"] = Value::make_bool(bluetooth_enabled.load());
                res["discoverable"] = Value::make_bool(bluetooth_discoverable.load());
                res["deviceName"] = Value::make_str("OpenStation Max");
                return res;
            }
        }

        if (name == "play_sound") {
            std::string kind = args.get("kind") ? args.get("kind")->as_str("wake") : "wake";
            if (kind == "alarm") {
                audio.play_timer_alarm();
            } else if (kind == "error") {
                audio.play_error_chime();
            } else if (kind == "tone") {
                int f = args.get("freq_hz") ? std::clamp(args.get("freq_hz")->as_int(440), 80, 8000) : 440;
                int dur = args.get("duration_ms") ? std::clamp(args.get("duration_ms")->as_int(700), 100, 4000) : 700;
                bool sweep = args.get("sweep") ? args.get("sweep")->as_bool(false) : false;
                audio.play_test_tone(f, dur, sweep);
            } else {
                audio.play_wake_chime();
            }
            res["ok"] = Value::make_bool(true);
            res["kind"] = Value::make_str(kind);
            return res;
        }

        if (name == "set_mic_mute") {
            bool muted = args.get("muted") ? args.get("muted")->as_bool(true) : true;
            toggle_mic_mute_state(muted, &muted);
            res["ok"] = Value::make_bool(true);
            res["muted"] = Value::make_bool(muted);
            if (muted) res["stopSession"] = Value::make_bool(true);
            return res;
        }

        if (name == "set_mic_sensitivity") {
            int sens = args.get("sensitivity") ? std::clamp(args.get("sensitivity")->as_int(85), 10, 100) : 85;
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                cfg.audio.mic_sensitivity = sens;
                cfg.sanitize_and_validate();
                c = cfg;
            }
            audio.update_config(c.audio);
            assistant.set_mic_sensitivity(c.audio.mic_sensitivity);
            save_cfg(c);
            res["ok"] = Value::make_bool(true);
            res["micSensitivity"] = Value::make_int(c.audio.mic_sensitivity);
            return res;
        }

        // --- LED Ring, Front Matrix Screen & Timers ---
        if (name == "set_led_ring") {
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                if (const auto* m = args.get("mode"); m && m->is_str() && is_valid_ring_mode(m->as_str())) {
                    std::string mode = m->as_str();
                    cfg.led_ring.mode = (mode == "spectrum") ? "music" : mode;
                }
                if (const auto* col = args.get("color"); col && col->is_str()) {
                    cfg.led_ring.color = col->as_str();
                }
                if (const auto* scol = args.get("secondary_color"); scol && scol->is_str()) {
                    cfg.led_ring.secondary_color = scol->as_str();
                }
                if (const auto* br = args.get("brightness"); br && br->is_num()) {
                    cfg.led_ring.brightness = std::clamp(br->as_int(160), 0, 255);
                    cfg.led_ring.auto_brightness = false;
                }
                if (const auto* ab = args.get("auto_brightness"); ab && ab->is_bool()) {
                    cfg.led_ring.auto_brightness = ab->as_bool(true);
                }
                if (const auto* sp = args.get("speed"); sp && sp->is_num()) {
                    cfg.led_ring.speed = std::clamp(sp->as_int(55), 1, 100);
                }
                cfg.sanitize_and_validate();
                c = cfg;
            }
            leds.update_config(c.led_ring, c.led_screen);
            save_cfg(c);
            res["ok"] = Value::make_bool(true);
            res["mode"] = Value::make_str(c.led_ring.mode);
            res["color"] = Value::make_str(c.led_ring.color);
            res["secondaryColor"] = Value::make_str(c.led_ring.secondary_color);
            res["brightness"] = Value::make_int(c.led_ring.brightness);
            res["speed"] = Value::make_int(c.led_ring.speed);
            return res;
        }

        if (name == "set_led_screen") {
            DaemonConfig c;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                if (const auto* m = args.get("mode"); m && m->is_str() && is_valid_screen_mode(m->as_str())) {
                    cfg.led_screen.mode = m->as_str();
                }
                if (const auto* t = args.get("text"); t && t->is_str()) {
                    cfg.led_screen.text = t->as_str();
                    if (!args.get("mode")) cfg.led_screen.mode = "text";
                }
                if (const auto* col = args.get("color"); col && col->is_str()) {
                    cfg.led_screen.color = col->as_str();
                }
                if (const auto* br = args.get("brightness"); br && br->is_num()) {
                    cfg.led_screen.brightness = std::clamp(br->as_int(100), 0, 100);
                    cfg.led_screen.auto_brightness = false;
                }
                if (const auto* ab = args.get("auto_brightness"); ab && ab->is_bool()) {
                    cfg.led_screen.auto_brightness = ab->as_bool(true);
                }
                if (const auto* sp = args.get("scroll_speed"); sp && sp->is_num()) {
                    cfg.led_screen.scroll_speed = std::clamp(sp->as_int(45), 1, 100);
                }
                cfg.sanitize_and_validate();
                c = cfg;
            }
            leds.update_config(c.led_ring, c.led_screen);
            save_cfg(c);
            res["ok"] = Value::make_bool(true);
            res["screenConnected"] = Value::make_bool(leds.screen_present());
            res["mode"] = Value::make_str(c.led_screen.mode);
            return res;
        }

        if (name == "show_screen_banner") {
            std::string txt = args.get("text") ? args.get("text")->as_str() : "";
            if (txt.empty()) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("text is required");
                return res;
            }
            std::string col = args.get("color") ? args.get("color")->as_str("#00dcff") : "#00dcff";
            int dur = args.get("duration_ms") ? std::clamp(args.get("duration_ms")->as_int(4500), 500, 20000) : 4500;
            uint8_t r = 0, g = 220, b = 255;
            parse_hex_rgb(col, r, g, b);
            const int shown_ms = leds.trigger_screen_text(txt, r, g, b, dur);
            res["ok"] = Value::make_bool(true);
            res["screenConnected"] = Value::make_bool(leds.screen_present());
            res["durationMs"] = Value::make_int(shown_ms);
            return res;
        }

        if (name == "manage_timer") {
            std::string act = args.get("action") ? args.get("action")->as_str("list") : "list";
            if (act == "set") {
                int sec = args.get("seconds") ? args.get("seconds")->as_int(0) : 0;
                if (sec < 1 || sec > 86400) {
                    res["ok"] = Value::make_bool(false);
                    res["error"] = Value::make_str("seconds must be 1..86400");
                    return res;
                }
                std::string label = args.get("label") ? args.get("label")->as_str() : "";
                int id = timers.set_timer(sec, label);
                leds.trigger_flash(255, 165, 0, 500);
                leds.trigger_task_icon("timer", 255, 185, 64, 5200);
                res["ok"] = Value::make_bool(true);
                res["id"] = Value::make_int(id);
                res["seconds"] = Value::make_int(sec);
                if (!label.empty()) res["label"] = Value::make_str(label);
                res["activeTimers"] = timers.list_timers_json();
                res["stopSession"] = Value::make_bool(true);
                return res;
            }
            if (act == "cancel" || act == "stop") {
                RingingAlarm stopped_ring;
                const bool stopped_active = stop_ringing_alarm(stopped_ring);
                std::string target = args.get("target") ? args.get("target")->as_str() : "";
                int removed = timers.cancel_timer(target);
                if (removed > 0 || stopped_active) leds.trigger_task_icon("check", 72, 238, 145, 3600);
                res["ok"] = Value::make_bool(removed > 0 || stopped_active);
                res["removed"] = Value::make_int(removed);
                res["stoppedRinging"] = Value::make_bool(stopped_active);
                res["activeTimers"] = timers.list_timers_json();
                res["stopSession"] = Value::make_bool(true);
                return res;
            }
            res["ok"] = Value::make_bool(true);
            res["timers"] = timers.list_timers_json();
            return res;
        }

        // --- TV, HDMI-CEC, Remote, Typing, Yandex Music & Apps ---
        if (name == "tv_hdmi_cec") {
            std::string act = args.get("action") ? normalize_cec_action(args.get("action")->as_str()) : "";
            if (act != "wake" && act != "standby" && act != "vol_up" && act != "vol_down" && act != "mute") {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("unknown CEC action");
                return res;
            }
            exec_hdmi_cec_action(act);
            if (act == "wake") uinput.send_key(143); // KEY_WAKEUP
            leds.trigger_task_icon("tv", 110, 210, 255, 4500);
            json::Value payload = json::Value::make_obj();
            payload["cmd"] = Value::make_str("cec");
            payload["action"] = Value::make_str(act);
            send_udp_json(8086, payload.dump(-1));
            res["ok"] = Value::make_bool(true);
            res["action"] = Value::make_str(act);
            res["stopSession"] = Value::make_bool(true);
            return res;
        }

        if (name == "remote_control" || name == "media_control") {
            std::string act = args.get("action") ? args.get("action")->as_str() : "";
            int repeat = args.get("repeat") ? std::clamp(args.get("repeat")->as_int(1), 1, 10) : 1;
            bool ok = false;
            for (int r = 0; r < repeat; ++r) {
                if (r > 0) usleep(45000);
                if (act == "home") {
                    trigger_go_home();
                    ok = true;
                } else {
                    ok = uinput.send_android_action(act);
                }
                if (!ok) break;
            }
            if (ok) {
                if (act == "home") leds.trigger_task_icon("apps", 232, 198, 134, 3600);
            }
            res["ok"] = Value::make_bool(ok);
            res["action"] = Value::make_str(act);
            res["repeat"] = Value::make_int(repeat);
            res["stopSession"] = Value::make_bool(true);
            return res;
        }

        if (name == "setup_remote") {
            json::Value payload = json::Value::make_obj();
            payload["cmd"] = json::Value::make_str("setup_remote");
            bool sent = ensure_launcher_service_udp(8086) && send_udp_json(8086, payload.dump(-1));
            if (!sent) {
                sent = spawn_detached({
                    "/system/bin/am", "start",
                    "-n", "com.openstation.launcher/.RemoteSetupActivity"
                });
            }
            if (sent) {
                leds.trigger_task_icon("settings", 0, 212, 255, 4500);
                leds.trigger_screen_text("ПУЛЬТ...", 0, 212, 255, 4500);
            }
            res["ok"] = Value::make_bool(sent);
            res["message"] = Value::make_str(sent ? "Открываю настройку и поиск пульта на телевизоре." : "Не удалось открыть настройку пульта.");
            res["stopSession"] = Value::make_bool(true);
            return res;
        }

        if (name == "find_remote") {
            json::Value payload = Value::make_obj();
            payload["cmd"] = Value::make_str("find_remote");
            bool sent = send_udp_json(8086, payload.dump(-1));
            leds.trigger_flash(232, 198, 134, 2400);
            leds.trigger_screen_text("ПУЛЬТ!", 232, 198, 134, 4500);
            res["ok"] = Value::make_bool(sent);
            res["message"] = Value::make_str(sent ? "Отправила сигнал поиска на BLE-пульт — он зазвенит."
                                                  : "Не удалось связаться с BLE-сервисом пульта.");
            res["stopSession"] = Value::make_bool(true);
            return res;
        }

        if (name == "type_text") {
            std::string txt = args.get("text") ? args.get("text")->as_str() : "";
            if (txt.empty()) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("text is required");
                return res;
            }
            bool press_enter = args.get("press_enter") ? args.get("press_enter")->as_bool(false) : false;
            dispatch_remote_text(txt);
            if (press_enter) {
                usleep(80000);
                uinput.send_android_action("ok");
            }
            res["ok"] = Value::make_bool(true);
            res["typed"] = Value::make_str(txt);
            res["pressEnter"] = Value::make_bool(press_enter);
            res["stopSession"] = Value::make_bool(true);
            return res;
        }

        if (name == "music_control") {
            std::string act = args.get("action") ? args.get("action")->as_str() : "";
            std::string query = args.get("query") ? args.get("query")->as_str() : "";
            std::string mood = args.get("mood") ? args.get("mood")->as_str("any") : "any";
            bool open_ui = args.get("open_ui") ? args.get("open_ui")->as_bool(false) : false;

            const auto* provider_arg = args.get("provider");
            const auto provider = provider_arg ? provider_arg->as_str() : "";
            if (provider == "spotify" || (provider.empty() && act != "open" && spotify_music.selected())) {
                const auto response = spotify_music.voice_command(args);
                json::Parser::parse(std::string(response.body.begin(), response.body.end()), res);
                const bool ok = response.status == 200;
                res["ok"] = Value::make_bool(ok);
                res["source"] = Value::make_str("spotify");
                res["action"] = Value::make_str(act);
                const auto* started = res.get("started");
                const auto* opened = res.get("opened");
                if (ok && ((started && started->as_bool()) || (opened && opened->as_bool()))) {
                    spotify_music.set_provider("spotify");
                    if (started && started->as_bool())
                        send_udp_json(8086, "{\"cmd\":\"music_action\",\"action\":\"PAUSE_ALL\"}");
                }
                if (ok && (act == "next" || act == "prev" || act == "previous" ||
                           act == "pause" || act == "stop")) {
                    res["stopSession"] = Value::make_bool(true);
                }
                return res;
            }

            if (act == "like") {
                leds.trigger_task_icon("heart", 255, 72, 110, 4800);
            }

            if (act == "open") {
                bool udp_ok = ensure_launcher_service_udp(8086);
                Value payload = Value::make_obj();
                payload["cmd"] = Value::make_str("launch_music");
                if (udp_ok) {
                    send_udp_json(8086, payload.dump(-1));
                } else {
                    spawn_detached({"/system/bin/am", "start", "-n", "com.openstation.launcher/.YandexMusicActivity"});
                }
                res["ok"] = Value::make_bool(true);
                res["action"] = Value::make_str("open");
                res["music"] = get_music_json();
                res["stopSession"] = Value::make_bool(true);
                return res;
            }

            if (act == "play_my_wave" || act == "play_query" || act == "play_liked") {
                if (!ensure_launcher_service_udp(8086)) {
                    res["ok"] = Value::make_bool(false);
                    res["error"] = Value::make_str("StationAudioService (UDP 8086) did not respond");
                    return res;
                }
                if (act == "play_query" && query.empty()) {
                    act = "play_my_wave";
                }
                uint64_t prev_seq = 0;
                std::string prev_track_id;
                {
                    std::lock_guard<std::mutex> lk(music_mu);
                    prev_seq = music_state.seq;
                    prev_track_id = music_state.track_id;
                }

                Value payload = Value::make_obj();
                if (act == "play_my_wave") {
                    payload["cmd"] = Value::make_str("play_my_wave");
                    payload["mood"] = Value::make_str(mood.empty() ? "any" : mood);
                    payload["openUi"] = Value::make_bool(open_ui);
                } else if (act == "play_query") {
                    payload["cmd"] = Value::make_str("play_query");
                    payload["query"] = Value::make_str(query);
                    payload["openUi"] = Value::make_bool(open_ui);
                } else {
                    payload["cmd"] = Value::make_str("music_action");
                    payload["action"] = Value::make_str("PLAY_LIKED");
                }
                send_udp_json(8086, payload.dump(-1));

                MusicPlaybackState cur;
                uint64_t seen_seq = prev_seq;
                bool saw_buffering = false;
                auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
                while (!g_stop.load() && std::chrono::steady_clock::now() < deadline) {
                    {
                        std::lock_guard<std::mutex> lk(music_mu);
                        cur = music_state;
                    }
                    if (cur.seq > seen_seq) {
                        seen_seq = cur.seq;
                        if (cur.buffering) {
                            saw_buffering = true;
                        } else if (!cur.error.empty()) {
                            break;
                        } else if (saw_buffering && cur.playing && !cur.title.empty()) {
                            break;
                        } else if (!cur.track_id.empty() && cur.track_id != prev_track_id && cur.playing) {
                            break;
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(60));
                }
                {
                    std::lock_guard<std::mutex> lk(music_mu);
                    cur = music_state;
                }

                bool auth_req = (cur.error.rfind("AUTH_REQUIRED:", 0) == 0);
                std::string err_clean = cur.error;
                if (auth_req) {
                    err_clean = err_clean.substr(strlen("AUTH_REQUIRED:"));
                    while (!err_clean.empty() && err_clean.front() == ' ') err_clean.erase(err_clean.begin());
                }
                bool has_err = !err_clean.empty();
                res["ok"] = Value::make_bool(!has_err);
                res["action"] = Value::make_str(act);
                res["playing"] = Value::make_bool(cur.playing);
                res["buffering"] = Value::make_bool(cur.buffering);
                res["source"] = Value::make_str(cur.source_label);
                res["hasAuth"] = Value::make_bool(cur.has_auth);
                res["authRequired"] = Value::make_bool(auth_req);
                if (!cur.track_id.empty()) {
                    res["trackId"] = Value::make_str(cur.track_id);
                    res["title"] = Value::make_str(cur.title);
                    res["artist"] = Value::make_str(cur.artist);
                    if (!cur.album.empty()) res["album"] = Value::make_str(cur.album);
                }
                if (!cur.codec_label.empty()) res["codec"] = Value::make_str(cur.codec_label);
                if (has_err) res["error"] = Value::make_str(err_clean);
                if (!auth_req) {
                    res["stopSession"] = Value::make_bool(true);
                }
                return res;
            }

            std::string player_act;
            std::string uinput_act;
            if (act == "play_pause") {
                player_act = "PLAY_PAUSE";
                uinput_act = "play_pause";
            } else if (act == "play") {
                player_act = "RESUME";
                uinput_act = "play_pause";
            } else if (act == "pause") {
                player_act = "PAUSE";
                uinput_act = "play_pause";
            } else if (act == "stop") {
                player_act = "STOP";
                uinput_act = "stop";
            } else if (act == "next") {
                player_act = "NEXT";
                uinput_act = "next";
            } else if (act == "prev" || act == "previous") {
                player_act = "PREV";
                uinput_act = "prev";
            } else if (act == "like") {
                player_act = "LIKE";
            } else if (act == "dislike") {
                player_act = "DISLIKE";
            } else {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("unknown music action");
                return res;
            }

            if (act == "play") {
                ensure_launcher_service_udp(8086);
            }
            if (is_udp_port_bound(8086)) {
                uint64_t prev_seq = 0;
                std::string prev_track_id;
                bool prev_liked = false;
                {
                    std::lock_guard<std::mutex> lk(music_mu);
                    prev_seq = music_state.seq;
                    prev_track_id = music_state.track_id;
                    prev_liked = music_state.liked;
                }
                Value payload = Value::make_obj();
                payload["cmd"] = Value::make_str("music_action");
                payload["action"] = Value::make_str(player_act);
                send_udp_json(8086, payload.dump(-1));

                if (act == "next" || act == "prev" || act == "dislike" || act == "like") {
                    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
                    MusicPlaybackState cur;
                    while (!g_stop.load() && std::chrono::steady_clock::now() < deadline) {
                        {
                            std::lock_guard<std::mutex> lk(music_mu);
                            cur = music_state;
                        }
                        if (cur.seq > prev_seq) {
                            if (act == "like") {
                                if (cur.liked != prev_liked || !cur.error.empty()) break;
                            } else if ((!cur.buffering && cur.track_id != prev_track_id) || !cur.error.empty()) {
                                break;
                            }
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(60));
                    }
                }
                MusicPlaybackState snap;
                {
                    std::lock_guard<std::mutex> lk(music_mu);
                    snap = music_state;
                }
                bool auth_req = (snap.error.rfind("AUTH_REQUIRED:", 0) == 0);
                res["ok"] = Value::make_bool(!auth_req);
                res["backend"] = Value::make_str("native_udp");
                res["action"] = Value::make_str(act);
                if (!snap.title.empty()) {
                    res["title"] = Value::make_str(snap.title);
                    res["artist"] = Value::make_str(snap.artist);
                }
                res["playing"] = Value::make_bool(snap.playing);
                res["liked"] = Value::make_bool(snap.liked);
                if (auth_req) {
                    res["authRequired"] = Value::make_bool(true);
                    res["error"] = Value::make_str(snap.error);
                } else {
                    if (act == "next" || act == "prev" || act == "previous") {
                        res["silent"] = Value::make_bool(true);
                    }
                    res["stopSession"] = Value::make_bool(true);
                }
                return res;
            } else if (!uinput_act.empty()) {
                bool ok = uinput.send_android_action(uinput_act);
                res["ok"] = Value::make_bool(ok);
                res["backend"] = Value::make_str("uinput");
                res["action"] = Value::make_str(act);
                if (act == "next" || act == "prev" || act == "previous") {
                    res["silent"] = Value::make_bool(true);
                }
                res["stopSession"] = Value::make_bool(true);
                return res;
            }
            res["ok"] = Value::make_bool(false);
            res["error"] = Value::make_str("player service unavailable");
            return res;
        }

        if (name == "radio_control") {
            const std::string act = args.get("action") ? args.get("action")->as_str("play") : "play";
            const std::string query = args.get("query") ? args.get("query")->as_str() : "";
            const std::string url = args.get("url") ? args.get("url")->as_str() : "";
            const bool open_ui = args.get("open_ui") ? args.get("open_ui")->as_bool(false) : false;

            if (act == "open") {
                const bool udp_ok = ensure_launcher_service_udp(8086);
                Value payload = Value::make_obj();
                payload["cmd"] = Value::make_str("launch_radio");
                bool sent = udp_ok && send_udp_json(8086, payload.dump(-1));
                if (!sent) {
                    sent = spawn_detached({"/system/bin/am", "start", "-n", "com.openstation.launcher/.RadioActivity"});
                }
                res["ok"] = Value::make_bool(sent);
                res["action"] = Value::make_str("open");
                res["stopSession"] = Value::make_bool(true);
                return res;
            }

            if (act == "list") {
                const auto all = internet_radio.list_stations();
                Value arr = Value::make_arr();
                for (size_t i = 0; i < all.size() && i < 25; ++i) {
                    Value item = Value::make_obj();
                    item["id"] = Value::make_str(all[i].id);
                    item["name"] = Value::make_str(all[i].name);
                    item["genre"] = Value::make_str(all[i].genre);
                    item["favorite"] = Value::make_bool(all[i].favorite);
                    arr.push(std::move(item));
                }
                res["ok"] = Value::make_bool(true);
                res["stations"] = std::move(arr);
                return res;
            }

            if (act == "search") {
                std::vector<RadioStation> matches;
                if (auto local = internet_radio.match_local_station(query)) {
                    matches.push_back(*local);
                }
                if (matches.empty() || !query.empty()) {
                    auto online = internet_radio.search_online(query, "", 8);
                    for (auto& st : online) {
                        matches.push_back(std::move(st));
                        if (matches.size() >= 10) break;
                    }
                }
                Value arr = Value::make_arr();
                for (const auto& st : matches) arr.push(st.to_json());
                res["ok"] = Value::make_bool(!arr.arr_val.empty());
                res["query"] = Value::make_str(query);
                res["stations"] = std::move(arr);
                return res;
            }

            if (act == "pause" || act == "stop") {
                const bool sent = is_udp_port_bound(8086) && [&]() {
                    Value payload = Value::make_obj();
                    payload["cmd"] = Value::make_str("radio_action");
                    payload["action"] = Value::make_str(act == "pause" ? "PAUSE" : "STOP");
                    return send_udp_json(8086, payload.dump(-1));
                }();
                res["ok"] = Value::make_bool(sent);
                res["action"] = Value::make_str(act);
                res["stopSession"] = Value::make_bool(true);
                return res;
            }

            if (act == "next" || act == "prev" || act == "previous") {
                const int delta = (act == "next") ? 1 : -1;
                auto target = internet_radio.adjacent_station(current_radio_station_id(), delta, false);
                if (!target.has_value()) {
                    res["ok"] = Value::make_bool(false);
                    res["error"] = Value::make_str("Нет доступных радиостанций");
                    return res;
                }
                MusicPlaybackState snap;
                const bool ok = trigger_radio_station_play(*target, open_ui, true, true, &snap);
                res["ok"] = Value::make_bool(ok && snap.error.empty());
                res["action"] = Value::make_str(act);
                res["station"] = target->to_json();
                res["playing"] = Value::make_bool(snap.playing);
                res["sourceLabel"] = Value::make_str(target->name);
                if (!snap.title.empty()) res["title"] = Value::make_str(snap.title);
                if (!snap.artist.empty()) res["artist"] = Value::make_str(snap.artist);
                if (!snap.error.empty()) res["error"] = Value::make_str(snap.error);
                res["silent"] = Value::make_bool(true);
                res["stopSession"] = Value::make_bool(true);
                return res;
            }

            // Default: play
            RadioStation target;
            std::string err;
            if (!resolve_radio_target("", url, "", "", query, true, target, err)) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str(err);
                return res;
            }
            MusicPlaybackState snap;
            const bool launched = trigger_radio_station_play(target, open_ui, true, true, &snap);
            const bool has_err = !launched || (!snap.error.empty() && snap.source == "radio");
            res["ok"] = Value::make_bool(!has_err);
            res["action"] = Value::make_str("play");
            res["station"] = target.to_json();
            res["playing"] = Value::make_bool(snap.playing);
            res["buffering"] = Value::make_bool(snap.buffering);
            res["sourceLabel"] = Value::make_str(target.name);
            if (!snap.title.empty()) res["title"] = Value::make_str(snap.title);
            if (!snap.artist.empty()) res["artist"] = Value::make_str(snap.artist);
            if (!launched && snap.error.empty()) {
                res["error"] = Value::make_str("Сервис воспроизведения недоступен");
            } else if (!snap.error.empty()) {
                res["error"] = Value::make_str(snap.error);
            }
            res["stopSession"] = Value::make_bool(true);
            return res;
        }

        if (name == "manage_apps") {
            std::string act = args.get("action") ? args.get("action")->as_str("list") : "list";
            if (act == "list") {
                res["ok"] = Value::make_bool(true);
                res["apps"] = list_apps_json_arr();
                return res;
            }
            if (act == "open_url") {
                std::string url = args.get("url") ? args.get("url")->as_str() : "";
                bool valid_url = (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0);
                for (unsigned char ch : url) {
                    if (ch <= 0x20) { valid_url = false; break; }
                }
                if (!valid_url) {
                    res["ok"] = Value::make_bool(false);
                    res["error"] = Value::make_str("valid http:// or https:// url is required");
                    return res;
                }
                bool spawned = spawn_detached({
                    "/system/bin/am", "start",
                    "-a", "android.intent.action.VIEW",
                    "-d", url
                });
                if (spawned) leds.trigger_task_icon("browser", 56, 208, 255, 5600);
                res["ok"] = Value::make_bool(spawned);
                res["url"] = Value::make_str(url);
                res["stopSession"] = Value::make_bool(true);
                return res;
            }
            std::string q = args.get("app") ? args.get("app")->as_str() : "";
            if (q.empty()) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("app name or package is required");
                return res;
            }
            if (act == "launch") {
                if (openstation::is_market_query(q)) {
                    launch_market_activity();
                    res["ok"] = Value::make_bool(true);
                    res["package"] = Value::make_str(openstation::kVirtualMarketPkg);
                    res["label"] = Value::make_str(openstation::kVirtualMarketLabel);
                    res["stopSession"] = Value::make_bool(true);
                    return res;
                }
                if (is_yandex_music_query(q)) {
                    launch_music_activity();
                    res["ok"] = Value::make_bool(true);
                    res["label"] = Value::make_str("Яндекс Музыка · Моя волна");
                    res["stopSession"] = Value::make_bool(true);
                    return res;
                }
                std::string pkg, matched_label;
                resolve_app_pkg(q, pkg, matched_label);
                if (pkg.empty() || !is_valid_package_name(pkg)) {
                    res["ok"] = Value::make_bool(false);
                    res["error"] = Value::make_str("app not found");
                    return res;
                }
                Value payload = Value::make_obj();
                payload["cmd"] = Value::make_str("launch");
                payload["package"] = Value::make_str(pkg);
                send_udp_json(8086, payload.dump(-1));
                if (!is_udp_port_bound(8086)) {
                    spawn_detached({
                        "/system/bin/monkey", "-p", pkg,
                        "-c", "android.intent.category.LEANBACK_LAUNCHER",
                        "-c", "android.intent.category.LAUNCHER",
                        "1"
                    });
                }
                trigger_task_icon_for_app(pkg, matched_label);
                res["ok"] = Value::make_bool(true);
                res["package"] = Value::make_str(pkg);
                res["label"] = Value::make_str(matched_label);
                res["stopSession"] = Value::make_bool(true);
                return res;
            }
            if (act == "close") {
                if (is_yandex_music_query(q)) {
                    Value payload = Value::make_obj();
                    payload["cmd"] = Value::make_str("music_action");
                    payload["action"] = Value::make_str("PAUSE");
                    send_udp_json(8086, payload.dump(-1));
                    uinput.send_android_action("home");
                    res["ok"] = Value::make_bool(true);
                    res["action"] = Value::make_str("minimized_home");
                    return res;
                }
                std::string pkg, matched_label;
                resolve_app_pkg(q, pkg, matched_label);
                if (pkg.empty() || !is_valid_package_name(pkg)) {
                    res["ok"] = Value::make_bool(false);
                    res["error"] = Value::make_str("app not found");
                    return res;
                }
                if (pkg == "com.openstation.launcher" || pkg == "com.openstation.ime") {
                    uinput.send_android_action("home");
                    res["ok"] = Value::make_bool(true);
                    res["package"] = Value::make_str(pkg);
                    res["note"] = Value::make_str("core OpenStation service kept alive; returned to Home");
                    return res;
                }
                ShellResult sr = run_shell_with_timeout("/system/bin/am force-stop " + pkg, 4, 512);
                res["ok"] = Value::make_bool(!sr.timed_out && sr.exit_code == 0);
                res["package"] = Value::make_str(pkg);
                if (!sr.output.empty()) res["output"] = Value::make_str(sr.output);
                return res;
            }
            res["ok"] = Value::make_bool(false);
            res["error"] = Value::make_str("unknown manage_apps action");
            return res;
        }

        if (name == "list_apps") {
            res["ok"] = Value::make_bool(true);
            res["apps"] = list_apps_json_arr();
            return res;
        }

        if (name == "launch_app") {
            std::string q = args.get("app") ? args.get("app")->as_str() : "";
            if (openstation::is_market_query(q)) {
                launch_market_activity();
                res["ok"] = Value::make_bool(true);
                res["package"] = Value::make_str(openstation::kVirtualMarketPkg);
                res["label"] = Value::make_str(openstation::kVirtualMarketLabel);
                return res;
            }
            if (is_yandex_music_query(q)) {
                launch_music_activity();
                res["ok"] = Value::make_bool(true);
                res["label"] = Value::make_str("Яндекс Музыка · Моя волна");
                return res;
            }
            std::string pkg, matched_label;
            resolve_app_pkg(q, pkg, matched_label);
            if (pkg.empty() || !is_valid_package_name(pkg)) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("app not found");
                return res;
            }
            Value payload = Value::make_obj();
            payload["cmd"] = Value::make_str("launch");
            payload["package"] = Value::make_str(pkg);
            send_udp_json(8086, payload.dump(-1));
            if (!is_udp_port_bound(8086)) {
                spawn_detached({
                    "/system/bin/monkey", "-p", pkg,
                    "-c", "android.intent.category.LEANBACK_LAUNCHER",
                    "-c", "android.intent.category.LAUNCHER",
                    "1"
                });
            }
            trigger_task_icon_for_app(pkg, matched_label);
            res["ok"] = Value::make_bool(true);
            res["package"] = Value::make_str(pkg);
            res["label"] = Value::make_str(matched_label);
            return res;
        }

        if (name == "mqtt_publish") {
            std::string topic = args.get("topic") ? args.get("topic")->as_str() : "";
            std::string payload = args.get("payload") ? args.get("payload")->as_str() : "";
            bool retain = args.get("retain") ? args.get("retain")->as_bool(false) : false;
            if (topic.empty()) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("topic is required");
                return res;
            }
            if (!mqtt.is_connected()) {
                res["ok"] = Value::make_bool(false);
                res["error"] = Value::make_str("MQTT broker is not connected or disabled");
                return res;
            }
            bool sent = mqtt.publish(topic, payload, retain);
            res["ok"] = Value::make_bool(sent);
            res["topic"] = Value::make_str(topic);
            return res;
        }

        if (name == "ha_get_states") {
            HomeAssistantConfig ha;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                ha = cfg.home_assistant;
            }
            std::string domain = args.get("domain") ? args.get("domain")->as_str() : "";
            std::string query = args.get("query") ? args.get("query")->as_str() : "";
            return openstation::ha_fetch_states_with(
                ha, openstation::http_perform, domain, query,
                /*for_assistant=*/true, /*max_items=*/60, &g_stop).body;
        }

        if (name == "ha_call_service") {
            HomeAssistantConfig ha;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                ha = cfg.home_assistant;
            }
            std::string domain = args.get("domain") ? args.get("domain")->as_str() : "";
            std::string service = args.get("service") ? args.get("service")->as_str() : "";
            std::string entity_id = args.get("entity_id") ? args.get("entity_id")->as_str() : "";
            Value extra = Value::make_obj();
            if (const auto* dj = args.get("data_json"); dj && dj->is_str() && !dj->as_str().empty()) {
                Value parsed;
                if (!json::Parser::parse(dj->as_str(), parsed) || !parsed.is_obj()) {
                    res["ok"] = Value::make_bool(false);
                    res["error"] = Value::make_str("data_json must be a JSON object");
                    return res;
                }
                extra = std::move(parsed);
            }
            if (const auto* b = args.get("brightness_pct"); b && b->is_num()) {
                extra["brightness_pct"] = Value::make_int(std::clamp(b->as_int(100), 0, 100));
            }
            if (const auto* t = args.get("temperature"); t && t->is_num()) {
                extra["temperature"] = Value::make_num(t->as_double(22.0));
            }
            auto r = openstation::ha_call_service_with(
                ha, openstation::http_perform, domain, service, entity_id,
                &extra, /*allow_assistant_domains=*/true, &g_stop);
            if (r.body.get("ok") && r.body.get("ok")->as_bool(false)) {
                leds.trigger_task_icon("sparkle", 80, 220, 255, 3600);
            }
            return r.body;
        }

        if (name == "zigbee_list_devices") {
            return zigbee.get_status_json();
        }

        if (name == "zigbee_control") {
            std::string target = args.get("device") ? args.get("device")->as_str() : "";
            std::string command = args.get("command") ? args.get("command")->as_str() : "";
            int value = args.get("value") ? args.get("value")->as_int(-1) : -1;
            std::string err;
            bool ok = zigbee.control_device(target, command, value, &err);
            res["ok"] = Value::make_bool(ok);
            if (!ok) res["error"] = Value::make_str(err.empty() ? "zigbee_control_failed" : err);
            else leds.trigger_task_icon("sparkle", 0, 220, 180, 3200);
            return res;
        }

        if (name == "zigbee_permit_join") {
            int sec = args.get("seconds") ? args.get("seconds")->as_int(120) : 120;
            bool ok = zigbee.set_permit_join(sec);
            res["ok"] = Value::make_bool(ok);
            res["seconds"] = Value::make_int(std::clamp(sec, 0, 254));
            if (ok && sec > 0) leds.trigger_task_icon("sparkle", 0, 200, 255, 3500);
            return res;
        }

        if (name == "stop_assistant") {
            res["ok"] = Value::make_bool(true);
            res["stopSession"] = Value::make_bool(true);
            return res;
        }

        if (plugins.has_tool(name)) {
            leds.trigger_task_icon("settings", 0, 212, 255, 3200);
            return plugins.execute_tool(name, args, &g_stop);
        }

        res["ok"] = Value::make_bool(false);
        res["error"] = Value::make_str("unknown tool");
        return res;
    };
    acb.get_plugin_tools = [&]() -> json::Value {
        return plugins.get_assistant_tool_decls();
    };
    acb.get_plugin_instructions = [&]() -> std::string {
        return plugins.get_assistant_prompt_suffix();
    };

    auto dsp_plugin = std::make_shared<openstation::DspPlugin>();
    plugins.register_native_plugin(dsp_plugin);
    // "Плавная громкость": quiet low end of the volume slider. Settings changes re-apply the current
    // volume at once (same percent, so a pending startup ramp is unaffected); saved settings loaded by
    // plugins.init() only update the curve, and the regular volume apply picks them up.
    std::atomic<bool> volume_curve_live{false};
    auto volume_curve_plugin = std::make_shared<openstation::VolumeCurvePlugin>();
    {
        openstation::VolumeCurveHost vch;
        vch.apply_curve = [&](const openstation::QuietLowEnd& q) {
            openstation::set_quiet_low_end(q);
            if (volume_curve_live.load()) {
                reapply_current_volume_and_route(/*force_vol=*/true, /*apply_route_now=*/false);
            }
        };
        vch.current_pct = [&]() { return volume_osd_pct.load(); };
        volume_curve_plugin->set_host(std::move(vch));
    }
    plugins.register_native_plugin(volume_curve_plugin);

    PluginCallbacks pcb;
    pcb.execute_builtin_tool = [&](const std::string& tname, const json::Value& targs) -> json::Value {
        if (plugins.has_tool(tname)) {
            json::Value er = json::Value::make_obj();
            er["ok"] = json::Value::make_bool(false);
            er["error"] = json::Value::make_str("recursive plugin tool call blocked");
            return er;
        }
        return acb.execute_tool(tname, targs);
    };
    pcb.mqtt_publish = [&](const std::string& topic, const std::string& payload, bool retain) -> bool {
        return mqtt.is_connected() && mqtt.publish(topic, payload, retain);
    };
    pcb.on_plugins_changed = [&]() {
        DaemonConfig c;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            c = cfg;
        }
        assistant.update_config(c.assistant);
    };

    DspHostCallbacks dsp_host;
    dsp_host.send_launcher_dsp = [&](const json::Value& payload) -> bool {
        if (!is_udp_port_bound(8086)) return false;
        return send_udp_json(8086, payload.dump(-1));
    };
    dsp_host.mixer_get_bool = [&](const char* ctrl, bool& out_val) -> bool {
        std::lock_guard<std::mutex> vol_lk(vol_apply_mu);
        return mixer.get_bool(ctrl, out_val);
    };
    dsp_host.mixer_set_bool = [&](const char* ctrl, bool val) -> bool {
        std::lock_guard<std::mutex> vol_lk(vol_apply_mu);
        return mixer.set_bool(ctrl, val);
    };
    dsp_host.on_hw_switches_changed = [&](bool weq, bool teq, bool wdrc, bool tdrc) {
        DaemonConfig c;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            if (cfg.audio.woofer_eq == weq && cfg.audio.tweeters_eq == teq &&
                cfg.audio.woofer_drc == wdrc && cfg.audio.tweeters_drc == tdrc) {
                return;
            }
            cfg.audio.woofer_eq = weq;
            cfg.audio.tweeters_eq = teq;
            cfg.audio.woofer_drc = wdrc;
            cfg.audio.tweeters_drc = tdrc;
            c = cfg;
        }
        save_cfg(c);
    };
    dsp_plugin->set_host_callbacks(std::move(dsp_host));

    plugins.init("/data/local/openstation/plugins", std::move(pcb));
    volume_curve_live.store(true);
    if (openstation::get_quiet_low_end().enabled) {
        reapply_current_volume_and_route(/*force_vol=*/true, /*apply_route_now=*/false);
    }

    DaemonConfig start_cfg;
    {
        std::lock_guard<std::mutex> lk(cfg_mu);
        start_cfg = cfg;
    }
    assistant.start(start_cfg.assistant, std::move(acb));

    DictationCallbacks dcb;
    dcb.send_event = [&](const json::Value& evt) {
        send_udp_json(8085, evt.dump(-1));
    };
    dcb.set_listening = [&](bool listening) {
        if (assistant.is_active() || wyoming.is_streaming()) return;
        leds.set_voice_state(listening ? VoiceVisualState::Listening : VoiceVisualState::Idle);
        set_music_duck(listening);
    };
    dcb.play_start_chime = [&]() {
        bool chime = true;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            chime = cfg.assistant.chime_enabled;
        }
        if (chime) audio.play_wake_chime();
    };
    dcb.play_error_chime = [&]() {
        audio.play_error_chime();
    };
    dcb.mic_muted = [&]() {
        std::lock_guard<std::mutex> lk(cfg_mu);
        return cfg.audio.mic_muted;
    };
    dcb.before_start = [&]() {
        if (assistant.is_active()) assistant.stop_session("keyboard_dictation");
    };
    dictation.start(std::move(dcb));

    wyoming.start(
        start_cfg.wyoming,
        [&](const int16_t* samples, size_t frames, int rate, int ch) {
            audio.play_pcm(samples, frames, rate, ch);
        },
        [&](const std::string& st) {
            if (!assistant.is_active()) {
                if (st == "streaming") leds.set_voice_state(VoiceVisualState::Listening);
                else if (st == "thinking") leds.set_voice_state(VoiceVisualState::Thinking);
                else if (st == "tts") leds.set_voice_state(VoiceVisualState::Speaking);
                else leds.set_voice_state(VoiceVisualState::Idle);
                set_music_duck(st == "streaming" || st == "thinking" || st == "tts");
            }
        });

    audio.set_spectrum_needed_cb([&]() {
        return leds.needs_spectrum();
    });

    audio.set_playback_reference_sink([&](const int16_t* pcm, size_t count) {
        assistant.feed_playback_16k(pcm, count);
    });

    std::mutex audio_recover_mu;
    auto recover_android_audio_services = [&]() {
        std::lock_guard<std::mutex> lk(audio_recover_mu);
        if (g_stop.load()) return;
        const std::string cmd = R"SH(
h_st=$(getprop init.svc.vendor.audio-hal-2-0 2>/dev/null | tr -d '\r\n')
a_st=$(getprop init.svc.audioserver 2>/dev/null | tr -d '\r\n')
if [ -n "$h_st" ] || [ -n "$a_st" ]; then
    stop audioserver 2>/dev/null || true
    stop vendor.audio-hal-2-0 2>/dev/null || true
    w=0
    while [ $w -lt 4 ]; do
        [ -z "$(pidof audioserver android.hardware.audio@2.0-service 2>/dev/null)" ] && break
        w=$((w+1))
        sleep 0.5
    done
    killall -9 audioserver android.hardware.audio@2.0-service 2>/dev/null || true
    # Find capture holders via the kernel's per-substream owner_pid. Do NOT walk /proc/*/fd/* here:
    # with ~2000 fds and one readlink fork each it takes ~40 s on the station, blowing the shell
    # timeout after audioserver/audio-hal were already stopped.
    for st in /proc/asound/card*/pcm*c/sub*/status; do
        pid=$(sed -n 's/^owner_pid[^0-9]*\([0-9][0-9]*\).*/\1/p' "$st" 2>/dev/null)
        [ -n "$pid" ] || continue
        # Match the full argv[0] (comm is truncated to 15 chars) against the exact stock
        # Yandex voice stack only; never kill arbitrary apps that merely contain "yandex".
        argv0=$(tr '\0' '\n' < "/proc/$pid/cmdline" 2>/dev/null | head -n 1)
        name=${argv0##*/}
        case "$name" in
            com.yandex.io.sdk|com.yandex.io.sdk:*|quasar|quasar_*|quasar-*)
                kill -9 "$pid" 2>/dev/null || true
                ;;
        esac
    done
    sleep 0.5
    start vendor.audio-hal-2-0 2>/dev/null || true
    i=0
    while [ $i -lt 12 ]; do
        h=$(getprop init.svc.vendor.audio-hal-2-0 2>/dev/null | tr -d '\r\n')
        [ "$h" = "running" ] && break
        i=$((i+1))
        sleep 0.5
    done
    start audioserver 2>/dev/null || true
    i=0
    while [ $i -lt 16 ]; do
        h=$(getprop init.svc.vendor.audio-hal-2-0 2>/dev/null | tr -d '\r\n')
        a=$(getprop init.svc.audioserver 2>/dev/null | tr -d '\r\n')
        [ "$h" = "running" ] && [ "$a" = "running" ] && break
        i=$((i+1))
        sleep 0.5
    done
    sleep 0.4
    echo "AUDIO_RECOVER_OK:$h:$a"
fi
)SH";
        ShellResult sr = run_shell_with_timeout(cmd, 25, 1024);
        LOGW("Audio", "Android audio service recovery finished (rc=%d, out=%s)",
             sr.exit_code, trim_ws_copy(sr.output).c_str());
        if (sr.output.find("AUDIO_RECOVER_OK:") == std::string::npos) {
            // The script may have been killed after stopping the services: never leave audio dead.
            ShellResult fix = run_shell_with_timeout(
                "start vendor.audio-hal-2-0 2>/dev/null; start audioserver 2>/dev/null; sleep 1; "
                "echo \"$(getprop init.svc.vendor.audio-hal-2-0):$(getprop init.svc.audioserver)\"",
                8, 256);
            LOGW("Audio", "Audio recovery did not complete; forced service start (%s)",
                 trim_ws_copy(fix.output).c_str());
        }
        if (!g_stop.load()) {
            if (!mixer.is_open()) {
                mixer.init(-1);
            }
            if (mixer.is_open()) {
                reapply_current_volume_and_route(true, true);
            }
        }
    };

    audio.start(
        start_cfg.audio,
        [&](const int16_t* pcm, size_t count, float rms, bool vqe_input) {
            // Keyboard dictation owns the microphone while it records (no wake word, no assistant).
            if (dictation.capturing()) {
                dictation.feed(pcm, count, rms, audio.processed_noise_level());
                return;
            }
            DaemonConfig c_snap;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                c_snap = cfg;
            }
            if (c_snap.assistant.uses_live_assistant()) {
                assistant.feed_audio_16k(pcm, count, rms, audio.processed_noise_level(), vqe_input);
            }
            if (c_snap.wyoming.enabled && (c_snap.assistant.mode == "wyoming" || !c_snap.assistant.enabled)) {
                wyoming.feed_audio_16k(pcm, count, rms);
            }
        },
        [&](const std::array<float, 24>& bands) {
            leds.set_spectrum(bands);
        },
        [&]() {
            return !assistant.is_active() && !wyoming.is_streaming() && !dictation.capturing();
        },
        recover_android_audio_services);

    audio.set_ws_audio_sink([&](const int16_t* pcm, size_t samples) {
        http.broadcast_ws_audio(pcm, samples);
    });

    mdns.start(start_cfg.device_hostname, start_cfg.web_port, start_cfg.wyoming.port);
    adb_mgr.start(start_cfg.network, start_cfg.device_hostname, [&](int adb_port) {
        mdns.update_adb_port(adb_port);
    });

    mqtt.start(start_cfg.mqtt, [&](const std::string& topic_suffix, const std::string& payload) {
        DaemonConfig next_c;
        bool dirty = false;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            if (topic_suffix == "ring/set") {
                json::Value v;
                if (json::Parser::parse(payload, v) && v.is_obj()) {
                    if (auto* s = v.get("state"); s && s->is_str()) {
                        if (s->as_str() == "OFF") cfg.led_ring.mode = "off";
                        else if (cfg.led_ring.mode == "off") cfg.led_ring.mode = "solid";
                    }
                    if (auto* b = v.get("brightness"); b && b->is_num()) {
                        cfg.led_ring.brightness = std::clamp(b->as_int(), 0, 255);
                        cfg.led_ring.auto_brightness = false;
                    }
                    if (auto* ef = v.get("effect"); ef && ef->is_str()) {
                        std::string m = ef->as_str();
                        if (is_valid_ring_mode(m)) {
                            cfg.led_ring.mode = (m == "spectrum") ? "music" : m;
                        }
                    }
                    if (auto* col = v.get("color"); col && col->is_obj()) {
                        int r = col->get("r") ? col->get("r")->as_int(0) : 0;
                        int g = col->get("g") ? col->get("g")->as_int(212) : 212;
                        int b = col->get("b") ? col->get("b")->as_int(255) : 255;
                        char hx[16];
                        snprintf(hx, sizeof(hx), "#%02x%02x%02x",
                                 std::clamp(r, 0, 255),
                                 std::clamp(g, 0, 255),
                                 std::clamp(b, 0, 255));
                        cfg.led_ring.color = hx;
                    }
                    dirty = true;
                }
            } else if (topic_suffix == "mute/set") {
                cfg.audio.mic_muted = (payload == "ON" || payload == "true" || payload == "1");
                dirty = true;
            } else if (topic_suffix == "woofer_vol/set") {
                int raw_v = std::clamp(atoi(payload.c_str()), 0, 255);
                int base_woo = curve_base_speaker_reg(std::max(1, volume_osd_pct.load()));
                cfg.audio.woofer_trim = std::clamp(raw_v - base_woo, -40, 40);
                dirty = true;
            } else if (topic_suffix == "route/set") {
                if (is_valid_output_route(payload)) {
                    cfg.audio.output_route = payload;
                    dirty = true;
                }
            } else if (topic_suffix.rfind("zigbee/", 0) == 0 && topic_suffix.size() > 11 &&
                       topic_suffix.rfind("/set") == topic_suffix.size() - 4) {
                std::string ieee = topic_suffix.substr(7, topic_suffix.size() - 11);
                json::Value v;
                if (json::Parser::parse(payload, v) && v.is_obj()) {
                    if (auto* st = v.get("state"); st && st->is_str()) {
                        std::string sv = st->as_str();
                        if (sv == "ON" || sv == "on") zigbee.control_device(ieee, "on");
                        else if (sv == "OFF" || sv == "off") zigbee.control_device(ieee, "off");
                        else if (sv == "TOGGLE" || sv == "toggle") zigbee.control_device(ieee, "toggle");
                    }
                    if (auto* br = v.get("brightness"); br && br->is_num()) {
                        int pct = std::clamp(br->as_int() * 100 / 254, 0, 100);
                        zigbee.control_device(ieee, "brightness", pct);
                    }
                    if (auto* ct = v.get("color_temp"); ct && ct->is_num()) {
                        zigbee.control_device(ieee, "color_temp", ct->as_int());
                    }
                    if (auto* tt = v.get("temperature"); tt && tt->is_num()) {
                        zigbee.control_device(ieee, "target_temp", static_cast<int>(tt->as_double() * 10.0 + 0.5));
                    }
                    if (auto* mode = v.get("hvac_mode"); mode && mode->is_str()) {
                        std::string mv = mode->as_str();
                        int mval = (mv == "off") ? 0 : (mv == "auto" ? 1 : (mv == "cool" ? 3 : 4));
                        zigbee.control_device(ieee, "hvac_mode", mval);
                    }
                } else {
                    if (payload == "ON" || payload == "on") zigbee.control_device(ieee, "on");
                    else if (payload == "OFF" || payload == "off") zigbee.control_device(ieee, "off");
                    else if (payload == "TOGGLE" || payload == "toggle") zigbee.control_device(ieee, "toggle");
                    else if (payload == "heat" || payload == "auto" || payload == "cool" || payload == "off") {
                        int mval = (payload == "off") ? 0 : (payload == "auto" ? 1 : (payload == "cool" ? 3 : 4));
                        zigbee.control_device(ieee, "hvac_mode", mval);
                    } else {
                        char* ep = nullptr;
                        double tv = std::strtod(payload.c_str(), &ep);
                        if (ep && ep != payload.c_str() && tv >= 5.0 && tv <= 45.0) {
                            zigbee.control_device(ieee, "target_temp", static_cast<int>(tv * 10.0 + 0.5));
                        }
                    }
                }
            } else if (topic_suffix.rfind("zigbee/", 0) == 0 && topic_suffix.size() > 16 &&
                       topic_suffix.rfind("/set_temp") == topic_suffix.size() - 9) {
                std::string ieee = topic_suffix.substr(7, topic_suffix.size() - 16);
                char* ep = nullptr;
                double tv = std::strtod(payload.c_str(), &ep);
                if (ep && ep != payload.c_str() && tv >= 5.0 && tv <= 45.0) {
                    zigbee.control_device(ieee, "target_temp", static_cast<int>(tv * 10.0 + 0.5));
                }
            } else if (topic_suffix.rfind("zigbee/", 0) == 0 && topic_suffix.size() > 16 &&
                       topic_suffix.rfind("/set_mode") == topic_suffix.size() - 9) {
                std::string ieee = topic_suffix.substr(7, topic_suffix.size() - 16);
                int mval = (payload == "off" || payload == "OFF") ? 0 : ((payload == "auto") ? 1 : 4);
                zigbee.control_device(ieee, "hvac_mode", mval);
            }
            if (dirty) {
                cfg.sanitize_and_validate();
                next_c = cfg;
            }
        }
        if (dirty) {
            std::lock_guard<std::mutex> apply_lk(config_apply_mu);
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                next_c = cfg;
            }
            apply_hw_config(next_c, inputs.headphone_plugged());
            save_cfg(next_c);
        }
    });

    auto publish_zigbee_ha = [&](const std::string& ieee_hex, const ZigbeeDevice& dev) {
        if (!mqtt.is_connected()) return;
        std::string base_topic;
        bool disc = false;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            base_topic = cfg.mqtt.base_topic;
            disc = cfg.mqtt.discovery;
        }
        using json::Value;
        Value st = Value::make_obj();
        if (dev.has_on) st["state"] = Value::make_str(dev.on_state ? "ON" : "OFF");
        if (dev.has_brightness) st["brightness"] = Value::make_int(std::clamp(dev.brightness_pct * 254 / 100, 0, 254));
        if (dev.has_color_temp) st["color_temp"] = Value::make_int(dev.color_temp_mireds);
        if (dev.has_temp) st["temperature"] = Value::make_num(dev.temperature_c);
        if (dev.has_target_temp) st["target_temperature"] = Value::make_num(dev.target_temp_c);
        if (dev.has_hvac_mode) st["hvac_mode"] = Value::make_str(dev.hvac_mode);
        if (dev.has_humidity) st["humidity"] = Value::make_num(dev.humidity_pct);
        if (dev.has_battery) st["battery"] = Value::make_int(dev.battery_pct);
        if (dev.has_contact) st["contact"] = Value::make_bool(dev.contact);
        if (dev.has_occupancy) st["occupancy"] = Value::make_bool(dev.occupancy);
        if (dev.has_power) st["power"] = Value::make_num(dev.power_w);
        st["linkquality"] = Value::make_int(dev.lqi);
        std::string state_topic = base_topic + "/zigbee/" + ieee_hex + "/state";
        mqtt.publish(state_topic, st.dump(-1), true);

        if (disc) {
            std::string comp = (dev.category == "thermostat" || dev.has_target_temp) ? "climate"
                             : (dev.category == "light") ? "light"
                             : (dev.category == "switch" || dev.category == "plug") ? "switch"
                             : (dev.category == "motion" || dev.category == "contact") ? "binary_sensor"
                             : "sensor";
            Value cfg_j = Value::make_obj();
            cfg_j["name"] = Value::make_str(dev.name);
            cfg_j["uniq_id"] = Value::make_str("openstation_zb_" + ieee_hex);
            if (comp == "climate") {
                cfg_j["mode_stat_t"] = Value::make_str(state_topic);
                cfg_j["mode_stat_tpl"] = Value::make_str("{{ value_json.hvac_mode | default('heat') }}");
                cfg_j["mode_cmd_t"] = Value::make_str(base_topic + "/zigbee/" + ieee_hex + "/set_mode");
                cfg_j["temp_stat_t"] = Value::make_str(state_topic);
                cfg_j["temp_stat_tpl"] = Value::make_str("{{ value_json.target_temperature | default(22) }}");
                cfg_j["temp_cmd_t"] = Value::make_str(base_topic + "/zigbee/" + ieee_hex + "/set_temp");
                cfg_j["curr_temp_t"] = Value::make_str(state_topic);
                cfg_j["curr_temp_tpl"] = Value::make_str("{{ value_json.temperature }}");
                cfg_j["min_temp"] = Value::make_num(5.0);
                cfg_j["max_temp"] = Value::make_num(40.0);
                cfg_j["temp_step"] = Value::make_num(0.5);
                Value modes = Value::make_arr();
                modes.push(Value::make_str("off"));
                modes.push(Value::make_str("heat"));
                modes.push(Value::make_str("auto"));
                cfg_j["modes"] = std::move(modes);
            } else {
                cfg_j["stat_t"] = Value::make_str(state_topic);
                if (comp == "light" || comp == "switch") {
                    cfg_j["cmd_t"] = Value::make_str(base_topic + "/zigbee/" + ieee_hex + "/set");
                    cfg_j["val_tpl"] = Value::make_str("{{ value_json.state }}");
                    if (comp == "light") cfg_j["schema"] = Value::make_str("json");
                } else if (dev.has_temp) {
                    cfg_j["dev_cla"] = Value::make_str("temperature");
                    cfg_j["unit_of_meas"] = Value::make_str("°C");
                    cfg_j["val_tpl"] = Value::make_str("{{ value_json.temperature }}");
                } else if (dev.has_humidity) {
                    cfg_j["dev_cla"] = Value::make_str("humidity");
                    cfg_j["unit_of_meas"] = Value::make_str("%");
                    cfg_j["val_tpl"] = Value::make_str("{{ value_json.humidity }}");
                } else if (dev.has_contact) {
                    cfg_j["dev_cla"] = Value::make_str("door");
                    cfg_j["val_tpl"] = Value::make_str("{{ 'OFF' if value_json.contact else 'ON' }}");
                } else if (dev.has_occupancy) {
                    cfg_j["dev_cla"] = Value::make_str("motion");
                    cfg_j["val_tpl"] = Value::make_str("{{ 'ON' if value_json.occupancy else 'OFF' }}");
                }
            }
            mqtt.publish("homeassistant/" + comp + "/openstation_zb_" + ieee_hex + "/config", cfg_j.dump(-1), true);
            if (dev.has_battery) {
                Value bj = Value::make_obj();
                bj["name"] = Value::make_str(dev.name + " Battery");
                bj["uniq_id"] = Value::make_str("openstation_zb_" + ieee_hex + "_bat");
                bj["stat_t"] = Value::make_str(state_topic);
                bj["dev_cla"] = Value::make_str("battery");
                bj["unit_of_meas"] = Value::make_str("%");
                bj["val_tpl"] = Value::make_str("{{ value_json.battery }}");
                mqtt.publish("homeassistant/sensor/openstation_zb_" + ieee_hex + "_bat/config", bj.dump(-1), true);
            }
        }
    };

    ZigbeeCallbacks zcb;
    zcb.broadcast_event = [&](const json::Value& evt) {
        if (http.ws_client_count() > 0) {
            http.broadcast_ws_text(evt.dump(-1));
        }
    };
    zcb.on_device_updated = publish_zigbee_ha;
    zigbee.start(start_cfg.zigbee, zcb);

    auto build_status_json = [&]() -> json::Value {
        using json::Value;
        DaemonConfig c;
        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            c = cfg;
        }
        auto up = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::steady_clock::now() - start_tp)
                      .count();
        std::string local_ip = MdnsResponder::detect_local_ipv4();
        Value root = Value::make_obj();
        root["hostname"] = Value::make_str(c.device_hostname);
        root["ip"] = Value::make_str(local_ip);
        root["uptimeSec"] = Value::make_int(up);
        root["firmwareVersion"] = Value::make_str(kFirmwareVersion);
        root["autonomous"] = Value::make_bool(true);
        root["device"] = Value::make_str("Yandex Station Max (yandexstation_2 / S905X2)");
        {
            std::lock_guard<std::mutex> lk(dns_mu);
            root["privateDnsMode"] = Value::make_str(private_dns_mode_cache);
            root["privateDnsHost"] = Value::make_str(private_dns_host_cache);
        }
        root["hardware"] = leds.get_status_json();

        Value au = Value::make_obj();
        Value mixer_json = mixer.get_status_json();
        Value eng_json = audio.get_status_json();
        au["mixer"] = mixer_json;
        au["engine"] = eng_json;
        {
            static std::once_flag diag_once;
            static std::string cached_dt_id;
            static std::string cached_hw_rev;
            static std::string cached_backup_dt_id;
            static std::string cached_i2c_audio;
            std::call_once(diag_once, [&]() {
                char buf[PROP_VALUE_MAX] {};
                if (__system_property_get("ro.boot.hardware.amlogic_dt_id", buf) > 0) {
                    cached_dt_id = buf;
                } else {
                    cached_dt_id = openstation::hw::ascii_trim(
                        openstation::hw::read_text_bounded("/proc/device-tree/amlogic-dt-id", 128));
                }
                std::memset(buf, 0, sizeof(buf));
                if (__system_property_get("ro.boot.hardware.revision", buf) > 0) {
                    cached_hw_rev = buf;
                }
                const std::string bak_blob = openstation::hw::read_text_bounded("/data/local/openstation/misc_backup.img", 2048);
                cached_backup_dt_id = openstation::hw::extract_amlogic_dt_id_from_blob(bak_blob);
                cached_i2c_audio = openstation::hw::scan_sysfs_i2c_audio_codecs();
            });
            Value diag = Value::make_obj();
            diag["dtId"] = Value::make_str(cached_dt_id);
            diag["hwRevision"] = Value::make_str(cached_hw_rev);
            diag["backupDtId"] = Value::make_str(cached_backup_dt_id);
            diag["i2cAudio"] = Value::make_str(
                !cached_i2c_audio.empty() ? cached_i2c_audio : openstation::hw::scan_sysfs_i2c_audio_codecs());
            std::string csum = eng_json.get("cardsSummary") ? eng_json.get("cardsSummary")->as_str() : "";
            if (csum.empty() && mixer_json.get("cardsSummary")) csum = mixer_json.get("cardsSummary")->as_str();
            if (csum.empty() || !mixer.is_open()) {
                csum = openstation::hw::probe_live_asound().cards_summary;
            }
            diag["cardsSummary"] = Value::make_str(csum);
            au["diag"] = std::move(diag);
        }
        au["volumePercent"] = Value::make_int(volume_osd_pct.load());
        au["volumeMaxSteps"] = Value::make_int(android_vol_max.load());
        const int wanted_hdmi = (c.audio.output_route == "hdmi") ? 1 : 0;
        const char* hdmi_state = (hdmi_policy_state.load() == wanted_hdmi)
                                     ? "ready"
                                     : (hdmi_policy_failed.load() ? "error" : "pending");
        au["hdmiRouteState"] = Value::make_str(hdmi_state);
        root["audio"] = std::move(au);

        root["assistant"] = assistant.get_status_json();
        root["startupShownThisBoot"] = Value::make_bool(is_startup_shown_flag());
        {
            const std::string raw_post_ota_ver = read_first_line(kPostOtaWizardPath);
            const bool post_ota_valid =
                openstation::should_show_post_ota_wizard(raw_post_ota_ver, kFirmwareVersion);
            if (!raw_post_ota_ver.empty() && !post_ota_valid) {
                unlink(kPostOtaWizardPath);
                LOGW("MAIN", "Ignoring and clearing stale post_ota_wizard.ver '%s' (running v%s)",
                     raw_post_ota_ver.c_str(), kFirmwareVersion);
            }
            const std::string post_ota_wiz_ver =
                post_ota_valid ? openstation::normalize_firmware_version(raw_post_ota_ver) : "";
            root["postOtaWizardVersion"] = Value::make_str(post_ota_wiz_ver);
            root["postOtaWizardPending"] = Value::make_bool(post_ota_valid);
            if (post_ota_valid) {
                FILE* manifest = fopen("/data/local/openstation/firmware_manifest.json", "rb");
                if (manifest) {
                    std::string data(65536, '\0');
                    const size_t n = fread(&data[0], 1, data.size(), manifest);
                    fclose(manifest);
                    data.resize(n);
                    Value parsed;
                    if (json::Parser::parse(data, parsed) && parsed.is_obj()) {
                        const auto* version = parsed.get("version");
                        const auto* notes = parsed.get("changelog");
                        if (version && version->as_str() == post_ota_wiz_ver && notes && notes->is_str())
                            root["postOtaChangelog"] = Value::make_str(notes->as_str());
                    }
                }
            }
        }
        root["music"] = get_music_json();
        root["radioRevision"] = Value::make_int(static_cast<int64_t>(internet_radio.revision()));
        root["timers"] = timers.list_timers_json();
        root["wyoming"] = wyoming.get_status_json();
        root["mqtt"] = mqtt.get_status_json();
        root["zigbee"] = zigbee.get_status_json();
        root["ota"] = ota.get_status_json();
        root["plugins"] = plugins.get_summary_json();
        {
            std::lock_guard<std::mutex> lk(power_mu);
            root["sleepMode"] = Value::make_bool(!power_tracker.is_awake());
        }
        root["bootanim"] = ota.get_bootanim_status_json();
        root["wifiAdb"] = adb_mgr.get_status_json(local_ip, c.device_hostname);

        Value bt = Value::make_obj();
        bt["enabled"] = Value::make_bool(bluetooth_enabled.load());
        bt["adapterEnabled"] = Value::make_bool(bluetooth_adapter_enabled.load());
        bt["discoverable"] = Value::make_bool(bluetooth_discoverable.load());
        bt["a2dpConnected"] = Value::make_bool(bluetooth_a2dp_connected.load());
        {
            std::lock_guard<std::mutex> lk(bt_meta_mu);
            if (!bt_a2dp_device.empty()) bt["a2dpDevice"] = Value::make_str(bt_a2dp_device);
        }
        bt["discoverableRemainingSec"] = Value::make_int(
            std::max<int64_t>(0, (bt_discoverable_until_ms.load() - steady_ms_now()) / 1000)
        );
        bt["deviceName"] = Value::make_str("OpenStation Max");
        root["bluetooth"] = std::move(bt);
        root["miscRepair"] = build_misc_repair_json(up);

        {
            std::lock_guard<std::mutex> lk(last_weather_mu);
            if (has_last_weather) {
                root["lastWeather"] = last_weather_json;
            }
        }
        Value public_config = c.to_json();
        public_config["assistant"]["gptLiveBridgeToken"] = Value::make_str("");
        public_config["assistant"]["gptLiveBridgeTokenSet"] = Value::make_bool(!c.assistant.gpt_live_bridge_token.empty());
        public_config["assistant"]["geminiApiKey"] = Value::make_str("");
        public_config["assistant"]["geminiApiKeySet"] = Value::make_bool(!c.assistant.gemini_api_key.empty());
        public_config["mqtt"]["password"] = Value::make_str("");
        public_config["mqtt"]["passwordConfigured"] = Value::make_bool(!c.mqtt.password.empty());
        public_config["mqtt"]["passwordSet"] = Value::make_bool(!c.mqtt.password.empty());
        if (Value* ha = &public_config["homeAssistant"]; ha->is_obj()) {
            ha->obj_val.erase("token");
            (*ha)["tokenSet"] = Value::make_bool(!c.home_assistant.token.empty());
        }
        root["alarms"] = public_config["alarms"];
        root["ringingAlarm"] = ringing_alarm_json();
        root["config"] = std::move(public_config);
        return root;
    };

    auto dispatch_remote_action = [&](const std::string& action) -> bool {
        if (action == "home") {
            trigger_go_home();
            return true;
        }
        if (action == "power") {
            handle_remote_power_toggle(false);
            return true;
        }
        if (action == "sleep") {
            apply_power_sleep_mode(true, true, true);
            return true;
        }
        if (action == "wake" || action == "wakeup") {
            apply_power_sleep_mode(false, true, true);
            return true;
        }
        return uinput.send_android_action(action);
    };

    Logger::instance().set_sink([&](const std::string& line) {
        if (http.ws_client_count() > 0) {
            json::Value msg = json::Value::make_obj();
            msg["type"] = json::Value::make_str("log");
            msg["line"] = json::Value::make_str(line);
            http.broadcast_ws_text(msg.dump(-1));
        }
    });

    ::unlink("/data/local/openstation/openstationd.ready");
    MediaReceiverManager media_receivers(g_stop);
    auto http_handler = [&](const HttpRequest& req) -> HttpResponse {
            if (req.method == "GET" && req.path == "/api/status") {
                return HttpResponse::json(build_status_json().dump(-1));
            }
            if (req.method == "GET" && req.path == "/api/capabilities") {
                using json::Value;
                Value cap = Value::make_obj();
                cap["firmwareVersion"] = Value::make_str(kFirmwareVersion);
                Value voices = Value::make_arr();
                struct VoiceMeta { const char* id; const char* label; const char* gender; };
                static constexpr VoiceMeta kVoices[] = {
                    {"Aoede", "Аойда · мягкий, естественный", "female"},
                    {"Kore", "Кора · уверенный, тёплый", "female"},
                    {"Leda", "Леда · звонкий, молодой", "female"},
                    {"Zephyr", "Зефир · лёгкий, дружелюбный", "female"},
                    {"Puck", "Пак · живой, энергичный", "male"},
                    {"Charon", "Харон · глубокий, спокойный", "male"},
                    {"Fenrir", "Фенрир · выразительный, низкий", "male"},
                    {"Orus", "Орус · твёрдый, ровный", "male"}
                };
                for (const auto& vm : kVoices) {
                    Value o = Value::make_obj();
                    o["id"] = Value::make_str(vm.id);
                    o["label"] = Value::make_str(vm.label);
                    o["gender"] = Value::make_str(vm.gender);
                    voices.push(std::move(o));
                }
                cap["voices"] = std::move(voices);
                auto make_str_arr = [](std::initializer_list<const char*> items) {
                    Value a = Value::make_arr();
                    for (const char* s : items) a.push(Value::make_str(s));
                    return a;
                };
                cap["audioRoutes"] = make_str_arr({"auto", "speakers", "headphones", "both", "hdmi"});
                cap["eqPresets"] = make_str_arr({"balanced", "flat", "bass_boost", "vocal", "night", "rock", "electronic", "custom"});
                cap["ledModes"] = make_str_arr({"off", "solid", "breathe", "rainbow", "spinner", "music", "voice"});
                cap["screenModes"] = make_str_arr({"off", "clock", "face", "text", "spectrum", "snake"});
                cap["clockStyles"] = make_str_arr({"classic", "minimal", "bold", "seconds", "binary", "neon", "retro", "matrix", "yandex1", "yandex2", "yandex3"});
                cap["visualizerStyles"] = make_str_arr({"pulse_bars", "beat_wave", "bass_nova", "mirror_meter", "spark_burst", "vu_plasma", "track_title", "stock_wave", "stock_pads", "stock_bricks", "stock_fluid"});
                cap["inputActions"] = make_str_arr({"assistant", "play_pause", "next", "prev", "mic_mute", "led_cycle", "bt_toggle", "launcher", "stop_alarm", "vol_up", "vol_down", "none"});
                return HttpResponse::json(cap.dump(-1));
            }
            if (req.path == "/api/music/provider" || req.path.rfind("/api/music/spotify/", 0) == 0) {
                auto response = spotify_music.handle(req);
                if (response.status == 200 && req.path == "/api/music/spotify/command") {
                    json::Value input;
                    if (json::Parser::parse(req.body, input)) {
                        const auto* action = input.get("action");
                        json::Value result;
                        json::Parser::parse(std::string(response.body.begin(), response.body.end()), result);
                        const auto* opened = result.get("opened");
                        if ((!opened || !opened->as_bool()) && action &&
                            (action->as_str() == "play" || action->as_str() == "resume"))
                            send_udp_json(8086, "{\"cmd\":\"music_action\",\"action\":\"PAUSE_ALL\"}");
                    }
                }
                return response;
            }
            if (req.path == "/api/music/receivers" && req.method == "GET") {
                return HttpResponse::json(media_receivers.get_all_status().dump(-1));
            }
            if (req.path == "/api/music/receivers" && req.method == "POST") {
                return media_receivers.handle_post(req, {});
            }
            if (req.method == "GET" && req.path == "/api/radio/state") {
                json::Value out = internet_radio.to_state_json();
                out["ok"] = json::Value::make_bool(true);
                out["music"] = get_music_json();
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "GET" && req.path == "/api/radio/search") {
                const std::string q = url_decode_str(get_query_param(req.query, "q"));
                const std::string tag = url_decode_str(get_query_param(req.query, "tag"));
                int limit = 24;
                const std::string lim_s = get_query_param(req.query, "limit");
                if (!lim_s.empty()) limit = std::clamp(atoi(lim_s.c_str()), 1, 40);
                auto online = internet_radio.search_online(q, tag, limit);
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(true);
                out["query"] = json::Value::make_str(q);
                out["tag"] = json::Value::make_str(tag);
                json::Value arr = json::Value::make_arr();
                for (const auto& st : online) arr.push(st.to_json());
                out["stations"] = std::move(arr);
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/radio/play") {
                json::Value v;
                if (!req.body.empty() && (!json::Parser::parse(req.body, v) || !v.is_obj())) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"invalid json\"}", 400);
                }
                if (!v.is_obj()) v = json::Value::make_obj();
                const std::string id = v.get("id") ? v.get("id")->as_str() : "";
                const std::string url = v.get("url") ? v.get("url")->as_str() : "";
                const std::string name = v.get("name") ? v.get("name")->as_str() : "";
                const std::string genre = v.get("genre") ? v.get("genre")->as_str() : "";
                const std::string query = v.get("query") ? v.get("query")->as_str() : "";
                const bool open_ui = v.get("openUi") ? v.get("openUi")->as_bool(false) : false;
                const bool wait_ready = v.get("wait") ? v.get("wait")->as_bool(false) : false;

                RadioStation target;
                std::string err;
                if (!resolve_radio_target(id, url, name, genre, query, true, target, err)) {
                    json::Value e = json::Value::make_obj();
                    e["ok"] = json::Value::make_bool(false);
                    e["error"] = json::Value::make_str(err);
                    return HttpResponse::json(e.dump(-1), 400);
                }
                MusicPlaybackState snap;
                const bool sent = trigger_radio_station_play(target, open_ui, false, wait_ready, &snap);
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(sent);
                out["station"] = target.to_json();
                if (!sent) out["error"] = json::Value::make_str("StationAudioService (UDP 8086) did not respond");
                if (wait_ready) out["music"] = snap.to_json();
                return HttpResponse::json(out.dump(-1), sent ? 200 : 503);
            }
            if (req.method == "POST" && req.path == "/api/radio/command") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"invalid json\"}", 400);
                }
                std::string act = v.get("action") ? v.get("action")->as_str() : "";
                for (char& ch : act) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                const bool favorites_only = v.get("favoritesOnly") ? v.get("favoritesOnly")->as_bool(false) : false;

                if (act == "next" || act == "prev" || act == "previous") {
                    const int delta = (act == "next") ? 1 : -1;
                    auto next_st = internet_radio.adjacent_station(current_radio_station_id(), delta, favorites_only);
                    if (!next_st.has_value()) {
                        return HttpResponse::json("{\"ok\":false,\"error\":\"Нет доступных радиостанций\"}", 404);
                    }
                    const bool sent = trigger_radio_station_play(*next_st, false, false, false, nullptr);
                    json::Value out = json::Value::make_obj();
                    out["ok"] = json::Value::make_bool(sent);
                    out["station"] = next_st->to_json();
                    return HttpResponse::json(out.dump(-1), sent ? 200 : 503);
                }
                if (act == "open") {
                    const bool sent = ensure_launcher_service_udp(8086) && send_udp_json(8086, "{\"cmd\":\"launch_radio\"}");
                    return HttpResponse::json(sent ? "{\"ok\":true}" : "{\"ok\":false}", sent ? 200 : 503);
                }
                if (act == "play" || act == "resume" || act == "toggle") {
                    bool radio_loaded = false;
                    {
                        std::lock_guard<std::mutex> lk(music_mu);
                        radio_loaded = (music_state.source == "radio" && (music_state.playing || music_state.paused));
                    }
                    if (!radio_loaded && (act == "play" || act == "resume" || act == "toggle")) {
                        if (auto def = internet_radio.default_station()) {
                            const bool sent = trigger_radio_station_play(*def, false, false, false, nullptr);
                            json::Value out = json::Value::make_obj();
                            out["ok"] = json::Value::make_bool(sent);
                            out["station"] = def->to_json();
                            return HttpResponse::json(out.dump(-1), sent ? 200 : 503);
                        }
                    }
                }
                std::string upper_act;
                if (act == "play" || act == "resume") upper_act = "RESUME";
                else if (act == "pause") upper_act = "PAUSE";
                else if (act == "toggle" || act == "play_pause") upper_act = "PLAY_PAUSE";
                else if (act == "stop") upper_act = "STOP";
                else {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"unknown radio action\"}", 400);
                }
                json::Value payload = json::Value::make_obj();
                payload["cmd"] = json::Value::make_str("radio_action");
                payload["action"] = json::Value::make_str(upper_act);
                const bool sent = ensure_launcher_service_udp(8086) && send_udp_json(8086, payload.dump(-1));
                return HttpResponse::json(sent ? "{\"ok\":true}" : "{\"ok\":false}", sent ? 200 : 503);
            }
            if (req.method == "POST" && req.path == "/api/radio/stations") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"invalid json\"}", 400);
                }
                const std::string act = v.get("action") ? v.get("action")->as_str() : "";
                std::string err;
                bool ok_res = false;
                std::string affected_id;
                if (act == "add") {
                    const std::string name = v.get("name") ? v.get("name")->as_str() : "";
                    const std::string url = v.get("url") ? v.get("url")->as_str() : "";
                    const std::string genre = v.get("genre") ? v.get("genre")->as_str() : "";
                    const std::string codec = v.get("codec") ? v.get("codec")->as_str() : "";
                    const int bitrate = v.get("bitrate") ? v.get("bitrate")->as_int(0) : 0;
                    const bool fav = v.get("favorite") ? v.get("favorite")->as_bool(true) : true;
                    ok_res = internet_radio.add_custom_station(name, url, genre, affected_id, err, fav, codec, bitrate);
                } else if (act == "delete" || act == "remove") {
                    affected_id = v.get("id") ? v.get("id")->as_str() : "";
                    ok_res = internet_radio.remove_station(affected_id, err);
                } else if (act == "favorite") {
                    affected_id = v.get("id") ? v.get("id")->as_str() : "";
                    const bool fav = v.get("favorite") ? v.get("favorite")->as_bool(true) : true;
                    ok_res = internet_radio.set_favorite(affected_id, fav, err);
                } else if (act == "reset_defaults") {
                    ok_res = internet_radio.reset_defaults(err);
                } else {
                    err = "unknown stations action";
                }
                if (!ok_res) {
                    json::Value e = json::Value::make_obj();
                    e["ok"] = json::Value::make_bool(false);
                    e["error"] = json::Value::make_str(err);
                    return HttpResponse::json(e.dump(-1), 400);
                }
                json::Value out = internet_radio.to_state_json();
                out["ok"] = json::Value::make_bool(true);
                if (!affected_id.empty()) out["id"] = json::Value::make_str(affected_id);
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/config") {
                json::Value v;
                if (!json::Parser::parse(req.body, v)) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                std::lock_guard<std::mutex> apply_lk(config_apply_mu);
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    const std::string prev_name = cfg.assistant.name;
                    const std::string prev_kws = cfg.assistant.kws_keywords;
                    cfg.from_json(v);
                    if (cfg.assistant.name != prev_name && cfg.assistant.kws_keywords == prev_kws) {
                        cfg.assistant.kws_keywords = cfg.assistant.name;
                        cfg.sanitize_and_validate();
                    }
                    c = cfg;
                }
                apply_hw_config(c, inputs.headphone_plugged());
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    c = cfg;
                }
                save_cfg(c);
                return HttpResponse::json(build_status_json().dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/led/calibrate") {
                json::Value v;
                int mode = -2;
                if (json::Parser::parse(req.body, v) && v.get("mode")) {
                    mode = v.get("mode")->as_int(-2);
                }
                leds.trigger_calibration(mode, 4500);
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/bluetooth/toggle") {
                toggle_bluetooth_mode();
                json::Value resp = json::Value::make_obj();
                resp["ok"] = json::Value::make_bool(true);
                resp["enabled"] = json::Value::make_bool(bluetooth_enabled.load());
                resp["discoverable"] = json::Value::make_bool(bluetooth_discoverable.load());
                return HttpResponse::json(resp.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/bluetooth/discoverable") {
                int dur = 300;
                json::Value v;
                if (json::Parser::parse(req.body, v) && v.is_obj() && v.get("durationSec")) {
                    dur = v.get("durationSec")->as_int(300);
                }
                apply_bluetooth_mode(true, true, dur);
                json::Value resp = json::Value::make_obj();
                resp["ok"] = json::Value::make_bool(true);
                resp["enabled"] = json::Value::make_bool(true);
                resp["discoverable"] = json::Value::make_bool(true);
                return HttpResponse::json(resp.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/bluetooth/disable") {
                bool full_off = false;
                json::Value v;
                if (json::Parser::parse(req.body, v) && v.is_obj()) {
                    if (const auto* f = v.get("fullAdapter"); f && f->is_bool()) full_off = f->as_bool();
                }
                apply_bluetooth_mode(false, false, 0, full_off);
                json::Value resp = json::Value::make_obj();
                resp["ok"] = json::Value::make_bool(true);
                resp["enabled"] = json::Value::make_bool(false);
                resp["adapterEnabled"] = json::Value::make_bool(bluetooth_adapter_enabled.load());
                resp["discoverable"] = json::Value::make_bool(false);
                return HttpResponse::json(resp.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/bluetooth/adapter_state") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj() ||
                    !v.get("enabled") || !v.get("enabled")->is_bool() ||
                    !v.get("discoverable") || !v.get("discoverable")->is_bool()) {
                    return HttpResponse::json("{\"error\":\"invalid adapter state\"}", 400);
                }
                bool enabled = v.get("enabled")->as_bool();
                bool discoverable = enabled && v.get("discoverable")->as_bool();
                bool adapter_on = enabled;
                if (const auto* ae = v.get("adapterEnabled"); ae && ae->is_bool()) adapter_on = ae->as_bool();
                bool a2dp_conn = false;
                if (const auto* ac = v.get("a2dpConnected"); ac && ac->is_bool()) a2dp_conn = ac->as_bool();
                std::string a2dp_dev = v.get("a2dpDevice") && v.get("a2dpDevice")->is_str() ? v.get("a2dpDevice")->as_str() : "";
                bluetooth_enabled.store(enabled);
                bluetooth_adapter_enabled.store(adapter_on);
                bluetooth_discoverable.store(discoverable);
                bluetooth_a2dp_connected.store(a2dp_conn);
                {
                    std::lock_guard<std::mutex> lk(bt_meta_mu);
                    bt_a2dp_device = std::move(a2dp_dev);
                }
                if (!discoverable) bt_discoverable_until_ms.store(0);
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/bluetooth/device_event") {
                json::Value v;
                if (json::Parser::parse(req.body, v)) {
                    std::string ev = v.get("event") ? v.get("event")->as_str("") : "";
                    if (ev == "connected") {
                        leds.trigger_bluetooth_visual("connected", 5000);
                        leds.trigger_flash(40, 255, 195, 1100);
                        audio.play_bt_chime("connected");
                    } else if (ev == "disconnected") {
                        leds.trigger_bluetooth_visual("disconnected", 3500);
                        leds.trigger_flash(255, 140, 90, 900);
                        audio.play_bt_chime("disconnected");
                    }
                }
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/leds/recover") {
                leds.force_recover_screen();
                json::Value resp = json::Value::make_obj();
                resp["ok"] = json::Value::make_bool(true);
                resp["recoveries"] = json::Value::make_int(leds.screen_recoveries());
                return HttpResponse::json(resp.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/system/startup_show") {
                bool force = (get_query_param(req.query, "force") == "1");
                bool silent = (get_query_param(req.query, "silent") == "1");
                json::Value bv;
                if (!req.body.empty() && json::Parser::parse(req.body, bv) && bv.is_obj()) {
                    if (const auto* f = bv.get("force"); f && f->is_bool()) force = f->as_bool(force);
                    if (const auto* s = bv.get("silent"); s && s->is_bool()) silent = s->as_bool(silent);
                }
                bool already = is_startup_shown_flag();
                if (!already || force) {
                    trigger_startup_presentation(!silent, false);
                }
                json::Value resp = json::Value::make_obj();
                resp["ok"] = json::Value::make_bool(true);
                resp["alreadyShown"] = json::Value::make_bool(already);
                return HttpResponse::json(resp.dump(-1));
            }
            if (req.method == "GET" && req.path == "/api/bluetooth/status") {
                json::Value bt = json::Value::make_obj();
                bt["ok"] = json::Value::make_bool(true);
                bt["enabled"] = json::Value::make_bool(bluetooth_enabled.load());
                bt["adapterEnabled"] = json::Value::make_bool(bluetooth_adapter_enabled.load());
                bt["discoverable"] = json::Value::make_bool(bluetooth_discoverable.load());
                bt["a2dpConnected"] = json::Value::make_bool(bluetooth_a2dp_connected.load());
                {
                    std::lock_guard<std::mutex> lk(bt_meta_mu);
                    if (!bt_a2dp_device.empty()) bt["a2dpDevice"] = json::Value::make_str(bt_a2dp_device);
                }
                bt["discoverableRemainingSec"] = json::Value::make_int(
                    std::max<int64_t>(0, (bt_discoverable_until_ms.load() - steady_ms_now()) / 1000)
                );
                bt["deviceName"] = json::Value::make_str("OpenStation Max");
                return HttpResponse::json(bt.dump(-1));
            }
            if (req.method == "GET" && req.path == "/api/misc/status") {
                refresh_misc_repair_status(/*allow_power_up=*/false);
                auto up_s = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::steady_clock::now() - start_tp)
                                .count();
                return HttpResponse::json(build_misc_repair_json(up_s).dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/misc/dismiss") {
                {
                    std::lock_guard<std::mutex> lk(g_misc_repair_state.mu);
                    g_misc_repair_state.dismissed = true;
                }
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/misc/convert") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj() ||
                    !(v.get("confirm") && v.get("confirm")->as_bool(false))) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"explicit user confirmation required\"}", 400);
                }
                auto rep = openstation::hw::convert_legacy_misc_to_universal(openstation::hw::MiscPaths{});
                refresh_misc_repair_status(/*allow_power_up=*/false);
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(rep.action != openstation::hw::MiscRepairAction::Failed);
                out["converted"] = json::Value::make_bool(rep.wrote_flash);
                out["detail"] = json::Value::make_str(rep.detail);
                out["targetDtId"] = json::Value::make_str(rep.target_dt_id);
                LOGI("Hardware", "misc convert request: %s", rep.detail.c_str());
                return HttpResponse::json(out.dump(-1), rep.action == openstation::hw::MiscRepairAction::Failed ? 500 : 200);
            }
            if (req.method == "POST" && req.path == "/api/misc/flash") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"invalid json\"}", 400);
                }
                const bool confirmed = v.get("confirm") && v.get("confirm")->as_bool(false);
                if (!confirmed) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"explicit user confirmation required\"}", 400);
                }
                std::string rev = v.get("revision") && v.get("revision")->is_str()
                    ? v.get("revision")->as_str() : "";
                auto target = openstation::hw::parse_misc_revision(rev);
                if (target == openstation::hw::MiscTarget::None) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"unknown hardware revision (use 0008_00052 or 00053)\"}", 400);
                }
                {
                    std::lock_guard<std::mutex> lk(g_misc_repair_state.mu);
                    if (g_misc_repair_state.flashing) {
                        return HttpResponse::json("{\"ok\":false,\"error\":\"misc flash already in progress\"}", 409);
                    }
                    g_misc_repair_state.flashing = true;
                    g_misc_repair_state.flash_status = "flashing";
                    g_misc_repair_state.flash_error.clear();
                }
                auto rep = openstation::hw::flash_verified_misc_target(
                    target,
                    openstation::hw::MiscPaths{},
                    /*allow_reboot=*/false);
                if (rep.action == openstation::hw::MiscRepairAction::Failed || !rep.wrote_flash) {
                    {
                        std::lock_guard<std::mutex> lk(g_misc_repair_state.mu);
                        g_misc_repair_state.flashing = false;
                        g_misc_repair_state.flash_status = "failed";
                        g_misc_repair_state.flash_error = rep.detail;
                    }
                    json::Value er = json::Value::make_obj();
                    er["ok"] = json::Value::make_bool(false);
                    er["error"] = json::Value::make_str(rep.detail.empty() ? "misc flash failed" : rep.detail);
                    return HttpResponse::json(er.dump(-1), 500);
                }
                {
                    std::lock_guard<std::mutex> lk(g_misc_repair_state.mu);
                    g_misc_repair_state.report = rep;
                    g_misc_repair_state.initialized = true;
                    g_misc_repair_state.dismissed = true;
                    g_misc_repair_state.flash_status = "flashed_rebooting";
                    g_misc_repair_state.flash_error.clear();
                }
                LOGW("Hardware", "User-confirmed misc flash complete (%s -> %s); rebooting...",
                     openstation::hw::revision_id_for_target(target).c_str(), rep.target_dt_id.c_str());
                std::thread([]() {
                    ::sync();
                    std::this_thread::sleep_for(std::chrono::milliseconds(800));
                    ::sync();
                    const int rc = std::system("/system/bin/reboot >/dev/null 2>&1");
                    if (rc != 0) {
                        std::lock_guard<std::mutex> lk(g_misc_repair_state.mu);
                        g_misc_repair_state.flashing = false;
                        g_misc_repair_state.flash_status = "reboot_failed";
                        g_misc_repair_state.flash_error = "Reboot command returned non-zero status";
                    }
                }).detach();
                json::Value okr = json::Value::make_obj();
                okr["ok"] = json::Value::make_bool(true);
                okr["rebooting"] = json::Value::make_bool(true);
                okr["revision"] = json::Value::make_str(openstation::hw::revision_id_for_target(target));
                okr["targetDtId"] = json::Value::make_str(rep.target_dt_id);
                okr["detail"] = json::Value::make_str(rep.detail);
                return HttpResponse::json(okr.dump(-1));
            }
            if (req.path == "/api/plugins" && req.method == "GET") {
                return HttpResponse::json(plugins.get_plugins_json().dump(-1));
            }
            if (req.path.rfind("/api/plugins/", 0) == 0 && req.method == "POST") {
                const bool json_request = req.content_type == "application/json" ||
                                          req.content_type.rfind("application/json;", 0) == 0;
                const bool same_origin = req.origin.empty() || req.origin == "http://" + req.host ||
                                         req.origin == "https://" + req.host;
                if (!json_request || !same_origin) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"Откройте веб-пульт станции напрямую\"}", 403);
                }
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"invalid json\"}", 400);
                }
                auto json_err = [](const std::string& msg, int code = 400) {
                    json::Value e = json::Value::make_obj();
                    e["ok"] = json::Value::make_bool(false);
                    e["error"] = json::Value::make_str(msg);
                    return HttpResponse::json(e.dump(-1), code);
                };

                if (req.path == "/api/plugins/install") {
                    const auto* mv = v.get("manifest");
                    if (!mv || !mv->is_obj()) {
                        return json_err("Передайте JSON-манифест плагина в поле manifest");
                    }
                    std::string err;
                    std::string pid = mv->get("id") ? mv->get("id")->as_str() : "";
                    if (!plugins.install_from_manifest(*mv, "local://custom", {}, true, err)) {
                        return json_err(err.empty() ? "Install failed" : err, 400);
                    }
                    json::Value out = json::Value::make_obj();
                    out["ok"] = json::Value::make_bool(true);
                    out["id"] = json::Value::make_str(pid);
                    out["plugin"] = plugins.get_plugin_json(pid);
                    return HttpResponse::json(out.dump(-1));
                }
                if (req.path == "/api/plugins/toggle") {
                    const std::string pid = v.get("id") ? v.get("id")->as_str() : "";
                    const bool enabled = v.get("enabled") ? v.get("enabled")->as_bool(false) : false;
                    std::string err;
                    if (!plugins.set_enabled(pid, enabled, err)) return json_err(err, 404);
                    json::Value out = json::Value::make_obj();
                    out["ok"] = json::Value::make_bool(true);
                    out["id"] = json::Value::make_str(pid);
                    out["enabled"] = json::Value::make_bool(enabled);
                    out["plugin"] = plugins.get_plugin_json(pid);
                    out["summary"] = plugins.get_summary_json();
                    return HttpResponse::json(out.dump(-1));
                }
                if (req.path == "/api/plugins/uninstall") {
                    const std::string pid = v.get("id") ? v.get("id")->as_str() : "";
                    std::string err;
                    if (!plugins.uninstall(pid, err)) return json_err(err, 400);
                    json::Value out = json::Value::make_obj();
                    out["ok"] = json::Value::make_bool(true);
                    out["id"] = json::Value::make_str(pid);
                    out["summary"] = plugins.get_summary_json();
                    return HttpResponse::json(out.dump(-1));
                }
                if (req.path == "/api/plugins/settings") {
                    const std::string pid = v.get("id") ? v.get("id")->as_str() : "";
                    const auto* sv = v.get("settings");
                    if (!sv || !sv->is_obj()) return json_err("settings object is required");
                    std::string err;
                    if (!plugins.update_settings(pid, *sv, err)) return json_err(err, 400);
                    json::Value out = json::Value::make_obj();
                    out["ok"] = json::Value::make_bool(true);
                    out["id"] = json::Value::make_str(pid);
                    out["plugin"] = plugins.get_plugin_json(pid);
                    return HttpResponse::json(out.dump(-1));
                }
                if (req.path == "/api/plugins/action" || req.path == "/api/plugins/run") {
                    const std::string pid = v.get("id") ? v.get("id")->as_str() : "";
                    const std::string aid = v.get("actionId") ? v.get("actionId")->as_str() : "";
                    const json::Value args_obj = (v.get("args") && v.get("args")->is_obj())
                                                     ? *v.get("args") : json::Value::make_obj();
                    json::Value res = plugins.run_action(pid, aid, args_obj, &g_stop);
                    const bool ok = res.get("ok") ? res.get("ok")->as_bool(true) : true;
                    json::Value pjson = plugins.get_plugin_json(pid);
                    if (!pjson.is_null()) res["plugin"] = std::move(pjson);
                    return HttpResponse::json(res.dump(-1), ok ? 200 : 400);
                }
                return json_err("Unknown plugin endpoint", 404);
            }
            if (req.method == "GET" && req.path == "/api/weather") {
                std::string city = url_decode_str(get_query_param(req.query, "city"));
                int days = 3;
                std::string ds = get_query_param(req.query, "days");
                if (!ds.empty()) days = std::clamp(atoi(ds.c_str()), 1, 3);
                bool silent = (get_query_param(req.query, "silent") == "1");

                std::string fb_city;
                double fb_lat = 0.0, fb_lon = 0.0;
                bool auto_det = true;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    auto_det = cfg.location.auto_detect;
                    fb_city = !cfg.location.city.empty() ? cfg.location.city : cfg.location.resolved_city;
                    if (cfg.location.city.empty()) {
                        fb_lat = cfg.location.lat;
                        fb_lon = cfg.location.lon;
                    }
                }
                if (city.empty() && fb_city.empty() && fb_lat == 0.0 && fb_lon == 0.0 && auto_det) {
                    GeoLocationResult geo = detect_location_by_ip(&g_stop);
                    if (geo.ok) {
                        fb_city = geo.city;
                        fb_lat = geo.lat;
                        fb_lon = geo.lon;
                        DaemonConfig c;
                        {
                            std::lock_guard<std::mutex> lk(cfg_mu);
                            cfg.location.resolved_city = geo.city;
                            cfg.location.resolved_country = geo.country;
                            cfg.location.resolved_epoch = static_cast<int64_t>(std::time(nullptr));
                            if (cfg.location.city.empty()) {
                                cfg.location.lat = geo.lat;
                                cfg.location.lon = geo.lon;
                            }
                            cfg.sanitize_and_validate();
                            c = cfg;
                        }
                        save_cfg(c);
                        push_style_sync_to_launcher(c);
                    }
                }
                json::Value wres = tool_get_weather(city, days, fb_lat, fb_lon, fb_city, &g_stop);
                if (wres.get("ok") && wres.get("ok")->as_bool(false)) {
                    trigger_weather_visuals(wres, !silent);
                }
                return HttpResponse::json(wres.dump(-1), (wres.get("ok") && wres.get("ok")->as_bool(false)) ? 200 : 502);
            }
            if (req.method == "POST" && req.path == "/api/location/detect") {
                GeoLocationResult geo = detect_location_by_ip(&g_stop);
                if (!geo.ok) {
                    json::Value err = json::Value::make_obj();
                    err["ok"] = json::Value::make_bool(false);
                    err["error"] = json::Value::make_str(geo.error.empty() ? "IP geolocation failed" : geo.error);
                    return HttpResponse::json(err.dump(-1), 502);
                }
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cfg.location.auto_detect = true;
                    cfg.location.city.clear();
                    cfg.location.resolved_city = geo.city;
                    cfg.location.resolved_country = geo.country;
                    cfg.location.resolved_epoch = static_cast<int64_t>(std::time(nullptr));
                    cfg.location.lat = geo.lat;
                    cfg.location.lon = geo.lon;
                    cfg.sanitize_and_validate();
                    c = cfg;
                }
                save_cfg(c);
                push_style_sync_to_launcher(c);
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(true);
                out["city"] = json::Value::make_str(geo.city);
                out["country"] = json::Value::make_str(geo.country);
                out["lat"] = json::Value::make_num(geo.lat);
                out["lon"] = json::Value::make_num(geo.lon);
                out["location"] = c.to_json()["location"];
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/audio/eq") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                std::lock_guard<std::mutex> apply_lk(config_apply_mu);
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    bool preset_given = false;
                    bool bands_given = false;
                    bool bass_given = false;
                    std::string next_preset = cfg.audio.eq_preset;
                    if (const auto* p = v.get("preset"); p && p->is_str()) {
                        if (!is_valid_eq_preset(p->as_str())) {
                            return HttpResponse::json("{\"error\":\"invalid preset\"}", 400);
                        }
                        next_preset = p->as_str();
                        cfg.audio.eq_preset = next_preset;
                        preset_given = true;
                    }
                    if (const auto* eb = v.get("bands") ? v.get("bands") : v.get("eqBands");
                        eb && eb->is_arr() && !eb->arr_val.empty()) {
                        for (size_t i = 0; i < 10 && i < eb->arr_val.size(); ++i) {
                            cfg.audio.eq_bands[i] = std::clamp(static_cast<float>(eb->arr_val[i].as_double(0.0)), -12.0f, 12.0f);
                        }
                        bands_given = true;
                    }
                    if (const auto* bb = v.get("bassBoost"); bb && bb->is_num()) {
                        cfg.audio.bass_boost = std::clamp(bb->as_int(cfg.audio.bass_boost), 0, 100);
                        bass_given = true;
                    }
                    if (preset_given && next_preset != "custom" && !bands_given) {
                        int def_bass = cfg.audio.bass_boost;
                        apply_eq_preset_defaults(next_preset, cfg.audio.eq_bands, def_bass);
                        if (!bass_given) cfg.audio.bass_boost = def_bass;
                    } else if ((bands_given || bass_given) && !preset_given) {
                        cfg.audio.eq_preset = "custom";
                    }
                    cfg.sanitize_and_validate();
                    c = cfg;
                }
                audio.update_config(c.audio);
                push_eq_to_launcher(c);
                push_style_sync_to_launcher(c);
                save_cfg(c);
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(true);
                out["preset"] = json::Value::make_str(c.audio.eq_preset);
                out["bassBoost"] = json::Value::make_int(c.audio.bass_boost);
                json::Value eb = json::Value::make_arr();
                for (float g : c.audio.eq_bands) eb.push(json::Value::make_num(g));
                out["eqBands"] = std::move(eb);
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/audio/route") {
                json::Value v;
                if (json::Parser::parse(req.body, v) && v.get("route") && v.get("route")->is_str()) {
                    std::string route = v.get("route")->as_str();
                    if (!is_valid_output_route(route)) {
                        return HttpResponse::json("{\"error\":\"invalid route\"}", 400);
                    }
                    std::lock_guard<std::mutex> apply_lk(config_apply_mu);
                    DaemonConfig c;
                    {
                        std::lock_guard<std::mutex> lk(cfg_mu);
                        cfg.audio.output_route = route;
                    }
                    reapply_current_volume_and_route(true, true);
                    {
                        std::lock_guard<std::mutex> lk(cfg_mu);
                        c = cfg;
                    }
                    save_cfg(c);
                    return HttpResponse::json("{\"ok\":true}");
                }
                return HttpResponse::json("{\"error\":\"missing route\"}", 400);
            }
            if (req.method == "POST" && req.path == "/api/audio/recover") {
                recover_android_audio_services();
                audio.request_capture_reopen(true);
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(true);
                out["audio"] = audio.get_status_json();
                out["mixer"] = mixer.get_status_json();
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/audio/reload_eq") {
                std::lock_guard<std::mutex> cfg_lock(config_apply_mu);
                std::lock_guard<std::mutex> vol_lock(vol_apply_mu);
                bool ok = mixer.reload_amp_defaults();
                if (ok) {
                    DaemonConfig c;
                    {
                        std::lock_guard<std::mutex> lk(cfg_mu);
                        c = cfg;
                    }
                    mixer.set_bool("Woofer EQ Switch", c.audio.woofer_eq);
                    mixer.set_bool("Woofer DRC Switch", c.audio.woofer_drc);
                    mixer.set_bool("Tweeters EQ Switch", c.audio.tweeters_eq);
                    mixer.set_bool("Tweeters DRC Switch", c.audio.tweeters_drc);
                    mixer.set_enum("Loopback Enable", c.audio.loopback_enable ? "Enable" : "Disable");
                    apply_curve_unlocked(volume_osd_pct.load(), true, true, true);
                }
                return HttpResponse::json(ok ? "{\"ok\":true}" : "{\"ok\":false}");
            }
            if (req.method == "POST" && req.path == "/api/audio/test_tone") {
                json::Value v;
                int freq = 440, dur = 700;
                bool sweep = false;
                if (json::Parser::parse(req.body, v)) {
                    if (v.get("freq")) freq = v.get("freq")->as_int(440);
                    if (v.get("duration")) dur = v.get("duration")->as_int(700);
                    if (v.get("sweep")) sweep = v.get("sweep")->as_bool(false);
                }
                audio.play_test_tone(freq, dur, sweep);
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/audio/capture_toggle") {
                json::Value v;
                bool en = true;
                if (json::Parser::parse(req.body, v) && v.get("enabled")) {
                    en = v.get("enabled")->as_bool(true);
                }
                audio.set_capture_enabled(en);
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/audio/spectrum") {
                json::Value v;
                if (json::Parser::parse(req.body, v)) {
                    const json::Value* arr = v.get("bands");
                    if (arr && arr->is_arr()) {
                        std::array<float, 24> bands{};
                        for (size_t i = 0; i < std::min<size_t>(24, arr->arr_val.size()); ++i) {
                            double dv = arr->arr_val[i].as_double(0.0);
                            float fv = std::isfinite(dv) ? static_cast<float>(dv) : 0.0f;
                            bands[i] = std::clamp(fv, 0.0f, 1.0f);
                        }
                        audio.push_external_spectrum(bands);
                    }
                }
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "GET" && req.path == "/api/audio/wav") {
                int sec = 5;
                std::string qs = get_query_param(req.query, "sec");
                if (!qs.empty()) sec = atoi(qs.c_str());
                auto wav = audio.export_recent_wav(sec);
                return HttpResponse::bytes(std::move(wav), "audio/wav", 200);
            }
            if (req.method == "POST" && req.path == "/api/wyoming/trigger") {
                int dur = 6000;
                json::Value v;
                if (json::Parser::parse(req.body, v) && v.get("duration")) {
                    dur = v.get("duration")->as_int(6000);
                }
                wyoming.trigger_button_session(dur);
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/assistant/trigger") {
                std::string reason = "webui";
                std::string keyword = "stock";
                bool wake = false;
                json::Value v;
                if (json::Parser::parse(req.body, v)) {
                    if (v.get("reason") && v.get("reason")->is_str()) {
                        reason = v.get("reason")->as_str();
                    }
                    if (v.get("wake") && v.get("wake")->is_bool()) {
                        wake = v.get("wake")->as_bool(false);
                    }
                    if (v.get("keyword") && v.get("keyword")->is_str()) {
                        keyword = v.get("keyword")->as_str();
                    }
                }
                bool ok = wake ? assistant.trigger_wake_session(keyword)
                               : assistant.trigger_session(reason);
                return HttpResponse::json(ok ? "{\"ok\":true}" : "{\"ok\":false}", ok ? 200 : 400);
            }
            if (req.method == "POST" && req.path == "/api/assistant/stop") {
                assistant.stop_session("webui_stop");
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.path.rfind("/api/dictation/", 0) == 0) {
                // OpenStation keyboard microphone key (local speech recognition).
                json::Value v;
                json::Parser::parse(req.body, v);
                const std::string session = (v.get("session") && v.get("session")->is_str())
                                                ? v.get("session")->as_str() : "";
                json::Value res = json::Value::make_obj();
                if (req.method == "POST" && req.path == "/api/dictation/start") {
                    std::string err;
                    const bool ok = dictation.begin(session, err);
                    res["ok"] = json::Value::make_bool(ok);
                    if (!ok) res["error"] = json::Value::make_str(err);
                    return HttpResponse::json(res.dump(-1), ok ? 200 : 409);
                }
                if (req.method == "POST" && req.path == "/api/dictation/stop") {
                    std::string text;
                    const bool ok = dictation.finish(session, text);
                    res["ok"] = json::Value::make_bool(ok);
                    if (ok) res["text"] = json::Value::make_str(text);
                    return HttpResponse::json(res.dump(-1), ok ? 200 : 404);
                }
                if (req.method == "POST" && req.path == "/api/dictation/cancel") {
                    dictation.cancel(session);
                    return HttpResponse::json("{\"ok\":true}");
                }
                if (req.method == "POST" && req.path == "/api/dictation/keyboard") {
                    dictation.set_keyboard_shown(v.get("shown") && v.get("shown")->as_bool(false));
                    return HttpResponse::json("{\"ok\":true}");
                }
                if (req.method == "GET" && req.path == "/api/dictation/status") {
                    return HttpResponse::json(dictation.status_json().dump(-1));
                }
            }
            if (req.method == "POST" && req.path == "/api/assistant/text") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("text") || !v.get("text")->is_str()) {
                    return HttpResponse::json("{\"error\":\"missing text\"}", 400);
                }
                bool ok = assistant.send_text_prompt(v.get("text")->as_str());
                return HttpResponse::json(ok ? "{\"ok\":true}" : "{\"ok\":false}", ok ? 200 : 400);
            }
            if (req.method == "POST" && req.path == "/api/assistant/update_announcement") {
                if (!openstation::should_show_post_ota_wizard(read_first_line(kPostOtaWizardPath), kFirmwareVersion))
                    return HttpResponse::json("{\"ok\":false}", 409);
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("text") || !v.get("text")->is_str())
                    return HttpResponse::json("{\"ok\":false}", 400);
                const std::string text = v.get("text")->as_str();
                if (text.empty() || text.size() > 1800)
                    return HttpResponse::json("{\"ok\":false}", 400);
                const std::string prompt = "Прочитай вслух только следующее сообщение, без дополнений: " + text;
                bool ok = assistant.announce_update(prompt);
                return HttpResponse::json(ok ? "{\"ok\":true}" : "{\"ok\":false}", ok ? 200 : 409);
            }
            if (req.method == "POST" && req.path == "/api/assistant/test") {
                json::Value v;
                json::Parser::parse(req.body, v);
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    c = cfg;
                }
                const auto* mode = v.get("mode");
                // Older clients use this endpoint to test Gemini even when another mode is active.
                if (mode && mode->as_str() == "gpt_live") {
                    if (const auto* url = v.get("gptLiveBridgeUrl"); url && url->is_str()) {
                        c.assistant.gpt_live_bridge_url = trim_ws_copy(url->as_str());
                    }
                    if (const auto* token = v.get("gptLiveBridgeToken"); token && token->is_str() && !token->as_str().empty()) {
                        c.assistant.gpt_live_bridge_token = trim_ws_copy(token->as_str());
                    }
                    return HttpResponse::json(openstation::probe_gpt_live_bridge(c.assistant).dump(-1));
                }
                std::string key = c.assistant.gemini_api_key;
                std::string model = c.assistant.gemini_model.empty() ? std::string("gemini-3.8-live") : c.assistant.gemini_model;
                std::string proxy = c.assistant.gemini_proxy_host;
                if (v.is_obj()) {
                    if (const auto* k = v.get("geminiApiKey"); k && k->is_str() && !trim_ws_copy(k->as_str()).empty()) {
                        key = k->as_str();
                    }
                    if (const auto* m = v.get("geminiModel"); m && m->is_str() && !trim_ws_copy(m->as_str()).empty()) {
                        model = trim_ws_copy(m->as_str());
                    }
                    if (const auto* p = v.get("geminiProxyHost"); p && p->is_str()) {
                        proxy = p->as_str();
                    }
                }
                json::Value pr = probe_gemini_live_json(key, model, proxy);
                return HttpResponse::json(pr.dump(-1), 200);
            }
            if (req.method == "POST" && req.path == "/api/assistant/agent_mode") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                const auto* en = v.get("enabled") ? v.get("enabled") : v.get("agentMode");
                if (!en || !en->is_bool()) {
                    return HttpResponse::json("{\"error\":\"enabled boolean required\"}", 400);
                }
                std::lock_guard<std::mutex> apply_lk(config_apply_mu);
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cfg.assistant.agent_mode = en->as_bool(false);
                    cfg.sanitize_and_validate();
                    c = cfg;
                }
                assistant.update_config(c.assistant);
                push_style_sync_to_launcher(c);
                save_cfg(c);
                leds.trigger_task_icon(c.assistant.agent_mode ? "terminal" : "check",
                                       c.assistant.agent_mode ? 72 : 120,
                                       c.assistant.agent_mode ? 240 : 215,
                                       c.assistant.agent_mode ? 165 : 255,
                                       3200);
                json::Value resp = json::Value::make_obj();
                resp["ok"] = json::Value::make_bool(true);
                resp["agentMode"] = json::Value::make_bool(c.assistant.agent_mode);
                return HttpResponse::json(resp.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/leds/task_icon") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                std::string icon = v.get("icon") ? v.get("icon")->as_str("star") : "star";
                std::string col = v.get("color") ? v.get("color")->as_str() : "";
                std::string pixels = v.get("pixels") ? v.get("pixels")->as_str() : "";
                int dur = v.get("durationMs") ? std::clamp(v.get("durationMs")->as_int(5500), 1200, 15000) : 5500;
                uint8_t r = 0, g = 220, b = 255;
                if (icon == "youtube") { r = 255; g = 42; b = 42; }
                else if (icon == "music") { r = 255; g = 200; b = 48; }
                else if (icon == "telegram") { r = 38; g = 178; b = 255; }
                else if (icon == "terminal") { r = 72; g = 240; b = 165; }
                if (!col.empty()) parse_hex_rgb(col, r, g, b);
                leds.trigger_task_icon(icon, r, g, b, dur, pixels);
                json::Value resp = json::Value::make_obj();
                resp["ok"] = json::Value::make_bool(true);
                resp["icon"] = json::Value::make_str(icon);
                return HttpResponse::json(resp.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/setup/complete") {
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cfg.setup_completed = true;
                    c = cfg;
                }
                ::unlink(kPostOtaWizardPath);
                save_cfg(c);
                json::Value st = build_status_json();
                std::string out = st.dump(-1);
                if (http.ws_client_count() > 0) {
                    json::Value msg = json::Value::make_obj();
                    msg["type"] = json::Value::make_str("telemetry");
                    msg["data"] = std::move(st);
                    http.broadcast_ws_text(msg.dump(-1));
                }
                return HttpResponse::json(out);
            }
            if (req.method == "POST" && req.path == "/api/setup/dismiss_ota_wizard") {
                ::unlink(kPostOtaWizardPath);
                json::Value st = build_status_json();
                std::string out = st.dump(-1);
                if (http.ws_client_count() > 0) {
                    json::Value msg = json::Value::make_obj();
                    msg["type"] = json::Value::make_str("telemetry");
                    msg["data"] = std::move(st);
                    http.broadcast_ws_text(msg.dump(-1));
                }
                return HttpResponse::json(out);
            }
            if (req.method == "POST" && req.path == "/api/setup/reset") {
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cfg.setup_completed = false;
                    c = cfg;
                }
                save_cfg(c);
                json::Value st = build_status_json();
                std::string out = st.dump(-1);
                if (http.ws_client_count() > 0) {
                    json::Value msg = json::Value::make_obj();
                    msg["type"] = json::Value::make_str("telemetry");
                    msg["data"] = std::move(st);
                    http.broadcast_ws_text(msg.dump(-1));
                }
                return HttpResponse::json(out);
            }
            if (req.method == "GET" && req.path == "/api/system/dns/latency") {
                // Probe a fixed allowlist: hostnames supplied by clients must never reach a shell.
                struct Probe { const char* host; const char* target; double ms = -1; };
                Probe probes[] = {{"dns.comss.one", "dns.comss.one"},
                                  {"one.one.one.one", "1.1.1.1"},
                                  {"dns.google", "8.8.8.8"},
                                  {"dns.quad9.net", "9.9.9.9"}};
                std::vector<std::thread> workers;
                for (auto& probe : probes) {
                    workers.emplace_back([&probe]() {
                        auto result = run_argv_with_timeout(
                            {"/system/bin/ping", "-c", "2", "-W", "2", probe.target}, 5, 2048);
                        if (result.timed_out || result.exit_code != 0) return;
                        const auto pos = result.output.find(" = ");
                        if (pos == std::string::npos) return;
                        const char* p = result.output.c_str() + pos + 3;
                        char* end = nullptr;
                        (void)strtod(p, &end); // min/avg/max/mdev
                        if (!end || *end != '/') return;
                        probe.ms = strtod(end + 1, &end);
                        if (probe.ms < 0 || probe.ms > 60000) probe.ms = -1;
                    });
                }
                for (auto& worker : workers) worker.join();
                json::Value out = json::Value::make_obj();
                for (const auto& probe : probes) {
                    out[probe.host] = json::Value::make_int(probe.ms >= 0 ? static_cast<int>(std::round(probe.ms)) : -1);
                }
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/system/dns") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                std::string mode = "hostname";
                if (const auto* mp = v.get("mode"); mp && mp->is_str()) mode = mp->as_str();
                if (mode != "hostname" && mode != "opportunistic" && mode != "off") {
                    return HttpResponse::json("{\"error\":\"invalid mode\"}", 400);
                }
                std::string host;
                if (const auto* hp = v.get("host"); hp && hp->is_str()) host = trim_ws_copy(hp->as_str());
                if (mode == "hostname" && !is_valid_dns_host(host)) {
                    return HttpResponse::json("{\"error\":\"invalid dns host\"}", 400);
                }
                std::string cmd;
                if (mode == "hostname" && !host.empty()) {
                    cmd = "/system/bin/settings put global private_dns_specifier " + host + " && ";
                }
                cmd += "/system/bin/settings put global private_dns_mode " + mode;
                ShellResult sr = run_shell_with_timeout(cmd, 4, 256);
                refresh_private_dns_cache();
                json::Value out = json::Value::make_obj();
                {
                    std::lock_guard<std::mutex> lk(dns_mu);
                    out["ok"] = json::Value::make_bool(!sr.timed_out && sr.exit_code == 0 &&
                        private_dns_mode_cache == mode && (mode != "hostname" || private_dns_host_cache == host));
                    out["mode"] = json::Value::make_str(private_dns_mode_cache);
                    out["host"] = json::Value::make_str(private_dns_host_cache);
                }
                if (!sr.output.empty()) out["output"] = json::Value::make_str(sr.output);
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "GET" && req.path == "/api/system/wifi_adb") {
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    c = cfg;
                }
                std::string local_ip = MdnsResponder::detect_local_ipv4();
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(true);
                out["wifiAdb"] = adb_mgr.get_status_json(local_ip, c.device_hostname);
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/system/wifi_adb") {
                std::string action = "repair";
                bool cfg_dirty = false;
                std::lock_guard<std::mutex> apply_lk(config_apply_mu);
                DaemonConfig c;
                if (!req.body.empty()) {
                    json::Value v;
                    if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                        return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                    }
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    if (const auto* ap = v.get("action"); ap && ap->is_str()) {
                        action = ap->as_str();
                        if (action != "repair" && action != "restart" &&
                            action != "enable" && action != "disable") {
                            return HttpResponse::json("{\"error\":\"invalid action\"}", 400);
                        }
                        if (action == "enable") {
                            cfg.network.wifi_adb_enabled = true;
                            cfg_dirty = true;
                        } else if (action == "disable") {
                            cfg.network.wifi_adb_enabled = false;
                            cfg_dirty = true;
                        }
                    }
                    if (const auto* ep = v.get("enabled"); ep && ep->is_bool()) {
                        cfg.network.wifi_adb_enabled = ep->as_bool(cfg.network.wifi_adb_enabled);
                        cfg_dirty = true;
                    }
                    if (const auto* pp = v.get("port"); pp && pp->is_num()) {
                        int port_val = pp->as_int(cfg.network.wifi_adb_port);
                        if (port_val < 1024 || port_val > 65535) {
                            return HttpResponse::json("{\"error\":\"invalid port (1024..65535)\"}", 400);
                        }
                        cfg.network.wifi_adb_port = port_val;
                        cfg_dirty = true;
                    }
                    if (const auto* pw = v.get("wifiPowerSaveOff"); pw && pw->is_bool()) {
                        cfg.network.wifi_power_save_off = pw->as_bool(cfg.network.wifi_power_save_off);
                        cfg_dirty = true;
                    }
                    if (cfg_dirty) {
                        cfg.sanitize_and_validate();
                    }
                    c = cfg;
                } else {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    c = cfg;
                }

                if (cfg_dirty) {
                    adb_mgr.update_config(c.network, c.device_hostname);
                    save_cfg(c);
                }

                bool force_restart = (action == "restart");
                bool ok = adb_mgr.repair_now("webui_" + action, force_restart);
                json::Value st = build_status_json();
                st["ok"] = json::Value::make_bool(ok);
                std::string out = st.dump(-1);
                if (http.ws_client_count() > 0) {
                    json::Value msg = json::Value::make_obj();
                    msg["type"] = json::Value::make_str("telemetry");
                    msg["data"] = std::move(st);
                    http.broadcast_ws_text(msg.dump(-1));
                }
                return HttpResponse::json(out);
            }
            if (req.method == "POST" && req.path == "/api/system/restart_daemon") {
                bool spawned = schedule_daemon_restart(500);
                return HttpResponse::json(spawned ? "{\"ok\":true}" : "{\"ok\":false}", spawned ? 200 : 500);
            }
            if (req.method == "POST" && req.path == "/api/system/reboot") {
                spawn_detached({
                    "/system/bin/sh", "-c",
                    "sleep 0.6; /system/bin/svc power reboot || /system/bin/reboot"
                });
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/system/screen_state") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj() || !v.get("awake")) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"missing awake\"}", 400);
                }
                const bool awake = v.get("awake")->as_bool(true);
                {
                    std::lock_guard<std::mutex> lk(power_mu);
                    power_tracker.on_screen_state_reported(awake, steady_ms_now());
                }
                leds.set_sleep_mode(!awake);
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(true);
                out["awake"] = json::Value::make_bool(awake);
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "GET" && req.path == "/api/system/ime") {
                json::Value out = get_openstation_ime_status_json();
                out["ok"] = json::Value::make_bool(true);
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/system/ime") {
                const bool active = ensure_openstation_ime_active(true, 6);
                json::Value out = get_openstation_ime_status_json();
                out["ok"] = json::Value::make_bool(active);
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "GET" && req.path == "/api/ota/status") {
                return HttpResponse::json(ota.get_status_json().dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/ota/check") {
                if (!req.body.empty()) {
                    json::Value v;
                    if (json::Parser::parse(req.body, v) && v.is_obj()) {
                        std::lock_guard<std::mutex> apply_lk(config_apply_mu);
                        DaemonConfig c;
                        bool updated = false;
                        {
                            std::lock_guard<std::mutex> lk(cfg_mu);
                            if (const auto* rp = v.get("repo"); rp && rp->is_str()) {
                                cfg.ota.repo = rp->as_str();
                                updated = true;
                            }
                            if (const auto* br = v.get("branch"); br && br->is_str()) {
                                cfg.ota.branch = br->as_str();
                                updated = true;
                            }
                            if (const auto* ac = v.get("autoCheck"); ac && ac->is_bool()) {
                                cfg.ota.auto_check = ac->as_bool(cfg.ota.auto_check);
                                updated = true;
                            }
                            if (const auto* sb = v.get("syncBootanimation"); sb && sb->is_bool()) {
                                cfg.ota.sync_bootanimation = sb->as_bool(cfg.ota.sync_bootanimation);
                                updated = true;
                            }
                            if (updated) {
                                cfg.sanitize_and_validate();
                                c = cfg;
                            }
                        }
                        if (updated) {
                            ota.update_config(c.ota);
                            save_cfg(c);
                        }
                    }
                }
                bool started = ota.check_now();
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(started);
                out["started"] = json::Value::make_bool(started);
                out["ota"] = ota.get_status_json();
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/ota/install") {
                bool force = false;
                if (!req.body.empty()) {
                    json::Value v;
                    if (json::Parser::parse(req.body, v) && v.is_obj()) {
                        if (const auto* fp = v.get("force"); fp) force = fp->as_bool(false);
                    }
                }
                OtaInstallStartResult r = ota.start_install(force);
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(r.accepted);
                out["message"] = json::Value::make_str(r.message);
                out["ota"] = ota.get_status_json();
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "GET" && req.path == "/api/bootanim/status") {
                return HttpResponse::json(ota.get_bootanim_status_json().dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/bootanim/upload") {
                BootAnimOpResult r = ota.apply_uploaded_bootanimation(req.body.data(), req.body.size());
                if (r.ok) {
                    DaemonConfig c;
                    {
                        std::lock_guard<std::mutex> lk(cfg_mu);
                        cfg.ota.sync_bootanimation = false;
                        c = cfg;
                    }
                    ota.update_config(c.ota);
                    save_cfg(c);
                }
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(r.ok);
                out["message"] = json::Value::make_str(r.message);
                out["bootanim"] = ota.get_bootanim_status_json();
                return HttpResponse::json(out.dump(-1), r.ok ? 200 : 400);
            }
            if (req.method == "POST" && req.path == "/api/bootanim/restore") {
                BootAnimOpResult r = ota.restore_stock_bootanimation();
                if (r.ok) {
                    DaemonConfig c;
                    {
                        std::lock_guard<std::mutex> lk(cfg_mu);
                        cfg.ota.sync_bootanimation = false;
                        c = cfg;
                    }
                    ota.update_config(c.ota);
                    save_cfg(c);
                }
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(r.ok);
                out["message"] = json::Value::make_str(r.message);
                out["bootanim"] = ota.get_bootanim_status_json();
                return HttpResponse::json(out.dump(-1), r.ok ? 200 : 400);
            }
            if (req.method == "POST" && req.path == "/api/bootanim/install_ota") {
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cfg.ota.sync_bootanimation = true;
                    c = cfg;
                }
                ota.update_config(c.ota);
                save_cfg(c);
                BootAnimOpResult r = ota.install_openstation_bootanimation_sync();
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(r.ok);
                out["message"] = json::Value::make_str(r.message);
                out["bootanim"] = ota.get_bootanim_status_json();
                out["ota"] = ota.get_status_json();
                return HttpResponse::json(out.dump(-1), r.ok ? 200 : 400);
            }
            if (req.method == "POST" && req.path == "/api/bootanim/preview") {
                spawn_detached({
                    "/system/bin/sh", "-c",
                    "setprop service.bootanim.exit 0; setprop ctl.start bootanim; sleep 5; "
                    "setprop service.bootanim.exit 1; sleep 1; setprop ctl.stop bootanim"
                });
                return HttpResponse::json("{\"ok\":true,\"message\":\"Предпросмотр заставки запущен на экране ТВ (5 сек)\"}");
            }
            if (req.method == "POST" && req.path == "/api/audio/volume") {
                json::Value v;
                if (!json::Parser::parse(req.body, v)) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                int woo = 3, twe = 3, hp = 0;
                int applied = 0;
                if (const auto* p = v.get("percent"); p && p->is_num()) {
                    applied = set_android_volume_pct(p->as_int(volume_osd_pct.load()), true, &woo, &twe, &hp);
                } else if (const auto* d = v.get("delta"); d && d->is_num()) {
                    applied = step_android_volume_pct(d->as_int(0), true, &woo, &twe, &hp);
                } else {
                    applied = step_android_volume_pct(0, true, &woo, &twe, &hp);
                }
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(true);
                out["volumePercent"] = json::Value::make_int(applied);
                out["wooferVolume"] = json::Value::make_int(woo);
                out["tweetersVolume"] = json::Value::make_int(twe);
                out["headphoneVolume"] = json::Value::make_int(hp);
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/audio/volume_state") {
                json::Value v;
                if (!json::Parser::parse(req.body, v)) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                if (const auto* m = v.get("max"); m && m->is_num()) {
                    android_vol_max.store(std::clamp(m->as_int(15), 1, 200));
                }
                bool show_osd = v.get("showOsd") ? v.get("showOsd")->as_bool(true) : true;
                bool is_bt_phone = false;
                if (const auto* src = v.get("source"); src && src->is_str() && src->as_str() == "bt_phone") {
                    is_bt_phone = true;
                }
                int applied_pct = 0;
                bool suppressed = false;
                bool should_note_user_vol = false;
                int resync_android_pct = -1;
                {
                    std::lock_guard<std::mutex> lk(vol_apply_mu);
                    int64_t age_ms = steady_ms_now() - last_daemon_vol_cmd_ms.load();
                    if (!is_bt_phone && age_ms >= 0 && age_ms < 900) {
                        suppressed = true;
                    } else {
                        int pct = volume_osd_pct.load();
                        bool first_sync = !first_vol_state_seen.exchange(true);
                        if (startup_ramp_pending.load() && !show_osd) {
                            // Keep startup volume before the first sound; background Android sync must not bypass it.
                            pct = volume_osd_pct.load();
                        } else if (const auto* p = v.get("percent"); p && p->is_num()) {
                            const int android_pct = std::clamp(p->as_int(pct), 0, 100);
                            if (openstation::reject_android_boot_volume(first_sync, show_osd, android_pct,
                                                                        startup_max_pct.load())) {
                                // Power-on: Android restored a louder stream volume than the station may
                                // start at. Keep the daemon's volume and push it back to Android.
                                pct = volume_osd_pct.load();
                                resync_android_pct = pct;
                                LOGI("Audio", "Ignoring Android's restored %d%% at power-on (cap %d%%); keeping %d%%",
                                     android_pct, startup_max_pct.load(), pct);
                            } else {
                                pct = android_pct;
                                volume_osd_pct.store(pct);
                                if (!first_sync || show_osd) should_note_user_vol = true;
                            }
                        }
                        apply_curve_unlocked(pct, first_sync, true, false);
                        reconcile_unlocked();
                        applied_pct = pct;
                    }
                }
                if (suppressed) {
                    return HttpResponse::json("{\"ok\":true,\"suppressed\":true}");
                }
                if (resync_android_pct >= 0) {
                    set_android_volume_pct(resync_android_pct, false, nullptr, nullptr, nullptr, /*from_ramp=*/true);
                }
                if (should_note_user_vol) {
                    note_user_volume(applied_pct, false);
                }
                if (show_osd) {
                    leds.trigger_volume_osd(applied_pct);
                } else {
                    leds.update_volume_osd_if_active(applied_pct);
                }
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/screen/text") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("text") || !v.get("text")->is_str()) {
                    return HttpResponse::json("{\"error\":\"missing text\"}", 400);
                }
                std::string txt = v.get("text")->as_str();
                int dur = v.get("durationMs") ? v.get("durationMs")->as_int(4000) : 4000;
                uint8_t r = static_cast<uint8_t>(std::clamp(v.get("r") ? v.get("r")->as_int(0) : 0, 0, 255));
                uint8_t g = static_cast<uint8_t>(std::clamp(v.get("g") ? v.get("g")->as_int(220) : 220, 0, 255));
                uint8_t b = static_cast<uint8_t>(std::clamp(v.get("b") ? v.get("b")->as_int(255) : 255, 0, 255));
                leds.trigger_screen_text(txt, r, g, b, dur);
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/music/state") {
                json::Value v;
                if (!json::Parser::parse(req.body, v)) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
                bool should_banner = false;
                bool keep_track_title = false;
                bool clear_track_title = false;
                bool started_yandex_playback = false;
                std::string full_track_title;
                {
                    std::lock_guard<std::mutex> lk(music_mu);
                    const bool was_playing = music_state.playing && !music_state.paused;
                    music_state.update_from_json(v, now_ms);
                    const bool active = music_state.playing && !music_state.paused;
                    started_yandex_playback = !was_playing && active;
                    if (!music_state.title.empty()) {
                        full_track_title = music_state.artist.empty()
                            ? music_state.title
                            : (music_state.artist + " - " + music_state.title);
                    }
                    if (active && !full_track_title.empty()) {
                        keep_track_title = true;
                        const std::string key =
                            (!music_state.track_id.empty() ? music_state.track_id : "") + "|" + full_track_title;
                        if (key != last_announced_music_banner) {
                            last_announced_music_banner = key;
                            should_banner = true;
                        }
                    } else if (!music_state.playing && !music_state.paused && full_track_title.empty()) {
                        last_announced_music_banner.clear();
                        clear_track_title = true;
                    } else if (!full_track_title.empty()) {
                        keep_track_title = true;
                    }
                }
                if (started_yandex_playback) spotify_music.pause_if_playing();
                update_led_music_playing();
                if (keep_track_title) {
                    leds.set_music_track_title(full_track_title);
                } else if (clear_track_title) {
                    leds.set_music_track_title("");
                }
                if (should_banner) {
                    bool skip_banner_for_track_vis = false;
                    {
                        std::lock_guard<std::mutex> clk(cfg_mu);
                        skip_banner_for_track_vis =
                            cfg.led_screen.auto_music_visualizer &&
                            cfg.led_screen.visualizer_style == "track_title" &&
                            cfg.led_screen.mode != "off";
                    }
                    if (!skip_banner_for_track_vis) {
                        leds.trigger_music_track_banner(full_track_title);
                    }
                }
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/music/command") {
                json::Value v;
                if (!json::Parser::parse(req.body, v)) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                bool udp_ok = ensure_launcher_service_udp(8086);
                std::string raw = v.dump(-1);
                bool sent = udp_ok && send_udp_json(8086, raw);
                if (const auto* cmd = v.get("cmd"); cmd && cmd->is_str() && cmd->as_str() == "launch_music") {
                    if (!sent) {
                        const auto* login = v.get("openLogin");
                        if (login && login->is_bool() && login->as_bool()) {
                            sent = spawn_detached({"/system/bin/am", "start", "-n", "com.openstation.launcher/.YandexMusicActivity", "--es", "tab", "auth", "--ez", "open_login", "true"});
                        } else {
                            sent = spawn_detached({"/system/bin/am", "start", "-n", "com.openstation.launcher/.YandexMusicActivity"});
                        }
                    }
                }
                return HttpResponse::json(sent ? "{\"ok\":true}" : "{\"ok\":false}");
            }
            if (req.method == "POST" && req.path == "/api/remote/key") {
                json::Value v;
                if (!json::Parser::parse(req.body, v)) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                bool ok = false;
                if (auto* act = v.get("action"); act && act->is_str()) {
                    ok = dispatch_remote_action(act->as_str());
                } else if (auto* kc = v.get("keycode"); kc && kc->is_num()) {
                    ok = uinput.send_key(kc->as_int());
                }
                return HttpResponse::json(ok ? "{\"ok\":true}" : "{\"ok\":false}");
            }
            if (req.method == "POST" && req.path == "/api/remote/mouse") {
                json::Value v;
                if (!json::Parser::parse(req.body, v)) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                bool ok = true;
                int dx = v.get("dx") ? v.get("dx")->as_int(0) : 0;
                int dy = v.get("dy") ? v.get("dy")->as_int(0) : 0;
                if (dx != 0 || dy != 0) {
                    ok &= uinput.send_mouse_move(dx, dy);
                }
                if (auto* clk = v.get("click"); clk && clk->as_bool(false)) {
                    int btn = v.get("button") ? v.get("button")->as_int(0) : 0;
                    int cnt = v.get("count") ? v.get("count")->as_int(1) : 1;
                    ok &= uinput.send_mouse_click(btn, cnt);
                }
                if (auto* scr = v.get("scroll"); scr && scr->as_int(0) != 0) {
                    ok &= uinput.send_mouse_scroll(scr->as_int(0));
                }
                return HttpResponse::json(ok ? "{\"ok\":true}" : "{\"ok\":false}");
            }
            if (req.method == "POST" && req.path == "/api/remote/find") {
                json::Value payload = json::Value::make_obj();
                payload["cmd"] = json::Value::make_str("find_remote");
                bool sent = ensure_launcher_service_udp(8086) && send_udp_json(8086, payload.dump(-1));
                leds.trigger_flash(232, 198, 134, 2200);
                leds.trigger_screen_text("ПУЛЬТ!", 232, 198, 134, 4000);
                return HttpResponse::json(sent ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"launcher service unavailable\"}");
            }
            if (req.method == "POST" && req.path == "/api/remote/pair") {
                json::Value v;
                const bool force = (json::Parser::parse(req.body, v) && v.get("force"))
                    ? v.get("force")->as_bool(true) : true;
                json::Value payload = json::Value::make_obj();
                payload["cmd"] = json::Value::make_str("pair_remote");
                payload["force"] = json::Value::make_bool(force);
                bool sent = ensure_launcher_service_udp(8086) && send_udp_json(8086, payload.dump(-1));
                leds.trigger_flash(0, 212, 255, 1800);
                leds.trigger_screen_text("BLE ПУЛЬТ", 0, 212, 255, 4000);
                return HttpResponse::json(sent ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"launcher service unavailable\"}");
            }
            if (req.method == "POST" && req.path == "/api/remote/forget") {
                json::Value payload = json::Value::make_obj();
                payload["cmd"] = json::Value::make_str("forget_remote");
                bool sent = ensure_launcher_service_udp(8086) && send_udp_json(8086, payload.dump(-1));
                leds.trigger_flash(0, 212, 255, 1800);
                leds.trigger_screen_text("BLE СБРОС", 0, 212, 255, 4000);
                return HttpResponse::json(sent ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"launcher service unavailable\"}");
            }
            if (req.method == "POST" && req.path == "/api/remote/text") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("text")) {
                    return HttpResponse::json("{\"error\":\"missing text\"}", 400);
                }
                dispatch_remote_text(v.get("text")->as_str());
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "POST" && req.path == "/api/remote/cec") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("cmd")) {
                    return HttpResponse::json("{\"error\":\"missing cmd\"}", 400);
                }
                std::string act = normalize_cec_action(v.get("cmd")->as_str());
                if (act == "standby" || act == "wake") {
                    std::lock_guard<std::mutex> lk(power_mu);
                    power_tracker.note_cec_power_tx(steady_ms_now());
                    if (act == "wake") power_tracker.set_explicit_awake(true, steady_ms_now());
                }
                if (act == "wake") {
                    leds.set_sleep_mode(false);
                    uinput.send_key(143); // KEY_WAKEUP
                }
                exec_hdmi_cec_action(act);
                json::Value payload = json::Value::make_obj();
                payload["cmd"] = json::Value::make_str("cec");
                payload["action"] = json::Value::make_str(act);
                send_udp_json(8086, payload.dump(-1));
                return HttpResponse::json("{\"ok\":true}");
            }
            auto finalize_pm_outcome = [&](bool ok, bool timed_out, const std::string& output) {
                if (ok) {
                    {
                        std::lock_guard<std::mutex> lk(apps_mu);
                        apps_cache = json::Value::make_arr();
                    }
                    json::Value rcmd = json::Value::make_obj();
                    rcmd["cmd"] = json::Value::make_str("refresh_apps");
                    send_udp_json(8086, rcmd.dump(-1));
                    leds.trigger_flash(16, 210, 129, 900);
                } else {
                    leds.trigger_flash(255, 85, 85, 700);
                }
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(ok);
                out["output"] = json::Value::make_str(timed_out ? (output + "\n[timeout]") : output);
                return HttpResponse::json(out.dump(-1), ok ? 200 : 400);
            };
            auto finalize_pm_mutation = [&](const ShellResult& sr) {
                return finalize_pm_outcome(
                    sr.output.find("Success") != std::string::npos,
                    sr.timed_out,
                    sr.output);
            };
            if (req.method == "POST" && req.path == "/api/apps/install") {
                const bool has_file = !req.body_file.empty();
                std::string apk_path = has_file ? req.body_file : "/data/local/openstation/app_upload_tmp/upload.apk";
                if (!has_file) {
                    if (req.body.size() < 256 ||
                        !(req.body[0] == 'P' && req.body[1] == 'K' && req.body[2] == 3 && req.body[3] == 4)) {
                        return HttpResponse::json("{\"ok\":false,\"error\":\"Invalid APK file (expected ZIP/APK archive)\"}", 400);
                    }
                    mkdir("/data/local/openstation/app_upload_tmp", 0755);
                    FILE* fp = fopen(apk_path.c_str(), "wb");
                    if (!fp) {
                        return HttpResponse::json("{\"ok\":false,\"error\":\"Failed to open temp APK path\"}", 500);
                    }
                    size_t written = fwrite(req.body.data(), 1, req.body.size(), fp);
                    fflush(fp);
                    fsync(fileno(fp));
                    fclose(fp);
                    if (written != req.body.size()) {
                        unlink(apk_path.c_str());
                        return HttpResponse::json("{\"ok\":false,\"error\":\"Incomplete APK write\"}", 500);
                    }
                } else {
                    struct stat ust {};
                    uint8_t magic[4] = {};
                    FILE* fp = fopen(apk_path.c_str(), "rb");
                    const size_t n = fp ? fread(magic, 1, 4, fp) : 0;
                    if (fp) fclose(fp);
                    if (stat(apk_path.c_str(), &ust) != 0 || ust.st_size < 256 ||
                        n < 4 || magic[0] != 'P' || magic[1] != 'K' || magic[2] != 3 || magic[3] != 4) {
                        unlink(apk_path.c_str());
                        return HttpResponse::json("{\"ok\":false,\"error\":\"Invalid APK file (expected ZIP/APK archive)\"}", 400);
                    }
                }
                ApkInstallOutcome res = install_apk_file(apk_path, "", 210);
                unlink(apk_path.c_str());
                return finalize_pm_outcome(res.ok, res.timed_out, res.output);
            }
            if (req.method == "POST" && req.path == "/api/apps/install_path") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("path") || !v.get("path")->is_str()) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"missing path\"}", 400);
                }
                std::string raw_path = v.get("path")->as_str();
                bool delete_after = v.get("deleteAfter") && v.get("deleteAfter")->is_bool() && v.get("deleteAfter")->as_bool();
                std::string expected_pkg;
                if (const auto* pk = v.get("package"); pk && pk->is_str()) {
                    const std::string cand = trim_ws_copy(pk->as_str());
                    if (is_valid_package_name(cand)) expected_pkg = cand;
                }
                if (raw_path.empty() || raw_path.size() > 512 || raw_path.find("..") != std::string::npos) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"invalid APK path\"}", 400);
                }
                for (unsigned char ch : raw_path) {
                    if (ch < 32) {
                        return HttpResponse::json("{\"ok\":false,\"error\":\"invalid control chars in path\"}", 400);
                    }
                }
                char resolved[PATH_MAX];
                if (!realpath(raw_path.c_str(), resolved)) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"APK file not found\"}", 404);
                }
                std::string can_path(resolved);
                auto has_apk_ext = [](const std::string& p) {
                    if (p.size() < 4) return false;
                    std::string tail = p.substr(p.size() - 4);
                    for (char& ch : tail) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    return tail == ".apk";
                };
                const char* allowed_prefixes[] = {
                    "/data/user/0/com.openstation.launcher/",
                    "/data/data/com.openstation.launcher/",
                    "/data/local/openstation/",
                    "/data/media/0/",
                    "/sdcard/",
                    "/storage/",
                    "/mnt/"
                };
                bool prefix_ok = false;
                for (const char* pfx : allowed_prefixes) {
                    if (can_path.rfind(pfx, 0) == 0) {
                        prefix_ok = true;
                        break;
                    }
                }
                if (!prefix_ok || !has_apk_ext(can_path)) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"APK path outside allowed directories\"}", 403);
                }
                struct stat st {};
                if (stat(can_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 256) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"Invalid or empty APK file\"}", 400);
                }
                uint8_t magic[4] = {0, 0, 0, 0};
                if (FILE* f = fopen(can_path.c_str(), "rb")) {
                    size_t n = fread(magic, 1, 4, f);
                    fclose(f);
                    if (n < 4 || magic[0] != 'P' || magic[1] != 'K' || magic[2] != 3 || magic[3] != 4) {
                        return HttpResponse::json("{\"ok\":false,\"error\":\"File is not a valid ZIP/APK archive\"}", 400);
                    }
                } else {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"Unable to read APK file\"}", 403);
                }
                ApkInstallOutcome res = install_apk_file(can_path, expected_pkg, 210);
                if (delete_after) {
                    unlink(can_path.c_str());
                }
                if (res.ok && !expected_pkg.empty() && !openstation::is_protected_app_package(expected_pkg)) {
                    // Market installs: hand the app every permission it asks for so it works on a
                    // remote-only TV without permission dialogs.
                    openstation::grant_all_requested_app_permissions(expected_pkg);
                }
                return finalize_pm_outcome(res.ok, res.timed_out, res.output);
            }
            if (req.method == "POST" && req.path == "/api/apps/uninstall") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("package") || !v.get("package")->is_str()) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"missing package\"}", 400);
                }
                std::string pkg = v.get("package")->as_str();
                if (!is_valid_package_name(pkg)) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"invalid package\"}", 400);
                }
                if (openstation::is_protected_app_package(pkg)) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"Protected system package cannot be uninstalled\"}", 403);
                }
                ShellResult sr = run_argv_with_timeout({"/system/bin/pm", "uninstall", pkg}, 45);
                return finalize_pm_mutation(sr);
            }
            if (req.path == "/api/timers" || req.path == "/api/timers/cancel") {
                json::Value out = json::Value::make_obj();
                if (req.method == "POST") {
                    json::Value v;
                    if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                        return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                    }
                    if (req.path == "/api/timers") {
                        const auto* s = v.get("seconds");
                        int sec = (s && s->is_num()) ? s->as_int(0) : 0;
                        if (sec < 1 || sec > 86400) {
                            return HttpResponse::json("{\"error\":\"seconds must be 1..86400\"}", 400);
                        }
                        std::string label = (v.get("label") && v.get("label")->is_str()) ? v.get("label")->as_str() : "";
                        utf8_truncate(label, 64);
                        int id = timers.set_timer(sec, label);
                        leds.trigger_flash(255, 165, 0, 500);
                        out["id"] = json::Value::make_int(id);
                    } else {
                        const auto* t = v.get("id");
                        std::string target;
                        if (t && t->is_num()) target = std::to_string(t->as_int(0));
                        else if (t && t->is_str()) target = trim_ws_copy(t->as_str());
                        if (target.empty()) {
                            return HttpResponse::json("{\"error\":\"missing id\"}", 400);
                        }
                        out["removed"] = json::Value::make_int(timers.cancel_timer(target));
                    }
                    out["ok"] = json::Value::make_bool(true);
                } else if (req.method != "GET" || req.path != "/api/timers") {
                    return HttpResponse::json("{\"error\":\"method not allowed\"}", 405);
                }
                out["timers"] = timers.list_timers_json();
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "GET" && req.path == "/api/alarms") {
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    c = cfg;
                }
                json::Value out = json::Value::make_obj();
                out["alarms"] = c.to_json()["alarms"];
                out["ringingAlarm"] = ringing_alarm_json();
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/alarms") {
                json::Value v;
                const json::Value* arr = nullptr;
                if (!json::Parser::parse(req.body, v) || !(arr = v.get("alarms")) || !arr->is_arr()) {
                    return HttpResponse::json("{\"error\":\"missing alarms array\"}", 400);
                }
                DaemonConfig parsed;
                json::Value patch = json::Value::make_obj();
                patch["alarms"] = *arr;
                parsed.from_json(patch);
                if (parsed.alarms.size() != std::min<size_t>(arr->arr_val.size(), 20)) {
                    return HttpResponse::json("{\"error\":\"invalid alarm (time must be HH:MM)\"}", 400);
                }
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cfg.alarms = parsed.alarms;
                    c = cfg;
                }
                save_cfg(c);
                {
                    std::lock_guard<std::mutex> lk(alarm_mu);
                    snoozed_alarms.clear();
                }
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(true);
                out["alarms"] = c.to_json()["alarms"];
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && (req.path == "/api/alarms/stop" || req.path == "/api/alarms/snooze")) {
                RingingAlarm stopped;
                if (!stop_ringing_alarm(stopped)) {
                    return HttpResponse::json("{\"ok\":false,\"error\":\"not_ringing\"}");
                }
                json::Value out = json::Value::make_obj();
                out["ok"] = json::Value::make_bool(true);
                    if (req.path == "/api/alarms/snooze") {
                        int minutes = 5;
                        json::Value v;
                        if (json::Parser::parse(req.body, v) && v.get("minutes") && v.get("minutes")->is_num()) {
                            minutes = std::clamp(v.get("minutes")->as_int(5), 1, 60);
                        }
                        if (stopped.is_timer) {
                            const int tid = timers.set_timer(minutes * 60, stopped.label);
                            out["timerId"] = json::Value::make_int(tid);
                            out["snoozeMinutes"] = json::Value::make_int(minutes);
                        } else {
                            SnoozedAlarm s;
                            s.alarm.id = stopped.id;
                            s.alarm.label = stopped.label;
                            s.alarm.time = stopped.time;
                            s.alarm.sound = stopped.sound;
                            s.fire_epoch = std::time(nullptr) + minutes * 60;
                            {
                                std::lock_guard<std::mutex> lk(alarm_mu);
                                snoozed_alarms.push_back(s);
                            }
                            out["snoozeMinutes"] = json::Value::make_int(minutes);
                            out["fireEpoch"] = json::Value::make_int(static_cast<int64_t>(s.fire_epoch));
                        }
                    }
                out["id"] = json::Value::make_int(stopped.id);
                out["ringingAlarm"] = json::Value::make_null();
                return HttpResponse::json(out.dump(-1));
            }
            if ((req.method == "GET" && req.path == "/api/ha/states") ||
                (req.method == "POST" && req.path == "/api/ha/service")) {
                HomeAssistantConfig ha;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    ha = cfg.home_assistant;
                }
                if (req.path == "/api/ha/service") {
                    json::Value v;
                    if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                        return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                    }
                    auto str_of = [&](const char* k) {
                        const auto* x = v.get(k);
                        return (x && x->is_str()) ? x->as_str() : std::string();
                    };
                    const auto* data_obj = v.get("data");
                    auto r = openstation::ha_call_service_with(
                        ha, openstation::http_perform,
                        str_of("domain"), str_of("service"), str_of("entity_id"),
                        (data_obj && data_obj->is_obj()) ? data_obj : nullptr,
                        /*allow_assistant_domains=*/false, &g_stop);
                    return HttpResponse::json(r.body.dump(-1), r.http_status);
                }
                auto r = openstation::ha_fetch_states_with(
                    ha, openstation::http_perform, "", "",
                    /*for_assistant=*/false, /*max_items=*/0, &g_stop);
                return HttpResponse::json(r.body.dump(-1), r.http_status);
            }
            if (req.method == "GET" && req.path == "/api/zigbee/status") {
                return HttpResponse::json(zigbee.get_status_json().dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/zigbee/permit_join") {
                json::Value v;
                int sec = 120;
                if (json::Parser::parse(req.body, v) && v.is_obj()) {
                    if (auto* s = v.get("seconds"); s && s->is_num()) sec = s->as_int(120);
                }
                bool ok = zigbee.set_permit_join(sec);
                json::Value out = zigbee.get_status_json();
                out["ok"] = json::Value::make_bool(ok);
                return HttpResponse::json(out.dump(-1), ok ? 200 : 503);
            }
            if (req.method == "POST" && req.path == "/api/zigbee/channel") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("channel") || !v.get("channel")->is_num()) {
                    return HttpResponse::json("{\"error\":\"missing channel\"}", 400);
                }
                int ch = std::clamp(v.get("channel")->as_int(15), 11, 26);
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cfg.zigbee.channel = ch;
                    cfg.sanitize_and_validate();
                    save_cfg(cfg);
                }
                bool ok = zigbee.set_channel(ch);
                json::Value out = zigbee.get_status_json();
                out["ok"] = json::Value::make_bool(ok);
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/zigbee/device/control") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.is_obj()) {
                    return HttpResponse::json("{\"error\":\"invalid json\"}", 400);
                }
                std::string target = v.get("ieee") ? v.get("ieee")->as_str() : "";
                if (target.empty() && v.get("name")) target = v.get("name")->as_str();
                std::string command = v.get("command") ? v.get("command")->as_str() : "";
                int value = v.get("value") ? v.get("value")->as_int(-1) : -1;
                std::string err;
                bool ok = zigbee.control_device(target, command, value, &err);
                json::Value out = zigbee.get_status_json();
                out["ok"] = json::Value::make_bool(ok);
                if (!ok) out["error"] = json::Value::make_str(err);
                return HttpResponse::json(out.dump(-1), ok ? 200 : 400);
            }
            if (req.method == "POST" && req.path == "/api/zigbee/device/rename") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("ieee") || !v.get("name")) {
                    return HttpResponse::json("{\"error\":\"missing ieee or name\"}", 400);
                }
                bool ok = zigbee.rename_device(v.get("ieee")->as_str(), v.get("name")->as_str());
                json::Value out = zigbee.get_status_json();
                out["ok"] = json::Value::make_bool(ok);
                return HttpResponse::json(out.dump(-1), ok ? 200 : 404);
            }
            if (req.method == "POST" && req.path == "/api/zigbee/device/interview") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("ieee")) {
                    return HttpResponse::json("{\"error\":\"missing ieee\"}", 400);
                }
                bool ok = zigbee.interview_device(v.get("ieee")->as_str());
                return HttpResponse::json(ok ? "{\"ok\":true}" : "{\"ok\":false}", ok ? 200 : 404);
            }
            if (req.method == "POST" && req.path == "/api/zigbee/device/remove") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("ieee")) {
                    return HttpResponse::json("{\"error\":\"missing ieee\"}", 400);
                }
                bool ok = zigbee.remove_device(v.get("ieee")->as_str(), true);
                json::Value out = zigbee.get_status_json();
                out["ok"] = json::Value::make_bool(ok);
                return HttpResponse::json(out.dump(-1), ok ? 200 : 404);
            }
            if (req.method == "POST" && req.path == "/api/zigbee/reset") {
                zigbee.reset_network();
                return HttpResponse::json(zigbee.get_status_json().dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/apps/cache") {
                json::Value v;
                if (json::Parser::parse(req.body, v) && v.is_arr()) {
                    std::lock_guard<std::mutex> lk(apps_mu);
                    apps_cache = std::move(v);
                }
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "GET" && req.path == "/api/apps") {
                json::Value out = json::Value::make_obj();
                out["apps"] = list_apps_json_arr();
                return HttpResponse::json(out.dump(-1));
            }
            if (req.method == "POST" && req.path == "/api/apps/launch") {
                json::Value v;
                if (!json::Parser::parse(req.body, v) || !v.get("package") || !v.get("package")->is_str()) {
                    return HttpResponse::json("{\"error\":\"missing package\"}", 400);
                }
                std::string pkg = v.get("package")->as_str();
                if (openstation::is_virtual_market_pkg(pkg)) {
                    launch_market_activity();
                    return HttpResponse::json("{\"ok\":true}");
                }
                if (openstation::is_virtual_music_pkg(pkg)) {
                    launch_music_activity();
                    return HttpResponse::json("{\"ok\":true}");
                }
                if (!is_valid_package_name(pkg)) {
                    return HttpResponse::json("{\"error\":\"invalid package\"}", 400);
                }
                json::Value payload = json::Value::make_obj();
                payload["cmd"] = json::Value::make_str("launch");
                payload["package"] = json::Value::make_str(pkg);
                send_udp_json(8086, payload.dump(-1));
                if (!is_udp_port_bound(8086)) {
                    spawn_detached({
                        "/system/bin/monkey", "-p", pkg,
                        "-c", "android.intent.category.LEANBACK_LAUNCHER",
                        "-c", "android.intent.category.LAUNCHER",
                        "1"
                    });
                }
                return HttpResponse::json("{\"ok\":true}");
            }
            if (req.method == "GET" && req.path == "/api/logs") {
                json::Value arr = json::Value::make_arr();
                for (const auto& l : Logger::instance().recent(150)) {
                    arr.push(json::Value::make_str(l));
                }
                json::Value out = json::Value::make_obj();
                out["logs"] = std::move(arr);
                return HttpResponse::json(out.dump(-1));
            }
            return HttpResponse::json("{\"error\":\"unknown endpoint\"}", 404);
        };

    bool http_started = false;
    for (int http_try = 0; http_try < 20 && !g_stop.load(); ++http_try) {
        if (http.start(start_cfg.web_port, http_handler, [&](const std::string& ws_msg) {
                json::Value v;
                if (json::Parser::parse(ws_msg, v) && v.get("cmd")) {
                    std::string cmd = v.get("cmd")->as_str();
                    if (cmd == "key" && v.get("action")) {
                        dispatch_remote_action(v.get("action")->as_str());
                    } else if (cmd == "mouse_move") {
                        int dx = v.get("dx") ? v.get("dx")->as_int(0) : 0;
                        int dy = v.get("dy") ? v.get("dy")->as_int(0) : 0;
                        uinput.send_mouse_move(dx, dy);
                    } else if (cmd == "mouse_click") {
                        int btn = v.get("button") ? v.get("button")->as_int(0) : 0;
                        int cnt = v.get("count") ? v.get("count")->as_int(1) : 1;
                        uinput.send_mouse_click(btn, cnt);
                    } else if (cmd == "mouse_scroll") {
                        int dy = v.get("dy") ? v.get("dy")->as_int(0) : 0;
                        uinput.send_mouse_scroll(dy);
                    } else if (cmd == "mute_toggle") {
                        toggle_mic_mute_state(false);
                    }
                }
            })) {
            http_started = true;
            break;
        }
        if (http_try + 1 < 20 && !g_stop.load()) {
            LOGW("HttpServer", "Retrying bind(:%d) attempt %d/20...", start_cfg.web_port, http_try + 1);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }

    int exit_code = 0;
    if (http_started) {
        const std::string ready_marker =
            openstation::format_daemon_ready_marker(static_cast<long>(getpid()), kFirmwareVersion);
        write_text_file_atomic("/data/local/openstation/openstationd.ready", ready_marker);
        dns_init_thread = std::thread([&]() { refresh_private_dns_cache(); });
        std::thread([&] {
            ShellResult pw = run_argv_with_timeout({"/system/bin/dumpsys", "power"}, 4, 4096);
            if (pw.exit_code == 0 && pw.output.find("mWakefulness=Asleep") != std::string::npos) {
                {
                    std::lock_guard<std::mutex> lk(power_mu);
                    power_tracker.set_explicit_awake(false, steady_ms_now());
                }
                leds.set_sleep_mode(true);
                LOGI("Power", "Initial state sync: display is Asleep");
            }
        }).detach();

        {
            std::lock_guard<std::mutex> lk(cfg_mu);
            start_cfg = cfg;
        }
        ota.start(kFirmwareVersion, start_cfg.ota, [&](const json::Value& st) {
            const auto* state_value = st.get("state");
            const auto* percent_value = st.get("progressPct");
            const std::string state = state_value ? state_value->as_str() : "";
            const bool updating = state == "downloading" || state == "verifying" ||
                                  state == "installing" || state == "restarting";
            leds.set_ota_progress(updating, percent_value ? percent_value->as_int() : 0);
            if (http.ws_client_count() > 0) {
                json::Value msg = json::Value::make_obj();
                msg["type"] = json::Value::make_str("ota");
                msg["data"] = st;
                http.broadcast_ws_text(msg.dump(-1));
            }
        });
    } else {
        LOGE("Main", "HttpServer failed to bind port %d after retries; exiting so watchdog/rollback recovers",
             start_cfg.web_port);
        g_stop.store(true);
        exit_code = 1;
    }

    // Non-blocking loopback UDP 8087 receiver for low-overhead visualizer spectrum updates (96-byte float[24] or JSON)
    int spec_udp_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (spec_udp_fd >= 0) {
        int opt = 1;
        setsockopt(spec_udp_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        int fl = fcntl(spec_udp_fd, F_GETFL, 0);
        if (fl >= 0) fcntl(spec_udp_fd, F_SETFL, fl | O_NONBLOCK);
        struct sockaddr_in saddr {};
        saddr.sin_family = AF_INET;
        saddr.sin_port = htons(8087);
        saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(spec_udp_fd, reinterpret_cast<struct sockaddr*>(&saddr), sizeof(saddr)) < 0) {
            LOGW("Main", "UDP 8087 spectrum bind failed: %s", strerror(errno));
            ::close(spec_udp_fd);
            spec_udp_fd = -1;
        }
    }

    // Main telemetry, spectrum & MQTT periodic sync loop (adaptive cadence: 50ms voice / 100ms WS / 250ms idle)
    bool prev_voice_active = false;
    bool initial_udp_synced = false;
    bool initial_startup_show_played = false;
    auto last_voice_udp_tp = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto last_ws_tp = std::chrono::steady_clock::now();
    auto last_mqtt_tp = std::chrono::steady_clock::now();

    std::thread misc_late_thread;
    std::thread plugin_sched_thread;
    std::string prev_ws_telemetry;
    int ws_idle_ticks = 0;

    while (!g_stop.load()) {
        if (!initial_udp_synced && is_udp_port_bound(8086)) {
            DaemonConfig c_init;
            {
                std::lock_guard<std::mutex> lk(cfg_mu);
                c_init = cfg;
            }
            push_eq_to_launcher(c_init);
            push_style_sync_to_launcher(c_init);
            plugins.sync_runtime_all();
            const bool first_push = !first_route_push_seen.exchange(true);
            push_hdmi_route_to_launcher(c_init.audio.output_route, volume_osd_pct.load(), !first_push && (c_init.audio.output_route == "hdmi"));
            if (startup_ramp_pending.load()) {
                json::Value vcmd = json::Value::make_obj();
                vcmd["cmd"] = json::Value::make_str("volume_set");
                vcmd["percent"] = json::Value::make_int(volume_osd_pct.load());
                vcmd["showUi"] = json::Value::make_bool(false);
                vcmd["showOsd"] = json::Value::make_bool(false);
                send_udp_json(8086, vcmd.dump(-1));
            }
            if (!c_init.setup_completed && !initial_startup_show_played && !is_startup_shown_flag()) {
                initial_startup_show_played = true;
                trigger_startup_presentation(true, true);
            }
            initial_udp_synced = true;
        } else if (!initial_startup_show_played &&
                   std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start_tp).count() >= 6) {
            initial_startup_show_played = true;
            if (!is_startup_shown_flag()) {
                trigger_startup_presentation(true, true);
            }
        }

        // Drain any incoming UDP 8087 spectrum & music_active datagrams
        if (spec_udp_fd >= 0) {
            std::array<float, 24> latest_bands{};
            bool has_latest = false;
            char ubuf[512];
            for (int iter = 0; iter < 32; ++iter) {
                ssize_t n = recvfrom(spec_udp_fd, ubuf, sizeof(ubuf) - 1, 0, nullptr, nullptr);
                if (n <= 0) break;
                if (n == static_cast<ssize_t>(24 * sizeof(float))) {
                    for (size_t b = 0; b < 24; ++b) {
                        float fv = 0.0f;
                        std::memcpy(&fv, ubuf + b * sizeof(float), sizeof(float));
                        latest_bands[b] = std::isfinite(fv) ? std::clamp(fv, 0.0f, 1.0f) : 0.0f;
                    }
                    has_latest = true;
                } else if (ubuf[0] == '{') {
                    ubuf[n] = '\0';
                    json::Value v;
                    if (json::Parser::parse(std::string(ubuf, static_cast<size_t>(n)), v)) {
                        const json::Value* cmd_v = v.get("cmd");
                        if (cmd_v && cmd_v->is_str() && cmd_v->as_str() == "music_active") {
                            bool pl = v.get("playing") ? v.get("playing")->as_bool(false) : false;
                            ext_music_playing.store(pl);
                            update_led_music_playing();
                        }
                        const json::Value* arr = v.get("bands");
                        if (arr && arr->is_arr()) {
                            latest_bands.fill(0.0f);
                            for (size_t i = 0; i < std::min<size_t>(24, arr->arr_val.size()); ++i) {
                                double dv = arr->arr_val[i].as_double(0.0);
                                latest_bands[i] = std::isfinite(dv) ? std::clamp(static_cast<float>(dv), 0.0f, 1.0f) : 0.0f;
                            }
                            has_latest = true;
                        }
                    }
                }
            }
            if (has_latest) {
                audio.push_external_spectrum(latest_bands);
            }
        }

        auto now = std::chrono::steady_clock::now();
        static auto last_fast_reconcile_tp = now;
        const bool in_boot_audio_window =
            std::chrono::duration_cast<std::chrono::seconds>(now - start_tp).count() < 20;
        if ((in_boot_audio_window || audio.is_playing()) &&
            (now - last_fast_reconcile_tp) >= std::chrono::milliseconds(150)) {
            last_fast_reconcile_tp = now;
            reconcile_volume_if_drifted();
        }
        bool v_act = assistant.is_active() || audio.is_playback_or_tail_active(250);
        if ((v_act && (now - last_voice_udp_tp) >= std::chrono::milliseconds(45)) ||
            (!v_act && prev_voice_active)) {
            float tts = audio.playback_level();
            float mic = std::clamp(assistant.last_mic_rms() / 4200.0f, 0.0f, 1.0f);
            json::Value vmsg = json::Value::make_obj();
            vmsg["cmd"] = json::Value::make_str("voice_level");
            vmsg["state"] = json::Value::make_str(AssistantManager::state_str(assistant.state()));
            vmsg["ttsRms"] = json::Value::make_num(v_act ? tts : 0.0f);
            vmsg["micRms"] = json::Value::make_num(v_act ? mic : 0.0f);
            send_udp_json(8086, vmsg.dump(-1));
            last_voice_udp_tp = now;
            prev_voice_active = v_act;
        }

        size_t ws_cnt = http.ws_client_count();
        if (ws_cnt > 0 && (now - last_ws_tp) >= std::chrono::milliseconds(200)) {
            last_ws_tp = now;
            json::Value msg = json::Value::make_obj();
            msg["type"] = json::Value::make_str("telemetry");
            msg["data"] = build_status_json();
            std::string dumped = msg.dump(-1);
            if (dumped != prev_ws_telemetry || ++ws_idle_ticks >= 5) {
                prev_ws_telemetry = std::move(dumped);
                ws_idle_ticks = 0;
                http.broadcast_ws_text(prev_ws_telemetry);
            }
        }

        if ((now - last_mqtt_tp) >= std::chrono::seconds(5)) {
            last_mqtt_tp = now;
            ensure_focus_helper();
            reconcile_volume_if_drifted();
            if (!dns_late_probed &&
                std::chrono::duration_cast<std::chrono::seconds>(now - start_tp).count() >= 12) {
                bool empty_dns = false;
                {
                    std::lock_guard<std::mutex> lk(dns_mu);
                    empty_dns = private_dns_mode_cache.empty() || private_dns_host_cache.empty();
                }
                if (empty_dns) refresh_private_dns_cache();
                dns_late_probed = true;
                if (misc_late_thread.joinable()) misc_late_thread.join();
                misc_late_thread = std::thread([]() { refresh_misc_repair_status(/*allow_power_up=*/true); });
            }
            static bool zb_ha_synced = false;
            if (mqtt.is_connected()) {
                if (!zb_ha_synced) {
                    zb_ha_synced = true;
                    for (const auto& zd : zigbee.list_devices()) {
                        if (zd.interviewed || zd.has_temp || zd.has_target_temp || zd.has_on) {
                            publish_zigbee_ha(openstation::zigbee::ieee_to_hex(zd.ieee), zd);
                        }
                    }
                }
                DaemonConfig c;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    c = cfg;
                }
                json::Value hw_st = leds.get_status_json();
                double mc_temp = 0.0;
                if (const auto* t = hw_st.get("socTempC")) mc_temp = t->as_double(0.0);
                mqtt.publish_state(
                    c.led_ring.mode,
                    c.led_ring.mode != "off",
                    leds.effective_brightness(),
                    c.led_ring.color,
                    c.audio.mic_muted,
                    c.audio.woofer_volume,
                    c.audio.output_route,
                    leds.current_lux(),
                    mc_temp,
                    inputs.headphone_plugged());
            }
        }

        alarm_tick();
        static std::atomic<bool> plugin_sched_busy{false};
        if (!plugin_sched_busy.exchange(true)) {
            if (plugin_sched_thread.joinable()) plugin_sched_thread.join();
            plugin_sched_thread = std::thread([&]() {
                plugins.tick_schedules(&g_stop);
                plugin_sched_busy.store(false);
            });
        }

        int sleep_ms = v_act ? 50 : (ws_cnt > 0 ? 100 : 250);
        if (spec_udp_fd >= 0) {
            struct pollfd pfd {};
            pfd.fd = spec_udp_fd;
            pfd.events = POLLIN;
            poll(&pfd, 1, sleep_ms);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        }
    }

    LOGI("Main", "Shutting down...");
    ::unlink("/data/local/openstation/openstationd.ready");
    if (spec_udp_fd >= 0) ::close(spec_udp_fd);
    Logger::instance().set_sink(nullptr);
    http.stop();
    wyoming.stop();
    inputs.stop();
    startup_ramp_cancel.store(true);
    {
        std::lock_guard<std::mutex> rlk(startup_ramp_mu);
        if (startup_ramp_thread.joinable()) startup_ramp_thread.join();
    }
    dictation.stop();
    audio.stop();
    timers.stop();
    assistant.stop();
    ota.stop();
    plugins.stop();
    hdmi_route_worker.stop();
    if (dns_init_thread.joinable()) dns_init_thread.join();
    if (plugin_sched_thread.joinable()) plugin_sched_thread.join();
    if (misc_late_thread.joinable()) misc_late_thread.join();
    if (misc_startup_thread.joinable()) misc_startup_thread.join();
    if (ensure_launcher_ble_perms.joinable()) ensure_launcher_ble_perms.join();
    if (geo_thread.joinable()) geo_thread.join();
    if (timezone_thread.joinable()) timezone_thread.join();
    media_receivers.join();
    if (remove_test_tts.joinable()) remove_test_tts.join();
    if (remote_voice_thread.joinable()) remote_voice_thread.join();
    zigbee.stop();
    mqtt.stop();
    adb_mgr.stop();
    mdns.stop();
    leds.stop();
    uinput.close();
    mixer.close();
    return exit_code;
}
