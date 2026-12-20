# Build-time dashboard config for the ESP-IDF apps.
#
#   include(${CMAKE_CURRENT_LIST_DIR}/../../../cmake/yad_dashboard.cmake)
#   yad_dashboard_source(DASHBOARD_SRC "${CMAKE_CURRENT_LIST_DIR}/dashboard.json")
#   idf_component_register(SRCS "app_main.cpp" "${DASHBOARD_SRC}" ...)
#
# Builds tools/cfggen for the host (ExternalProject) and runs it on the JSON. The generated
# source defines `const yad::GeneratedDashboard kGeneratedDashboard`, whose page tree is
# constant data that stays in flash; pass it to yad::esp32app::run().

get_filename_component(YAD_ROOT_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

function(yad_dashboard_source out_var json_path)
    set(_gen "${CMAKE_CURRENT_BINARY_DIR}/yad_dashboard_config.cpp")
    set(${out_var} "${_gen}" PARENT_SCOPE)

    # ESP-IDF evaluates component CMakeLists once in script mode to collect requirements;
    # the build rules below only exist in the real pass.
    if(CMAKE_BUILD_EARLY_EXPANSION)
        return()
    endif()

    if(NOT EXISTS "${json_path}")
        message(FATAL_ERROR "${json_path} not found: copy dashboard.example.json next to it and edit it.")
    endif()

    include(ExternalProject)
    set(_tool_dir "${CMAKE_BINARY_DIR}/yad_cfggen")
    set(_tool "${_tool_dir}/cfggen${CMAKE_HOST_EXECUTABLE_SUFFIX}")
    if(NOT TARGET yad_cfggen_host)
        # A plain host build: no toolchain file, so the host compiler is used.
        ExternalProject_Add(yad_cfggen_host
            SOURCE_DIR "${YAD_ROOT_DIR}/tools/cfggen"
            BINARY_DIR "${_tool_dir}"
            # The install prefix is explicit only to quiet CMake 4.5's CMP0225 warning: the
            # tool is never installed.
            CMAKE_ARGS -DCMAKE_BUILD_TYPE=Release
                       "-DCMAKE_INSTALL_PREFIX=<INSTALL_DIR>"
            INSTALL_COMMAND ""
            BUILD_ALWAYS ON  # the sub-build is a no-op unless config.cpp, json_view.cpp or cfggen changed
            BUILD_BYPRODUCTS "${_tool}")
    endif()

    add_custom_command(
        OUTPUT "${_gen}"
        COMMAND "${_tool}" "${json_path}" "${_gen}" kGeneratedDashboard
        DEPENDS "${json_path}" "${_tool}" yad_cfggen_host
        COMMENT "Generating dashboard config from ${json_path}"
        VERBATIM)
    set_source_files_properties("${_gen}" PROPERTIES GENERATED TRUE)
endfunction()
