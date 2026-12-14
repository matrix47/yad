# Logitech G19 LCD plugin for g19daemon. Built out of tree against the plugin SDK
# that g19daemon installs (find_package(G19Daemon)), so yad changes don't need a
# g19daemon rebuild.
find_package(G19Daemon 0.6 REQUIRED)
find_package(Qt6 REQUIRED COMPONENTS Core Gui)
include(GNUInstallDirs)

set(YAD_G19_CONFIG_DIR "${CMAKE_INSTALL_DATADIR}/g19daemon/yad"
    CACHE PATH "Where to install the G19 plugin's default dashboard config")

qt_add_resources(YAD_G19_QRC yad.qrc)

add_library(yad_g19_plugin SHARED
    yad_plugin.cpp
    yad_plugin.hpp
    ${YAD_G19_QRC}
)
set_target_properties(yad_g19_plugin PROPERTIES
    OUTPUT_NAME yad
    AUTOMOC ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_compile_definitions(yad_g19_plugin PRIVATE
    YAD_INSTALLED_CONFIG_PATH="${CMAKE_INSTALL_PREFIX}/${YAD_G19_CONFIG_DIR}/default_dashboard.json"
    YAD_FALLBACK_CONFIG_PATH="${PROJECT_SOURCE_DIR}/assets/configs/default_dashboard.json"
)
target_link_libraries(yad_g19_plugin PRIVATE
    yad_posix
    yad
    G19Daemon::sdk
    Qt6::Core
    Qt6::Gui
)
# Keep libyad/mbedtls symbols private to the plugin inside g19daemon.
target_link_options(yad_g19_plugin PRIVATE "LINKER:--exclude-libs,ALL")

install(TARGETS yad_g19_plugin LIBRARY DESTINATION "${G19DAEMON_PLUGINS_DIR}")
install(FILES "${PROJECT_SOURCE_DIR}/assets/configs/default_dashboard.json"
    DESTINATION "${YAD_G19_CONFIG_DIR}")
