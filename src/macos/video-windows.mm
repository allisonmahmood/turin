#include "video-windows.h"

#include <QGuiApplication>
#include <QScreen>
#include <QWindow>

#import <AppKit/AppKit.h>

// AppKit tells the window server a panel must not activate its app only when
// NSWindowStyleMaskNonactivatingPanel is there at creation. Qt creates the panel without it, and
// adding it later leaves the panel activating (pin-host-macos.mm does the same).
@interface NSWindow (TurinVideoActivation)
- (void)_setPreventsActivation:(BOOL)prevents;
@end

namespace {
bool onCocoa() { return QGuiApplication::platformName() == QLatin1StringView("cocoa"); }

NSView *nativeView(const QWindow &window) {
    return onCocoa() && window.handle() ? (__bridge NSView *)reinterpret_cast<void *>(window.winId())
                                        : nil;
}

// On every Space and beside full-screen apps. MoveToActiveSpace, which Qt gives tool windows,
// throws together with CanJoinAllSpaces, so both change at once.
void joinEverySpace(NSWindow *window) {
    window.collectionBehavior =
        (window.collectionBehavior &
         ~(NSWindowCollectionBehaviorMoveToActiveSpace | NSWindowCollectionBehaviorManaged |
           NSWindowCollectionBehaviorTransient | NSWindowCollectionBehaviorFullScreenPrimary |
           NSWindowCollectionBehaviorFullScreenNone)) |
        NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary |
        NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
}

// A panel that never activates Turin, and can have the keys all the same.
void neverActivate(NSWindow *window) {
    // Setting floatingPanel resets the level, so this comes before it.
    if ([window isKindOfClass:NSPanel.class]) {
        ((NSPanel *)window).floatingPanel = YES;
        window.styleMask |= NSWindowStyleMaskNonactivatingPanel;
    }
    if ([window respondsToSelector:@selector(_setPreventsActivation:)])
        [window _setPreventsActivation:YES];
}

void makeClear(NSWindow *window) {
    window.opaque = NO;
    window.backgroundColor = NSColor.clearColor;
    window.hasShadow = NO; // what it shows paints its own
    window.hidesOnDeactivate = NO;
    // What it shows is sRGB: a window in the display's own space would shift it.
    window.colorSpace = NSColorSpace.sRGBColorSpace;
}
} // namespace

void floatWindow(QWindow &shown, Float level) {
    NSWindow *window = nativeView(shown).window;
    if (!window)
        return;
    neverActivate(window);
    window.level = level == Float::Card ? NSFloatingWindowLevel : NSScreenSaverWindowLevel;
    joinEverySpace(window);
    makeClear(window);
    [window orderFrontRegardless]; // which an app that isn't active has to insist on
}

void takeKeyboard(QWindow &shown) {
    NSView *view = nativeView(shown);
    [view.window makeFirstResponder:view];
    [view.window makeKeyWindow];
}

void coverScreen(QWindow &shown) {
    NSView *view = nativeView(shown);
    NSWindow *window = view.window;
    if (!window)
        return;
    neverActivate(window);
    makeClear(window);
    window.animationBehavior = NSWindowAnimationBehaviorNone;
    joinEverySpace(window);
    window.level = NSScreenSaverWindowLevel;
    // Qt's screens have their origin at the primary one's top left, AppKit's at its bottom left.
    const QRect area = shown.screen()->geometry();
    const CGFloat height = NSScreen.screens.firstObject.frame.size.height;
    [window setFrame:NSMakeRect(area.x(), height - area.y() - area.height(), area.width(), area.height())
             display:YES];
    [NSApp activate];
    [window makeFirstResponder:view];
    [window makeKeyAndOrderFront:nil];
}

void activate() {
    if (onCocoa())
        [NSApp activate];
}

void setInDock(bool shown) {
    if (!onCocoa())
        return;
    const auto policy =
        shown ? NSApplicationActivationPolicyRegular : NSApplicationActivationPolicyAccessory;
    if (NSApp.activationPolicy != policy)
        NSApp.activationPolicy = policy;
}

void bringForward(QWindow &window) {
    if (!onCocoa())
        return;
    [NSApp activate];
    // macOS may decline to activate an app that wasn't in front. The window comes up all the same,
    // and has the keyboard as soon as it is clicked.
    [nativeView(window).window orderFrontRegardless];
    window.requestActivate();
}
