cmake_minimum_required(VERSION 3.20)

if(DEFINED ESP_PLATFORM)
    # ESP-IDF component registration (uses pre-generated static assets)
    idf_component_register(
        SRCS
            src/core/config.cpp
            src/core/fb.cpp
            src/core/view.cpp
            src/core/cards.cpp
            src/core/gzip.cpp
            src/core/http.cpp
            src/core/ws.cpp
            src/core/providers.cpp
            src/core/detail_format.cpp
            src/core/ha_values.cpp
            src/core/snapshot.cpp
            src/core/json_view.cpp
            src/core/ha_client.cpp
            src/core/exporter_poller.cpp
            src/core/engine.cpp
            src/core/generated_assets.cpp
            src/platforms/esp32/esp32_platform.cpp
            src/platforms/esp32/esp32_wifi.cpp
            src/platforms/esp32/esp32_app.cpp
            src/platforms/esp32/esp32_alloc_watch.cpp
        INCLUDE_DIRS
            include
            src/platforms/esp32
        REQUIRES
            esp-tls
            lwip
            esp_timer
        PRIV_REQUIRES
            esp_wifi
            esp_netif
            esp_event
            nvs_flash
    )
    return()
endif()

project(yad VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(YAD_BUILD_POSIX "Build POSIX/mbedtls3 platform backend" ON)
option(YAD_BUILD_PREVIEW "Build SDL3 zero-Qt yad_preview application" ON)
option(YAD_BUILD_WEACT "Build headless WeAct Studio USB CDC display daemon (yad_weact)" OFF)
option(YAD_INSTALL_SYSTEMD "Install systemd service unit when building yad_weact" ON)
option(YAD_BUILD_IMMICH "Build extras/immich (the Immich photo frame app, libyad_immich)" ON)
option(YAD_ENABLE_PIPEWIRE "Enable optional libpipewire-0.3 profiler monitor for pipewire_errors cards" ON)
option(YAD_BUILD_KDE_APPLET "Build the Plasma 6 dashboard applet (needs Qt6 Quick, libplasma, KF6CoreAddons)" OFF)
option(YAD_BUILD_G19_PLUGIN "Build the Logitech G19 plugin for g19daemon (needs the g19daemon plugin SDK)" OFF)
option(YAD_BUILD_XFCE_PLUGIN "Build the Xfce 4 panel plugin (needs libxfce4panel-2.0, libxfce4util, GTK 3)" OFF)
# cfggen runs at build time, so the tests need a native build; off by default when cross-compiling.
if(CMAKE_CROSSCOMPILING)
    set(_yad_tests_default OFF)
else()
    set(_yad_tests_default ON)
endif()
option(YAD_BUILD_TESTS "Build cfggen and check its output against the runtime JSON parser (ctest)" ${_yad_tests_default})
set(YAD_REGEN_ASSETS "AUTO" CACHE STRING "Regenerate C++ asset tables via tools/gen_assets.py (AUTO, ON, OFF)")

find_package(PkgConfig QUIET)
find_package(ZLIB QUIET)

set(YAD_ASSETS_CPP "${CMAKE_CURRENT_SOURCE_DIR}/src/core/generated_assets.cpp")
set(_yad_do_regen OFF)
if(YAD_REGEN_ASSETS STREQUAL "ON")
    set(_yad_do_regen ON)
elseif(YAD_REGEN_ASSETS STREQUAL "AUTO")
    find_program(_YAD_RSVG rsvg-convert)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(_YAD_RSVG AND Python3_Interpreter_FOUND)
        execute_process(
            COMMAND ${Python3_EXECUTABLE} -c "import PIL"
            RESULT_VARIABLE _YAD_PIL_RC
            OUTPUT_QUIET ERROR_QUIET
        )
        if(_YAD_PIL_RC EQUAL 0 AND (EXISTS "/usr/share/fonts/misc/ter-u14n.otb" OR EXISTS "/usr/share/fonts/TTF/TerminusTTF.ttf"))
            set(_yad_do_regen ON)
        endif()
    endif()
endif()

if(_yad_do_regen)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    file(GLOB_RECURSE YAD_ASSET_INPUTS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/frames/*.9.png"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/*.svg"
    )
    set(YAD_ASSETS_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated_assets.cpp")
    add_custom_command(
        OUTPUT "${YAD_ASSETS_CPP}"
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_assets.py"
            --assets-dir "${CMAKE_CURRENT_SOURCE_DIR}/assets"
            --out "${YAD_ASSETS_CPP}"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_assets.py"
            ${YAD_ASSET_INPUTS}
        COMMENT "Generating static C++ bitmap assets for libyad"
        VERBATIM
    )
else()
    message(STATUS "yad: using pre-generated src/core/generated_assets.cpp")
endif()

# 1. Portable core library (zero Qt, zero OS/GUI deps)
add_library(yad STATIC
    src/core/config.cpp
    src/core/fb.cpp
    src/core/view.cpp
    src/core/cards.cpp
    src/core/gzip.cpp
    src/core/http.cpp
    src/core/ws.cpp
    src/core/providers.cpp
    src/core/detail_format.cpp
    src/core/ha_values.cpp
    src/core/snapshot.cpp
    src/core/json_view.cpp
    src/core/ha_client.cpp
    src/core/exporter_poller.cpp
    src/core/engine.cpp
    "${YAD_ASSETS_CPP}"
)
set_target_properties(yad PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
add_library(yad::core ALIAS yad)
target_include_directories(yad PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
if(ZLIB_FOUND)
    target_compile_definitions(yad PUBLIC YAD_HAS_ZLIB=1)
    target_link_libraries(yad PUBLIC ZLIB::ZLIB)
endif()

# 2. POSIX + mbedtls3 platform library (for desktop yad_preview, WeAct daemon & G19 yad plugin)
if(YAD_BUILD_POSIX)
    if(EXISTS "/usr/lib/mbedtls3/cmake")
        list(APPEND CMAKE_PREFIX_PATH "/usr/lib/mbedtls3/cmake")
    endif()
    find_package(MbedTLS REQUIRED)

    add_library(yad_posix STATIC
        src/platforms/posix/posix_platform.cpp
        src/platforms/posix/posix_net.cpp
        src/platforms/posix/local_sys.cpp
        src/platforms/posix/pipewire_monitor.cpp
    )
    set_target_properties(yad_posix PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    add_library(yad::posix ALIAS yad_posix)
    target_include_directories(yad_posix PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    if(EXISTS "/usr/include/mbedtls3")
        target_include_directories(yad_posix PUBLIC "/usr/include/mbedtls3")
    endif()
    find_package(Threads REQUIRED)
    target_link_libraries(yad_posix PUBLIC
        yad
        Threads::Threads
        MbedTLS::mbedtls
        MbedTLS::mbedx509
        MbedTLS::mbedcrypto
        dl
    )
    # Optional PipeWire profiler monitoring for "pipewire_errors" cards.
    if(YAD_ENABLE_PIPEWIRE)
        pkg_check_modules(PIPEWIRE QUIET IMPORTED_TARGET libpipewire-0.3)
        if(PIPEWIRE_FOUND)
            target_link_libraries(yad_posix PUBLIC PkgConfig::PIPEWIRE)
            target_compile_definitions(yad_posix PRIVATE YAD_HAVE_PIPEWIRE=1)
        endif()
    endif()
endif()

# 3. Zero-Qt SDL3 preview application
if(YAD_BUILD_PREVIEW AND YAD_BUILD_POSIX)
    pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
    pkg_check_modules(PNG REQUIRED IMPORTED_TARGET libpng)

    add_executable(yad_preview apps/yad_preview/main.cpp apps/yad_preview/alloc_stats.cpp)
    target_compile_definitions(yad_preview PRIVATE
        YAD_DEFAULT_CONFIG_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/configs/default_dashboard.json"
        YAD_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_link_libraries(yad_preview PRIVATE
        yad_posix
        yad
        PkgConfig::SDL3
        PkgConfig::PNG
    )
endif()

# 4. Headless WeAct Studio USB CDC display daemon (zero SDL/Qt)
if(YAD_BUILD_WEACT AND YAD_BUILD_POSIX)
    include(GNUInstallDirs)
    add_executable(yad_weact apps/yad_weact/main.cpp)
    target_compile_definitions(yad_weact PRIVATE
        YAD_WEACT_DEFAULT_CONFIG_PATH="${CMAKE_INSTALL_FULL_DATADIR}/yad/weact_096_portrait.json"
        YAD_WEACT_SOURCE_CONFIG_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/configs/weact_096_portrait.json"
    )
    target_link_libraries(yad_weact PRIVATE
        yad_posix
        yad
    )
    install(TARGETS yad_weact RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
    install(FILES assets/configs/weact_096_portrait.json DESTINATION "${CMAKE_INSTALL_DATADIR}/yad")
    set(YAD_SYSCONF_DIR "/etc" CACHE PATH "System configuration directory for yad_weact")
    install(FILES apps/yad_weact/weact.conf DESTINATION "${YAD_SYSCONF_DIR}/yad")
    if(YAD_INSTALL_SYSTEMD)
        set(YAD_SYSTEMD_UNIT_DIR "${CMAKE_INSTALL_PREFIX}/lib/systemd/system"
            CACHE PATH "systemd system unit directory for yad-weact.service")
        install(FILES apps/yad_weact/yad-weact.service DESTINATION "${YAD_SYSTEMD_UNIT_DIR}")
    endif()
endif()

# 5. Plasma 6 applet (Qt consumer; libyad itself stays Qt-free)
if(YAD_BUILD_KDE_APPLET AND YAD_BUILD_POSIX)
    add_subdirectory(apps/kde_applet)
endif()

# 6. Logitech G19 plugin for g19daemon (Qt consumer)
if(YAD_BUILD_G19_PLUGIN AND YAD_BUILD_POSIX)
    add_subdirectory(apps/g19_plugin)
endif()

# 7. Xfce 4 panel plugin (GTK 3 consumer)
if(YAD_BUILD_XFCE_PLUGIN AND YAD_BUILD_POSIX)
    add_subdirectory(apps/xfce_plugin)
endif()

# 8. extras/immich: the Immich photo frame, a separate app beside the dashboard (only the ESP32
#    boards use it; built here so it keeps compiling).
if(YAD_BUILD_IMMICH)
    add_subdirectory(extras/immich)
endif()

# 9. cfggen (dashboard.json -> C++ for the ESP32 apps) and a check that its output matches the
#    runtime parser for every committed config; unit tests.
if(YAD_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tools/cfggen)
    file(GLOB YAD_TEST_CONFIGS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/configs/*.json"
        "${CMAKE_CURRENT_SOURCE_DIR}/apps/*/main/dashboard.example.json")
    foreach(cfg IN LISTS YAD_TEST_CONFIGS)
        file(RELATIVE_PATH rel "${CMAKE_CURRENT_SOURCE_DIR}" "${cfg}")
        string(MAKE_C_IDENTIFIER "${rel}" id)
        set(gen "${CMAKE_CURRENT_BINARY_DIR}/cfggen_tests/${id}.cpp")
        add_custom_command(
            OUTPUT "${gen}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/cfggen_tests"
            COMMAND cfggen "${cfg}" "${gen}" kGeneratedDashboard
            DEPENDS cfggen "${cfg}"
            VERBATIM)
        add_executable(cfggen_rt_${id} tests/cfggen_roundtrip.cpp "${gen}")
        target_link_libraries(cfggen_rt_${id} PRIVATE yad)
        add_test(NAME cfggen_${id} COMMAND cfggen_rt_${id} "${cfg}")
    endforeach()

    add_executable(detail_format_test tests/detail_format_test.cpp)
    target_link_libraries(detail_format_test PRIVATE yad)
    add_test(NAME detail_format COMMAND detail_format_test)

    add_executable(ha_values_test tests/ha_values_test.cpp)
    target_link_libraries(ha_values_test PRIVATE yad)
    add_test(NAME ha_values COMMAND ha_values_test)

    add_executable(disk_sum_test tests/disk_sum_test.cpp)
    target_link_libraries(disk_sum_test PRIVATE yad)
    add_test(NAME disk_sum COMMAND disk_sum_test)

    add_executable(json_ws_test tests/json_ws_test.cpp)
    target_link_libraries(json_ws_test PRIVATE yad)
    add_test(NAME json_ws COMMAND json_ws_test)

    add_executable(snapshot_test tests/snapshot_test.cpp)
    target_link_libraries(snapshot_test PRIVATE yad)
    add_test(NAME snapshot COMMAND snapshot_test)

    add_executable(param_value_test tests/param_value_test.cpp)
    target_link_libraries(param_value_test PRIVATE yad)
    add_test(NAME param_value COMMAND param_value_test)

    add_executable(host_pie_test tests/host_pie_test.cpp)
    target_link_libraries(host_pie_test PRIVATE yad)
    add_test(NAME host_pie COMMAND host_pie_test)

    add_executable(gpu_poll_gate_test tests/gpu_poll_gate_test.cpp)
    add_test(NAME gpu_poll_gate COMMAND gpu_poll_gate_test)
endif()
