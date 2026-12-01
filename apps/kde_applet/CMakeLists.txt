# Plasma 6 applet "yad.dashboard". Laid out like plasma_add_applet() output, but built with plain
# qt_add_qml_module so extra-cmake-modules isn't needed. Plasma finds the QML and config schema
# inside the plugin under :/qt/qml/plasma/applet/yad/dashboard/.
find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Qml Quick)
find_package(KF6CoreAddons REQUIRED)
# PlasmaConfig.cmake pulls in extra-cmake-modules via KF6Package; when ECM isn't installed,
# use the library and headers directly (the applet only needs Plasma::Applet).
find_package(ECM QUIET NO_MODULE)
if(ECM_FOUND)
    find_package(Plasma REQUIRED)
endif()
if(NOT TARGET Plasma::Plasma)
    find_package(KF6Config REQUIRED)
    find_library(YAD_PLASMA_LIBRARY NAMES Plasma REQUIRED)
    find_path(YAD_PLASMA_INCLUDE_DIR NAMES Plasma/Applet PATH_SUFFIXES Plasma REQUIRED)
    add_library(Plasma::Plasma UNKNOWN IMPORTED)
    set_target_properties(Plasma::Plasma PROPERTIES
        IMPORTED_LOCATION "${YAD_PLASMA_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${YAD_PLASMA_INCLUDE_DIR}")
    target_link_libraries(Plasma::Plasma INTERFACE KF6::ConfigCore KF6::CoreAddons Qt6::Gui Qt6::Qml)
    message(STATUS "yad: Plasma CMake package not usable without extra-cmake-modules, using ${YAD_PLASMA_LIBRARY}")
endif()
include(GNUInstallDirs)

qt_policy(SET QTP0001 NEW)

set(_id yad.dashboard)
add_library(${_id} SHARED
    yad_applet.cpp
    yad_view.cpp
    yad_view.hpp
)
set_target_properties(${_id} PROPERTIES
    PREFIX ""
    AUTOMOC ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins/plasma/applets"
)
target_compile_definitions(${_id} PRIVATE
    YAD_DEFAULT_CONFIG_PATH="${PROJECT_SOURCE_DIR}/assets/configs/default_dashboard.json"
)

qt_add_qml_module(${_id}
    URI plasma.applet.yad.dashboard
    VERSION 1.0
    NO_PLUGIN
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/plasma/applet/yad/dashboard"
    QML_FILES main.qml configGeneral.qml
    RESOURCES config.qml main.xml
)

target_link_libraries(${_id} PRIVATE
    yad_posix
    yad
    Qt6::Quick
    Qt6::Qml
    KF6::CoreAddons
    Plasma::Plasma
)
# Keep libyad/mbedtls symbols private to the plugin inside plasmashell.
target_link_options(${_id} PRIVATE "LINKER:--exclude-libs,ALL")

set(YAD_APPLET_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/qt6/plugins/plasma/applets"
    CACHE PATH "Where to install the yad.dashboard Plasma applet plugin")
install(TARGETS ${_id} LIBRARY DESTINATION "${YAD_APPLET_INSTALL_DIR}")
