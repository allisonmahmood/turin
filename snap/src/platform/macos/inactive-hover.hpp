/** @fileoverview Hover for Turin's windows while Turin is not the active
 *  app. Qt 6.12 drops enter, move, leave and cursor updates from its
 *  tracking area unless NSApp.isActive, and an accessory app whose panels
 *  never activate it is almost never active. A tracking area of our own
 *  delivers them meanwhile, so a pin shows its buttons and tooltips and the
 *  capture overlay's crosshair and window highlight follow the pointer
 *  before the first click. */
#pragma once

class QWidget;
class QWindow;

/// Delivers enter, move and leave to the top-level `widget` while Turin is
/// inactive, and shows the cursor it asks for; while Turin is active, Qt
/// does both and this stays quiet. Once per native view, so call it whenever
/// Qt may have made a new one, such as on every show. Does nothing off Cocoa
/// or before Qt has made the view. GUI thread.
void hoverWhileInactive(QWidget &widget);
/// The same for a window that is no widget's, such as the video process's
/// Qt Quick ones. Once it has been shown.
void hoverWhileInactive(QWindow &window);
