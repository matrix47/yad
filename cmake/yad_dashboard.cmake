# Build-time dashboard config for the ESP-IDF apps.
#
#   include(${CMAKE_CURRENT_LIST_DIR}/../../../cmake/yad_dashboard.cmake)
#   yad_dashboard_source(DASHBOARD_SRC "${CMAKE_CURRENT_LIST_DIR}/dashboard.json")
#   idf_component_register(SRCS "app_main.cpp" "${DASHBOARD_SRC}" ...)
#
# Builds tools/cfggen for the host (ExternalProject, with ESP-IDF's cJSON sources) and runs it
# on the JSON. The generated source defines `const yad::GeneratedDashboard kGeneratedDashboard`,
# whose page tree is constant data that stays in flash; pass it to yad::esp32app::run().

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

    # cJSON sources for the host tool: ESP-IDF's json component.
    idf_build_get_property(_comps BUILD_COMPONENTS)
    set(_cjson "")
    foreach(_c json espressif__cjson)
        if(_c IN_LIST _comps)
            idf_component_get_property(_dir ${_c} COMPONENT_DIR)
            foreach(_cand "${_dir}/cJSON" "${_dir}")
                if(EXISTS "${_cand}/cJSON.c")
                    set(_cjson "${_cand}")
                    break()
                endif()
            endforeach()
        endif()
        if(_cjson)
            break()
        endif()
    endforeach()
    if(NOT _cjson AND EXISTS "$ENV{IDF_PATH}/components/json/cJSON/cJSON.c")
        set(_cjson "$ENV{IDF_PATH}/components/json/cJSON")
    endif()
    if(NOT _cjson)
        message(FATAL_ERROR "yad_dashboard_source: cJSON sources not found (ESP-IDF json component)")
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
            CMAKE_ARGS -DCMAKE_BUILD_TYPE=Release "-DCJSON_SOURCE_DIR=${_cjson}"
                       "-DCMAKE_INSTALL_PREFIX=<INSTALL_DIR>"
            INSTALL_COMMAND ""
            BUILD_ALWAYS ON  # the sub-build is a no-op unless config.cpp or cfggen changed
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
