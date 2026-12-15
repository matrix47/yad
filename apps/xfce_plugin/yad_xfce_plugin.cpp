// Xfce 4 panel plugin "YAD Dashboard": the Plasma applet's behaviour on a GtkDrawingArea.
//
// Sizing follows the panel mode:
//   - deskbar / vertical: the panel sets the width (a deskbar plugin spans every row), the height
//     is the configured dashboard height;
//   - horizontal: the configured width, the panel sets the height.
// The dashboard is always rendered at the configured height; a shorter plugin crops the bottom.

#include "yad/engine.hpp"
#include "yad/posix_platform.hpp"

#include <gtk/gtk.h>
#include <libxfce4panel/libxfce4panel.h>
#include <libxfce4util/libxfce4util.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>

namespace {

constexpr int kMinEngineWidth = 16;
constexpr guint kBusyStepMs = 20;  // while an HTTP fetch / photo download is in flight
constexpr guint kIdleStepMs = 50;  // otherwise (HA WebSocket, render deadline)
constexpr guint kReloadDebounceMs = 250;

struct YadPlugin {
    XfcePanelPlugin *plugin = nullptr;
    GtkWidget *area = nullptr;
    GtkWidget *dialog = nullptr;
    GtkWidget *pathEntry = nullptr;

    // Settings (saved in the plugin's rc file).
    std::string configPath;  // empty = ~/.config/G19Daemon/dashboard.json, then the built-in default
    int dashboardHeight = 240;
    int preferredWidth = 120;
    int pixelScale = 1;
    bool localSensors = true;

    std::unique_ptr<yad::PosixPlatform> platform;
    std::unique_ptr<yad::YadEngine> engine;
    cairo_surface_t *surface = nullptr;
    bool configLoaded = false;
    std::string error;
    uint64_t nextRenderWallMs = 0;
    double scrollAccum = 0.0;
    int allocWidth = 0;

    guint tickId = 0;
    guint reloadId = 0;
    GFileMonitor *monitor = nullptr;
    std::string watchedName;
};

// ---- settings --------------------------------------------------------------------------------

void readSettings(YadPlugin *p) {
    gchar *file = xfce_panel_plugin_lookup_rc_file(p->plugin);
    if (!file) return;
    XfceRc *rc = xfce_rc_simple_open(file, TRUE);
    g_free(file);
    if (!rc) return;
    p->configPath = xfce_rc_read_entry(rc, "config_path", "");
    p->dashboardHeight = std::clamp(xfce_rc_read_int_entry(rc, "dashboard_height", 240), 16, 4096);
    p->preferredWidth = std::clamp(xfce_rc_read_int_entry(rc, "preferred_width", 120), 16, 4096);
    p->pixelScale = std::clamp(xfce_rc_read_int_entry(rc, "pixel_scale", 1), 1, 8);
    p->localSensors = xfce_rc_read_bool_entry(rc, "local_sensors", TRUE);
    xfce_rc_close(rc);
}

void writeSettings(YadPlugin *p) {
    gchar *file = xfce_panel_plugin_save_location(p->plugin, TRUE);
    if (!file) return;
    XfceRc *rc = xfce_rc_simple_open(file, FALSE);
    g_free(file);
    if (!rc) return;
    xfce_rc_write_entry(rc, "config_path", p->configPath.c_str());
    xfce_rc_write_int_entry(rc, "dashboard_height", p->dashboardHeight);
    xfce_rc_write_int_entry(rc, "preferred_width", p->preferredWidth);
    xfce_rc_write_int_entry(rc, "pixel_scale", p->pixelScale);
    xfce_rc_write_bool_entry(rc, "local_sensors", p->localSensors);
    xfce_rc_close(rc);
}

std::string resolvedConfigPath(const YadPlugin *p) {
    std::string path = p->configPath;
    path.erase(0, path.find_first_not_of(" \t"));
    path.erase(path.find_last_not_of(" \t") + 1);
    if (path.rfind("file://", 0) == 0) {
        gchar *local = g_filename_from_uri(path.c_str(), nullptr, nullptr);
        if (local) {
            path = local;
            g_free(local);
        }
    }
    if (path == "~" || path.rfind("~/", 0) == 0) path = std::string(g_get_home_dir()) + path.substr(1);
    if (!path.empty()) return path;

    gchar *user = g_build_filename(g_get_home_dir(), ".config", "G19Daemon", "dashboard.json", nullptr);
    std::string result = g_file_test(user, G_FILE_TEST_EXISTS) ? user : YAD_DEFAULT_CONFIG_PATH;
    g_free(user);
    return result;
}

// ---- rendering -------------------------------------------------------------------------------

void setError(YadPlugin *p, const std::string &e) {
    if (e == p->error) return;
    p->error = e;
    gtk_widget_set_tooltip_text(GTK_WIDGET(p->plugin), e.empty() ? ("YAD Dashboard") : e.c_str());
    gtk_widget_queue_draw(p->area);
}

void dropSurface(YadPlugin *p) {
    if (p->surface) cairo_surface_destroy(p->surface);
    p->surface = nullptr;
}

void renderNow(YadPlugin *p, bool sampleSensors) {
    if (!p->engine || !p->configLoaded) return;
    const uint64_t nowWall = p->platform->nowWallMs();
    const yad::Framebuffer &fb = p->engine->getFrame(p->platform->nowMs(),
                                                     static_cast<std::time_t>(nowWall / 1000ULL), sampleSensors);
    const int w = fb.width();
    const int h = fb.height();
    if (!p->surface || cairo_image_surface_get_width(p->surface) != w ||
        cairo_image_surface_get_height(p->surface) != h) {
        dropSurface(p);
        p->surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
    }
    // RGB32 pixels are native-endian 0xFFRRGGBB, which is CAIRO_FORMAT_RGB24.
    cairo_surface_flush(p->surface);
    unsigned char *dst = cairo_image_surface_get_data(p->surface);
    const int dstStride = cairo_image_surface_get_stride(p->surface);
    const auto *src = static_cast<const unsigned char *>(fb.rawData());
    const int srcStride = fb.strideBytes();
    const size_t rowBytes = static_cast<size_t>(w) * 4;
    for (int y = 0; y < h; ++y) std::memcpy(dst + y * dstStride, src + y * srcStride, rowBytes);
    cairo_surface_mark_dirty(p->surface);
    gtk_widget_queue_draw(p->area);
}

gboolean onDraw(GtkWidget *widget, cairo_t *cr, YadPlugin *p) {
    if (p->surface) {
        // Top-aligned: when the plugin is shorter than the dashboard the bottom is cut off.
        cairo_save(cr);
        cairo_scale(cr, p->pixelScale, p->pixelScale);
        cairo_set_source_surface(cr, p->surface, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
        cairo_paint(cr);
        cairo_restore(cr);
    } else if (!p->error.empty()) {
        const int w = gtk_widget_get_allocated_width(widget);
        PangoLayout *layout = gtk_widget_create_pango_layout(widget, p->error.c_str());
        pango_layout_set_width(layout, std::max(1, w - 4) * PANGO_SCALE);
        pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
        cairo_set_source_rgb(cr, 1.0, 0.25, 0.25);
        cairo_move_to(cr, 2, 2);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
    }
    return TRUE;
}

// ---- engine & timers -------------------------------------------------------------------------

gboolean onTick(gpointer data);

void scheduleTick(YadPlugin *p, guint ms) {
    if (p->tickId) g_source_remove(p->tickId);
    p->tickId = g_timeout_add(ms, onTick, p);
}

void resetRenderClock(YadPlugin *p) {
    p->nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(p->platform->nowWallMs(),
                                                            static_cast<uint64_t>(p->engine->getIntervalMs()));
}

gboolean onTick(gpointer data) {
    auto *p = static_cast<YadPlugin *>(data);
    p->tickId = 0;
    if (!p->engine || !p->configLoaded) return G_SOURCE_REMOVE;
    p->engine->step();
    const uint64_t nowWall = p->platform->nowWallMs();
    const auto interval = static_cast<uint64_t>(p->engine->getIntervalMs());
    if (p->nextRenderWallMs > nowWall + interval + 1000ULL) {
        // Wall clock jumped back (suspend/resume, NTP).
        p->nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(nowWall, interval);
    }
    if (nowWall >= p->nextRenderWallMs) {
        renderNow(p, true);
        p->nextRenderWallMs = yad::YadEngine::advanceAlignedWallMs(p->nextRenderWallMs, nowWall, interval);
    }
    scheduleTick(p, p->engine->hasActiveWork() ? kBusyStepMs : kIdleStepMs);
    return G_SOURCE_REMOVE;
}

int engineWidth(const YadPlugin *p) { return std::max(kMinEngineWidth, p->allocWidth / p->pixelScale); }

void loadConfig(YadPlugin *p) {
    if (!p->engine) return;
    const std::string path = resolvedConfigPath(p);
    std::string err;
    if (!p->engine->loadConfigFromFile(path, &err)) {
        // Keep showing the last good dashboard; a half-written file is common while editing.
        if (!p->configLoaded) dropSurface(p);
        setError(p, path + ": " + err);
        gtk_widget_queue_draw(p->area);
        return;
    }
    p->configLoaded = true;
    setError(p, std::string());
    renderNow(p, true);
    p->engine->step();
    resetRenderClock(p);
    scheduleTick(p, kIdleStepMs);
}

void recreateEngine(YadPlugin *p) {
    if (p->tickId) g_source_remove(p->tickId);
    p->tickId = 0;
    p->engine.reset();
    p->platform = std::make_unique<yad::PosixPlatform>(p->localSensors);
    p->engine = std::make_unique<yad::YadEngine>(*p->platform, engineWidth(p), p->dashboardHeight,
                                                 yad::PixelFormat::RGB32, 0);
    p->configLoaded = false;
    loadConfig(p);
}

void syncEngineSize(YadPlugin *p) {
    if (p->allocWidth < 1) return;
    if (!p->engine) {
        recreateEngine(p);
        return;
    }
    const int w = engineWidth(p);
    if (w == p->engine->width() && p->dashboardHeight == p->engine->height()) {
        gtk_widget_queue_draw(p->area);
        return;
    }
    p->engine->resize(w, p->dashboardHeight);
    if (p->configLoaded) renderNow(p, false);
}

// ---- config file watching --------------------------------------------------------------------

void reload(YadPlugin *p);

gboolean onReloadDebounced(gpointer data) {
    auto *p = static_cast<YadPlugin *>(data);
    p->reloadId = 0;
    reload(p);
    return G_SOURCE_REMOVE;
}

bool sameName(GFile *file, const std::string &name) {
    if (!file) return false;
    gchar *base = g_file_get_basename(file);
    const bool same = base && name == base;
    g_free(base);
    return same;
}

void onConfigDirChanged(GFileMonitor *, GFile *file, GFile *other, GFileMonitorEvent, gpointer data) {
    auto *p = static_cast<YadPlugin *>(data);
    // Editors save by writing a temp file and renaming it over the config: look at both names.
    if (!sameName(file, p->watchedName) && !sameName(other, p->watchedName)) return;
    if (p->reloadId) g_source_remove(p->reloadId);
    p->reloadId = g_timeout_add(kReloadDebounceMs, onReloadDebounced, p);
}

void watchConfig(YadPlugin *p) {
    if (p->monitor) {
        g_file_monitor_cancel(p->monitor);
        g_object_unref(p->monitor);
        p->monitor = nullptr;
    }
    GFile *file = g_file_new_for_path(resolvedConfigPath(p).c_str());
    GFile *dir = g_file_get_parent(file);
    gchar *base = g_file_get_basename(file);
    p->watchedName = base ? base : "";
    g_free(base);
    if (dir) {
        p->monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES, nullptr, nullptr);
        if (p->monitor) g_signal_connect(p->monitor, "changed", G_CALLBACK(onConfigDirChanged), p);
        g_object_unref(dir);
    }
    g_object_unref(file);
}

void reload(YadPlugin *p) {
    watchConfig(p);
    if (p->allocWidth < 1) return;  // the engine is created on the first allocation
    if (!p->engine) {
        recreateEngine(p);
        return;
    }
    loadConfig(p);
}

// ---- panel geometry --------------------------------------------------------------------------

void applySizeRequest(YadPlugin *p) {
    const XfcePanelPluginMode mode = xfce_panel_plugin_get_mode(p->plugin);
    // Never "small": in a deskbar panel a small plugin takes one row, a big one spans all rows.
    xfce_panel_plugin_set_small(p->plugin, FALSE);
    if (mode == XFCE_PANEL_PLUGIN_MODE_HORIZONTAL) {
        gtk_widget_set_size_request(GTK_WIDGET(p->plugin), p->preferredWidth * p->pixelScale, -1);
    } else {
        gtk_widget_set_size_request(GTK_WIDGET(p->plugin), -1, p->dashboardHeight * p->pixelScale);
    }
}

gboolean onSizeChanged(XfcePanelPlugin *, gint, YadPlugin *p) {
    applySizeRequest(p);
    return TRUE;  // handled: otherwise the panel makes the plugin a size × size square
}

void onModeChanged(XfcePanelPlugin *, XfcePanelPluginMode, YadPlugin *p) { applySizeRequest(p); }

void onAreaSizeAllocate(GtkWidget *, GdkRectangle *alloc, YadPlugin *p) {
    if (alloc->width == p->allocWidth) return;
    p->allocWidth = alloc->width;
    syncEngineSize(p);
}

// ---- input -----------------------------------------------------------------------------------

void switchPage(YadPlugin *p, bool next) {
    if (!p->engine || p->engine->pageCount() < 2) return;
    if (next)
        p->engine->nextPage();
    else
        p->engine->prevPage();
    renderNow(p, false);
}

gboolean onButtonPress(GtkWidget *, GdkEventButton *ev, YadPlugin *p) {
    // Right clicks fall through to the panel's plugin menu.
    if (ev->button != 1 || ev->type != GDK_BUTTON_PRESS) return FALSE;
    if (!p->engine || !p->configLoaded) return FALSE;
    const int x = static_cast<int>(ev->x) / p->pixelScale;
    const int y = static_cast<int>(ev->y) / p->pixelScale;
    if (!p->engine->handleTap(x, y)) return FALSE;
    renderNow(p, false);
    resetRenderClock(p);
    return TRUE;
}

gboolean onScroll(GtkWidget *, GdkEventScroll *ev, YadPlugin *p) {
    if (!p->engine || p->engine->pageCount() < 2) return FALSE;
    switch (ev->direction) {
    case GDK_SCROLL_UP:
        switchPage(p, false);
        break;
    case GDK_SCROLL_DOWN:
        switchPage(p, true);
        break;
    case GDK_SCROLL_SMOOTH:
        p->scrollAccum += ev->delta_y;
        while (p->scrollAccum >= 1.0) {
            p->scrollAccum -= 1.0;
            switchPage(p, true);
        }
        while (p->scrollAccum <= -1.0) {
            p->scrollAccum += 1.0;
            switchPage(p, false);
        }
        break;
    default:
        return FALSE;
    }
    return TRUE;
}

// ---- configuration dialog --------------------------------------------------------------------

void applyPath(YadPlugin *p) {
    if (!p->pathEntry) return;
    const std::string path = gtk_entry_get_text(GTK_ENTRY(p->pathEntry));
    if (path == p->configPath) return;
    p->configPath = path;
    reload(p);
}

void onHeightChanged(GtkSpinButton *spin, YadPlugin *p) {
    p->dashboardHeight = gtk_spin_button_get_value_as_int(spin);
    applySizeRequest(p);
    syncEngineSize(p);
}

void onWidthChanged(GtkSpinButton *spin, YadPlugin *p) {
    p->preferredWidth = gtk_spin_button_get_value_as_int(spin);
    applySizeRequest(p);
}

void onScaleChanged(GtkSpinButton *spin, YadPlugin *p) {
    p->pixelScale = gtk_spin_button_get_value_as_int(spin);
    applySizeRequest(p);
    syncEngineSize(p);
}

void onLocalToggled(GtkToggleButton *button, YadPlugin *p) {
    p->localSensors = gtk_toggle_button_get_active(button);
    if (p->engine) recreateEngine(p);
}

void onPathActivate(GtkEntry *, YadPlugin *p) { applyPath(p); }

gboolean onPathFocusOut(GtkWidget *, GdkEvent *, YadPlugin *p) {
    applyPath(p);
    return FALSE;
}

void onBrowse(GtkButton *, YadPlugin *p) {
    GtkWidget *chooser = gtk_file_chooser_dialog_new(("Dashboard config"), GTK_WINDOW(p->dialog),
                                                     GTK_FILE_CHOOSER_ACTION_OPEN, ("_Cancel"), GTK_RESPONSE_CANCEL,
                                                     ("_Open"), GTK_RESPONSE_ACCEPT, nullptr);
    GtkFileFilter *json = gtk_file_filter_new();
    gtk_file_filter_set_name(json, ("JSON files"));
    gtk_file_filter_add_pattern(json, "*.json");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(chooser), json);
    GtkFileFilter *all = gtk_file_filter_new();
    gtk_file_filter_set_name(all, ("All files"));
    gtk_file_filter_add_pattern(all, "*");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(chooser), all);
    gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(chooser), resolvedConfigPath(p).c_str());
    if (gtk_dialog_run(GTK_DIALOG(chooser)) == GTK_RESPONSE_ACCEPT) {
        gchar *file = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
        if (file) {
            gtk_entry_set_text(GTK_ENTRY(p->pathEntry), file);
            g_free(file);
            applyPath(p);
        }
    }
    gtk_widget_destroy(chooser);
}

void onDialogResponse(GtkDialog *dialog, gint, YadPlugin *p) {
    applyPath(p);
    writeSettings(p);
    p->pathEntry = nullptr;
    p->dialog = nullptr;
    gtk_widget_destroy(GTK_WIDGET(dialog));
    xfce_panel_plugin_unblock_menu(p->plugin);
}

GtkWidget *addSpin(GtkGrid *grid, int row, const char *label, int min, int max, int value, const char *unit) {
    GtkWidget *l = gtk_label_new_with_mnemonic(label);
    gtk_label_set_xalign(GTK_LABEL(l), 0.0f);
    gtk_grid_attach(grid, l, 0, row, 1, 1);
    GtkWidget *spin = gtk_spin_button_new_with_range(min, max, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), value);
    gtk_label_set_mnemonic_widget(GTK_LABEL(l), spin);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(box), spin, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new(unit), FALSE, FALSE, 0);
    gtk_grid_attach(grid, box, 1, row, 1, 1);
    return spin;
}

void onConfigure(XfcePanelPlugin *plugin, YadPlugin *p) {
    if (p->dialog) {
        gtk_window_present(GTK_WINDOW(p->dialog));
        return;
    }
    xfce_panel_plugin_block_menu(plugin);

    p->dialog = gtk_dialog_new_with_buttons(("YAD Dashboard"), nullptr, GTK_DIALOG_DESTROY_WITH_PARENT,
                                            ("_Close"), GTK_RESPONSE_CLOSE, nullptr);
    gtk_window_set_screen(GTK_WINDOW(p->dialog), gtk_widget_get_screen(GTK_WIDGET(plugin)));
    gtk_window_set_icon_name(GTK_WINDOW(p->dialog), "utilities-system-monitor");
    gtk_window_set_position(GTK_WINDOW(p->dialog), GTK_WIN_POS_CENTER);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 12);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(p->dialog))), grid, TRUE, TRUE, 0);

    GtkWidget *pathLabel = gtk_label_new_with_mnemonic(("Dashboard _config:"));
    gtk_label_set_xalign(GTK_LABEL(pathLabel), 0.0f);
    gtk_grid_attach(GTK_GRID(grid), pathLabel, 0, 0, 1, 1);
    GtkWidget *pathBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    p->pathEntry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(p->pathEntry), p->configPath.c_str());
    gtk_entry_set_placeholder_text(GTK_ENTRY(p->pathEntry), "~/.config/G19Daemon/dashboard.json");
    gtk_entry_set_width_chars(GTK_ENTRY(p->pathEntry), 40);
    gtk_widget_set_hexpand(p->pathEntry, TRUE);
    gtk_label_set_mnemonic_widget(GTK_LABEL(pathLabel), p->pathEntry);
    g_signal_connect(p->pathEntry, "activate", G_CALLBACK(onPathActivate), p);
    g_signal_connect(p->pathEntry, "focus-out-event", G_CALLBACK(onPathFocusOut), p);
    gtk_box_pack_start(GTK_BOX(pathBox), p->pathEntry, TRUE, TRUE, 0);
    GtkWidget *browse = gtk_button_new_from_icon_name("document-open", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(browse, ("Choose a dashboard JSON file"));
    g_signal_connect(browse, "clicked", G_CALLBACK(onBrowse), p);
    gtk_box_pack_start(GTK_BOX(pathBox), browse, FALSE, FALSE, 0);
    gtk_grid_attach(GTK_GRID(grid), pathBox, 1, 0, 1, 1);

    GtkWidget *height = addSpin(GTK_GRID(grid), 1, ("_Height:"), 16, 4096, p->dashboardHeight, "px");
    g_signal_connect(height, "value-changed", G_CALLBACK(onHeightChanged), p);
    GtkWidget *width =
        addSpin(GTK_GRID(grid), 2, ("_Width (horizontal panel):"), 16, 4096, p->preferredWidth, "px");
    g_signal_connect(width, "value-changed", G_CALLBACK(onWidthChanged), p);
    GtkWidget *scale = addSpin(GTK_GRID(grid), 3, ("_Pixel scale:"), 1, 8, p->pixelScale, "×");
    g_signal_connect(scale, "value-changed", G_CALLBACK(onScaleChanged), p);

    GtkWidget *local = gtk_check_button_new_with_mnemonic(("Read this machine's /proc and _NVML"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(local), p->localSensors);
    g_signal_connect(local, "toggled", G_CALLBACK(onLocalToggled), p);
    gtk_grid_attach(GTK_GRID(grid), local, 0, 4, 2, 1);

    GtkWidget *note = gtk_label_new(
        "In a vertical or deskbar panel the width follows the panel and the height is fixed. "
        "When the plugin is shorter than the height, the bottom of the dashboard is cut off. "
        "The config file is reloaded when it changes.");
    gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(note), 60);
    gtk_label_set_xalign(GTK_LABEL(note), 0.0f);
    gtk_style_context_add_class(gtk_widget_get_style_context(note), "dim-label");
    gtk_grid_attach(GTK_GRID(grid), note, 0, 5, 2, 1);

    g_signal_connect(p->dialog, "response", G_CALLBACK(onDialogResponse), p);
    gtk_widget_show_all(p->dialog);
}

// ---- menu, save, teardown --------------------------------------------------------------------

void onMenuNext(GtkMenuItem *, YadPlugin *p) { switchPage(p, true); }
void onMenuPrev(GtkMenuItem *, YadPlugin *p) { switchPage(p, false); }
void onMenuReload(GtkMenuItem *, YadPlugin *p) { reload(p); }

void addMenuItem(YadPlugin *p, const char *label, const char *icon, GCallback cb) {
    GtkWidget *item = gtk_menu_item_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(box), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new_with_mnemonic(label), FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(item), box);
    g_signal_connect(item, "activate", cb, p);
    gtk_widget_show_all(item);
    xfce_panel_plugin_menu_insert_item(p->plugin, GTK_MENU_ITEM(item));
}

void onSave(XfcePanelPlugin *, YadPlugin *p) { writeSettings(p); }

void onFreeData(XfcePanelPlugin *, YadPlugin *p) {
    if (p->dialog) gtk_widget_destroy(p->dialog);
    if (p->tickId) g_source_remove(p->tickId);
    if (p->reloadId) g_source_remove(p->reloadId);
    if (p->monitor) {
        g_file_monitor_cancel(p->monitor);
        g_object_unref(p->monitor);
    }
    dropSurface(p);
    p->engine.reset();
    p->platform.reset();
    delete p;
}

void construct(XfcePanelPlugin *plugin) {
    auto *p = new YadPlugin;
    p->plugin = plugin;
    readSettings(p);

    p->area = gtk_drawing_area_new();
    gtk_widget_add_events(p->area, GDK_BUTTON_PRESS_MASK | GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
    g_signal_connect(p->area, "draw", G_CALLBACK(onDraw), p);
    g_signal_connect(p->area, "size-allocate", G_CALLBACK(onAreaSizeAllocate), p);
    g_signal_connect(p->area, "button-press-event", G_CALLBACK(onButtonPress), p);
    g_signal_connect(p->area, "scroll-event", G_CALLBACK(onScroll), p);
    gtk_container_add(GTK_CONTAINER(plugin), p->area);
    gtk_widget_show(p->area);
    xfce_panel_plugin_add_action_widget(plugin, p->area);
    gtk_widget_set_tooltip_text(GTK_WIDGET(plugin), ("YAD Dashboard"));

    g_signal_connect(plugin, "size-changed", G_CALLBACK(onSizeChanged), p);
    g_signal_connect(plugin, "mode-changed", G_CALLBACK(onModeChanged), p);
    g_signal_connect(plugin, "configure-plugin", G_CALLBACK(onConfigure), p);
    g_signal_connect(plugin, "save", G_CALLBACK(onSave), p);
    g_signal_connect(plugin, "free-data", G_CALLBACK(onFreeData), p);
    xfce_panel_plugin_menu_show_configure(plugin);
    addMenuItem(p, ("_Previous Page"), "go-previous", G_CALLBACK(onMenuPrev));
    addMenuItem(p, ("_Next Page"), "go-next", G_CALLBACK(onMenuNext));
    addMenuItem(p, ("_Reload Dashboard Config"), "view-refresh", G_CALLBACK(onMenuReload));

    applySizeRequest(p);
    watchConfig(p);
}

void onRealize(XfcePanelPlugin *plugin) {
    g_signal_handlers_disconnect_by_func(plugin, reinterpret_cast<gpointer>(onRealize), nullptr);
    construct(plugin);
}

}  // namespace

// What XFCE_PANEL_PLUGIN_REGISTER expands to, spelled out: the macro assigns g_object_new()'s
// gpointer without a cast, which C++ does not allow.
extern "C" G_MODULE_EXPORT XfcePanelPlugin *xfce_panel_module_construct(const gchar *name, gint uniqueId,
                                                                        const gchar *displayName,
                                                                        const gchar *comment, gchar **arguments,
                                                                        GdkScreen *screen) {
    g_return_val_if_fail(GDK_IS_SCREEN(screen), nullptr);
    g_return_val_if_fail(name != nullptr && uniqueId != -1, nullptr);
    auto *plugin = static_cast<XfcePanelPlugin *>(g_object_new(XFCE_TYPE_PANEL_PLUGIN, "name", name, "unique-id",
                                                               uniqueId, "display-name", displayName, "comment",
                                                               comment, "arguments", arguments, nullptr));
    g_signal_connect_after(plugin, "realize", G_CALLBACK(onRealize), nullptr);
    return plugin;
}
