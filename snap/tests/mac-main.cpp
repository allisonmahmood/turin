/** @fileoverview turin-mac-tests: the screenshot side's checks that need no
 *  desktop, on macOS. Everything it writes stays under one temporary
 *  directory and the artifacts directory; it fails if ~/Library gained any of
 *  Turin's files while it ran. */
#include "capture-state.hpp"
#include "capture.hpp"
#include "chrome-theme.hpp"
#include "cut-mapping-smoke.hpp"
#include "cut-smoke.hpp"
#include "look-smoke.hpp"
#include "mac-platform-smoke.hpp"
#include "output-config.hpp"
#include "overlay-chrome.hpp"
#include "palette-config-smoke.hpp"
#include "pin-layout-smoke.hpp"
#include "png-smoke.hpp"
#include "record-smoke.hpp"
#include "stitch-smoke.hpp"
#include "stroke-smoothing-smoke.hpp"
#include "theme-bridge.hpp"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QTemporaryDir>
#include <QTextStream>
#include <QtCore/qtestsupport_core.h>
#include <QtEnvironmentVariables>

#include <functional>
#include <utility>

namespace {
bool checkAppearance(QString &error) {
  qunsetenv("TURIN_THEME");
  if (chromeMode() != ChromeMode::System) {
    error = QStringLiteral("A fresh Mac launch must follow the system appearance");
    return false;
  }
  // Offscreen the bridge supplies a dark appearance. Check the first paint
  // as well as the palette loaded asynchronously from the generated file.
  startMacThemeBridge();
  const bool startsDark = chromeTheme().surface.lightness() < chromeTheme().foreground.lightness();
  const QString theme = QFileInfo(defaultConfigPath()).dir().filePath(QStringLiteral("theme"));
  const ChromeTheme system = loadChromeTheme(theme);
  const bool loaded = system.surface.lightness() < system.foreground.lightness() &&
                      QTest::qWaitFor([&] { return chromeTheme() == system; }, 3000);
  resetChromeTheme();
  if (!startsDark || !loaded) {
    error = QStringLiteral("Mac chrome must stay dark while the system palette loads");
    return false;
  }
  QSettings config(defaultConfigPath(), QSettings::IniFormat);
  config.setValue(QStringLiteral("appearance/theme"), QStringLiteral("light"));
  config.sync();
  startMacThemeBridge();
  const bool light = chromeMode() == ChromeMode::Light && chromeTheme() == ChromeTheme{};
  resetChromeTheme();
  if (config.status() != QSettings::NoError || !light) {
    error = QStringLiteral("Mac appearance did not honour an explicit light theme");
    return false;
  }
  return true;
}

/// Where Turin would put files in ~/Library: its own and, had a path gone
/// through QStandardPaths' config or state location, Preferences.
QStringList libraryPaths() {
  const QDir library(QDir::home().filePath(QStringLiteral("Library")));
  return {library.filePath(QStringLiteral("Application Support/omacap")),
          library.filePath(QStringLiteral("Caches/omacap")),
          library.filePath(QStringLiteral("Preferences/omacap"))};
}

QStringList existing(const QStringList &paths) {
  QStringList found;
  for (const QString &path : paths)
    if (QFileInfo::exists(path))
      found << path;
  return found;
}
} // namespace

int main(int argc, char **argv) {
  const QStringList libraryBefore = existing(libraryPaths());
  QTemporaryDir isolated;
  if (!isolated.isValid())
    return 19;
  for (const auto &[variable, name] :
       {std::pair{"OMACAP_STATE_DIR", "state"}, std::pair{"OMACAP_RUNTIME_DIR", "run"},
        std::pair{"OMACAP_RECENT_DIR", "recent"},
        std::pair{"OMACAP_SCREENSHOT_DIR", "screenshots"},
        // No theme: the built-in chrome colours and no wallpaper.
        std::pair{"OMACAP_THEME_ROOT", "theme"}}) {
    const QString path = isolated.filePath(QString::fromLatin1(name));
    if (!QDir().mkpath(path) ||
        !QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                         QFileDevice::ExeOwner))
      return 19;
    qputenv(variable, path.toUtf8());
  }
  // Captures start plain and editors never remember a look for the next
  // check; the look suite sets its own.
  saveLastLook(CaptureLook::plain());
  setRememberLooks(false);

  QApplication application(argc, argv);
  QApplication::setFont(chromeDefaultFont());
  if (!loadCaptureFonts())
    return 17;
  const QString artifacts =
      QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("smoke-output"));
  if (!QDir().mkpath(artifacts))
    return 18;
  const QString outputRoot = QDir(artifacts).filePath(QStringLiteral("capture"));

  const std::pair<const char *, std::function<bool(QString &)>> suites[] = {
      {"mac-platform", runMacPlatformSmoke},
      {"png", runPngSmoke},
      {"cut", runCutSmoke},
      {"cut-mapping",
       [&](QString &error) { return runCutMappingSmoke(application, outputRoot, error); }},
      {"stitch",
       [](QString &error) {
         error = QStringLiteral("stitcher checks failed");
         return runStitchChecks();
       }},
      {"stroke-smoothing",
       [&](QString &error) { return runStrokeSmoothingSmoke(application, error); }},
      {"palette-config", runPaletteConfigSmoke},
      {"pin-layout", runPinLayoutSmoke},
      {"record", [&](QString &error) { return runRecordSmoke(application, error); }},
      {"look", [&](QString &error) { return runLookSmoke(application, error); }},
      {"appearance", checkAppearance},
  };
  QTextStream out(stdout);
  int failures = 0;
  for (const auto &[name, run] : suites) {
    QString error;
    if (run(error)) {
      out << "PASS " << name << Qt::endl;
    } else {
      ++failures;
      out << "FAIL " << name << ": " << error << Qt::endl;
    }
  }

  const QStringList libraryAfter = existing(libraryPaths());
  for (const QString &path : libraryAfter) {
    if (!libraryBefore.contains(path)) {
      ++failures;
      out << "FAIL isolation: created " << path << Qt::endl;
    }
  }
  if (!libraryBefore.isEmpty())
    out << "NOTE isolation: already present, not checked: " << libraryBefore.join(u", ")
        << Qt::endl;
  out << (failures ? "FAILED" : "PASSED") << Qt::endl;
  return failures ? 1 : 0;
}
