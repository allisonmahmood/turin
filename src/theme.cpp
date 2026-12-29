#include "theme.h"
#include "overlay-chrome.hpp"
#include "platform-traits.hpp"
#include <QApplication>
#include <QFileInfo>
#include <QStyleHints>
#ifdef Q_OS_MACOS
#include "backdrop-assets.hpp"
#include "output-config.hpp"
#endif

QString systemThemeDirectory() {
#ifdef Q_OS_MACOS
    if (!qEnvironmentVariableIsSet("OMACAP_THEME_ROOT"))
        return QFileInfo(defaultConfigPath()).path() + "/theme";
#endif
    return omarchyThemeDirectory();
}

bool systemThemeDark() {
#ifdef Q_OS_MACOS
    return QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark;
#else
    return false;
#endif
}

Theme::Theme(QObject *parent)
    : QObject(parent), root(omarchyCurrentDirectory()),
      watcher(chromeMode(), systemThemeDirectory(), nullptr, systemThemeDark()) {
    const auto apply = [this] {
        // Choosers are Qt widget dialogs; style them as Omasnap styles its file chooser.
        if (auto app = qobject_cast<QApplication *>(QCoreApplication::instance())) {
            app->setStyleSheet(chrome().tooltipStyleSheet() + chrome().fileDialogStyleSheet());
        }
        emit changed();
    };
    connect(&watcher, &ChromeThemeWatcher::changed, this, apply);
    apply();
}

std::function<QString()> Theme::wallpaperFinder() const {
#ifdef Q_OS_MACOS
    if (!qEnvironmentVariableIsSet("OMACAP_THEME_ROOT"))
        return currentWallpaperPath;
#endif
    return [root = root] { return QFileInfo(root + "/background").canonicalFilePath(); };
}

QFont Theme::font(int pixelSize, bool bold) const {
    return chromeFont(pixelSize, bold);
}

QFont Theme::mono(int pixelSize, bool bold) const {
    return chromeMonoFont(pixelSize, bold);
}

QColor Theme::alpha(const QColor &color, int alpha) const {
    return chromeAlpha(color, alpha);
}

QString Theme::keys(const QString &text) const {
    return platformKeyText(text);
}
