#pragma once
#include <gtk/gtk.h>
#include <string>

enum class OverlayMode { LayerShell, GnomeXWayland, PlainWindow };

bool Overlay_SelectMode(std::string& error);
OverlayMode Overlay_GetMode();
const char* Overlay_ModeName();
void Overlay_ShowGnomeWindow(GtkWindow* window, const GdkRectangle& geometry);
