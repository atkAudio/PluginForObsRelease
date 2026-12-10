#pragma once

class QDockWidget;
class QMainWindow;

namespace atk
{
// Every PluginHost dock id, and so its OBS dock's object name, starts with this.
constexpr const char* pluginHostDockIdPrefix = "atkaudio_pluginhost_";

// On: a floating PluginHost dock stops belonging to the OBS main window (so it stays visible when OBS is minimised)
// and stays above other apps. Off: restores OBS's default for floating docks. Docked docks are left alone, and
// nothing changes where isDockOnTopSupported() is false.
void applyDockOnTop(QDockWidget* dock, bool keepOnTop);

// Applies applyDockOnTop() to every PluginHost dock in the OBS main window.
void applyDockOnTopToAll(QMainWindow* mainWindow, bool keepOnTop);

// Windows and macOS only. On Linux, Wayland lets no app keep its windows on top, and on X11 Qt recreates the native
// window when the on-top flag changes, which can tear out the embedded plugin editor; the dock's owner also falls
// back to the whole app, so the dock would still minimise with OBS. Linux needs a different approach.
bool isDockOnTopSupported();
} // namespace atk
