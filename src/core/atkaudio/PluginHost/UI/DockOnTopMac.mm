#include "DockOnTopMac.h"

#include <QGuiApplication>
#include <QVariant>
#include <QWindow>

#import <AppKit/AppKit.h>

namespace atk
{
void setMacToolWindowAlwaysShown(QWindow* window, bool alwaysShown)
{
    if (window == nullptr)
        return;

    // Keeps the setting if Qt ever recreates the native window (QCocoaWindow::alwaysShowToolWindow reads it).
    window->setProperty("_q_macAlwaysShowToolWindow", QVariant(alwaysShown));

    // winId() is an NSView* only on Qt's Cocoa backend; on others, such as offscreen in tests, it is not a pointer.
    if (QGuiApplication::platformName() != QStringLiteral("cocoa"))
        return;

    NSView* view = reinterpret_cast<NSView*>(window->winId());
    if (view != nil && view.window != nil)
        view.window.hidesOnDeactivate = !alwaysShown;
}
} // namespace atk
