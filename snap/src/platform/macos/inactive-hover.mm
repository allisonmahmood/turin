/** @fileoverview inactive-hover.hpp's tracking area. Qt still enters the
 *  window under the pointer when Turin activates and leaves it when Turin
 *  resigns, around the hover delivered here; a gate on the window
 *  reconciles the two. */
#include "inactive-hover.hpp"

#include <QCoreApplication>
#include <QEnterEvent>
#include <QEvent>
#include <QGuiApplication>
#include <QMouseEvent>
#include <QObject>
#include <QPointer>
#include <QWidget>
#include <QWindow>

#import <AppKit/AppKit.h>
#import <objc/runtime.h>

/// Where Qt's QNSView keeps the cursor its window asked for
/// (QCocoaWindow::setWindowCursor). Qt shows it only from its own
/// cursorUpdate:, which it drops unless Turin is active.
@protocol TurinQtViewCursor
@property(nonatomic, readonly) NSCursor *cursor;
@end

namespace {

/// The buttons held right now, as Qt names them.
Qt::MouseButtons pressedButtons() {
  const NSUInteger pressed = NSEvent.pressedMouseButtons;
  Qt::MouseButtons buttons;
  buttons.setFlag(Qt::LeftButton, pressed & (1 << 0));
  buttons.setFlag(Qt::RightButton, pressed & (1 << 1));
  buttons.setFlag(Qt::MiddleButton, pressed & (1 << 2));
  return buttons;
}

/// The window's Cocoa view, once Qt has made it; nil before, or off Cocoa.
NSView *nativeView(const QWindow &window) {
  if (QGuiApplication::platformName() != QLatin1StringView("cocoa") || !window.handle())
    return nil;
  return (__bridge NSView *)reinterpret_cast<void *>(window.winId());
}

/// The pointer rests on the window's view: a click there would hit the
/// view, not a window above it or its window's title bar, which the view's
/// tracking area does not cover.
bool pointerOn(const QWindow &shown) {
  NSView *view = nativeView(shown);
  NSWindow *window = view.window;
  if (!window.visible)
    return false;
  const NSPoint screen = NSEvent.mouseLocation;
  return [NSWindow windowNumberAtPoint:screen belowWindowWithWindowNumber:0] ==
             window.windowNumber &&
         [view mouse:[view convertPoint:[window convertPointFromScreen:screen] fromView:nil]
              inRect:view.bounds];
}

/// Filters the window, ahead of Qt's dispatch to its widget or items, so
/// they hear one enter per leave. An enter while the window is under
/// the mouse is a duplicate, and so is a leave while it is not. A leave
/// while the pointer still rests on the view comes from Turin resigning,
/// not the pointer: it would drop the hover under the pointer, so it is
/// dropped too. That holds whether or not Turin is active again by the
/// time Qt delivers it.
class HoverGate final : public QObject {
public:
  /// Owned by `window`, which `widget` owns when there is one.
  HoverGate(QWindow &window, QWidget *widget)
      : QObject(&window), window_(window), widget_(widget) {}

  /// WA_UnderMouse follows the enters and leaves a widget itself has had;
  /// without one, this gate does.
  [[nodiscard]] bool inside() const { return widget_ ? widget_->underMouse() : inside_; }

protected:
  bool eventFilter(QObject *, QEvent *event) override {
    switch (event->type()) {
    case QEvent::Enter:
      if (inside())
        return true;
      inside_ = true;
      return false;
    case QEvent::Leave:
      if (!inside() || pointerOn(window_))
        return true;
      inside_ = false;
      return false;
    default:
      return false;
    }
  }

private:
  QWindow &window_;
  QPointer<QWidget> widget_;
  bool inside_ = false;
};

} // namespace

/// The tracking area's owner for one view. Quiet while Turin is active, when
/// Qt's own tracking area delivers the same events.
@interface TurinInactiveHover : NSObject
- (instancetype)initWithGate:(HoverGate *)gate window:(QWindow *)window view:(NSView *)view;
@end

@implementation TurinInactiveHover {
  QPointer<QWindow> _window;
  QPointer<HoverGate> _gate;
  __weak NSView *_view;
  /// This has set the cursor since the pointer last left.
  BOOL _shown;
}

- (instancetype)initWithGate:(HoverGate *)gate window:(QWindow *)window view:(NSView *)view {
  if ((self = [super init])) {
    _gate = gate;
    _window = window;
    _view = view;
  }
  return self;
}

- (void)mouseEntered:(NSEvent *)event {
  if (NSApp.isActive)
    return;
  [self send:QEvent::Enter event:event];
  [self showCursor];
}

- (void)mouseMoved:(NSEvent *)event {
  if (NSApp.isActive)
    return;
  // A window that maps under the pointer is never entered, only moved over.
  if (_gate && !_gate->inside())
    [self send:QEvent::Enter event:event];
  [self send:QEvent::MouseMove event:event];
  // After the move, which is what picks the cursor.
  [self showCursor];
}

- (void)mouseExited:(NSEvent *)event {
  if (NSApp.isActive)
    return;
  [self send:QEvent::Leave event:event];
  // As AppKit does for the active app when the pointer leaves a cursor area.
  if (_shown)
    [NSCursor.arrowCursor set];
  _shown = NO;
}

/// Shows the cursor the window asked for, as Qt's cursorUpdate: does while
/// Turin is active. Qt keeps none for the arrow. Sets it on every move:
/// NSCursor.currentCursor is Turin's own, not the one on screen, which the
/// active app may have changed since.
- (void)showCursor {
  NSView *view = _view;
  if (!_window || !_window->isVisible() || ![view respondsToSelector:@selector(cursor)])
    return;
  NSCursor *cursor = ((id<TurinQtViewCursor>)view).cursor;
  [(cursor ? cursor : NSCursor.arrowCursor) set];
  _shown = YES;
}

/// Sends hover to the window, where Qt's own tracking area sends it: the
/// window's gate drops a duplicate enter or leave, and the window hands its
/// widget a spontaneous move, which is what starts Qt's tooltip
/// timer.
- (void)send:(QEvent::Type)type event:(NSEvent *)event {
  NSView *view = _view;
  QWindow *window = _window.data();
  if (!window || !view.window || !window->isVisible() || NSIsEmptyRect(view.bounds))
    return;
  if (type == QEvent::Leave) {
    QEvent leave(QEvent::Leave);
    QCoreApplication::sendEvent(window, &leave);
    return;
  }
  // A windowless event carries its location in screen space.
  const NSPoint screen = event.window
                             ? [event.window convertPointToScreen:event.locationInWindow]
                             : event.locationInWindow;
  const NSPoint at = [view convertPoint:[view.window convertPointFromScreen:screen] fromView:nil];
  // The view is in AppKit points and the window in Qt's, which differ by
  // QT_SCALE_FACTOR; Qt maps the global point itself, as for its own input.
  const qreal scale = window->width() / NSWidth(view.bounds);
  const QPointF local(at.x * scale, (view.isFlipped ? at.y : NSHeight(view.bounds) - at.y) * scale);
  const QPointF global = window->mapToGlobal(local);
  if (type == QEvent::Enter) {
    QEnterEvent enter(local, local, global);
    QCoreApplication::sendEvent(window, &enter);
  } else {
    QMouseEvent move(QEvent::MouseMove, local, local, global, Qt::NoButton, pressedButtons(),
                     QGuiApplication::queryKeyboardModifiers());
    QCoreApplication::sendEvent(window, &move);
  }
}
@end

namespace {
void hover(QWindow &window, QWidget *widget) {
  NSView *view = nativeView(window);
  if (!view)
    return;
  // Once per view, which Qt replaces when it recreates the native window. A
  // QWindow kept across that gets a second gate, which decides as the first.
  static const void *const hoverKey = &hoverKey;
  if (objc_getAssociatedObject(view, hoverKey))
    return;
  auto *gate = new HoverGate(window, widget);
  window.installEventFilter(gate);
  // The area holds its owner weakly; the view keeps the owner alive, and
  // both go with the view. NSTrackingCursorUpdate is not offered with
  // NSTrackingActiveAlways (NSTrackingArea.h), so moves set the cursor.
  TurinInactiveHover *owner = [[TurinInactiveHover alloc] initWithGate:gate window:&window view:view];
  objc_setAssociatedObject(view, hoverKey, owner, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  [view addTrackingArea:[[NSTrackingArea alloc]
                            initWithRect:NSZeroRect
                                 options:NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved |
                                         NSTrackingActiveAlways | NSTrackingInVisibleRect
                                   owner:owner
                                userInfo:nil]];
}
} // namespace

void hoverWhileInactive(QWidget &widget) {
  if (QWindow *window = widget.internalWinId() ? widget.windowHandle() : nullptr)
    hover(*window, &widget);
}

void hoverWhileInactive(QWindow &window) { hover(window, nullptr); }
