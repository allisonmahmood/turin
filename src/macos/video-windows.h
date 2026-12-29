#pragma once
class QWindow;

// How the video process's windows sit on a Mac. Turin has no Dock icon and is seldom the app in
// front, so what it shows unasked must float there without taking anything from the app that is.

enum class Float {
    Card,            // over other apps' windows, as the previews of screenshots are
    AboveEverything, // over full-screen apps, the menu bar and the Dock too
};
// Floats `window`, a Qt::Tool one, over every app and Space without ever activating Turin. Call
// each time it has been shown: Qt resets some of this. Nothing off a Mac's desktop.
void floatWindow(QWindow &window, Float level);
// Gives a floating window the keys, which Turin needn't be the active app for.
void takeKeyboard(QWindow &window);
// Covers a whole screen with `window`, a Qt::Tool one, as the capture overlay does, menu bar and
// notch included. It has the keyboard whether or not macOS lets Turin become the active app.
void coverScreen(QWindow &window);
// Asks macOS to make Turin the active app.
void activate();
// Whether Turin is in the Dock and in the app switcher, as it is while its editor is a window.
void setInDock(bool shown);
// Brings Turin to the front with `window`, which the user just asked for.
void bringForward(QWindow &window);
