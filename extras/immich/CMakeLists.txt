# Immich photo frame: a full-screen app beside the yad dashboard (yad::immich::createPhotoFrame).
# yad's core does not depend on it; a device links it and registers it as an app.
#
# - ESP-IDF: an IDF component named "immich". Add this directory to EXTRA_COMPONENT_DIRS and
#   REQUIRES immich from the app's main component. JPEG decoding: esp_new_jpeg.
# - Desktop: the static library yad_immich (add_subdirectory from yad's root CMakeLists). JPEG
#   decoding: libturbojpeg when found, else photos fail with a clear status.

set(YAD_IMMICH_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/src/photo_frame.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/jpeg_decode.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/jpeg_memory_esp.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/image.cpp)

if(DEFINED ESP_PLATFORM)
    idf_component_register(
        SRCS ${YAD_IMMICH_SOURCES}
        INCLUDE_DIRS include
        REQUIRES yad espressif__esp_new_jpeg
        PRIV_REQUIRES heap)
    # esp_new_jpeg's allocations come from an arena reserved once (src/jpeg_memory_esp.cpp).
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=jpeg_calloc_inner" "-Wl,--wrap=jpeg_calloc_align_inner"
        "-Wl,--wrap=jpeg_free" "-Wl,--wrap=jpeg_free_align"
        # The wrappers' object is pulled in before the decoder library asks for them.
        "-Wl,-u,__wrap_jpeg_calloc_inner" "-Wl,-u,__wrap_jpeg_calloc_align_inner"
        "-Wl,-u,__wrap_jpeg_free" "-Wl,-u,__wrap_jpeg_free_align")
    return()
endif()

add_library(yad_immich STATIC ${YAD_IMMICH_SOURCES})
add_library(yad::immich ALIAS yad_immich)
target_include_directories(yad_immich PUBLIC ${CMAKE_CURRENT_LIST_DIR}/include)
target_link_libraries(yad_immich PUBLIC yad)

option(YAD_ENABLE_JPEG "Decode Immich photos with libturbojpeg" ON)
if(YAD_ENABLE_JPEG)
    pkg_check_modules(TURBOJPEG QUIET IMPORTED_TARGET libturbojpeg)
    if(TURBOJPEG_FOUND)
        target_link_libraries(yad_immich PRIVATE PkgConfig::TURBOJPEG)
        target_compile_definitions(yad_immich PRIVATE YAD_HAVE_TURBOJPEG=1)
    endif()
endif()
