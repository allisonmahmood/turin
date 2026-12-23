/** @fileoverview snapMain on Hyprland: the command line, the single-instance
 *  lock, and the capture overlay as a layer surface or a compositor window. */
#include <QFutureWatcher>
#include <QPromise>
#include <QtConcurrent/QtConcurrentRun>
#include "capture.hpp"
#include "capture-request.hpp"
#include "snap-main.hpp"
#include "chrome-theme.hpp"
#include "cli-path.hpp"
#include "editor.hpp"
#include "hyprctl.hpp"
#include "instance-lock.hpp"
#include "output-config.hpp"
#include "overlay-chrome.hpp"
#include "overlay-dismissal.hpp"
#include "overlay-surface.hpp"
#include "pin.hpp"
#include "pin-file.hpp"
#include "platform.hpp"
#include "png.hpp"
#include "recent-snaps.hpp"
#include "recording-state.hpp"
#include "startup-timing.hpp"

#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDeadlineTimer>
#include <QTimer>
#include <QApplication>

#include <algorithm>
#include <memory>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QLockFile>
#include <QScreen>
#include <QSocketNotifier>
#include <QUrl>

#include <csignal>
#include <expected>
#include <functional>
#include <future>
#include <optional>
#include <semaphore>
#include <utility>
#include <cerrno>
#include <fontconfig/fontconfig.h>
#include <malloc.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
class PosixSignalNotifier final : public QObject {
public:
  explicit PosixSignalNotifier(QObject *parent = nullptr) : QObject(parent) {
    if (::socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                     fds_) != 0)
      return; // Default signal disposition stays in effect.
    signalFd_ = fds_[0];

    struct sigaction sa{};
    sa.sa_handler = [](int) {
      const int savedErrno = errno;
      const char byte = 1;
      const int fd = signalFd_;
      if (fd >= 0)
        static_cast<void>(::write(fd, &byte, sizeof(byte)));
      errno = savedErrno;
    };
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigintInstalled_ = ::sigaction(SIGINT, &sa, &previousSigint_) == 0;
    sigtermInstalled_ = ::sigaction(SIGTERM, &sa, &previousSigterm_) == 0;
    if (!sigintInstalled_ && !sigtermInstalled_) {
      closeSockets();
      return;
    }

    notifier_ = new QSocketNotifier(fds_[1], QSocketNotifier::Read, this);
    connect(notifier_, &QSocketNotifier::activated, this, [this] {
      notifier_->setEnabled(false);
      char bytes[32];
      while (::read(fds_[1], bytes, sizeof(bytes)) > 0) {
      }
      if (declines && declines())
        notifier_->setEnabled(true);
      else
        QCoreApplication::quit();
    });
  }
  /// Whether to go on although asked to quit.
  std::function<bool()> declines;

  ~PosixSignalNotifier() override {
    if (sigintInstalled_)
      ::sigaction(SIGINT, &previousSigint_, nullptr);
    if (sigtermInstalled_)
      ::sigaction(SIGTERM, &previousSigterm_, nullptr);
    closeSockets();
  }

private:
  void closeSockets() {
    signalFd_ = -1;
    for (int &fd : fds_) {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  }

  static inline int fds_[2]{-1, -1};
  static inline volatile sig_atomic_t signalFd_ = -1;
  struct sigaction previousSigint_{};
  struct sigaction previousSigterm_{};
  bool sigintInstalled_ = false;
  bool sigtermInstalled_ = false;
  QSocketNotifier *notifier_ = nullptr;
};
/// Tells when a window has closed, once it is done handling that: a pin may
/// still ignore the close.
class CloseWatch final : public QObject {
public:
  CloseWatch(QWidget &window, std::function<void()> closed)
      : QObject(&window), closed_(std::move(closed)) {
    window.installEventFilter(this);
  }

protected:
  bool eventFilter(QObject *watched, QEvent *event) override {
    if (event->type() == QEvent::Close)
      QTimer::singleShot(0, this, [this, window = static_cast<QWidget *>(watched)] {
        if (!window->isVisible())
          closed_();
      });
    return QObject::eventFilter(watched, event);
  }

private:
  std::function<void()> closed_;
};

// What Hyprland answers, or nothing. Asked on a worker, including the pre-map
// rules: a wedged compositor is bounded and never stalls a visible editor.
QByteArray hyprctlOutput(const QStringList &arguments) {
  return hyprctl(arguments).value_or(QByteArray());
}

/// Omarchy fades layers in, all but Omasnap's. This one shows the screen it
/// froze, so it should simply be there: the same rule for Turin. Registered
/// before the overlay maps, and every time, since a theme reload drops it.
void showOverlayAtOnce() {
  hyprctlOutput({QStringLiteral("eval"),
                 QStringLiteral("hl.layer_rule({ name = \"turin-overlay\", "
                                "match = { namespace = \"^turin$\" }, "
                                "no_anim = true, animation = \"none\" })")});
}

/// The screen as it was when Turin was asked for: the focused monitor, then
/// its pixels, taken off this thread while Qt starts.
class ScreenGrab {
public:
  using Monitor = std::expected<MonitorInfo, QString>;

  /// Whether it can run before Qt does. Without Hyprland's socket it has to
  /// start processes, which need Qt.
  static bool beforeQt() {
    return !qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE");
  }
  /// `includeWindows` as for captureMonitorPixels().
  void start(bool includeWindows) {
    if (std::exchange(started_, true))
      return;
    pixels_.start();
    worker_ = QtConcurrent::run([this, includeWindows] {
      ScreenCapture taken;
      MonitorInfo monitor;
      const bool found = probeFocusedMonitor(monitor, taken.error);
      monitor_.set_value(found ? Monitor(monitor)
                               : Monitor(std::unexpected(taken.error)));
      taken.ok = found && captureMonitorPixels(monitor, taken.capture, includeWindows,
                                               taken.error, [this] { qtConnected_.acquire(); });
      // Not any sooner: a new rule redraws the screen, and the capture would
      // wait for the refresh after that.
      showOverlayAtOnce();
      pixels_.addResult(std::move(taken));
      pixels_.finish();
    });
  }
  /// The compositor answers no one while it copies the frame, so the copy
  /// waits until Qt has connected to it. Not until the overlay is set up: a
  /// new surface makes the compositor wait for another refresh first.
  void allowFrame() {
    if (!std::exchange(allowed_, true))
      qtConnected_.release();
  }
  [[nodiscard]] Monitor monitor() { return monitor_.get_future().get(); }
  [[nodiscard]] QFuture<ScreenCapture> pixels() const { return pixels_.future(); }
  ~ScreenGrab() {
    allowFrame();
    worker_.waitForFinished();
  }

private:
  bool started_ = false;
  bool allowed_ = false;
  std::promise<Monitor> monitor_;
  std::binary_semaphore qtConnected_{0};
  QPromise<ScreenCapture> pixels_;
  QFuture<void> worker_;
};

/// Says why there is no screenshot; the exit code.
int captureFailed(const QString &error) {
  qCritical().noquote() << error;
  sendCaptureNotification(QStringLiteral("Screenshot failed: %1").arg(error));
  return 1;
}

/// A full-screen shot that is only copied or saved shows nothing.
bool instantOutput(const CaptureRequest &request) {
  return request.captureMode == CaptureEditor::CaptureMode::Fullscreen &&
         request.quickOutputMode != QuickOutputMode::None &&
         request.quickOutputMode != QuickOutputMode::CopyAndPreview;
}

} // namespace

int snapMain(int argc, char **argv) {
  startupTimingMark("entered main");
  QCoreApplication::setApplicationName(QStringLiteral("turin"));
  QCoreApplication::setApplicationVersion(QString::fromLatin1(TURIN_VERSION));
  // Resolve editor presentation before Qt consumes its own command-line flags.
  QStringList rawArguments;
  for (int index = 0; index < argc; ++index)
    rawArguments.push_back(QString::fromLocal8Bit(argv[index]));
  QCommandLineParser startupParser;
  configureCaptureCommandLine(startupParser, true);
  const bool startupParsed = startupParser.parse(rawArguments);
  // That one also takes what Qt will have removed by then, and -copy for
  // --copy. What it alone understands, the parser after Qt decides.
  QCommandLineParser plainParser;
  configureCaptureCommandLine(plainParser);
  const bool windowedEditorProcess = startupParsed &&
      windowedEditorRequested(startupParser, loadEditorWindowMode(defaultConfigPath()));
  // The lock and the screen before Qt: the compositor hands over its next
  // frame, which takes about as long as starting Qt does. Whatever this
  // command line gets wrong, the parser below reports.
  std::expected<CaptureRequest, CaptureRequestError> resolved =
      std::unexpected(CaptureRequestError{});
  if (plainParser.parse(rawArguments) && readsTheSameAfterQt(plainParser, rawArguments) &&
      !plainParser.isSet(QStringLiteral("help")) &&
      !plainParser.isSet(QStringLiteral("help-all")) &&
      !plainParser.isSet(QStringLiteral("version")))
    resolved = resolveCaptureRequest(plainParser);
  std::optional<QLockFile> instanceLock;
  // Takes the lock for `wanted`. An exit code when this process ends here.
  const auto takeLock = [&instanceLock](const CaptureRequest &wanted) -> std::optional<int> {
    const QString runtime = secureRuntimeDirectory();
    startupTimingMark("runtime directory ready");
    if (runtime.isEmpty()) {
      qCritical() << "Could not create private runtime directory";
      return 1;
    }
    // Separate from the video process's lock: a second capture SIGTERMs
    // whoever holds this one.
    instanceLock.emplace(QDir(runtime).filePath(QStringLiteral("capture.lock")));
    // Every capture, quick output included, dismisses a running overlay
    // instead of starting a second one: a late capture would otherwise
    // photograph that overlay. Editing an image always takes over so the
    // requested editor can open.
    const InstanceLockResult lockResult = acquireInstanceLock(
        *instanceLock, wanted.editingImage() ? InstanceMode::EditFile
                                             : InstanceMode::Capture);
    startupTimingMark("instance lock acquired");
    if (lockResult.signalledPid != 0)
      qInfo().noquote() << QStringLiteral("Asked the running Turin overlay (pid %1) to "
                                          "quit")
                               .arg(lockResult.signalledPid);
    if (!lockResult.proceed) {
      if (!lockResult.error.isEmpty())
        qCritical().noquote() << lockResult.error;
      return lockResult.exitCode;
    }
    return std::nullopt;
  };
  std::optional<ScreenGrab> screen(std::in_place);
  if (resolved && !resolved->pin) {
    if (const auto ended = takeLock(*resolved))
      return *ended;
    // Taken before the overlay shows, or the dim overlay is what it takes.
    if (!resolved->editingImage() && ScreenGrab::beforeQt())
      screen->start(!instantOutput(*resolved));
  }
  // Reading the system's fonts is most of what loading Turin's takes. Qt's
  // font database picks up what this has read. Not for a command line that
  // ends here: it would exit in the middle of it.
  QFuture<void> fonts;
  if (resolved)
    fonts = QtConcurrent::run([] { FcInit(); });
  // Window::get below gives only the capture surface a layer-shell role.
  // Dialogs and pinned windows keep Qt's normal xdg-shell integration.
  qunsetenv("QT_WAYLAND_SHELL_INTEGRATION");
  // Omarchy exports QT_QPA_PLATFORMTHEME=gtk3 session-wide. Honouring it
  // loads the qgtk3 plugin, which initialises GTK inside this process
  // (measured 81-112 ms of QApplication construction, plus ~20-24 MiB of
  // RSS) for hand-painted chrome and Qt's own file chooser.
  // Qt's built-in generic theme is all it needs, so select it by name
  // (an empty value would let Qt pick a theme from XDG_CURRENT_DESKTOP
  // instead). The chrome font is pinned in chromeFont() rather than taken
  // from the theme. `-platformtheme gtk3` on the command line still
  // overrides this for debugging.
  qputenv("QT_QPA_PLATFORMTHEME", "generic");
  QGuiApplication::setDesktopFileName(QStringLiteral("turin"));
  QApplication application(argc, argv);
  screen->allowFrame();
  startupTimingMark("QApplication constructed");
  // With the external desktop theme bypassed, Qt's default font would be
  // generic "Sans Serif 9"; pin what the theme used to install before any
  // widget is created, so painter/widget default-font text keeps its size and
  // face.
  QApplication::setFont(chromeDefaultFont());

  // A stitched scroll capture (or any tall pinned image) exceeds Qt's default
  // 256 MB image-decode allocation limit; lift it so --file/--pin can open it.
  QImageReader::setAllocationLimit(0);
  PosixSignalNotifier signalNotifier(&application);

  QCommandLineParser parser;
  configureCaptureCommandLine(parser);
  parser.process(application);
  startupTimingMark("command line parsed");
  // After parsing: --help and --version exit() at once, which must not race
  // the theme loader's worker thread.
  initializeChromeTheme(chromeMode(), omarchyThemeDirectory());

  if (!resolved)
    resolved = resolveCaptureRequest(parser);
  if (!resolved) {
    qCritical().noquote() << resolved.error().message;
    return resolved.error().exitCode;
  }
  const CaptureRequest &request = *resolved;
  // Qt appends an explicit display name to window titles. Hyprland must
  // see the exact pin title for both window rules and stack placement.
  if (request.pin)
    return runPinnedCapture(request.pin->path, request.pin->lifetime);
  application.setApplicationDisplayName(QStringLiteral("Turin"));
  const QString &filePath = request.filePath;
  // Not taken yet when only Qt could make sense of the command line, which may
  // carry options of its own.
  if (!instanceLock)
    if (const auto ended = takeLock(request))
      return *ended;
  const QuickOutputMode quickOutputMode = request.quickOutputMode;
  const bool editingImage = request.editingImage();
  CaptureEditor::CaptureMode captureMode = request.captureMode;
  startupTimingMark("options resolved");
  fonts.waitForFinished();
  if (!loadCaptureFonts())
    return 1;
  startupTimingMark("capture font loaded");
  application.setQuitOnLastWindowClosed(true);

  CaptureData capture;
  OperationLog restoredLog;
  QString error;
  std::shared_ptr<PinSnapshotFile> pinDocument;
  if (request.pinDocument) {
    const QString &path = *request.pinDocument;
    if (!editingImage || !PinSnapshotFile::isOwnedPath(path)) {
      qCritical("Invalid pinned document");
      return 1;
    }
    pinDocument = std::make_shared<PinSnapshotFile>(path);
    if (!pinDocument->isLocked()) {
      qCritical("Could not retain the pinned document");
      return 1;
    }
  }
  if (editingImage) {
    QImage image;
    QString inputName;
    if (request.clipboardInput) {
      if (!loadClipboardImage(image, error)) {
        const QString message =
            QStringLiteral("Could not load clipboard image: %1").arg(error);
        qCritical().noquote() << message;
        sendCaptureNotification(message);
        return 1;
      }
      inputName = QStringLiteral("clipboard image");
    } else {
      QString localFile = QUrl(filePath).toLocalFile();
      if (localFile.isEmpty())
        localFile = filePath;
      image = readImage(localFile);
      if (image.isNull()) {
        qCritical().noquote()
            << QStringLiteral("Could not load image: %1").arg(filePath);
        return 1;
      }
      inputName = localFile;
      const QString sidecar = operationLogPath(localFile);
      if (QFile::exists(sidecar) &&
          !loadOperationLog(sidecar, restoredLog, error)) {
        qCritical().noquote()
            << QStringLiteral("Could not restore operation log: %1").arg(error);
        return 1;
      }
      // Ownership of private handoff files ends once both source and log
      // are in memory. Ordinary user files are excluded by the helper.
      removeEditorHandoff(localFile, request.handoffToken);
    }
    describeFileCapture(capture, image, restoredLog);
    capture.monitor.name = request.handoffMonitor;
    captureMode = CaptureEditor::CaptureMode::File;
    qInfo().noquote() << QStringLiteral("Opened %1 for annotation (%2x%3)")
                             .arg(inputName)
                             .arg(image.width())
                             .arg(image.height());
  } else {
    screen->start(!instantOutput(request));
    const ScreenGrab::Monitor monitor = screen->monitor();
    if (!monitor)
      return captureFailed(monitor.error());
    // The picker opens on the monitor and shows the pixels once they are in.
    capture.monitor = *monitor;
  }
  startupTimingMark(editingImage ? "input image prepared" : "focused monitor probed");

  if (!editingImage && instantOutput(request)) {
    ScreenCapture taken = screen->pixels().result();
    if (!taken.ok)
      return captureFailed(taken.error);
    capture = std::move(taken.capture);
    QString outputError;
    const QSize expectedSize(
        qRound(capture.previewSize.width() * capture.monitor.scale),
        qRound(capture.previewSize.height() * capture.monitor.scale));
    const QImage output = capture.monitor.scale <= 1.0 ||
                                  capture.source.size() == expectedSize
                              ? capture.source
                              : renderCapture(capture,
                                              QRectF(QPointF(), capture.previewSize), {},
                                              CaptureLook::plain());
    if (!quickOutput(output, quickOutputMode, outputError, capture.previewSize)) {
      qCritical().noquote() << outputError;
      return 1;
    }
    return 0;
  }

  QScreen *targetScreen = platformScreenForMonitor(capture.monitor);
  if (editingImage && !targetScreen) {
    // Files and clipboard images can have no handoff, or a disconnected
    // output. Keep the image's own geometry and scale.
    MonitorInfo focused;
    if (probeFocusedMonitor(focused, error)) {
      capture.monitor.name = focused.name;
      targetScreen = platformScreenForMonitor(focused);
    }
  }
  if (!targetScreen)
    targetScreen = QGuiApplication::primaryScreen();

  // A preview outlives the editor in this process: it is a window here rather
  // than a process of its own, so it need not wait for one to start.
  std::unique_ptr<QWidget> preview;
  const QSize editingPreview = capture.previewSize;
  // Outlives the editor: a scroll panel still up when it closes hands the
  // keyboard back to the surface as it goes.
  std::unique_ptr<OverlaySurface> overlay;
  auto owned = std::make_unique<CaptureEditor>(std::move(capture), captureMode,
                                               quickOutputMode, restoredLog, nullptr,
                                               request.editorWindowMode && !editingImage);
  CaptureEditor &editor = *owned;
  // A recording that starts while the editor is open (from the video side)
  // must not show any of it: the editor, a chooser, a message box over that.
  // They come back when it ends. The marker may have appeared since the
  // check above, before the watcher.
  std::optional<RecordingWatcher> recording(std::in_place);
  std::optional<RecordingConcealment> concealment(std::in_place, *recording);
  // Either can go first: the preview by its close button while the screenshot
  // is still being written, or because that failed and the editor is back. The
  // process ends once both have.
  bool previewOpen = false;
  bool editorClosed = false;
  // A capture that finds the lock taken asks its holder to quit, to dismiss
  // the picker, and an image to open asks to take its place. Once an area is
  // picked there is no picker: the screenshot is copied and saved first, and
  // its preview stays. A capture may ask a moment late, having seen the lock
  // just before it was let go.
  bool askedWhileSaving = false;
  QDeadlineTimer askedLate(0);
  signalNotifier.declines = [&] {
    if (!editorClosed && owned->outputting())
      return askedWhileSaving = true;
    return previewOpen && !askedLate.hasExpired();
  };
  // Nothing came of the wait: make room after all. The shelf has the shot.
  QObject::connect(&editor, &CaptureEditor::outputFailed, &application,
                   [&](const QString &failure) {
    if (!askedWhileSaving)
      return;
    sendCaptureNotification(failure);
    QCoreApplication::quit();
  });
  editor.setPreviewOpener([&](const QImage &card) {
    // Hyprland knows a pin by its exact title, which the app's name would
    // otherwise follow.
    const QString name = QApplication::applicationDisplayName();
    QApplication::setApplicationDisplayName({});
    // Refused, only the preview goes: the screenshot is still being saved.
    preview.reset(openPendingPin(card, PinLifetime::Timed,
                                 [](QWidget &refused) { refused.close(); }));
    if (!preview) {
      QApplication::setApplicationDisplayName(name);
    } else {
      QApplication::setQuitOnLastWindowClosed(false);
      previewOpen = true;
      new CloseWatch(*preview, [&] {
        previewOpen = false;
        if (editorClosed)
          QCoreApplication::quit();
      });
    }
    return preview.get();
  });
  // Left with only a preview, which can stay up for days, this process gives
  // back what the editor held: the lock, so the next capture opens rather than
  // closes this one (not before the clipboard has this one: they would copy in
  // either order), and a screen's worth of pixels a few times over.
  QTimer release;
  release.setInterval(50);
  QObject::connect(&editor, &CaptureEditor::closed, &release, [&] {
    editorClosed = true;
    if (!previewOpen) {
      if (preview)
        QCoreApplication::quit();
      return;
    }
    instanceLock->unlock();
    askedLate.setRemainingTime(1000);
    // It outlives the terminal it was started from, as a pin's own process does.
    ::signal(SIGHUP, SIG_IGN);
    // The pin conceals itself from recordings.
    concealment.reset();
    recording.reset();
    release.start();
  });
  QObject::connect(&release, &QTimer::timeout, &release, [&] {
    if (!owned->workersIdle())
      return;
    release.stop();
    owned.reset();
    overlay.reset();
    screen.reset();
    ::malloc_trim(0);
  });
  if (!editingImage) {
    QObject::connect(&editor, &CaptureEditor::captureReady, &application,
                     [](bool ok, const QString &failure) {
      startupTimingMark("monitor pixels captured");
      if (!ok)
        QApplication::exit(captureFailed(failure));
    }, Qt::SingleShotConnection); // A later one that fails, the editor shows.
    editor.awaitCapture(captureMode, screen->pixels());
  }
  editor.setPinDocument(std::move(pinDocument));
  if (request.recordPicker)
    editor.setRecordMode(true);
  startupTimingMark("CaptureEditor constructed");
  editor.setScreen(targetScreen);
  if (windowedEditorProcess && editingImage) {
    // An ordinary compositor window: the compositor manages it, and its own
    // float toggle works either way. The overlay chrome carries over
    // unchanged; only the surface role differs.
    editor.setWindowedPresentation(true);
    editor.setWindowedBackdropOpaque(
        loadEditorWindowBackdropOpaque(defaultConfigPath()));
    editor.setWindowTitle(
        filePath.isEmpty() ? QStringLiteral("turin")
                           : QStringLiteral("turin %1")
                                 .arg(QFileInfo(filePath).fileName()));
    // Size to the visible selection, not the pristine canvas: a handed-off
    // capture keeps its whole monitor underneath, but the window should hug
    // what is actually being annotated.
    const QSizeF selectionSize = editor.currentSelection().size();
    const QSize hugged =
        selectionSize.isEmpty() ? editingPreview : selectionSize.toSize();
    // The guide band's height depends on how wide the card may be, so
    // measure it at the width this window will have.
    const int legendHeight =
        hotkeyLegendAnchoredSize(editorHotkeyEntries(),
                                 std::max(392, hugged.width() + 100))
            .height();
    const QSize naturalSize =
        editorWindowSize(hugged, targetScreen->availableGeometry().size(),
                         legendHeight);
    // A hard floor clamps interactive floating resizes where the toolbar
    // still reads; a tiled window's compositor overrides the hint, and
    // that path is accepted as the tiled look.
    editor.setMinimumSize(640, 420);
    editor.resize(naturalSize);
    // Both rules registered before the window maps, so the compositor
    // floats, centers, and keeps it opaque from the first frame instead of
    // tiling briefly and popping out.
    const bool floatingWindow = loadEditorWindowFloating(defaultConfigPath());
    auto *rules = new QFutureWatcher<void>(&editor);
    QObject::connect(rules, &QFutureWatcher<void>::finished, &editor,
                     [&editor, rules, floatingWindow, naturalSize] {
      rules->deleteLater();
      editor.show();
      editor.setFocus(Qt::ActiveWindowFocusReason);
      if (!floatingWindow)
        return;
      auto *settle = new QTimer(&editor);
      settle->setInterval(50);
      settle->setSingleShot(true);
      auto *probe = new QFutureWatcher<bool>(&editor);
      QObject::connect(probe, &QFutureWatcher<bool>::finished, &editor,
                       [probe, settle, attempts = 0]() mutable {
        if (!probe->result() && ++attempts < 10)
          settle->start();
        else {
          settle->deleteLater();
          probe->deleteLater();
        }
      });
      const auto placementApplied = std::make_shared<bool>(false);
      QObject::connect(settle, &QTimer::timeout, &editor, [probe, naturalSize, placementApplied] {
        const qint64 pid = QCoreApplication::applicationPid();
        probe->setFuture(QtConcurrent::run([pid, naturalSize, placementApplied] {
          const QJsonArray clients = QJsonDocument::fromJson(
              hyprctlOutput({QStringLiteral("-j"), QStringLiteral("clients")})).array();
          for (const QJsonValue &value : clients) {
            const QJsonObject client = value.toObject();
            if (client.value(QStringLiteral("pid")).toInteger() != pid)
              continue;
            const bool floating = client.value(QStringLiteral("floating")).toBool();
            const QJsonArray size = client.value(QStringLiteral("size")).toArray();
            const bool sized = size.size() == 2 &&
                std::abs(size.at(0).toInt() - naturalSize.width()) <= 1 &&
                std::abs(size.at(1).toInt() - naturalSize.height()) <= 1;
            if (*placementApplied && floating && sized)
              return true;
            const QString selector = QStringLiteral("window = \"pid:%1\"").arg(pid);
            const auto dispatch = [](const QString &command) {
              return hyprctlOutput({QStringLiteral("dispatch"), command}).trimmed() == "ok";
            };
            if (!floating && !dispatch(QStringLiteral("hl.dsp.window.float({ %1 })").arg(selector)))
              return false;
            if (!dispatch(QStringLiteral("hl.dsp.window.resize({ x = %1, y = %2, relative = false, %3 })")
                              .arg(naturalSize.width()).arg(naturalSize.height()).arg(selector)) ||
                !dispatch(QStringLiteral("hl.dsp.window.center({ %1 })").arg(selector)))
              return false;
            *placementApplied = true;
            // A successful command precedes the compositor's state update.
            // Probe again rather than treating dispatch as confirmed placement.
            return false;
          }
          return false;
        }));
      });
      settle->start();
    });
    rules->setFuture(QtConcurrent::run([floatingWindow] {
      hyprctlOutput({QStringLiteral("eval"), editorFloatRuleScript(floatingWindow)});
      hyprctlOutput({QStringLiteral("eval"),
                     QStringLiteral("hl.window_rule({ name = \"turin-editor-opaque\", "
                                    "match = { title = \"^turin( .+)?$\" }, opacity = 1 })")});
    }));
    const int result = application.exec();
    // The closed editor may still be retaining its recent document. A fresh
    // capture must not mistake that background save for an active overlay.
    if (owned)
      owned->hide();
    instanceLock->unlock();
    return result;
  }
  if (editingImage)
    showOverlayAtOnce();
  editor.setGeometry(targetScreen->geometry());
  overlay = OverlaySurface::attach(editor, targetScreen);
  if (!overlay) {
    qCritical() << "Could not create capture overlay layer";
    return 1;
  }
  editor.setOverlaySurface(overlay.get());
  new OverlayDismissal(editor); // the editor's child
  startupTimingMark("layer surface configured");
  editor.show();
  editor.setFocus(Qt::ActiveWindowFocusReason);
  startupTimingMark("show requested; entering event loop");
  if (!editingImage)
    editor.prepareFirstPaint();

  const int result = application.exec();
  if (owned)
    owned->hide();
  instanceLock->unlock();
  return result;
}
