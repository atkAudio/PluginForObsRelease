#pragma once

class QWindow;

namespace atk
{
// Qt::Tool windows on macOS hide whenever the app loses focus. Qt only applies Qt::WA_MacAlwaysShowToolWindow when it
// creates the native window, so for an existing window this sets NSWindow.hidesOnDeactivate directly.
void setMacToolWindowAlwaysShown(QWindow* window, bool alwaysShown);
} // namespace atk
