#include "DockOnTop.h"

#ifdef __APPLE__
#include "DockOnTopMac.h"
#endif

#include <QDockWidget>
#include <QEvent>
#include <QGuiApplication>
#include <QMainWindow>
#include <QWindow>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
constexpr const char* kKeepOnTopProperty = "atkDockKeepOnTop";
constexpr const char* kModalWatcherName = "atkDockOnTopModalWatcher";

// Changing window flags makes Qt re-apply the native window style, so only change them when needed.
void setStaysOnTop(QWindow* window, bool onTop)
{
    if (window->flags().testFlag(Qt::WindowStaysOnTopHint) != onTop)
        window->setFlag(Qt::WindowStaysOnTopHint, onTop);
}

bool isBlockedByModalDialog(QWindow* window)
{
    QWindow* modal = QGuiApplication::modalWindow();
    return modal != nullptr && modal != window && modal->modality() == Qt::ApplicationModal;
}

// A modal dialog blocks the dock: it can't be clicked or moved. If the dock stayed on top it could cover the dialog,
// leaving no way to reach it and OBS looking frozen. So the dock steps back while it is blocked and returns on top
// when the dialog closes. Qt sends WindowBlocked/WindowUnblocked to every window a modal dialog blocks.
struct ModalWatcher final : public QObject
{
    QDockWidget* dock = nullptr;

    explicit ModalWatcher(QDockWidget* dockIn)
        : QObject(dockIn)
        , dock(dockIn)
    {
        setObjectName(kModalWatcherName);
    }

    bool eventFilter(QObject* watched, QEvent* event) override
    {
        bool blocked = event->type() == QEvent::WindowBlocked;
        bool unblocked = event->type() == QEvent::WindowUnblocked;
        if ((blocked || unblocked) && dock->isFloating() && dock->windowHandle() != nullptr)
            setStaysOnTop(dock->windowHandle(), unblocked && dock->property(kKeepOnTopProperty).toBool());

        return QObject::eventFilter(watched, event);
    }
};

void watchModalDialogs(QDockWidget* dock)
{
    if (dock->findChild<QObject*>(kModalWatcherName, Qt::FindDirectChildrenOnly) != nullptr)
        return;

    dock->installEventFilter(new ModalWatcher(dock));
}
} // namespace

// A floating QDockWidget is a Qt tool window whose transient parent is the OBS main window. Each platform ties it to
// that window: on Windows it becomes an owned window, which Windows hides when OBS is minimised. Qt copies the
// transient parent into the native owner on every show, so the transient parent is what has to change.
//
// The on-top flag is set on the QWindow, not the QWidget: QWidget::setWindowFlags() recreates the native window,
// which would tear the embedded plugin editor out of it. QWindow::setFlags() only updates the existing window.
void atk::applyDockOnTop(QDockWidget* dock, bool keepOnTop)
{
    if (dock == nullptr || !dock->isFloating() || !isDockOnTopSupported())
        return;

    QWindow* window = dock->windowHandle();
    if (window == nullptr)
        return;

    // Off restores what Qt itself sets when a widget is floated (QWidgetPrivate::reparentWidgetWindows).
    QWindow* obsWindow = nullptr;
    if (!keepOnTop && dock->parentWidget() != nullptr)
        obsWindow = dock->parentWidget()->window()->windowHandle();

    dock->setProperty(kKeepOnTopProperty, keepOnTop);
    if (keepOnTop)
        watchModalDialogs(dock);

    window->setTransientParent(obsWindow);
    setStaysOnTop(window, keepOnTop && !isBlockedByModalDialog(window));
    dock->setAttribute(Qt::WA_MacAlwaysShowToolWindow, keepOnTop);
#ifdef __APPLE__
    // The attribute alone only takes effect when Qt creates the native window; this dock's window already exists.
    setMacToolWindowAlwaysShown(window, keepOnTop);
#endif

#ifdef _WIN32
    // Qt applies a new transient parent to the native owner only at the next show; update the owner now as well.
    auto owner = obsWindow != nullptr ? static_cast<LONG_PTR>(obsWindow->winId()) : 0;
    SetWindowLongPtr(reinterpret_cast<HWND>(dock->winId()), GWLP_HWNDPARENT, owner);
#endif
}

void atk::applyDockOnTopToAll(QMainWindow* mainWindow, bool keepOnTop)
{
    if (mainWindow == nullptr)
        return;

    // OBS names each dock after the id it was added with (obs_frontend_add_dock_by_id).
    QList<QDockWidget*> docks = mainWindow->findChildren<QDockWidget*>();
    for (int i = 0; i < docks.size(); i++)
        if (docks[i]->objectName().startsWith(pluginHostDockIdPrefix))
            applyDockOnTop(docks[i], keepOnTop);
}

bool atk::isDockOnTopSupported()
{
#if defined(_WIN32) || defined(__APPLE__)
    return true;
#else
    return false;
#endif
}
