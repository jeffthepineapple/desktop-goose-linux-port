#include "overlay_mode.h"

#include <gdk/x11/gdkx.h>
#include <X11/Xatom.h>
#include <gtk4-layer-shell.h>
#include <cstdlib>
#include <string_view>

namespace {

OverlayMode g_mode = OverlayMode::PlainWindow;

bool InGnomeWaylandSession() {
    const char* desktop = std::getenv("XDG_CURRENT_DESKTOP");
    const char* session = std::getenv("XDG_SESSION_TYPE");
    if (!desktop || !session || g_ascii_strcasecmp(session, "wayland") != 0) return false;

    std::string_view desktops(desktop);
    while (!desktops.empty()) {
        const auto separator = desktops.find(':');
        const auto token = desktops.substr(0, separator);
        if (token.size() == 5 && g_ascii_strncasecmp(token.data(), "GNOME", 5) == 0) return true;
        if (separator == std::string_view::npos) break;
        desktops.remove_prefix(separator + 1);
    }
    return false;
}

} // namespace

bool Overlay_SelectMode(std::string& error) {
    GdkDisplay* display = gdk_display_get_default();
    if (!display) {
        error = "No graphical display is available for the overlay.";
        return false;
    }
    if (gtk_layer_is_supported()) {
        g_mode = OverlayMode::LayerShell;
    } else if (!InGnomeWaylandSession()) {
        g_mode = OverlayMode::PlainWindow;
    } else if (!GDK_IS_X11_DISPLAY(display)) {
        error = "GNOME Wayland does not support layer-shell. With XWayland enabled, run GDK_BACKEND=x11 CppGoose spawn.";
        return false;
    } else if (!gdk_display_supports_input_shapes(display)) {
        error = "XWayland does not support the input regions needed for click-through.";
        return false;
    } else {
        g_mode = OverlayMode::GnomeXWayland;
    }
    return true;
}

OverlayMode Overlay_GetMode() { return g_mode; }

const char* Overlay_ModeName() {
    switch (g_mode) {
        case OverlayMode::LayerShell: return "layer-shell";
        case OverlayMode::GnomeXWayland: return "gnome-xwayland";
        case OverlayMode::PlainWindow: return "plain-window";
    }
    return "unknown";
}

void Overlay_ShowGnomeWindow(GtkWindow* window, const GdkRectangle& geometry) {
    gtk_widget_realize(GTK_WIDGET(window));
    GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(window));
    Display* display = gdk_x11_display_get_xdisplay(gdk_surface_get_display(surface));
    const Window xid = gdk_x11_surface_get_xid(surface);

    const Atom dock = XInternAtom(display, "_NET_WM_WINDOW_TYPE_DOCK", False);
    XChangeProperty(display, xid, XInternAtom(display, "_NET_WM_WINDOW_TYPE", False),
                    XA_ATOM, 32, PropModeReplace, reinterpret_cast<const unsigned char*>(&dock), 1);
    const unsigned long allDesktops = 0xffffffffUL;
    XChangeProperty(display, xid, XInternAtom(display, "_NET_WM_DESKTOP", False),
                    XA_CARDINAL, 32, PropModeReplace, reinterpret_cast<const unsigned char*>(&allDesktops), 1);
    gdk_x11_surface_set_user_time(surface, 0);
    gdk_x11_surface_set_skip_taskbar_hint(surface, TRUE);
    gdk_x11_surface_set_skip_pager_hint(surface, TRUE);

    cairo_region_t* empty = cairo_region_create();
    gdk_surface_set_input_region(surface, empty);
    cairo_region_destroy(empty);

    gtk_widget_set_visible(GTK_WIDGET(window), TRUE);
    const int scale = gdk_surface_get_scale_factor(surface);
    XMoveResizeWindow(display, xid, geometry.x * scale, geometry.y * scale,
                      geometry.width * scale, geometry.height * scale);
    XFlush(display);
}
