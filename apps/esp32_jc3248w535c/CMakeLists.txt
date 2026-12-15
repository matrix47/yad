cmake_minimum_required(VERSION 3.16)

# Register the repository root as the "yad" ESP-IDF component.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../.." "${CMAKE_CURRENT_LIST_DIR}/../../extras/immich")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(yad_jc3248w535c)
