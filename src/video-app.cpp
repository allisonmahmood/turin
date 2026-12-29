#include "video-app.h"
#include "backend.h"
#include "exporter.h"
#include "overlay-chrome.hpp"
#include "sessions.h"
#include "video-owner.h"
#include "video-stage.h"
#include <QApplication>
#include <QDeadlineTimer>
#include <QQmlEngine>
#include <QQuickStyle>
#include <QThread>
#ifdef Q_OS_MACOS
#include "platform-traits.hpp"
#include <QDir>
#include <QSettings>
#include <mach-o/dyld.h>
#endif

namespace {
#ifdef Q_OS_MACOS
void preparePlatform() {
    // FFmpeg and FFprobe come with Turin, beside this program.
    char program[4096];
    uint32_t size = sizeof program;
    if (_NSGetExecutablePath(program, &size) == 0)
        qputenv("PATH", QFile::encodeName(QFileInfo(QFile::decodeName(program)).canonicalPath()) + ":" +
                            qgetenv("PATH"));
    // Apple's own backend doesn't play the Matroska files a session is made of.
    qputenv("QT_MEDIA_BACKEND", "ffmpeg");
    // Preferences beside Turin's other files, never in ~/Library/Preferences.
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                       QDir(platformStateRoot()).filePath("omacap"));
}
#else
void preparePlatform() {
    // As in Omasnap: LayerShellQt::Window::get gives only the overlay and the card a layer
    // role, so the floating editor and choosers keep Qt's xdg-shell integration. Qt's generic
    // platform theme skips loading GTK; choosers are Qt's own, styled from the Omarchy theme.
    qunsetenv("QT_WAYLAND_SHELL_INTEGRATION");
    qputenv("QT_QPA_PLATFORMTHEME", "generic");
}
#endif
} // namespace

int runVideoApp(int argc, char **argv) {
    preparePlatform();
    QGuiApplication::setDesktopFileName("turin");
    nameVideoApp();
    QApplication app(argc, argv);
    app.setApplicationDisplayName("Turin");
    app.setApplicationVersion(QStringLiteral(TURIN_VERSION));
    if (app.arguments().contains("--export")) {
        int i = app.arguments().indexOf("--export");
        return i + 1 < argc ? exportRecording(app.arguments()[i + 1]) : 2;
    }
    QApplication::setFont(chromeDefaultFont());
    QQuickStyle::setStyle("Basic");
    VideoOwner owner;
    // Another video process started first: it records the request or opens the file. One that
    // is starting listens only once it is ready, and one that is exiting answers nothing and
    // then lets go of the lock, so keep trying to hand the command over, or to take its place.
    const auto command = videoCommand(app.arguments().mid(1));
    const QDeadlineTimer deadline(10000);
    while (!owner.acquire()) {
        if (const auto forwarded = command ? forwardToVideoOwner(*command) : std::nullopt)
            return *forwarded;
        if (!command || deadline.hasExpired()) {
            qWarning("Turin is already running.");
            return 1;
        }
        QThread::msleep(50);
    }
    Theme theme;
    QQmlEngine engine;
    auto frames = new Frames;
    engine.addImageProvider("frames", frames);
    Backend backend(&theme, frames);
    VideoStage stage(engine, backend, theme);
    if (!stage.load())
        return 1;
    // The backend quits the app once no card or editor is open and nothing records, prepares
    // or exports.
    app.setQuitOnLastWindowClosed(false);
    if (!owner.attach(backend))
        stage.offerRecovery();
    return app.exec();
}
