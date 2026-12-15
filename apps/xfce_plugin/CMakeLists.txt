# Xfce 4 panel plugin "YAD Dashboard" (GTK 3). The panel finds yad-dashboard.desktop under
# <datadir>/xfce4/panel/plugins and loads libyad-dashboard.so from <libdir>/xfce4/panel/plugins.
pkg_check_modules(XFCE_PANEL REQUIRED IMPORTED_TARGET libxfce4panel-2.0 libxfce4util-1.0 gtk+-3.0)
include(GNUInstallDirs)

add_library(yad_xfce_plugin MODULE yad_xfce_plugin.cpp)
set_target_properties(yad_xfce_plugin PROPERTIES
    OUTPUT_NAME yad-dashboard
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/xfce4/lib/xfce4/panel/plugins"
)
target_compile_definitions(yad_xfce_plugin PRIVATE
    YAD_DEFAULT_CONFIG_PATH="${PROJECT_SOURCE_DIR}/assets/configs/default_dashboard.json"
)
target_link_libraries(yad_xfce_plugin PRIVATE
    yad_posix
    yad
    PkgConfig::XFCE_PANEL
)
# Keep libyad/mbedtls symbols private inside the panel, and never unload the module while the
# engine's threads may still run.
target_link_options(yad_xfce_plugin PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:-z,nodelete")

# A share/ tree next to the library so a test panel can use the build directly:
# XDG_DATA_DIRS=build/xfce4/share:/usr/share
configure_file(yad-dashboard.desktop
    "${CMAKE_BINARY_DIR}/xfce4/share/xfce4/panel/plugins/yad-dashboard.desktop" COPYONLY)

set(YAD_XFCE_PLUGIN_DIR "${CMAKE_INSTALL_LIBDIR}/xfce4/panel/plugins"
    CACHE PATH "Where to install libyad-dashboard.so for xfce4-panel")
set(YAD_XFCE_DESKTOP_DIR "${CMAKE_INSTALL_DATADIR}/xfce4/panel/plugins"
    CACHE PATH "Where to install yad-dashboard.desktop for xfce4-panel")
install(TARGETS yad_xfce_plugin LIBRARY DESTINATION "${YAD_XFCE_PLUGIN_DIR}")
install(FILES yad-dashboard.desktop DESTINATION "${YAD_XFCE_DESKTOP_DIR}")
