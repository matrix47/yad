# Host build of cfggen. Used directly by the desktop build (add_subdirectory) and as an
# ExternalProject by the ESP-IDF apps (cmake/yad_dashboard.cmake).
cmake_minimum_required(VERSION 3.16)
project(yad_cfggen LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(_yad_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

add_executable(cfggen
    ${CMAKE_CURRENT_LIST_DIR}/cfggen.cpp
    ${_yad_root}/src/core/config.cpp
    ${_yad_root}/src/core/json_view.cpp)
target_include_directories(cfggen PRIVATE ${_yad_root}/include)
