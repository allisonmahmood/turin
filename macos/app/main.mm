/** @fileoverview Turin.app's entry point: Qt set up as the screenshot side
 *  expects, then the command line (app-host.hpp). */
#include "app-host.hpp"

#include "capture-request.hpp"
#include "capture.hpp"
#include "cli-path.hpp"
#include "overlay-chrome.hpp"
#include "video-ipc.h"

#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QImageReader>
#include <QtLogging>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <unistd.h>

#import <Foundation/Foundation.h>

using namespace Qt::StringLiterals;

namespace {
/// Turns this process into turin-video, with the same arguments. It records
/// nothing here, so it needs nothing of the app's. Returns only on failure.
int becomeVideoProgram(char **argv) {
  NSString *program =
      [NSBundle.mainBundle.executablePath.stringByDeletingLastPathComponent
          stringByAppendingPathComponent:@"turin-video"];
  argv[0] = const_cast<char *>(program.fileSystemRepresentation);
  ::execv(argv[0], argv);
  std::perror(argv[0]);
  return 1;
}

/// What the command line asks to do with a video (AppLaunch::video).
QStringList videoRequest(const QStringList &arguments) {
  if (arguments == QStringList{u"--record"_s})
    return arguments;
  if (arguments.size() == 2 && arguments.first() == u"--record-request"_s)
    return arguments;
  const QString video = videoArgument(arguments);
  return arguments.size() == 1 && !video.isEmpty() ? QStringList{video} : QStringList();
}
} // namespace

int main(int argc, char **argv) {
  for (int i = 1; i < argc; ++i)
    if (std::strcmp(argv[i], "--export") == 0)
      return becomeVideoProgram(argv);
  QCoreApplication::setApplicationName(u"Turin"_s);
  QCoreApplication::setApplicationVersion(QString::fromLatin1(TURIN_VERSION));
  QApplication application(argc, argv);
  // Chrome text uses the pinned fonts, never the system's.
  QApplication::setFont(chromeDefaultFont());
  // A stitched or otherwise tall image exceeds Qt's 256 MB decode limit.
  // The clipboard keeps a ceiling of its own (clipboard-macos.mm).
  QImageReader::setAllocationLimit(0);

  AppLaunch launch;
  launch.video = videoRequest(application.arguments().mid(1));

  QCommandLineParser parser;
  configureCaptureCommandLine(parser);
  const QCommandLineOption selfCheck(
      u"self-check"_s,
      u"Render a styled screenshot to PNG without a display, then exit."_s, u"png"_s);
  parser.addOption(selfCheck);
  QCommandLineOption agent(
      u"agent"_s, u"Run as the menu bar app here, rather than hand requests to it."_s);
  agent.setFlags(QCommandLineOption::HiddenFromHelp);
  parser.addOption(agent);
  QCommandLineOption warmText(
      u"warm-text-recognition"_s, u"Get macOS ready to recognize text, then exit."_s);
  warmText.setFlags(QCommandLineOption::HiddenFromHelp);
  parser.addOption(warmText);
  // --help and --version exit here.
  if (launch.video.isEmpty())
    parser.process(application);
  else
    parser.parse({application.arguments().constFirst()});
  if (!loadCaptureFonts()) {
    qCritical("Could not load the bundled fonts");
    return 1;
  }
  if (parser.isSet(selfCheck))
    return runSelfCheck(parser.value(selfCheck));
  if (parser.isSet(warmText))
    return runTextWarmup();

  // LaunchServices (Finder, `open`, a command line handing over) starts
  // apps from launchd; a terminal or a script starts Turin as its child.
  launch.resident = ::getppid() == 1 || parser.isSet(agent);
  // Nothing asked of it but the app itself. From a terminal, a bare Turin
  // captures, as turin does on Linux.
  const bool bare = parser.positionalArguments().isEmpty() &&
                    std::ranges::all_of(parser.optionNames(),
                                        [](const QString &name) { return name == u"agent"_s; });
  if (launch.video.isEmpty() && (!launch.resident || !bare)) {
    auto request = resolveCaptureRequest(parser);
    if (!request) {
      qCritical().noquote() << request.error().message;
      return request.error().exitCode;
    }
    launch.request = *std::move(request);
  }
  return runApp(launch);
}
