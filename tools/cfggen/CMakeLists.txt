# Host build of cfggen. Used directly by the desktop build (add_subdirectory) and as an
# ExternalProject by the ESP-IDF apps (cmake/yad_dashboard.cmake), where cJSON comes from
# ESP-IDF's own sources via CJSON_SOURCE_DIR.
cmake_minimum_required(VERSION 3.16)
project(yad_cfggen LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CJSON_SOURCE_DIR "" CACHE PATH "Directory holding cJSON.c/cJSON.h; empty = system libcjson")

get_filename_component(_yad_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

add_executable(cfggen
    ${CMAKE_CURRENT_LIST_DIR}/cfggen.cpp
    ${_yad_root}/src/core/config.cpp)
target_include_directories(cfggen PRIVATE ${_yad_root}/include)

if(CJSON_SOURCE_DIR)
    enable_language(C)  # only to build cJSON.c; with system libcjson no C compiler is needed
    target_sources(cfggen PRIVATE ${CJSON_SOURCE_DIR}/cJSON.c)
    target_include_directories(cfggen PRIVATE ${CJSON_SOURCE_DIR})
elseif(TARGET PkgConfig::CJSON)
    target_link_libraries(cfggen PRIVATE PkgConfig::CJSON)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(CJSON REQUIRED IMPORTED_TARGET libcjson)
    target_link_libraries(cfggen PRIVATE PkgConfig::CJSON)
endif()

