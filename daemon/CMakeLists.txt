cmake_minimum_required(VERSION 3.18)
project(openstationd LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(ANDROID)
    set(_default_build_tests OFF)
else()
    set(_default_build_tests ON)
endif()
option(OPENSTATION_BUILD_TESTS "Build daemon unit tests and register with CTest" ${_default_build_tests})
option(OPENSTATION_ENABLE_SANITIZERS "Enable ASan + UBSan on unit tests" OFF)

# Static MbedTLS 3.6.7 for TLS/WSS Gemini Live client & HTTP client
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls" "${CMAKE_CURRENT_BINARY_DIR}/mbedtls" EXCLUDE_FROM_ALL)

if(ANDROID)
    # Generate embedded Web UI C++ header from daemon/web_ui/
    set(WEB_UI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/web_ui")
    set(WEB_ASSETS_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/web_assets.hpp")
    file(GLOB_RECURSE WEB_UI_ASSETS CONFIGURE_DEPENDS "${WEB_UI_DIR}/*")

    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_custom_command(
        OUTPUT "${WEB_ASSETS_HDR}"
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_web.py"
                "${WEB_UI_DIR}" "${WEB_ASSETS_HDR}"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_web.py"
            ${WEB_UI_ASSETS}
        COMMENT "Embedding Web UI assets into web_assets.hpp"
        VERBATIM
    )

    add_executable(openstationd
        src/main.cpp
        src/config.cpp
        src/system/station_helpers.cpp
        src/hw/alsa_mixer.cpp
        src/hw/framebuffer_hw.cpp
        src/hw/hardvol_policy.cpp
        src/hw/uinput_keys.cpp
        src/hw/input_monitor.cpp
        src/hw/audio_engine.cpp
        src/assistant/tls_ws_client.cpp
        src/assistant/proxy_selector.cpp
        src/assistant/wake_word.cpp
        src/assistant/offline_asr.cpp
        src/assistant/dictation_manager.cpp
        src/assistant/timer_manager.cpp
        src/assistant/assistant_manager.cpp
        src/assistant/gpt_live_bridge.cpp
        src/assistant/gpt_live_session.cpp
        src/assistant/gpt_live_tools.cpp
        src/wyoming/wyoming_server.cpp
        src/net/adb_manager.cpp
        src/net/mdns_responder.cpp
        src/net/media_receivers.cpp
        src/net/mqtt_client.cpp
        src/net/http_client.cpp
        src/net/internet_radio.cpp
        src/net/spotify_music.cpp
        src/net/web_tools.cpp
        src/zigbee/zigbee_manager.cpp
        src/ota/ota_manager.cpp
        src/plugins/plugin_manager.cpp
        src/plugins/dsp_plugin.cpp
        src/plugins/volume_curve_plugin.cpp
        src/web/http_ws_server.cpp
        "${WEB_ASSETS_HDR}"
    )

    target_include_directories(openstationd PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/include"
        "${CMAKE_CURRENT_BINARY_DIR}/generated"
    )

    target_compile_options(openstationd PRIVATE
        -O2
        -Wall
        -Wextra
        -Wno-unused-parameter
        -ffunction-sections
        -fdata-sections
    )

    target_link_options(openstationd PRIVATE
        -Wl,--gc-sections
    )

    target_link_libraries(openstationd PRIVATE
        mbedtls
        mbedx509
        mbedcrypto
        dl
        m
    )

    add_executable(openstation_bootlogod
        bootlogod/bootlogod.cpp
    )

    set_target_properties(openstation_bootlogod PROPERTIES
        OUTPUT_NAME "bootlogod"
    )

    target_compile_options(openstation_bootlogod PRIVATE
        -O2
        -Wall
        -Wextra
        -ffunction-sections
        -fdata-sections
    )

    target_link_options(openstation_bootlogod PRIVATE
        -static
        -Wl,--gc-sections
    )

    target_link_libraries(openstation_bootlogod PRIVATE
        m
    )
endif()

if(OPENSTATION_BUILD_TESTS)
    include(CTest)
    enable_testing()

    function(openstation_add_test name)
        add_executable(${name} ${ARGN})
        target_include_directories(${name} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/include"
        )
        target_compile_options(${name} PRIVATE -UNDEBUG -Wall -Wextra -Wno-unused-parameter)
        if(OPENSTATION_ENABLE_SANITIZERS)
            target_compile_options(${name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g)
            target_link_options(${name} PRIVATE -fsanitize=address,undefined)
        endif()
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    set(OPENSTATION_HEADER_ONLY_TESTS
        aec_filter_test
        alsa_card_discovery_test
        alsa_mixer_policy_test
        apk_path_test
        app_permission_policy_test
        apps_catalog_policy_test
        assistant_intents_test
        audio_recovery_policy_test
        dictation_policy_test
        framebuffer_pixel_test
        ha_client_test
        hardvol_policy_test
        hdmi_route_worker_test
        led_ring_policy_test
        listening_deadline_test
        live_turn_policy_test
        local_address_test
        misc_universal_test
        loopback_channels_test
        ota_health_test
        playback_gap_policy_test
        quick_media_commands_test
        remote_keys_test
        rtw_sdio_heal_test
        screen_animation_policy_test
        smart_dns_test
        spotify_track_match_test
        startup_volume_policy_test
        sntp_packet_test
        timezone_db_test
        voice_gain_policy_test
        wake_word_policy_test
        wake_word_tokens_test
    )
    foreach(t IN LISTS OPENSTATION_HEADER_ONLY_TESTS)
        openstation_add_test(${t} tests/${t}.cpp)
    endforeach()

    openstation_add_test(gpt_live_tools_test
        tests/gpt_live_tools_test.cpp
        src/assistant/gpt_live_tools.cpp
    )

    openstation_add_test(assistant_personality_config_test
        tests/assistant_personality_config_test.cpp
        src/config.cpp
    )

    openstation_add_test(volume_curve_test
        tests/volume_curve_test.cpp
        src/plugins/volume_curve_plugin.cpp
    )

    openstation_add_test(zigbee_protocol_test
        tests/zigbee_protocol_test.cpp
    )
    target_link_libraries(zigbee_protocol_test PRIVATE mbedcrypto m)

    if(UNIX AND NOT APPLE)
        openstation_add_test(framebuffer_scroll_test
            tests/framebuffer_scroll_test.cpp
            src/hw/framebuffer_hw.cpp
        )
        target_link_libraries(framebuffer_scroll_test PRIVATE m)

        openstation_add_test(misc_repair_test
            tests/misc_repair_test.cpp
        )

        openstation_add_test(timer_manager_test
            tests/timer_manager_test.cpp
            src/assistant/timer_manager.cpp
        )
        find_package(Threads REQUIRED)
        target_link_libraries(timer_manager_test PRIVATE Threads::Threads)

        openstation_add_test(wyoming_handshake_test
            tests/wyoming_handshake_test.cpp
            src/wyoming/wyoming_server.cpp
        )
        target_link_libraries(wyoming_handshake_test PRIVATE Threads::Threads)

        openstation_add_test(plugin_manager_test
            tests/plugin_manager_test.cpp
            src/plugins/plugin_manager.cpp
            src/net/http_client.cpp
        )
        target_link_libraries(plugin_manager_test PRIVATE mbedtls mbedx509 mbedcrypto Threads::Threads)

        openstation_add_test(dsp_plugin_test
            tests/dsp_plugin_test.cpp
            src/plugins/dsp_plugin.cpp
            src/plugins/plugin_manager.cpp
            src/net/http_client.cpp
        )
        target_link_libraries(dsp_plugin_test PRIVATE mbedtls mbedx509 mbedcrypto Threads::Threads)

        openstation_add_test(internet_radio_test
            tests/internet_radio_test.cpp
            src/net/internet_radio.cpp
            src/net/http_client.cpp
        )
        target_link_libraries(internet_radio_test PRIVATE mbedtls mbedx509 mbedcrypto Threads::Threads)
    endif()
endif()
