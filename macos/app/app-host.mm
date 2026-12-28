/** @fileoverview app-host.hpp. Turin.app stays resident in the menu bar
 *  (LSUIElement): a command line, the global hotkeys, the menu bar item,
 *  Finder's open requests and shared code's launchTurin() all become
 *  CaptureRequests that one router runs in this process, one capture or
 *  editor session at a time. Recordings and videos go to turin-video
 *  (video-host.hpp). Captures and image decoding run on workers, and
 *  a closed editor is deleted once its workers are done, so the GUI thread,
 *  which the menu bar and the hotkey need, never waits on them. */
#include "app-host.hpp"

#include "capture.hpp"
#include "cli-path.hpp"
#include "editor.hpp"
#include "host-hooks.hpp"
#include "hotkey-config.hpp"
#include "menu-bar.hpp"
#include "onboarding.hpp"
#include "output-config.hpp"
#include "overlay-chrome.hpp"
#include "overlay-surface.hpp"
#include "pin-file.hpp"
#include "pin.hpp"
#include "platform-traits.hpp"
#include "platform.hpp"
#include "screen-permission.hpp"
#include "theme-bridge.hpp"
#include "video-host.hpp"
#include "video-ipc.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileOpenEvent>
#include <QFuture>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequence>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QPainter>
#include <QPointer>
#include <QSaveFile>
#include <QScreen>
#include <QSettings>
#include <QTextStream>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>
#include <QtEnvironmentVariables>
#include <QtLogging>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

// Carbon's AssertMacros would otherwise define check() and friends.
#define __ASSERT_MACROS_DEFINE_VERSIONS_WITHOUT_UNDERSCORES 0
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>

using namespace Qt::StringLiterals;

namespace {
/// What became of a request: under way, or why not and the exit code a
/// command line that sent it exits with.
using Outcome = std::expected<void, CaptureRequestError>;
/// Hears what became of a request once that is known; empty for a request
/// no one waits on.
using Completion = std::function<void(const Outcome &)>;

void complete(const Completion &done, const Outcome &outcome) {
  if (done)
    done(outcome);
}

/// Logs and shows why a request failed. The app has no terminal to print to,
/// so the user hears of it whichever way the request came.
std::unexpected<CaptureRequestError> fail(const QString &message, int exitCode = 1) {
  qCritical().noquote() << message;
  sendCaptureNotification(message);
  return std::unexpected(CaptureRequestError{message, exitCode});
}

/// Whether Qt draws through AppKit. Off it (the offscreen platform, as in
/// the checks) there is no NSApp to put in the Dock or activate.
bool onCocoa() { return QGuiApplication::platformName() == QLatin1String("cocoa"); }

void activateApp() {
  if (onCocoa())
    [NSApp activate];
}

/// Puts Turin in the Dock and ⌘-Tab while a windowed editor is up, so it
/// can be switched back to; the menu bar is enough otherwise.
void setInDock(bool inDock) {
  if (!onCocoa())
    return;
  const NSApplicationActivationPolicy policy =
      inDock ? NSApplicationActivationPolicyRegular : NSApplicationActivationPolicyAccessory;
  if (NSApp.activationPolicy != policy)
    [NSApp setActivationPolicy:policy];
}

/// The screen showing `monitor`, else the primary one.
QScreen *screenFor(const MonitorInfo &monitor) {
  QScreen *screen = platformScreenForMonitor(monitor);
  return screen ? screen : QGuiApplication::primaryScreen();
}

// The agent socket: one JSON object per line each way, a line at most
// kMaxMessageBytes. A command line sends {"version", "request"?, "video"?},
// already resolved against its own working directory: a capture's request, or
// what to do with a video (AppLaunch::video). Without either it only asks
// whether Turin runs. The app answers {"exitCode", "error"?} once
// it knows what became of the request: the picker up, the editor open, a
// quick capture written, or why not.

/// `path` made absolute against this process's working directory, which the
/// resident app does not share. File URLs stay as they are.
QString absolutePath(const QString &path) {
  return path.isEmpty() || QUrl(path).isLocalFile() ? path : QFileInfo(path).absoluteFilePath();
}

/// For the command line's side: its paths become absolute on the way out.
QJsonObject encodeRequest(const CaptureRequest &request) {
  QJsonObject json{
      {u"filePath"_s, absolutePath(request.filePath)},
      {u"clipboard"_s, request.clipboardInput},
      {u"editorWindow"_s, request.editorWindowMode},
      {u"quickOutput"_s, std::to_underlying(request.quickOutputMode)},
      {u"captureMode"_s, std::to_underlying(request.captureMode)},
      {u"recordPicker"_s, request.recordPicker},
      {u"handoffToken"_s, request.handoffToken},
      {u"handoffMonitor"_s, request.handoffMonitor},
      {u"handoffDisplay"_s, qint64(request.handoffDisplay)},
  };
  if (request.pin)
    json.insert(u"pin"_s, QJsonObject{{u"path"_s, absolutePath(request.pin->path)},
                                      {u"lifetime"_s, std::to_underlying(request.pin->lifetime)}});
  if (request.pinDocument)
    json.insert(u"pinDocument"_s, absolutePath(*request.pinDocument));
  return json;
}

// A field of a request as encodeRequest() writes it; false, leaving `out`,
// for a value of any other type.
bool readField(const QJsonValue &value, QString &out) {
  if (!value.isString())
    return false;
  out = value.toString();
  return true;
}

bool readField(const QJsonValue &value, bool &out) {
  if (!value.isBool())
    return false;
  out = value.toBool();
  return true;
}

bool readField(const QJsonValue &value, quint32 &out) {
  const qint64 raw = value.toInteger(-1);
  if (raw < 0 || raw > std::numeric_limits<quint32>::max())
    return false;
  out = quint32(raw);
  return true;
}

/// An enum, sent as its number, from its first value to `last`.
template <typename Enum>
  requires std::is_enum_v<Enum>
bool readField(const QJsonValue &value, Enum &out, Enum last) {
  const qint64 raw = value.toInteger(-1);
  if (raw < 0 || raw > std::to_underlying(last))
    return false;
  out = static_cast<Enum>(raw);
  return true;
}

/// The first of `json`'s keys not in `known`, the empty key "" included;
/// none when it has none.
std::optional<QString> unknownKey(const QJsonObject &json, const QStringList &known) {
  const QStringList keys = json.keys();
  const auto unknown =
      std::ranges::find_if(keys, [&known](const QString &key) { return !known.contains(key); });
  return unknown != keys.end() ? std::optional(*unknown) : std::nullopt;
}

/// Why Turin.app refuses `request`, however it arrives: what
/// resolveCaptureRequest() refuses a command line for (options that
/// conflict, what macOS cannot do), in its words, and a pinned document
/// with no image to edit. None for a request a command line can make.
std::optional<QString> refusal(const CaptureRequest &request) {
  using Mode = CaptureEditor::CaptureMode;
  if (!kPlatformRecord && request.recordPicker)
    return u"Recording is not available on this platform"_s;
  if (!kPlatformScrollCapture && request.captureMode == Mode::Scroll)
    return u"Scroll capture is not available on this platform"_s;
  // A pin is all a pinning command line asks for; its editor mode is the
  // config's, and may be either.
  if (request.pin) {
    if (request.editingImage() || request.captureMode != Mode::Smart ||
        request.quickOutputMode != QuickOutputMode::None || request.pinDocument ||
        !request.handoffToken.isEmpty() || !request.handoffMonitor.isEmpty() ||
        request.handoffDisplay != 0)
      return u"Pinned mode cannot be combined with capture or edit targets"_s;
    return std::nullopt;
  }
  // Smart is also what no capture mode resolves to.
  if (!request.filePath.isEmpty() && request.captureMode != Mode::Smart)
    return u"An image file cannot be combined with a capture mode"_s;
  if (request.clipboardInput && (!request.filePath.isEmpty() || request.captureMode != Mode::Smart))
    return u"Clipboard input cannot be combined with another target"_s;
  if (request.editingImage() && request.quickOutputMode != QuickOutputMode::None)
    return u"Quick output options cannot be combined with an image input"_s;
  // Linux refuses it once it holds the instance lock.
  if (request.pinDocument && !request.editingImage())
    return u"Invalid pinned document"_s;
  return std::nullopt;
}

/// Resolves `arguments` (without the program) as Turin's command line,
/// refused as one sent over the agent socket is. Any thread.
std::expected<CaptureRequest, CaptureRequestError> requestFor(const QStringList &arguments) {
  QCommandLineParser parser;
  configureCaptureCommandLine(parser);
  if (!parser.parse(QStringList{u"Turin"_s} + arguments))
    return std::unexpected(CaptureRequestError{parser.errorText()});
  auto request = resolveCaptureRequest(parser);
  if (request)
    if (const auto refused = refusal(*request))
      return std::unexpected(CaptureRequestError{*refused});
  return request;
}

/// The request a command line of this version sent. A field missing,
/// mistyped or unknown is refused, never defaulted, and so is a request no
/// command line makes (refusal()).
std::expected<CaptureRequest, QString> decodeRequest(const QJsonObject &json) {
  const auto unreadable = [](const QString &field) {
    return std::unexpected(u"Turin could not read the request's %1"_s.arg(field));
  };
  if (const auto unknown = unknownKey(
          json, {u"filePath"_s, u"clipboard"_s, u"editorWindow"_s, u"quickOutput"_s,
                 u"captureMode"_s, u"recordPicker"_s, u"handoffToken"_s, u"handoffMonitor"_s,
                 u"handoffDisplay"_s, u"pin"_s, u"pinDocument"_s}))
    return unreadable(unknown->isEmpty() ? u"unnamed field"_s : *unknown);
  CaptureRequest request;
  QString bad;
  const auto field = [&bad](const QJsonObject &from, const QString &key, auto &out,
                            auto... last) {
    if (bad.isEmpty() && !readField(from[key], out, last...))
      bad = key;
  };
  field(json, u"filePath"_s, request.filePath);
  field(json, u"clipboard"_s, request.clipboardInput);
  field(json, u"editorWindow"_s, request.editorWindowMode);
  field(json, u"quickOutput"_s, request.quickOutputMode, QuickOutputMode::CopyAndPreview);
  // File, the last mode, is the editor's own for an image: never asked for.
  field(json, u"captureMode"_s, request.captureMode, CaptureEditor::CaptureMode::Fullscreen);
  field(json, u"recordPicker"_s, request.recordPicker);
  field(json, u"handoffToken"_s, request.handoffToken);
  field(json, u"handoffMonitor"_s, request.handoffMonitor);
  field(json, u"handoffDisplay"_s, request.handoffDisplay);
  if (json.contains(u"pin"_s)) {
    const QJsonObject pin = json[u"pin"_s].toObject();
    CaptureRequest::Pin decoded{{}, PinLifetime::Timed};
    if (!json[u"pin"_s].isObject() || unknownKey(pin, {u"path"_s, u"lifetime"_s}))
      bad = u"pin"_s;
    field(pin, u"path"_s, decoded.path);
    field(pin, u"lifetime"_s, decoded.lifetime, PinLifetime::Persistent);
    request.pin = decoded;
  }
  if (json.contains(u"pinDocument"_s)) {
    QString document;
    field(json, u"pinDocument"_s, document);
    request.pinDocument = document;
  }
  if (!bad.isEmpty())
    return unreadable(bad);
  if (const auto refused = refusal(request))
    return std::unexpected(*refused);
  return request;
}

QJsonObject replyJson(int exitCode, const QString &error = {}) {
  QJsonObject json{{u"exitCode"_s, exitCode}};
  if (!error.isEmpty())
    json.insert(u"error"_s, error);
  return json;
}

constexpr int kConnectMs = 1000;
/// How long a command line waits for the app to act on its request: a
/// capture, or decoding a large image, takes a moment.
constexpr int kAnswerMs = 30000;
/// How long a command line waits for a Turin that is starting to listen.
constexpr int kStartMs = 15000;
/// Longer than any request; a longer line is refused unread.
constexpr qint64 kMaxMessageBytes = 64 * 1024;
/// How long becoming the resident app waits out another Turin clearing
/// the same stale agent lock.
constexpr int kLockMs = 500;
/// How long an image waits for the session it replaces to go, short of
/// kAnswerMs so the command line hears why.
constexpr int kReplaceMs = 20000;
/// How often closed editors are checked for workers still running.
constexpr int kReapMs = 100;

/// Hands what `launch` asks for to the resident Turin listening at
/// `socketPath`, or only asks whether one listens when it asks for nothing. Its exit code; none when
/// nothing listens there.
std::optional<int> forward(const QString &socketPath, const AppLaunch &launch) {
  QLocalSocket socket;
  socket.connectToServer(socketPath);
  if (!socket.waitForConnected(kConnectMs))
    return std::nullopt;
  QJsonObject message{{u"version"_s, QString::fromLatin1(TURIN_VERSION)}};
  if (launch.request)
    message.insert(u"request"_s, encodeRequest(*launch.request));
  if (!launch.video.isEmpty())
    message.insert(u"video"_s, QJsonArray::fromStringList(launch.video));
  socket.write(QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n');
  while (!socket.canReadLine()) {
    // The app may have acted on it, so this does not retry.
    if (!socket.waitForReadyRead(kAnswerMs)) {
      qCritical("Turin took the request but did not answer");
      return 1;
    }
  }
  const QJsonObject reply = QJsonDocument::fromJson(socket.readLine()).object();
  if (const QString error = reply[u"error"_s].toString(); !error.isEmpty())
    qCritical().noquote() << error;
  return reply[u"exitCode"_s].toInt(1);
}

/// forward(), once a Turin that is starting up listens.
std::optional<int> forwardOnceListening(const QString &socketPath, const AppLaunch &launch) {
  const QDeadlineTimer deadline(kStartMs);
  do {
    if (const auto answered = forward(socketPath, launch))
      return answered;
    QThread::msleep(50);
  } while (!deadline.hasExpired());
  return std::nullopt;
}

/// Starts this bundle as the resident app through LaunchServices, which
/// makes Turin.app, not the terminal that ran this, responsible for its
/// Screen Recording permission. False when this binary is not in an app
/// bundle or LaunchServices refused.
bool launchResidentApp() {
  NSURL *bundle = NSBundle.mainBundle.bundleURL;
  if (![bundle.pathExtension isEqualToString:@"app"])
    return false;
  NSWorkspaceOpenConfiguration *configuration = [NSWorkspaceOpenConfiguration configuration];
  configuration.arguments = @[ @"--agent" ];
  configuration.activates = NO;
  configuration.addsToRecentItems = NO;
  // This process is an instance of the app too: LaunchServices would only
  // bring it forward.
  configuration.createsNewApplicationInstance = YES;
  // The app finds the agent socket, its state and the test hooks where this
  // process does.
  NSDictionary<NSString *, NSString *> *inherited = NSProcessInfo.processInfo.environment;
  NSMutableDictionary<NSString *, NSString *> *environment = [NSMutableDictionary dictionary];
  for (NSString *name in inherited)
    if ([name hasPrefix:@"OMACAP_"] || [name isEqualToString:@"TURIN_THEME"])
      environment[name] = inherited[name];
  configuration.environment = environment;
  // The handler runs on another queue, and may outlive the wait.
  const auto launched = std::make_shared<std::atomic<bool>>(false);
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  [NSWorkspace.sharedWorkspace
      openApplicationAtURL:bundle
             configuration:configuration
         completionHandler:^(NSRunningApplication *application, NSError *error) {
           if (error)
             qWarning().noquote() << QString::fromNSString(error.localizedDescription);
           launched->store(application != nil);
           dispatch_semaphore_signal(done);
         }];
  dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, int64_t(10 * NSEC_PER_SEC)));
  return launched->load();
}

/// Takes the lock only the resident app holds. NoError once held;
/// LockFailedError while a live Turin holds it. QLockFile itself clears a
/// lock whose Turin has exited, behind its .rmlock and only once it can take
/// the holder's flock, so of Turins starting together after a crash exactly
/// one takes it, and none unlinks a lock another has just taken.
QLockFile::LockError takeAgentLock(QLockFile &lock) {
  // Never stale by age: the resident app runs for days. A holder that is no
  // longer running still makes it stale.
  lock.setStaleLockTime(0);
  return lock.tryLock(kLockMs) ? QLockFile::NoError : lock.error();
}

struct KeyCode {
  Qt::Key key;
  UInt32 code;
};
/// Function keys: a hotkey on one alone takes nothing from typing.
constexpr std::array kFunctionKeys{
    KeyCode{Qt::Key_F1, kVK_F1},   KeyCode{Qt::Key_F2, kVK_F2},   KeyCode{Qt::Key_F3, kVK_F3},
    KeyCode{Qt::Key_F4, kVK_F4},   KeyCode{Qt::Key_F5, kVK_F5},   KeyCode{Qt::Key_F6, kVK_F6},
    KeyCode{Qt::Key_F7, kVK_F7},   KeyCode{Qt::Key_F8, kVK_F8},   KeyCode{Qt::Key_F9, kVK_F9},
    KeyCode{Qt::Key_F10, kVK_F10}, KeyCode{Qt::Key_F11, kVK_F11}, KeyCode{Qt::Key_F12, kVK_F12},
    KeyCode{Qt::Key_F13, kVK_F13}, KeyCode{Qt::Key_F14, kVK_F14}, KeyCode{Qt::Key_F15, kVK_F15},
    KeyCode{Qt::Key_F16, kVK_F16}, KeyCode{Qt::Key_F17, kVK_F17}, KeyCode{Qt::Key_F18, kVK_F18},
    KeyCode{Qt::Key_F19, kVK_F19}, KeyCode{Qt::Key_F20, kVK_F20},
};
/// Where every other key sits on an ANSI keyboard: Carbon registers key
/// positions, not characters. A recorded ⇧ chord may name the shifted
/// character ($ for ⇧4), so those map to their key too.
constexpr std::array kKeyCodes{
    KeyCode{Qt::Key_A, kVK_ANSI_A}, KeyCode{Qt::Key_B, kVK_ANSI_B}, KeyCode{Qt::Key_C, kVK_ANSI_C},
    KeyCode{Qt::Key_D, kVK_ANSI_D}, KeyCode{Qt::Key_E, kVK_ANSI_E}, KeyCode{Qt::Key_F, kVK_ANSI_F},
    KeyCode{Qt::Key_G, kVK_ANSI_G}, KeyCode{Qt::Key_H, kVK_ANSI_H}, KeyCode{Qt::Key_I, kVK_ANSI_I},
    KeyCode{Qt::Key_J, kVK_ANSI_J}, KeyCode{Qt::Key_K, kVK_ANSI_K}, KeyCode{Qt::Key_L, kVK_ANSI_L},
    KeyCode{Qt::Key_M, kVK_ANSI_M}, KeyCode{Qt::Key_N, kVK_ANSI_N}, KeyCode{Qt::Key_O, kVK_ANSI_O},
    KeyCode{Qt::Key_P, kVK_ANSI_P}, KeyCode{Qt::Key_Q, kVK_ANSI_Q}, KeyCode{Qt::Key_R, kVK_ANSI_R},
    KeyCode{Qt::Key_S, kVK_ANSI_S}, KeyCode{Qt::Key_T, kVK_ANSI_T}, KeyCode{Qt::Key_U, kVK_ANSI_U},
    KeyCode{Qt::Key_V, kVK_ANSI_V}, KeyCode{Qt::Key_W, kVK_ANSI_W}, KeyCode{Qt::Key_X, kVK_ANSI_X},
    KeyCode{Qt::Key_Y, kVK_ANSI_Y}, KeyCode{Qt::Key_Z, kVK_ANSI_Z}, KeyCode{Qt::Key_0, kVK_ANSI_0},
    KeyCode{Qt::Key_1, kVK_ANSI_1}, KeyCode{Qt::Key_2, kVK_ANSI_2}, KeyCode{Qt::Key_3, kVK_ANSI_3},
    KeyCode{Qt::Key_4, kVK_ANSI_4}, KeyCode{Qt::Key_5, kVK_ANSI_5}, KeyCode{Qt::Key_6, kVK_ANSI_6},
    KeyCode{Qt::Key_7, kVK_ANSI_7}, KeyCode{Qt::Key_8, kVK_ANSI_8}, KeyCode{Qt::Key_9, kVK_ANSI_9},
    KeyCode{Qt::Key_ParenRight, kVK_ANSI_0}, KeyCode{Qt::Key_Exclam, kVK_ANSI_1},
    KeyCode{Qt::Key_At, kVK_ANSI_2}, KeyCode{Qt::Key_NumberSign, kVK_ANSI_3},
    KeyCode{Qt::Key_Dollar, kVK_ANSI_4}, KeyCode{Qt::Key_Percent, kVK_ANSI_5},
    KeyCode{Qt::Key_AsciiCircum, kVK_ANSI_6}, KeyCode{Qt::Key_Ampersand, kVK_ANSI_7},
    KeyCode{Qt::Key_Asterisk, kVK_ANSI_8}, KeyCode{Qt::Key_ParenLeft, kVK_ANSI_9},
    KeyCode{Qt::Key_Minus, kVK_ANSI_Minus}, KeyCode{Qt::Key_Underscore, kVK_ANSI_Minus},
    KeyCode{Qt::Key_Equal, kVK_ANSI_Equal}, KeyCode{Qt::Key_Plus, kVK_ANSI_Equal},
    KeyCode{Qt::Key_BracketLeft, kVK_ANSI_LeftBracket},
    KeyCode{Qt::Key_BraceLeft, kVK_ANSI_LeftBracket},
    KeyCode{Qt::Key_BracketRight, kVK_ANSI_RightBracket},
    KeyCode{Qt::Key_BraceRight, kVK_ANSI_RightBracket},
    KeyCode{Qt::Key_Backslash, kVK_ANSI_Backslash}, KeyCode{Qt::Key_Bar, kVK_ANSI_Backslash},
    KeyCode{Qt::Key_Semicolon, kVK_ANSI_Semicolon}, KeyCode{Qt::Key_Colon, kVK_ANSI_Semicolon},
    KeyCode{Qt::Key_Apostrophe, kVK_ANSI_Quote}, KeyCode{Qt::Key_QuoteDbl, kVK_ANSI_Quote},
    KeyCode{Qt::Key_Comma, kVK_ANSI_Comma}, KeyCode{Qt::Key_Less, kVK_ANSI_Comma},
    KeyCode{Qt::Key_Period, kVK_ANSI_Period}, KeyCode{Qt::Key_Greater, kVK_ANSI_Period},
    KeyCode{Qt::Key_Slash, kVK_ANSI_Slash}, KeyCode{Qt::Key_Question, kVK_ANSI_Slash},
    KeyCode{Qt::Key_QuoteLeft, kVK_ANSI_Grave}, KeyCode{Qt::Key_AsciiTilde, kVK_ANSI_Grave},
    KeyCode{Qt::Key_Space, kVK_Space}, KeyCode{Qt::Key_Return, kVK_Return},
    KeyCode{Qt::Key_Tab, kVK_Tab}, KeyCode{Qt::Key_Backspace, kVK_Delete},
    KeyCode{Qt::Key_Delete, kVK_ForwardDelete}, KeyCode{Qt::Key_Left, kVK_LeftArrow},
    KeyCode{Qt::Key_Right, kVK_RightArrow}, KeyCode{Qt::Key_Up, kVK_UpArrow},
    KeyCode{Qt::Key_Down, kVK_DownArrow}, KeyCode{Qt::Key_Home, kVK_Home},
    KeyCode{Qt::Key_End, kVK_End}, KeyCode{Qt::Key_PageUp, kVK_PageUp},
    KeyCode{Qt::Key_PageDown, kVK_PageDown},
};

/// A hotkey as Carbon registers it.
struct CarbonHotkey {
  UInt32 code;
  UInt32 modifiers;
};

/// `hotkey` for Carbon; none for several chords, a key with no position, or
/// one that would take ordinary typing (no modifier but ⇧, off the function
/// keys).
std::optional<CarbonHotkey> carbonHotkey(const QKeySequence &hotkey) {
  if (hotkey.count() != 1)
    return std::nullopt;
  const QKeyCombination chord = hotkey[0];
  const Qt::KeyboardModifiers modifiers = chord.keyboardModifiers();
  // Qt calls ⌘ Control and ⌃ Meta on macOS.
  UInt32 carbon = 0;
  if (modifiers & Qt::ControlModifier)
    carbon |= cmdKey;
  if (modifiers & Qt::MetaModifier)
    carbon |= controlKey;
  if (modifiers & Qt::AltModifier)
    carbon |= optionKey;
  if (modifiers & Qt::ShiftModifier)
    carbon |= shiftKey;
  const auto find = [key = chord.key()](const auto &table) {
    const auto found = std::ranges::find(table, key, &KeyCode::key);
    return found != table.end() ? std::optional(found->code) : std::nullopt;
  };
  if (const auto function = find(kFunctionKeys))
    return CarbonHotkey{*function, carbon};
  const auto code = find(kKeyCodes);
  if (!code || (carbon & ~UInt32(shiftKey)) == 0)
    return std::nullopt;
  return CarbonHotkey{*code, carbon};
}

/// A shortcut registered with Carbon, so that it works in whichever app is
/// in front. Any number of them: each has its own handler, which leaves the
/// others' presses alone. GUI thread.
class GlobalHotkey {
public:
  /// `pressed` runs inside Carbon's event dispatch, on the GUI thread.
  explicit GlobalHotkey(std::function<void()> pressed) : pressed_(std::move(pressed)) {
    const EventTypeSpec spec{kEventClassKeyboard, kEventHotKeyPressed};
    if (InstallApplicationEventHandler(&GlobalHotkey::onEvent, 1, &spec, this, &handler_) != noErr) {
      handler_ = nullptr;
      qWarning("Could not listen for a shortcut");
    }
  }
  ~GlobalHotkey() {
    if (registered_)
      UnregisterEventHotKey(registered_);
    if (handler_)
      RemoveEventHandler(handler_);
  }
  GlobalHotkey(const GlobalHotkey &) = delete;
  GlobalHotkey &operator=(const GlobalHotkey &) = delete;

  /// Registers `hotkey` instead of the current one, or nothing for an empty
  /// one. False, keeping the current one, when Carbon cannot have it: a
  /// chord it has no key for, or one another app holds. Exclusive, so a
  /// chord another app has is refused rather than shared with it.
  bool set(const QKeySequence &hotkey) {
    if (hotkey == current_)
      return true;
    EventHotKeyRef replacement = nullptr;
    // Never the same twice in this process: every handler hears every press,
    // and tells its own by the id.
    static UInt32 serial = 0;
    const UInt32 id = ++serial;
    if (!hotkey.isEmpty()) {
      const auto carbon = carbonHotkey(hotkey);
      // Registered beside the current one first, so a refusal leaves it.
      if (!carbon || !handler_ ||
          RegisterEventHotKey(carbon->code, carbon->modifiers, EventHotKeyID{kSignature, id},
                              GetApplicationEventTarget(), kEventHotKeyExclusive,
                              &replacement) != noErr)
        return false;
    }
    if (registered_)
      UnregisterEventHotKey(registered_);
    registered_ = replacement;
    registeredId_ = replacement ? id : 0;
    current_ = hotkey;
    return true;
  }

  /// What is registered; empty for nothing.
  [[nodiscard]] QKeySequence current() const { return current_; }

private:
  static OSStatus onEvent(EventHandlerCallRef, EventRef event, void *context) {
    auto *self = static_cast<GlobalHotkey *>(context);
    EventHotKeyID id{};
    if (GetEventParameter(event, kEventParamDirectObject, typeEventHotKeyID, nullptr, sizeof(id),
                          nullptr, &id) != noErr ||
        id.signature != kSignature || id.id != self->registeredId_ || self->registeredId_ == 0)
      return eventNotHandledErr;
    self->pressed_();
    return noErr;
  }

  /// 'OmCp', spelled out: a multi-character literal is a warning.
  static constexpr OSType kSignature = (OSType('O') << 24) | (OSType('m') << 16) |
                                       (OSType('C') << 8) | OSType('p');
  std::function<void()> pressed_;
  EventHandlerRef handler_ = nullptr;
  EventHotKeyRef registered_ = nullptr;
  UInt32 registeredId_ = 0;
  QKeySequence current_;
};

/// What a worker made ready for a session.
struct Prepared {
  CaptureData capture;
  /// An image's edits, restored from the log beside it.
  OperationLog log;
  /// The image's file; empty for a capture or the clipboard.
  QString filePath;
  /// The pinned document the image edits, held (the lock is shared) before
  /// the session it replaces is asked to go; null for none.
  std::shared_ptr<PinSnapshotFile> pinDocument;
  /// A quick capture, copied or saved already: nothing to show.
  bool done = false;
};
using Preparation = std::expected<Prepared, CaptureRequestError>;

/// The display under the pointer for `request`: its pixels and windows for
/// the picker, or, for a quick full-screen copy or save, that output made
/// unless `cancelled` by then. Any thread.
Preparation captureScreen(const CaptureRequest &request, const std::atomic<bool> &cancelled) {
  Prepared prepared;
  CaptureData &capture = prepared.capture;
  QString error;
  // A full-screen copy or save needs no picker, so no window list either.
  const bool instantOutput = request.captureMode == CaptureEditor::CaptureMode::Fullscreen &&
                             request.quickOutputMode != QuickOutputMode::None &&
                             request.quickOutputMode != QuickOutputMode::CopyAndPreview;
  if (!probeFocusedMonitor(capture.monitor, error) ||
      !captureMonitorPixels(capture.monitor, capture, !instantOutput, error))
    return std::unexpected(CaptureRequestError{u"Screenshot failed: %1"_s.arg(error), 1});
  if (!instantOutput)
    return prepared;
  const QSize native(qRound(capture.previewSize.width() * capture.monitor.scale),
                     qRound(capture.previewSize.height() * capture.monitor.scale));
  const QImage output = capture.monitor.scale <= 1.0 || capture.source.size() == native
                            ? capture.source
                            : renderCapture(capture, QRectF(QPointF(), capture.previewSize), {},
                                            CaptureLook::plain());
  // A newer request superseded this one: the clipboard, the recents and the
  // screenshots folder are no longer this capture's to write.
  if (!quickOutput(output, request.quickOutputMode, error, capture.previewSize,
                   [&cancelled] { return cancelled.load(); }))
    return std::unexpected(CaptureRequestError{error, 1});
  prepared.done = true;
  return prepared;
}

/// The image `request` edits, with the edits its log restores and the
/// pinned document it returns them to. Any thread.
Preparation loadImage(const CaptureRequest &request) {
  Prepared prepared;
  // Held here, while the session this replaces is still open: a document
  // that is gone leaves that session as it is.
  if (request.pinDocument) {
    prepared.pinDocument = std::make_shared<PinSnapshotFile>(*request.pinDocument);
    if (!prepared.pinDocument->isLocked())
      return std::unexpected(CaptureRequestError{u"Could not retain the pinned document"_s, 1});
  }
  QString error;
  QImage image;
  if (request.clipboardInput) {
    if (!loadClipboardImage(image, error))
      return std::unexpected(
          CaptureRequestError{u"Could not load clipboard image: %1"_s.arg(error), 1});
  } else {
    prepared.filePath = QUrl(request.filePath).toLocalFile();
    if (prepared.filePath.isEmpty())
      prepared.filePath = request.filePath;
    image = loadImageFile(prepared.filePath, error);
    if (image.isNull())
      return std::unexpected(CaptureRequestError{error, 1});
    const QString sidecar = operationLogPath(prepared.filePath);
    if (QFile::exists(sidecar) && !loadOperationLog(sidecar, prepared.log, error))
      return std::unexpected(
          CaptureRequestError{u"Could not restore operation log: %1"_s.arg(error), 1});
  }
  describeFileCapture(prepared.capture, std::move(image), prepared.log);
  // Both, so the editor finds the very twin of two monitors sharing a name.
  prepared.capture.monitor.name = request.handoffMonitor;
  prepared.capture.monitor.displayId = request.handoffDisplay;
  return prepared;
}

/// Whether W between the editors goes ahead, decided once: by the GUI thread
/// saying so, or by the worker that launched it (installLauncher()) giving
/// up on waiting. A no, said or timed out, is the handoff's cancellation:
/// nothing replaces the editor handing off, which stays open.
struct HandoffAnswer {
  std::mutex mutex;
  std::condition_variable said;
  std::optional<bool> ready;

  /// Decides `value` unless it is decided already. Whether `value` is the
  /// answer: a yes after the worker gave up is not.
  bool say(bool value) {
    {
      const std::scoped_lock lock(mutex);
      if (ready)
        return *ready == value;
      ready = value;
    }
    said.notify_all();
    return true;
  }

  /// The answer; no, decided so, once `timeout` passes first.
  bool wait(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex);
    if (!said.wait_for(lock, timeout, [this] { return ready.has_value(); }))
      ready = false;
    return *ready;
  }
};

/// A Completion that tells `answer` whether the request is under way, and
/// says no once its last copy goes unheard: a request the host drops without
/// an outcome, or never routes, leaves no worker waiting.
Completion answering(std::shared_ptr<HandoffAnswer> answer) {
  struct Unheard {
    explicit Unheard(std::shared_ptr<HandoffAnswer> to) : answer(std::move(to)) {}
    ~Unheard() { answer->say(false); }
    Unheard(const Unheard &) = delete;
    Unheard &operator=(const Unheard &) = delete;
    std::shared_ptr<HandoffAnswer> answer;
  };
  return [unheard = std::make_shared<Unheard>(std::move(answer))](const Outcome &outcome) {
    unheard->answer->say(outcome.has_value());
  };
}

/// The first time an app reads text, macOS prepares its models for that app,
/// which takes over half a minute; after that a screenshot takes a tenth of a
/// second. Each version of macOS starts over. So it is done here, before the
/// user first asks for text, at a low priority and in a process of its own:
/// what the models take in memory goes with it.
void warmTextRecognitionOnce() {
  const QString state = platformStateRoot();
  if (state.isEmpty())
    return;
  const QString marker = QDir(state).filePath(u"omacap/text-recognition-ready"_s);
  const QByteArray system =
      QString::fromNSString(NSProcessInfo.processInfo.operatingSystemVersionString).toUtf8();
  if (QFile file(marker); file.open(QIODevice::ReadOnly) && file.readAll() == system)
    return;
  NSTask *task = [[NSTask alloc] init];
  task.executableURL = NSBundle.mainBundle.executableURL;
  task.arguments = @[ @"--warm-text-recognition" ];
  NSMutableDictionary<NSString *, NSString *> *environment =
      [NSProcessInfo.processInfo.environment mutableCopy];
  environment[@"QT_QPA_PLATFORM"] = @"offscreen"; // It shows nothing.
  task.environment = environment;
  task.qualityOfService = NSQualityOfServiceUtility;
  task.terminationHandler = ^(NSTask *ended) {
    // Tried again next launch otherwise.
    if (ended.terminationStatus != 0)
      return;
    QDir().mkpath(QFileInfo(marker).absolutePath());
    if (QSaveFile file(marker); file.open(QIODevice::WriteOnly) && file.write(system) > 0)
      file.commit();
  };
  if (NSError *error = nil; ![task launchAndReturnError:&error]) {
    qWarning().noquote() << "Could not prepare text recognition:"
                         << QString::fromNSString(error.localizedDescription);
    return;
  }
  // It goes with the app, which an update may be about to replace.
  QObject::connect(qApp, &QCoreApplication::aboutToQuit, qApp, [task] { [task terminate]; });
}

/// Only that pin goes when the desktop refuses it, where Linux ends its
/// pin's process.
void refusePin(QWidget &refused) {
  refused.close();
  refused.deleteLater();
}

/// The resident app. Everything that asks for a capture, an editor or a pin
/// ends up in route(), which keeps to one capture or editor session at a
/// time as Linux's instance lock does. GUI thread.
class AppHost final : public QObject {
public:
  explicit AppHost(QString socketPath);
  ~AppHost() override;
  AppHost(const AppHost &) = delete;
  AppHost &operator=(const AppHost &) = delete;

  /// Listens on the agent socket, then sets the app up: the theme, the menu
  /// bar item, the hotkey. False when the socket cannot be listened on.
  /// Holding the agent lock, so nothing else listens there.
  bool start();
  /// Acts on `request`, telling `done` what became of it once that is known.
  /// A pin opens beside whatever is up, at once. A capture closes the
  /// session that is up or on its way instead of starting, which is how the
  /// hotkey toggles the picker. An image replaces the session once it has
  /// loaded and its pinned document is held, so one that cannot be opened
  /// leaves the open editor as it is, which goes as Escape closes it,
  /// keeping its edits. A quick capture a newer request supersedes writes
  /// nothing. `handoff`, for W between the editors, is what the editor
  /// handing off waits on: it hears yes only once its replacement is built,
  /// and closes for it; a handoff it stopped waiting for opens nothing.
  void route(const CaptureRequest &request, Completion done = {},
             std::shared_ptr<HandoffAnswer> handoff = {});
  /// Acts on AppLaunch::video. What becomes of it, the user sees.
  void routeVideo(const QStringList &arguments);

protected:
  bool eventFilter(QObject *watched, QEvent *event) override;

private:
  struct Session {
    QPointer<CaptureEditor> editor;
    /// The editor while it is this session's, which its destroyed signal
    /// is told by.
    const QObject *identity = nullptr;
    /// Outlives the editor's session (overlay-surface.hpp); null for a
    /// windowed one.
    std::unique_ptr<OverlaySurface> overlay;
    bool windowed = false;
    /// The pinned document the editor edits; empty for none.
    QString pinDocument;
  };
  /// An editor made but not yet shown: on its overlay unless windowed.
  /// Shown by present(), or let go by discard().
  struct Built {
    CaptureEditor *editor = nullptr;
    std::unique_ptr<OverlaySurface> overlay;
    bool windowed = false;
    /// The pinned document it edits; empty for none.
    QString pinDocument;
    /// The image file it opened and the handoff token that came with it: a
    /// private handoff file is removed once the editor shows.
    QString filePath;
    QString handoffToken;
  };
  using Building = std::expected<Built, CaptureRequestError>;
  /// The session asked for next: a worker prepares it, then it waits for
  /// the open one to go.
  struct Pending {
    CaptureRequest request;
    Completion done;
    /// Which worker's answer is this request's.
    quint64 serial = 0;
    /// Set once the request is dropped, so its worker writes no quick output.
    std::shared_ptr<std::atomic<bool>> cancelled;
    /// What the editor handing off waits on; null for anything but W.
    std::shared_ptr<HandoffAnswer> handoff;
    std::optional<Prepared> prepared;
    /// W's replacement, once the editor handing off heard yes: it shows when
    /// that editor has closed, and nothing but quitting drops it.
    std::optional<Built> committed;
  };

  void routeArguments(const QStringList &arguments);
  /// Opens an image in the editor, or a video in the video editor.
  void openFile(const QString &path);
  void prepare(const CaptureRequest &request, Completion done,
               std::shared_ptr<HandoffAnswer> handoff);
  void onPrepared(quint64 serial, Preparation preparation);
  void commitHandoff(Prepared prepared);
  void presentPending();
  void supersede();
  void dropPending(const Outcome &outcome);
  Outcome openPicker(const CaptureRequest &request, CaptureData capture);
  Building buildEditor(const CaptureRequest &request, Prepared prepared);
  Building attach(CaptureEditor *editor, QScreen *screen, bool windowed);
  Outcome present(Building building);
  void discard(Built built);
  void retire(CaptureEditor *editor);
  void reapRetired();
  void endSession();
  Outcome openPin(const CaptureRequest::Pin &pin);
  /// Keeps `pin` among the open ones; null, as for a pin that could not open,
  /// is none.
  QWidget *keepPin(QWidget *pin);
  void installLauncher();
  void quitOnSignals();
  void watchDisplays();
  void serve(QLocalSocket *client);
  void answer(const QByteArray &line, const std::function<void(const QJsonObject &)> &reply);
  bool changeHotkey(Hotkey which, const QKeySequence &chosen);
  GlobalHotkey &registered(Hotkey which) { return which == Hotkey::Capture ? capture_ : record_; }
  void quit();

  QString socketPath_;
  QLocalServer server_;
  Session session_;
  std::optional<Pending> pending_;
  quint64 serial_ = 0;
  /// Gives up on an image whose session to replace will not go: a failed
  /// dismissal leaves an editor open.
  QTimer replaceDeadline_;
  /// Closed editors, deleted once their workers are done (reapRetired()).
  QList<QPointer<CaptureEditor>> retired_;
  QTimer reaper_;
  QList<QPointer<QWidget>> pins_;
  QDeadlineTimer restartDeadline_;
  bool quitting_ = false;
  /// SIGINT and SIGTERM, handled on their own serial queue.
  dispatch_queue_t signalQueue_ = nil;
  std::vector<dispatch_source_t> signalSources_;
  // Both leave Carbon's dispatch before capturing: the picker may run a while.
  GlobalHotkey capture_{[this] {
    static_cast<void>(QMetaObject::invokeMethod(
        this, [this] { routeArguments({}); }, Qt::QueuedConnection));
  }};
  GlobalHotkey record_{[this] {
    static_cast<void>(QMetaObject::invokeMethod(
        this, [this] { routeVideo({u"--record"_s}); }, Qt::QueuedConnection));
  }};
  /// Declared last, so it goes first: turin-video completes what it records
  /// while the rest of the app still stands.
  VideoHost video_;
};

AppHost::AppHost(QString socketPath) : socketPath_(std::move(socketPath)) {
  replaceDeadline_.setSingleShot(true);
  replaceDeadline_.setInterval(kReplaceMs);
  connect(&replaceDeadline_, &QTimer::timeout, this, [this] {
    if (pending_ && pending_->prepared && session_.editor)
      dropPending(fail(u"The open editor did not close, so Turin did not replace it"_s));
  });
  reaper_.setInterval(kReapMs);
  connect(&reaper_, &QTimer::timeout, this, [this] { reapRetired(); });
}

AppHost::~AppHost() {
  // Nothing may launch into a host that is going, or post to it.
  setTurinLauncher({});
  for (const dispatch_source_t &source : signalSources_)
    dispatch_source_cancel(source);
  if (signalQueue_)
    dispatch_sync(signalQueue_, ^{});
  for (const int number : {SIGINT, SIGTERM})
    ::signal(number, SIG_DFL);
  quitting_ = true;
  // Heard, so a worker waiting on it (a handoff) or writing for it (a quick
  // capture) lets it go, and a command line waiting on it hears why, before
  // the server and its sockets go.
  dropPending(std::unexpected(CaptureRequestError{u"Turin is quitting"_s, 1}));
  reaper_.stop();
  // While the application is still up: editors and pins drain their workers
  // as they go, and the overlay hands the keyboard back.
  delete session_.editor.data();
  for (const QPointer<CaptureEditor> &editor : std::as_const(retired_))
    delete editor.data();
  for (const QPointer<QWidget> &pin : std::as_const(pins_))
    delete pin.data();
}

bool AppHost::start() {
  // The agent lock is held: a socket file left here belongs to no one.
  QLocalServer::removeServer(socketPath_);
  server_.setSocketOptions(QLocalServer::UserAccessOption);
  if (!server_.listen(socketPath_)) {
    qCritical().noquote() << u"Could not listen on %1: %2"_s.arg(socketPath_, server_.errorString());
    return false;
  }
  connect(&server_, &QLocalServer::newConnection, this, [this] {
    while (QLocalSocket *client = server_.nextPendingConnection())
      serve(client);
  });

  QApplication::setQuitOnLastWindowClosed(false);
  startMacThemeBridge();
  setInDock(false);
  installLauncher();
  quitOnSignals();
  // Handoffs and pins a Turin that did not quit cleanly left behind. Both
  // keep anything younger than a day, and pins anything still locked.
  static_cast<void>(QtConcurrent::run([] {
    pruneEditorHandoffs();
    prunePinnedSnapshots();
  }));
  warmTextRecognitionOnce();
  watchDisplays();

  for (const Hotkey which : {Hotkey::Capture, Hotkey::Record}) {
    const QKeySequence hotkey = savedHotkey(which);
    if (registered(which).set(hotkey))
      continue;
    const QString shown = hotkey.toString(QKeySequence::NativeText);
    qWarning().noquote() << u"Could not register the shortcut %1"_s.arg(shown);
    sendCaptureNotification(u"Turin could not take %1, which another app may hold. Choose "
                            u"another shortcut from Turin's menu."_s.arg(shown));
  }
  installMenuBar(
      MenuBarActions{
          .onCapture = [this] { routeArguments({}); },
          .onRecord = [this] { routeVideo({u"--record"_s}); },
          .onEditClipboard = [this] { routeArguments({u"--clipboard"_s}); },
          .onOpenFile = [this](const QString &path) { openFile(path); },
          .onOpenOnboarding = [] { showOnboardingWindow([] { prewarmScreenCapture(); }); },
          .onHotkeyChanged = [this](Hotkey which, const QKeySequence &chosen) {
            return changeHotkey(which, chosen);
          },
          .canRestart = [this] {
            // A closed editor may still be writing. A superseded quick capture
            // can also outlive its request on the global worker pool.
            // turin-video is part of what an update replaces.
            return !quitting_ && !session_.editor && !pending_ && retired_.isEmpty() &&
                   !video_.busy() &&
                   std::ranges::none_of(pins_, [](const auto &pin) { return !pin.isNull(); }) &&
                   QThreadPool::globalInstance()->activeThreadCount() == 0 &&
                   std::ranges::none_of(QApplication::topLevelWidgets(), &QWidget::isVisible);
          },
          .setRestarting = [this](bool restarting) {
            // If AppKit cancels termination, don't lock out every future capture.
            restartDeadline_.setRemainingTime(restarting ? 30'000 : 0);
          },
          .onQuit = [this] { quit(); },
      },
      capture_.current(), record_.current());
  connect(&video_, &VideoHost::recordingChanged, this, &showRecording);
  // Finder's open requests reach the application object, and a closed
  // editor's deletion reaches its editor.
  qApp->installEventFilter(this);
  return true;
}

bool AppHost::eventFilter(QObject *watched, QEvent *event) {
  // Open With in Finder, an image dropped on the app, `open -a Turin a.png`.
  if (event->type() == QEvent::FileOpen && watched == qApp) {
    const auto *open = static_cast<QFileOpenEvent *>(event);
    openFile(open->file().isEmpty() ? open->url().toLocalFile() : open->file());
    return true;
  }
  // The session's editor closed (WA_DeleteOnClose): it is hidden, and goes
  // once its workers are done rather than waiting for them here.
  if (event->type() == QEvent::DeferredDelete && watched == session_.identity) {
    retire(session_.editor);
    return true;
  }
  return QObject::eventFilter(watched, event);
}

void AppHost::installLauncher() {
  // What shared code launches (a saved preview, a pin, the editor from a
  // pin, W between the editors) comes back here. The arguments resolve on
  // the launching thread, often a worker; the request runs on this one.
  setTurinLauncher([host = QPointer<AppHost>(this)](const QStringList &arguments) {
    // The picker's Record, with no turin-video running to take it.
    if (arguments.value(0) == u"--record-request"_s) {
      QObject *application = QCoreApplication::instance();
      return application && QMetaObject::invokeMethod(
                                application,
                                [host, arguments] {
                                  if (host)
                                    host->routeVideo(arguments);
                                },
                                Qt::QueuedConnection);
    }
    auto request = requestFor(arguments);
    if (!request) {
      qWarning().noquote() << request.error().message;
      return false;
    }
    // W between the editors, from the worker of the editor handing off,
    // which closes once this returns true: it returns once the replacement
    // is built (commitHandoff()), so one that cannot open leaves that
    // editor, and its edits, as they are. Given up on, it never opens.
    const auto handoff = !request->handoffToken.isEmpty() && !QThread::isMainThread()
                             ? std::make_shared<HandoffAnswer>()
                             : nullptr;
    QObject *application = QCoreApplication::instance();
    Completion done = handoff ? answering(handoff) : Completion();
    if (!application ||
        !QMetaObject::invokeMethod(
            application,
            [host, request = *std::move(request), done = std::move(done), handoff] {
              if (host)
                host->route(request, done, handoff);
            },
            Qt::QueuedConnection))
      return false;
    return !handoff || handoff->wait(std::chrono::milliseconds(kAnswerMs));
  });
}

void AppHost::quitOnSignals() {
  // Ctrl+C on `Turin --agent`, or a kill, quits as the menu does, so the
  // socket goes with the app. A serial queue, so the destructor can wait out
  // a handler in flight.
  signalQueue_ = dispatch_queue_create("dev.omacap.signals", DISPATCH_QUEUE_SERIAL);
  AppHost *host = this;
  for (const int number : {SIGINT, SIGTERM}) {
    // Delivered to the source instead.
    ::signal(number, SIG_IGN);
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL,
                                                      uintptr_t(number), 0, signalQueue_);
    dispatch_source_set_event_handler(source, ^{
      static_cast<void>(
          QMetaObject::invokeMethod(host, [host] { host->quit(); }, Qt::QueuedConnection));
    });
    dispatch_resume(source);
    signalSources_.push_back(source);
  }
}

void AppHost::watchDisplays() {
  // The capture path is warmed for the displays as they are now
  // (screen-permission.hpp).
  prewarmScreenCapture();
  const auto prewarm = [] { prewarmScreenCapture(); };
  const auto watch = [this, prewarm](QScreen *screen) {
    connect(screen, &QScreen::geometryChanged, this, prewarm);
  };
  for (QScreen *screen : QGuiApplication::screens())
    watch(screen);
  connect(qApp, &QGuiApplication::screenAdded, this, [watch, prewarm](QScreen *screen) {
    watch(screen);
    prewarm();
  });
  connect(qApp, &QGuiApplication::screenRemoved, this, prewarm);
  connect(qApp, &QGuiApplication::primaryScreenChanged, this, prewarm);
}

void AppHost::serve(QLocalSocket *client) {
  connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
  const auto reading = std::make_shared<QMetaObject::Connection>();
  *reading = connect(client, &QLocalSocket::readyRead, this, [this, client, reading] {
    // Bounded before anything is parsed, however the bytes arrived.
    const QByteArray head = client->peek(kMaxMessageBytes + 1);
    const qsizetype end = head.indexOf('\n');
    if (end < 0 && head.size() <= kMaxMessageBytes)
      return;
    // One request per connection.
    disconnect(*reading);
    const auto reply = [client = QPointer(client)](const QJsonObject &json) {
      if (!client)
        return;
      client->write(QJsonDocument(json).toJson(QJsonDocument::Compact) + '\n');
      // Written now rather than by the event loop: a reply as Turin quits
      // ("Turin is quitting") would otherwise go unsent with the socket,
      // which closing aborts.
      client->flush();
      if (client->bytesToWrite() > 0)
        client->waitForBytesWritten(200);
      client->disconnectFromServer();
    };
    if (end < 0)
      return reply(replyJson(2, u"The request is longer tha Turin reads"_s));
    answer(client->read(end + 1), reply);
  });
}

void AppHost::answer(const QByteArray &line,
                     const std::function<void(const QJsonObject &)> &reply) {
  QJsonParseError parsed{};
  const QJsonDocument document = QJsonDocument::fromJson(line, &parsed);
  const QJsonObject message = document.object();
  const QJsonValue version = message[u"version"_s];
  if (parsed.error != QJsonParseError::NoError || !document.isObject() || !version.isString())
    return reply(replyJson(2, u"Turin could not read the request"_s));
  // After an update, the command line may be newer than the app still
  // running: their requests need not agree.
  if (version.toString() != QLatin1StringView(TURIN_VERSION))
    return reply(replyJson(
        1, u"Turin %1 is running; quit it from the menu bar to use Turin %2"_s.arg(
               QLatin1StringView(TURIN_VERSION), version.toString())));
  if (unknownKey(message, {u"version"_s, u"request"_s, u"video"_s}))
    return reply(replyJson(2, u"Turin could not read the request"_s));
  if (message.contains(u"video"_s)) {
    QStringList arguments;
    for (const QJsonValue &argument : message[u"video"_s].toArray())
      arguments.append(argument.toString());
    if (arguments.isEmpty() || message.contains(u"request"_s))
      return reply(replyJson(2, u"Turin could not read the request"_s));
    routeVideo(arguments);
    return reply(replyJson(0));
  }
  if (!message.contains(u"request"_s))
    return reply(replyJson(0));
  if (!message[u"request"_s].isObject())
    return reply(replyJson(2, u"Turin could not read the request"_s));
  const auto request = decodeRequest(message[u"request"_s].toObject());
  if (!request)
    return reply(replyJson(2, request.error()));
  route(*request, [reply](const Outcome &outcome) {
    reply(outcome ? replyJson(0) : replyJson(outcome.error().exitCode, outcome.error().message));
  });
}

void AppHost::routeArguments(const QStringList &arguments) {
  const auto request = requestFor(arguments);
  if (!request) {
    static_cast<void>(fail(request.error().message, request.error().exitCode));
    return;
  }
  route(*request);
}

void AppHost::openFile(const QString &path) {
  if (const QString video = videoArgument({path}); !video.isEmpty())
    routeVideo({video});
  else
    routeArguments({u"--file"_s, path});
}

void AppHost::routeVideo(const QStringList &arguments) {
  if (quitting_ || !restartDeadline_.hasExpired())
    return;
  dismissLoginOffer();
  if (arguments.value(0) == u"--record"_s)
    video_.recordKey([this] { routeArguments({u"--record-picker"_s}); });
  else
    video_.run(arguments);
}

void AppHost::route(const CaptureRequest &request, Completion done,
                    std::shared_ptr<HandoffAnswer> handoff) {
  if (quitting_ || !restartDeadline_.hasExpired())
    return complete(done, std::unexpected(CaptureRequestError{u"Turin is quitting"_s, 1}));
  // A Finder open can arrive before AppKit finishes launching.
  dismissLoginOffer();
  if (request.pin)
    return complete(done, openPin(*request.pin));
  // W between the editors is under way: the editor handing off heard yes
  // and is closing, and its replacement shows once it has. Only a moment.
  if (pending_ && pending_->committed)
    return complete(done, fail(u"Turin is switching editors; try again"_s));
  if (!request.editingImage()) {
    if (session_.editor || pending_) {
      supersede();
      if (session_.editor)
        session_.editor->dismiss();
      return complete(done, {});
    }
    return prepare(request, std::move(done), {});
  }
  if (request.pinDocument) {
    if (!PinSnapshotFile::isOwnedPath(*request.pinDocument))
      return complete(done, fail(u"Invalid pinned document"_s));
    // A pin's Edit while its editor is open: that editor comes forward. The
    // pin's file does not have the edits it has not yet returned. A handoff
    // between the editors, which carries them, replaces it.
    if (request.handoffToken.isEmpty() && session_.editor &&
        QFileInfo(*request.pinDocument).absoluteFilePath() == session_.pinDocument) {
      if (session_.windowed)
        activateApp();
      session_.editor->raise();
      session_.editor->activateWindow();
      return complete(done, {});
    }
  }
  supersede();
  prepare(request, std::move(done), std::move(handoff));
}

void AppHost::prepare(const CaptureRequest &request, Completion done,
                      std::shared_ptr<HandoffAnswer> handoff) {
  // Without it macOS hands over the wallpaper instead of the screen. The
  // test capture source needs none.
  if (!request.editingImage() && !hasScreenCapturePermission() &&
      qEnvironmentVariableIsEmpty("OMACAP_TEST_CAPTURE")) {
    showOnboardingWindow([] { prewarmScreenCapture(); });
    return complete(
        done, std::unexpected(CaptureRequestError{u"Turin needs the Screen Recording "
                                                  u"permission: allow it in the window that "
                                                  u"opened"_s,
                                                  1}));
  }
  const quint64 serial = ++serial_;
  const auto cancelled = std::make_shared<std::atomic<bool>>(false);
  pending_ = Pending{.request = request,
                     .done = std::move(done),
                     .serial = serial,
                     .cancelled = cancelled,
                     .handoff = std::move(handoff)};
  // Off this thread: ScreenCaptureKit may take seconds, and so may a large
  // image, while the menu bar and the hotkey stay live.
  static_cast<void>(
      QtConcurrent::run([request, cancelled] {
        return request.editingImage() ? loadImage(request) : captureScreen(request, *cancelled);
      }).then(this, [this, serial](Preparation preparation) {
        onPrepared(serial, std::move(preparation));
      }));
}

void AppHost::onPrepared(quint64 serial, Preparation preparation) {
  // Superseded meanwhile; its requester has heard.
  if (!pending_ || pending_->serial != serial)
    return;
  if (!preparation)
    return dropPending(fail(preparation.error().message, preparation.error().exitCode));
  if (preparation->done)
    return dropPending({});
  if (pending_->handoff)
    return commitHandoff(*std::move(preparation));
  pending_->prepared = *std::move(preparation);
  if (!session_.editor)
    return presentPending();
  // Up once the open session has gone (endSession()), its edits kept.
  session_.editor->dismiss();
  replaceDeadline_.start();
}

void AppHost::commitHandoff(Prepared prepared) {
  // Built, on its overlay, before the editor handing off hears yes: one
  // that cannot be leaves that editor open, and the no it hears enables it.
  Building built = buildEditor(pending_->request, std::move(prepared));
  if (!built)
    return dropPending(std::unexpected(built.error()));
  // That editor gave up waiting and carries on: this never replaces it.
  if (!pending_->handoff->say(true)) {
    discard(*std::move(built));
    return dropPending(std::unexpected(
        CaptureRequestError{u"The editor stopped waiting for its replacement"_s, 1}));
  }
  // Heard: the editor handing off is the session this replaces, and closes
  // itself (endSession() then shows this).
  pending_->done = {};
  pending_->committed = *std::move(built);
  if (!session_.editor)
    presentPending();
}

void AppHost::presentPending() {
  replaceDeadline_.stop();
  Pending pending = *std::exchange(pending_, std::nullopt);
  const Outcome shown =
      pending.committed ? present(*std::move(pending.committed))
      : pending.request.editingImage()
          ? present(buildEditor(pending.request, *std::move(pending.prepared)))
          : openPicker(pending.request, std::move(pending.prepared->capture));
  complete(pending.done, shown);
}

void AppHost::supersede() {
  if (!pending_)
    return;
  // A capture cancelled by a newer request ends as on Linux, where a second
  // capture dismisses the first; an image that never opened is a failure.
  dropPending(pending_->request.editingImage()
                  ? Outcome(std::unexpected(CaptureRequestError{
                        u"Turin was asked for something else before the image opened"_s, 1}))
                  : Outcome());
}

void AppHost::dropPending(const Outcome &outcome) {
  replaceDeadline_.stop();
  if (auto pending = std::exchange(pending_, std::nullopt)) {
    pending->cancelled->store(true);
    if (pending->committed)
      discard(*std::move(pending->committed));
    complete(pending->done, outcome);
  }
}

Outcome AppHost::openPicker(const CaptureRequest &request, CaptureData capture) {
  qInfo().noquote() << u"Captured %1 with %2 selectable windows"_s.arg(capture.monitor.name)
                           .arg(capture.windows.size());
  QScreen *screen = screenFor(capture.monitor);
  auto *editor = new CaptureEditor(std::move(capture), request.captureMode,
                                   request.quickOutputMode, {}, nullptr, request.editorWindowMode);
  if (request.recordPicker)
    editor->setRecordMode(true);
  return present(attach(editor, screen, false));
}

AppHost::Building AppHost::buildEditor(const CaptureRequest &request, Prepared prepared) {
  const std::shared_ptr<PinSnapshotFile> pinDocument = std::move(prepared.pinDocument);
  const QString filePath = prepared.filePath;
  qInfo().noquote() << u"Opened %1 for annotation (%2x%3)"_s
                           .arg(filePath.isEmpty() ? u"clipboard image"_s : filePath)
                           .arg(prepared.capture.source.width())
                           .arg(prepared.capture.source.height());
  const QSize preview = prepared.capture.previewSize;
  QScreen *screen = screenFor(prepared.capture.monitor);
  auto *editor = new CaptureEditor(std::move(prepared.capture), CaptureEditor::CaptureMode::File,
                                   request.quickOutputMode, std::move(prepared.log));
  editor->setPinDocument(pinDocument);
  // --editor, or the config's [editor] mode, as on Linux: W hands an image
  // between the two.
  if (request.editorWindowMode) {
    editor->setWindowedPresentation(true);
    editor->setWindowedBackdropOpaque(loadEditorWindowBackdropOpaque(defaultConfigPath()));
    editor->setWindowTitle(filePath.isEmpty()
                               ? u"Turin"_s
                               : u"Turin %1"_s.arg(QFileInfo(filePath).fileName()));
    // Hug what is being annotated: a handed-off capture keeps its whole
    // monitor underneath its selection.
    const QSizeF selection = editor->currentSelection().size();
    const QSize hugged = selection.isEmpty() ? preview : selection.toSize();
    const int legendHeight =
        hotkeyLegendAnchoredSize(editorHotkeyEntries(), std::max(392, hugged.width() + 100))
            .height();
    const QRect available = screen->availableGeometry();
    editor->setMinimumSize(640, 420);
    editor->resize(editorWindowSize(hugged, available.size(), legendHeight));
    editor->setScreen(screen);
    editor->move(available.center() - editor->rect().center());
  }
  Building built = attach(editor, screen, request.editorWindowMode);
  if (built) {
    built->pinDocument = pinDocument ? pinDocument->path() : QString();
    built->filePath = filePath;
    built->handoffToken = request.handoffToken;
  }
  return built;
}

AppHost::Building AppHost::attach(CaptureEditor *editor, QScreen *screen, bool windowed) {
  // Closing hides it and ends the session; the host deletes it once its
  // workers are done (eventFilter()).
  editor->setAttribute(Qt::WA_DeleteOnClose);
  editor->setPreviewOpener([this](const QImage &card) {
    return keepPin(openPendingPin(card, PinLifetime::Timed, refusePin));
  });
  Built built{.editor = editor, .windowed = windowed};
  if (!windowed) {
    editor->setScreen(screen);
    editor->setGeometry(screen->geometry());
    built.overlay = OverlaySurface::attach(*editor, screen);
    if (!built.overlay) {
      delete editor;
      return fail(u"Could not create the capture overlay"_s);
    }
    editor->setOverlaySurface(built.overlay.get());
  }
  return built;
}

Outcome AppHost::present(Building building) {
  if (!building)
    return std::unexpected(building.error());
  Built &built = *building;
  CaptureEditor *editor = built.editor;
  session_ = Session{.editor = editor,
                     .identity = editor,
                     .overlay = std::move(built.overlay),
                     .windowed = built.windowed,
                     .pinDocument = built.pinDocument};
  // Deleted while still the session's: the host is going.
  connect(editor, &QObject::destroyed, this, [this, editor] {
    if (session_.identity == editor)
      endSession();
  });
  if (built.windowed)
    setInDock(true);
  editor->show();
  if (built.windowed) {
    // A menu bar app is not in front: bring the window to the user.
    activateApp();
    editor->raise();
    editor->activateWindow();
  }
  editor->setFocus(Qt::ActiveWindowFocusReason);
  // Private handoff files are ours once the editor holds source and log.
  if (!built.filePath.isEmpty())
    static_cast<void>(QtConcurrent::run([file = built.filePath, token = built.handoffToken] {
      static_cast<void>(removeEditorHandoff(file, token));
    }));
  return {};
}

void AppHost::discard(Built built) {
  // Its overlay first, as a closed session's goes before its editor.
  built.editor->setOverlaySurface(nullptr);
  built.overlay.reset();
  retired_.append(built.editor);
  reapRetired();
}

void AppHost::retire(CaptureEditor *editor) {
  retired_.append(editor);
  endSession();
  reapRetired();
}

void AppHost::reapRetired() {
  // Deleted only once idle, so ~CaptureEditor never waits on this thread.
  QList<CaptureEditor *> idle;
  retired_.removeIf([&idle](const QPointer<CaptureEditor> &editor) {
    if (editor && !editor->workersIdle())
      return false;
    if (editor)
      idle.append(editor);
    return true;
  });
  qDeleteAll(idle);
  if (retired_.isEmpty())
    reaper_.stop();
  else if (!reaper_.isActive())
    reaper_.start();
}

void AppHost::endSession() {
  // Goes at the end, after the next session is up: the overlay gives the
  // keyboard back to the app it took it from only when nothing of Turin's
  // took it over, and an overlay replacing it gives it back instead.
  if (session_.editor)
    session_.editor->setOverlaySurface(nullptr);
  const std::unique_ptr<OverlaySurface> overlay = std::move(session_.overlay);
  session_ = {};
  if (quitting_)
    return;
  setInDock(false);
  if (pending_ && (pending_->prepared || pending_->committed))
    presentPending();
}

QWidget *AppHost::keepPin(QWidget *pin) {
  pins_.removeIf([](const QPointer<QWidget> &open) { return open.isNull(); });
  if (pin) {
    pin->setAttribute(Qt::WA_DeleteOnClose);
    pins_.append(pin);
  }
  return pin;
}

Outcome AppHost::openPin(const CaptureRequest::Pin &pin) {
  if (!keepPin(openPinnedCapture(pin.path, pin.lifetime, refusePin)))
    return fail(u"Could not open the pinned image %1"_s.arg(pin.path));
  return {};
}

bool AppHost::changeHotkey(Hotkey which, const QKeySequence &chosen) {
  if (!registered(which).set(chosen))
    return false;
  saveHotkey(which, chosen);
  return true;
}

void AppHost::quit() {
  quitting_ = true;
  dropPending(std::unexpected(CaptureRequestError{u"Turin is quitting"_s, 1}));
  // The host's destructor closes what is open once the event loop is done.
  QCoreApplication::quit();
}

/// Something screenshot-like: a window with a title bar and some text.
QImage selfCheckSource() {
  QImage source(640, 400, QImage::Format_ARGB32_Premultiplied);
  QPainter painter(&source);
  QLinearGradient sky(0, 0, 0, source.height());
  sky.setColorAt(0, QColor(0x1e, 0x3a, 0x5f));
  sky.setColorAt(1, QColor(0x0b, 0x13, 0x20));
  painter.fillRect(source.rect(), sky);
  painter.fillRect(QRect(40, 40, 560, 320), QColor(0xf4, 0xf1, 0xea));
  painter.fillRect(QRect(40, 40, 560, 36), QColor(0x2b, 0x2d, 0x31));
  painter.setPen(QColor(0x22, 0x22, 0x22));
  painter.setFont(annotationTextFont(5, TextFont::InterDisplay));
  painter.drawText(QRect(64, 100, 512, 40), Qt::AlignLeft, QStringLiteral("Turin self-check"));
  return source;
}
} // namespace

int runApp(const AppLaunch &launch) {
  // Refused as the resident app refuses it over the socket, so a command
  // line hears the same whether it forwards or becomes that app.
  if (launch.request)
    if (const auto refused = refusal(*launch.request)) {
      qCritical().noquote() << *refused;
      return 2;
    }
  const QString runtime = turinRuntimeDir();
  if (runtime.isEmpty()) {
    // The socket and the lock would be in a different place for every
    // working directory.
    if (const QString override = qEnvironmentVariable("OMACAP_RUNTIME_DIR");
        !override.isEmpty() && !QDir::isAbsolutePath(override))
      qCritical("OMACAP_RUNTIME_DIR must be an absolute path, not %s", qUtf8Printable(override));
    else
      qCritical("Could not create Turin's private runtime directory");
    return 1;
  }
  const QString socketPath = QDir(runtime).filePath(u"agent.sock"_s);
  if (const auto answered = forward(socketPath, launch)) {
    if (!launch.request && launch.video.isEmpty())
      qInfo("Turin is already running");
    return *answered;
  }
  if (!launch.resident) {
    // Never the resident app itself: from a terminal, macOS would hold the
    // terminal responsible for Screen Recording.
    if (!launchResidentApp()) {
      qCritical("Could not start Turin.app through LaunchServices; open Turin.app, or run "
                "Turin --agent");
      return 1;
    }
    if (const auto answered = forwardOnceListening(socketPath, launch))
      return *answered;
    qCritical("Turin.app started but did not answer");
    return 1;
  }

  QLockFile lock(QDir(runtime).filePath(u"agent.lock"_s));
  if (const QLockFile::LockError locked = takeAgentLock(lock); locked != QLockFile::NoError) {
    if (locked == QLockFile::LockFailedError) {
      // Another Turin is becoming the resident app: it takes the request
      // once it listens.
      if (const auto answered = forwardOnceListening(socketPath, launch))
        return *answered;
    }
    qCritical("Could not become the resident Turin: %s is held or unusable",
              qUtf8Printable(lock.fileName()));
    return 1;
  }
  AppHost host(socketPath);
  if (!host.start())
    return 1;
  if (launch.request)
    host.route(*launch.request);
  if (!launch.video.isEmpty())
    host.routeVideo(launch.video);
  return QApplication::exec();
}

int runTextWarmup() {
  QImage page(640, 120, QImage::Format_RGB32);
  page.fill(Qt::white);
  {
    QPainter painter(&page);
    painter.setPen(Qt::black);
    painter.setFont(annotationTextFont(8, TextFont::InterDisplay));
    painter.drawText(page.rect(), Qt::AlignCenter, u"Turin reads text"_s);
  }
  QString error;
  if (!recognizeText(page, error).isEmpty())
    return 0;
  qCritical().noquote() << error;
  return 1;
}

int runSelfCheck(const QString &path) {
  const auto fail = [&path](const QString &reason) {
    qCritical().noquote() << QStringLiteral("self-check failed (%1): %2").arg(path, reason);
    return 1;
  };
  CaptureData capture;
  capture.source = selfCheckSource();
  capture.previewSize = capture.source.size();
  capture.monitor.geometry = QRect(QPoint(), capture.previewSize);

  Annotation label;
  label.kind = Annotation::Kind::Text;
  label.id = 1;
  label.start = QPointF(70, 300);
  label.text = QStringLiteral("Neucha, bundled");
  label.color = QColor(0xe0, 0x3e, 0x52);
  label.size = 5;
  label.textFont = TextFont::Neucha;
  Annotation arrow;
  arrow.kind = Annotation::Kind::Arrow;
  arrow.id = 2;
  arrow.start = QPointF(420, 330);
  arrow.end = QPointF(540, 250);
  arrow.color = label.color;
  arrow.size = 6;
  const QVector<Annotation> annotations{label, arrow};
  CaptureLook look;
  look.backdrop = BackgroundStyle::Aurora;

  const QRectF selection(QPointF(), capture.previewSize);
  const QImage rendered = renderCapture(capture, selection, annotations, look);
  const CaptureLayout layout =
      captureLayout(selection.size(), annotations, CanvasBoundaryMode::Framed, look);
  if (rendered.size() != layout.canvas.size().toSize())
    return fail(QStringLiteral("rendered %1x%2, the layout is %3x%4")
                    .arg(rendered.width())
                    .arg(rendered.height())
                    .arg(layout.canvas.width())
                    .arg(layout.canvas.height()));
  QString error;
  if (!savePngFile(rendered, path, error))
    return fail(error);

  const QImage written = QImageReader(path).read();
  if (written.size() != rendered.size())
    return fail(QStringLiteral("the PNG did not read back at %1x%2")
                    .arg(rendered.width())
                    .arg(rendered.height()));
  if (written.convertToFormat(QImage::Format_ARGB32) !=
      rendered.convertToFormat(QImage::Format_ARGB32))
    return fail(QStringLiteral("the PNG's pixels differ from the render"));
  // The card's centre, clear of the layers, is the screenshot's own pixel.
  const QPoint centre = selection.center().toPoint();
  if (std::ranges::any_of(annotations, [&](const Annotation &layer) {
        return annotationPaintedBounds(layer).contains(centre);
      }))
    return fail(QStringLiteral("a layer covers the card's centre"));
  const QPoint inCard = centre - layout.canvas.topLeft().toPoint();
  if (written.pixel(inCard) != capture.source.pixel(centre))
    return fail(QStringLiteral("the card is not where the layout puts it: %1 at %2,%3, "
                               "the screenshot has %4")
                    .arg(QColor::fromRgba(written.pixel(inCard)).name(QColor::HexArgb))
                    .arg(inCard.x())
                    .arg(inCard.y())
                    .arg(QColor::fromRgba(capture.source.pixel(centre)).name(QColor::HexArgb)));

  QTextStream(stdout) << QStringLiteral("self-check: wrote %1 (%2x%3)\n")
                             .arg(path)
                             .arg(written.width())
                             .arg(written.height());
  return 0;
}
