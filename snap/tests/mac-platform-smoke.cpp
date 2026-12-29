#include "mac-platform-smoke.hpp"

#include "backdrop-assets.hpp"
#include "capture-request.hpp"
#include "capture.hpp"
#include "cli-path.hpp"
#include "editor.hpp"
#include "output-config.hpp"
#include "platform-traits.hpp"
#include "png.hpp"
#include "video-ipc.h"

#include <QApplication>
#include <QBuffer>
#include <QCommandLineParser>
#include <QDir>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QImageReader>
#include <QPainter>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>
#include <QtEnvironmentVariables>
#include <QtTest/QTest>
#include <QUrl>

#include <ImageIO/ImageIO.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <future>
#include <tuple>
#include <utility>

static_assert(kPlatformRecord && !kPlatformScrollCapture);
static_assert(kPlatformWindowModifier == Qt::ControlModifier);

namespace {
bool checkKeyText(QString &error) {
  const std::pair<QString, QString> cases[] = {
      {QStringLiteral("Ctrl+Shift+S"), QStringLiteral(u"⌘⇧S")},
      {QStringLiteral("Redo · Ctrl+Shift+Z / Ctrl+Y"), QStringLiteral(u"Redo · ⌘⇧Z / ⌘Y")},
      {QStringLiteral("Close · X / Super+W / Esc"), QStringLiteral(u"Close · X / ⌘W / Esc")},
      {QStringLiteral("Alt+wheel smoothing"), QStringLiteral(u"⌥wheel smoothing")},
      {QStringLiteral("Ctrl+0 fits"), QStringLiteral(u"⌘0 fits")},
      {QStringLiteral("Cut out a band · Ctrl inserts"), QStringLiteral(u"Cut out a band · ⌘ inserts")},
      {QStringLiteral("Shift snaps 45°"), QStringLiteral(u"⇧ snaps 45°")},
      {QStringLiteral("Alternate · Shifted · Supersize · noCtrl+X"),
       QStringLiteral("Alternate · Shifted · Supersize · noCtrl+X")},
      {QString(), QString()},
  };
  for (const auto &[text, expected] : cases) {
    if (const QString shown = platformKeyText(text); shown != expected) {
      error = QStringLiteral("platformKeyText(\"%1\") is \"%2\", expected \"%3\"")
                  .arg(text, shown, expected);
      return false;
    }
  }
  return true;
}

bool checkPaths(QString &error) {
  const QString state = qEnvironmentVariable("OMACAP_STATE_DIR");
  const QString runtime = qEnvironmentVariable("OMACAP_RUNTIME_DIR");
  if (state.isEmpty() || runtime.isEmpty()) {
    error = QStringLiteral("OMACAP_STATE_DIR and OMACAP_RUNTIME_DIR must be set");
    return false;
  }
  if (platformStateRoot() != state || platformConfigRoot() != state ||
      defaultConfigPath() != state + QStringLiteral("/omacap/omacap.conf")) {
    error = QStringLiteral("State or config ignores OMACAP_STATE_DIR: %1, %2")
                .arg(platformStateRoot(), defaultConfigPath());
    return false;
  }
  // mac-main.cpp saved the plain look before any suite ran.
  if (!QFileInfo::exists(state + QStringLiteral("/omacap/capture.ini"))) {
    error = QStringLiteral("The remembered look is not under the state root");
    return false;
  }

  // Unset, state and config go to Application Support, never Preferences.
  // Only paths are computed here; nothing is created.
  {
    qunsetenv("OMACAP_STATE_DIR");
    const auto restore = qScopeGuard([&state] { qputenv("OMACAP_STATE_DIR", state.toUtf8()); });
    const QString support = QDir::homePath() + QStringLiteral("/Library/Application Support");
    if (platformStateRoot() != support ||
        defaultConfigPath() != support + QStringLiteral("/omacap/omacap.conf")) {
      error = QStringLiteral("Default state or config is not in Application Support: %1, %2")
                  .arg(platformStateRoot(), defaultConfigPath());
      return false;
    }
  }

  const auto privateDirectory = [](const QString &path) {
    const QFileInfo info(path);
    return info.isDir() &&
           info.permissions() == (QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                  QFileDevice::ExeOwner | QFileDevice::ReadUser |
                                  QFileDevice::WriteUser | QFileDevice::ExeUser);
  };
  if (turinRuntimeDir() != runtime || !privateDirectory(runtime)) {
    error = QStringLiteral("The runtime directory is not the private OMACAP_RUNTIME_DIR: %1")
                .arg(turinRuntimeDir());
    return false;
  }
  const QString snap = secureRuntimeDirectory();
  if (snap != QDir(runtime).filePath(QStringLiteral("snap")) || !privateDirectory(snap)) {
    error = QStringLiteral("Screenshot working files are not private under the runtime "
                           "directory: %1")
                .arg(snap);
    return false;
  }
  return true;
}

/// The runtime directory fails closed: a symlink in its place, or at the
/// app's own directory above the default one, is refused rather than written
/// through, as is a relative override; a missing or loose one ends up 0700.
bool checkRuntimeDirectorySafety(QString &error) {
  const QString runtime = qEnvironmentVariable("OMACAP_RUNTIME_DIR");
  const auto restore = qScopeGuard([&runtime] { qputenv("OMACAP_RUNTIME_DIR", runtime.toUtf8()); });
  QTemporaryDir scratch;
  if (!scratch.isValid()) {
    error = QStringLiteral("No temporary directory for the runtime checks");
    return false;
  }
  // A real directory (not a link to one), mode exactly 0700.
  const auto privateDirectory = [](const QString &path) {
    struct stat info{};
    return ::lstat(QFile::encodeName(path).constData(), &info) == 0 && S_ISDIR(info.st_mode) &&
           (info.st_mode & 07777) == S_IRWXU;
  };

  const QString target = scratch.filePath(QStringLiteral("elsewhere"));
  const QString link = scratch.filePath(QStringLiteral("linked"));
  if (!QDir().mkpath(target) || !QFile::link(target, link)) {
    error = QStringLiteral("Could not set up the symlinked runtime directory");
    return false;
  }
  qputenv("OMACAP_RUNTIME_DIR", link.toUtf8());
  if (const QString shown = turinRuntimeDir(); !shown.isEmpty()) {
    error = QStringLiteral("A symlinked runtime directory was accepted: %1").arg(shown);
    return false;
  }
  // Nor may the refusal turn into the working directory's "snap".
  const bool relativeBefore = QFileInfo::exists(QStringLiteral("snap"));
  if (!secureRuntimeDirectory().isEmpty() ||
      QFileInfo::exists(QDir(target).filePath(QStringLiteral("snap"))) ||
      QFileInfo::exists(QStringLiteral("snap")) != relativeBefore) {
    error = QStringLiteral("Screenshot working files went through a refused runtime directory");
    return false;
  }

  const QString missing = scratch.filePath(QStringLiteral("missing/run"));
  qputenv("OMACAP_RUNTIME_DIR", missing.toUtf8());
  if (turinRuntimeDir() != missing || !privateDirectory(missing) ||
      !privateDirectory(scratch.filePath(QStringLiteral("missing")))) {
    error = QStringLiteral("A missing runtime directory was not created 0700: %1")
                .arg(turinRuntimeDir());
    return false;
  }

  const QString loose = scratch.filePath(QStringLiteral("loose"));
  if (!QDir().mkpath(loose) ||
      !QFile::setPermissions(loose, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                        QFileDevice::ExeOwner | QFileDevice::ReadGroup |
                                        QFileDevice::ExeGroup | QFileDevice::ReadOther |
                                        QFileDevice::ExeOther)) {
    error = QStringLiteral("Could not set up the loose runtime directory");
    return false;
  }
  qputenv("OMACAP_RUNTIME_DIR", loose.toUtf8());
  if (turinRuntimeDir() != loose || !privateDirectory(loose)) {
    error = QStringLiteral("A 0755 runtime directory was not tightened to 0700");
    return false;
  }

  // Relative, the agent's lock and socket would land in whatever directory
  // each Turin was started from.
  const QString relative = QStringLiteral("turin-relative-runtime-check/run");
  const bool relativeExisted = QFileInfo::exists(relative);
  qputenv("OMACAP_RUNTIME_DIR", relative.toUtf8());
  if (const QString shown = turinRuntimeDir(); !shown.isEmpty() ||
      !secureRuntimeDirectory().isEmpty() || QFileInfo::exists(relative) != relativeExisted) {
    error = QStringLiteral("A relative runtime directory was accepted: %1").arg(shown);
    return false;
  }

  // The default directory under Caches: its omacap and run are both ours.
  const QString caches = scratch.filePath(QStringLiteral("Caches"));
  const QString ours = QDir(caches).filePath(QStringLiteral("omacap"));
  if (const QString made = runtimeDirUnder(caches);
      made != QDir(ours).filePath(QStringLiteral("run")) || !privateDirectory(ours) ||
      !privateDirectory(made)) {
    error = QStringLiteral("The default runtime directory was not made private: %1").arg(made);
    return false;
  }
  const QString linkedCaches = scratch.filePath(QStringLiteral("LinkedCaches"));
  const QString elsewhere = scratch.filePath(QStringLiteral("elsewhere-turin"));
  const QString linkedRun = scratch.filePath(QStringLiteral("RunLinkedCaches"));
  if (!QDir().mkpath(linkedCaches) || !QDir().mkpath(elsewhere) ||
      !QFile::link(elsewhere, QDir(linkedCaches).filePath(QStringLiteral("omacap"))) ||
      !QDir().mkpath(QDir(linkedRun).filePath(QStringLiteral("omacap"))) ||
      !QFile::link(elsewhere, QDir(linkedRun).filePath(QStringLiteral("omacap/run")))) {
    error = QStringLiteral("Could not set up the linked Caches directories");
    return false;
  }
  if (const QString made = runtimeDirUnder(linkedCaches);
      !made.isEmpty() || QFileInfo::exists(QDir(elsewhere).filePath(QStringLiteral("run")))) {
    error = QStringLiteral("A symlinked omacap directory under Caches was written through: %1")
                .arg(made);
    return false;
  }
  if (const QString made = runtimeDirUnder(linkedRun); !made.isEmpty()) {
    error = QStringLiteral("A symlinked run directory under Caches was accepted: %1").arg(made);
    return false;
  }
  return true;
}

/// Status hints read as macOS writes them, but what is interpolated into
/// them (a window title naming a file here) stays as it is.
bool checkStatusKeyText(QString &error) {
  const QString title = QStringLiteral("Alt+notes.png · Ctrl+Shift+S draft");
  CaptureData capture;
  capture.monitor.geometry = QRect(0, 0, 800, 600);
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#6480a0")));
  capture.previewSize = QSize(800, 600);
  capture.windows = {{{300, 150, 300, 300}, QStringLiteral("1"), title, QStringLiteral("preview")}};

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Window);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  QApplication::processEvents();
  QEnterEvent enter({60, 300}, {60, 300}, editor.mapToGlobal(QPoint(60, 300)));
  QApplication::sendEvent(&editor, &enter);
  QTest::keyClick(&editor, Qt::Key_Right, kPlatformWindowModifier);
  QApplication::processEvents();
  const QString wanted = title + QStringLiteral(u" · ⌘Arrows choose · Enter captures");
  if (editor.statusForTest() != wanted) {
    error = QStringLiteral("Window status is \"%1\", expected \"%2\"")
                .arg(editor.statusForTest(), wanted);
    return false;
  }
  return true;
}

/// What resolveCaptureRequest() makes of `arguments`: empty when it accepts
/// them, else the refusal.
QString refusal(const QStringList &arguments) {
  QCommandLineParser parser;
  configureCaptureCommandLine(parser);
  if (!parser.parse(QStringList{QStringLiteral("Turin")} + arguments))
    return parser.errorText();
  const auto request = resolveCaptureRequest(parser);
  return request ? QString() : request.error().message;
}

bool checkRefusals(QString &error) {
  for (const QStringList &arguments :
       {QStringList{QStringLiteral("--scroll")}, QStringList{QStringLiteral("scroll")},
        // A pin is no way around it.
        QStringList{QStringLiteral("--pin"), QStringLiteral("foo.png"),
                    QStringLiteral("--scroll")}}) {
    if (const QString refused = refusal(arguments);
        !refused.contains(QStringLiteral("not available on this platform"))) {
      error =
          QStringLiteral("macOS did not refuse \"%1\" as unavailable: %2")
              .arg(arguments.join(u' '), refused.isEmpty() ? QStringLiteral("accepted") : refused);
      return false;
    }
  }
  for (const QStringList &arguments :
       {QStringList{}, QStringList{QStringLiteral("--capture-region")},
        QStringList{QStringLiteral("fullscreen"), QStringLiteral("--copy")},
        QStringList{QStringLiteral("--record-picker")},
        QStringList{QStringLiteral("--pin"), QStringLiteral("foo.png")}}) {
    if (const QString refused = refusal(arguments); !refused.isEmpty()) {
      error = QStringLiteral("macOS refused \"%1\": %2").arg(arguments.join(u' '), refused);
      return false;
    }
  }
  return true;
}

/// Sends an Objective-C message from C++: `send<long>(board, "changeCount")`.
template <typename Result = id, typename... Arguments>
Result send(id receiver, const char *selector, Arguments... arguments) {
  return reinterpret_cast<Result (*)(id, SEL, Arguments...)>(objc_msgSend)(
      receiver, sel_registerName(selector), arguments...);
}

id objcClass(const char *name) { return reinterpret_cast<id>(objc_getClass(name)); }

/// Drains what the Objective-C calls in its scope autoreleased.
class AutoreleasePool {
public:
  AutoreleasePool() : pool_(send(send(objcClass("NSAutoreleasePool"), "alloc"), "init")) {}
  ~AutoreleasePool() { send<void>(pool_, "drain"); }
  AutoreleasePool(const AutoreleasePool &) = delete;
  AutoreleasePool &operator=(const AutoreleasePool &) = delete;

private:
  id pool_;
};

/// Runs `work` on Qt's worker pool and waits, as the editor's copies, OCR
/// and wallpaper lookup run.
template <typename Work> auto onWorker(Work work) {
  return QtConcurrent::run(std::move(work)).result();
}

/// Opaque, every pixel distinct, so a swapped channel or flipped row shows.
QImage pixelFixture(QColor tint) {
  QImage image(37, 23, QImage::Format_RGB32);
  for (int y = 0; y < image.height(); ++y)
    for (int x = 0; x < image.width(); ++x)
      image.setPixel(x, y, qRgb((x * 7 + tint.red()) % 256, (y * 11 + tint.green()) % 256,
                                ((x + y) * 3 + tint.blue()) % 256));
  return image;
}

bool samePixels(const QImage &a, const QImage &b) {
  if (a.size() != b.size())
    return false;
  for (int y = 0; y < a.height(); ++y)
    for (int x = 0; x < a.width(); ++x)
      if (a.pixel(x, y) != b.pixel(x, y))
        return false;
  return true;
}

/// `picture` encoded by ImageIO as `type`, a UTI such as `public.tiff`,
/// with its colour space's profile.
QByteArray encodeWithImageIO(CGImageRef picture, CFStringRef type) {
  CFMutableDataRef data = CFDataCreateMutable(nullptr, 0);
  CGImageDestinationRef destination = CGImageDestinationCreateWithData(data, type, 1, nullptr);
  bool encoded = false;
  if (destination && picture) {
    CGImageDestinationAddImage(destination, picture, nullptr);
    encoded = CGImageDestinationFinalize(destination);
  }
  if (destination)
    CFRelease(destination);
  const QByteArray bytes = encoded ? QByteArray::fromCFData(data) : QByteArray();
  CFRelease(data);
  return bytes;
}

QByteArray encodeWithImageIO(const QImage &image, CFStringRef type) {
  CGImageRef picture = image.convertToFormat(QImage::Format_RGB32).toCGImage();
  const QByteArray bytes = encodeWithImageIO(picture, type);
  if (picture)
    CGImageRelease(picture);
  return bytes;
}

/// A `side` px square PNG tagged Display P3, every pixel holding `p3`'s
/// numbers as they are.
QByteArray displayP3Png(int side, QColor p3) {
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
  CGContextRef context =
      CGBitmapContextCreate(nullptr, side, side, 8, 0, space, kCGImageAlphaNoneSkipLast);
  CGColorSpaceRelease(space);
  if (!context)
    return {};
  auto *pixels = static_cast<uchar *>(CGBitmapContextGetData(context));
  const size_t stride = CGBitmapContextGetBytesPerRow(context);
  for (int y = 0; y < side; ++y)
    for (int x = 0; x < side; ++x) {
      uchar *pixel = pixels + size_t(y) * stride + size_t(x) * 4;
      pixel[0] = uchar(p3.red());
      pixel[1] = uchar(p3.green());
      pixel[2] = uchar(p3.blue());
      pixel[3] = 255;
    }
  CGImageRef picture = CGBitmapContextCreateImage(context);
  CGContextRelease(context);
  const QByteArray png = encodeWithImageIO(picture, CFSTR("public.png"));
  if (picture)
    CGImageRelease(picture);
  return png;
}

/// `p3`'s numbers in Display P3 as sRGB ones, as ColorSync matches them.
QColor displayP3InSrgb(QColor p3) {
  CGColorSpaceRef from = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
  CGColorSpaceRef to = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  const CGFloat components[] = {p3.redF(), p3.greenF(), p3.blueF(), 1};
  CGColorRef color = CGColorCreate(from, components);
  CGColorRef matched =
      CGColorCreateCopyByMatchingToColorSpace(to, kCGRenderingIntentDefault, color, nullptr);
  const CGFloat *rgb = CGColorGetComponents(matched);
  const auto unit = [](CGFloat value) { return float(std::clamp<CGFloat>(value, 0, 1)); };
  const QColor srgb = QColor::fromRgbF(unit(rgb[0]), unit(rgb[1]), unit(rgb[2]));
  CGColorRelease(matched);
  CGColorRelease(color);
  CGColorSpaceRelease(to);
  CGColorSpaceRelease(from);
  return srgb;
}

/// The largest difference between two colours in any channel, 0–255.
int channelDistance(QColor a, QColor b) {
  return std::max({std::abs(a.red() - b.red()), std::abs(a.green() - b.green()),
                   std::abs(a.blue() - b.blue())});
}

/// The colour profile ImageIO finds in the picture at `path`, by name.
/// Qt's JPEG reader does not report one.
QString colorProfile(const QString &path) {
  CFURLRef url = QUrl::fromLocalFile(path).toCFURL();
  CGImageSourceRef source = CGImageSourceCreateWithURL(url, nullptr);
  CFRelease(url);
  if (!source)
    return {};
  CFDictionaryRef properties = CGImageSourceCopyPropertiesAtIndex(source, 0, nullptr);
  CFRelease(source);
  if (!properties)
    return {};
  const auto name =
      static_cast<CFStringRef>(CFDictionaryGetValue(properties, kCGImagePropertyProfileName));
  const QString profile = name ? QString::fromCFString(name) : QString();
  CFRelease(properties);
  return profile;
}

/// Copies and pastes from a worker through a private pasteboard named by
/// $OMACAP_PASTEBOARD: PNG and text round-trip exactly, a copied PNG file
/// goes over byte for byte, TIFF decodes, and a copied image file wins over
/// the icon Finder puts beside it. The user's clipboard never changes.
bool checkClipboard(QString &error) {
  AutoreleasePool pool;
  id pasteboardClass = objcClass("NSPasteboard");
  const long generalBefore = send<long>(send(pasteboardClass, "generalPasteboard"), "changeCount");
  id board = send(pasteboardClass, "pasteboardWithUniqueName");
  qputenv("OMACAP_PASTEBOARD", QString::fromNSString(send<NSString *>(board, "name")).toUtf8());
  const auto release = qScopeGuard([board] {
    qunsetenv("OMACAP_PASTEBOARD");
    send<void>(board, "releaseGlobally");
  });
  const auto put = [board](const QByteArray &bytes, const QString &type) {
    return send<BOOL>(board, "setData:forType:", bytes.toNSData(), type.toNSString());
  };

  const QImage picture = pixelFixture(QColor(10, 200, 90));
  const auto [pngCopied, pngPasted, pngError] = onWorker([picture] {
    QString failure;
    QImage pasted;
    const bool copied =
        copyImageToClipboard(picture, failure) && loadClipboardImage(pasted, failure);
    return std::tuple{copied, pasted, failure};
  });
  if (!pngCopied || !samePixels(pngPasted, picture)) {
    error = QStringLiteral("A copied image did not paste back unchanged: %1").arg(pngError);
    return false;
  }
  const QByteArray onBoard =
      QByteArray::fromNSData(
          send<NSData *>(board, "dataForType:", QStringLiteral("public.png").toNSString()));
  if (!onBoard.startsWith("\x89PNG")) {
    error = QStringLiteral("The clipboard does not hold the image as public.png");
    return false;
  }

  QTemporaryDir scratch;
  const QString pngPath = scratch.filePath(QStringLiteral("copied.png"));
  QFile pngFile(pngPath);
  const QByteArray pngBytes = onBoard + QByteArrayLiteral("trailing bytes only a copy keeps");
  if (!scratch.isValid() || !pngFile.open(QIODevice::WriteOnly) ||
      pngFile.write(pngBytes) != pngBytes.size()) {
    error = QStringLiteral("Could not write the PNG file fixture");
    return false;
  }
  pngFile.close();
  if (const QString failure = onWorker([pngPath] {
        QString copyError;
        return copyPngFileToClipboard(pngPath, copyError) ? QString() : copyError;
      });
      !failure.isEmpty() ||
      QByteArray::fromNSData(
          send<NSData *>(board, "dataForType:", QStringLiteral("public.png").toNSString())) !=
          pngBytes) {
    error = QStringLiteral("A PNG file did not reach the clipboard byte for byte: %1").arg(failure);
    return false;
  }

  const QString text = QStringLiteral(u"Grüße, 文字 ✓\nsecond line");
  if (const QString failure = onWorker([text] {
        QString copyError;
        return copyTextToClipboard(text, copyError) ? QString() : copyError;
      });
      !failure.isEmpty() ||
      QString::fromNSString(send<NSString *>(board, "stringForType:",
                                 QStringLiteral("public.utf8-plain-text").toNSString())) != text) {
    error = QStringLiteral("Copied text did not paste back unchanged: %1").arg(failure);
    return false;
  }
  const auto paste = [] {
    return onWorker([] {
      QImage pasted;
      QString failure;
      return std::pair{loadClipboardImage(pasted, failure) ? pasted : QImage(), failure};
    });
  };
  if (const auto [pasted, failure] = paste();
      !pasted.isNull() || failure != QStringLiteral("Clipboard does not contain an image")) {
    error = QStringLiteral("Text on the clipboard was taken for an image: %1").arg(failure);
    return false;
  }

  const QImage tiffPicture = pixelFixture(QColor(160, 20, 240));
  send<long>(board, "clearContents");
  if (!put(encodeWithImageIO(tiffPicture, CFSTR("public.tiff")), QStringLiteral("public.tiff"))) {
    error = QStringLiteral("Could not put the TIFF fixture on the private pasteboard");
    return false;
  }
  if (const auto [pasted, failure] = paste(); !samePixels(pasted, tiffPicture)) {
    error = QStringLiteral("A TIFF on the clipboard did not paste unchanged: %1").arg(failure);
    return false;
  }

  // As Finder copies a file: its URL, and its icon as an image beside it.
  const QImage filePicture = pixelFixture(QColor(250, 120, 0));
  const QString filePath = scratch.filePath(QStringLiteral("finder copy.png"));
  send<long>(board, "clearContents");
  if (!filePicture.save(filePath) ||
      !put(QUrl::fromLocalFile(filePath).toEncoded(), QStringLiteral("public.file-url")) ||
      !put(encodeWithImageIO(tiffPicture, CFSTR("public.tiff")), QStringLiteral("public.tiff"))) {
    error = QStringLiteral("Could not put the copied file fixture on the private pasteboard");
    return false;
  }
  if (const auto [pasted, failure] = paste(); !samePixels(pasted, filePicture)) {
    error = QStringLiteral("A copied image file pasted as %1 instead of its picture: %2")
                .arg(samePixels(pasted, tiffPicture) ? QStringLiteral("its icon")
                                                     : QStringLiteral("something else"),
                     failure);
    return false;
  }

  // A damaged PNG in the first item hides no good one in the second.
  const auto pngItem = [](const QByteArray &bytes) {
    id item = send(send(send(objcClass("NSPasteboardItem"), "alloc"), "init"), "autorelease");
    send<BOOL>(item, "setData:forType:", bytes.toNSData(), QStringLiteral("public.png").toNSString());
    return item;
  };
  const id items[] = {pngItem(QByteArrayLiteral("\x89PNG\r\n\x1a\ndamaged")), pngItem(onBoard)};
  send<long>(board, "clearContents");
  if (!send<BOOL>(board, "writeObjects:",
                  send(objcClass("NSArray"), "arrayWithObjects:count:", items, 2ul))) {
    error = QStringLiteral("Could not put two PNG items on the private pasteboard");
    return false;
  }
  if (const auto [pasted, failure] = paste(); !samePixels(pasted, picture)) {
    error = QStringLiteral("A damaged first PNG hid the good second one: %1").arg(failure);
    return false;
  }

  // What only ImageIO reads keeps to the decode budget Qt keeps for its own
  // readers: under a 1 MiB limit, a 1024 px square TIFF (4 MiB) is refused.
  {
    const int limit = QImageReader::allocationLimit();
    const auto restoreLimit = qScopeGuard([limit] { QImageReader::setAllocationLimit(limit); });
    QImageReader::setAllocationLimit(1);
    QImage large(1024, 1024, QImage::Format_RGB32);
    large.fill(QColor(90, 90, 200));
    send<long>(board, "clearContents");
    if (!put(encodeWithImageIO(large, CFSTR("public.tiff")), QStringLiteral("public.tiff"))) {
      error = QStringLiteral("Could not put the large TIFF fixture on the private pasteboard");
      return false;
    }
    if (const auto [pasted, failure] = paste();
        !pasted.isNull() || failure != QStringLiteral("Clipboard image could not be decoded")) {
      error = QStringLiteral("A TIFF beyond the decode budget was decoded (%1x%2): %3")
                  .arg(pasted.width())
                  .arg(pasted.height())
                  .arg(failure);
      return false;
    }

    // A 16-bit PNG decodes to 8 bytes a pixel: a 512 px square (2 MiB) is
    // refused by whichever decoder reads it, though at 4 bytes a pixel it
    // would fit exactly; a 256 px one (512 KiB) still pastes.
    const auto deepPng = [](int side) {
      QImage deep(side, side, QImage::Format_RGBA64);
      deep.fill(QColor(30, 140, 90));
      QByteArray bytes;
      QBuffer buffer(&bytes);
      if (!buffer.open(QIODevice::WriteOnly) || !deep.save(&buffer, "PNG"))
        return std::pair{deep, QByteArray()};
      return std::pair{deep, bytes};
    };
    for (const auto &[side, fits] : {std::pair{512, false}, std::pair{256, true}}) {
      const auto [deep, bytes] = deepPng(side);
      QBuffer written;
      written.setData(bytes);
      if (bytes.isEmpty() || !written.open(QIODevice::ReadOnly) ||
          QImageReader(&written).imageFormat() != QImage::Format_RGBA64) {
        error = QStringLiteral("Could not encode the %1 px 16-bit PNG fixture").arg(side);
        return false;
      }
      send<long>(board, "clearContents");
      if (!put(bytes, QStringLiteral("public.png"))) {
        error = QStringLiteral("Could not put the 16-bit PNG on the private pasteboard");
        return false;
      }
      const auto [pasted, failure] = paste();
      const bool refused =
          pasted.isNull() && failure == QStringLiteral("Clipboard image could not be decoded");
      if (fits ? !samePixels(pasted, deep) : !refused) {
        error = QStringLiteral("Under a 1 MiB limit, a %1 px 16-bit PNG %2 (%3x%4): %5")
                    .arg(side)
                    .arg(fits ? QStringLiteral("did not paste") : QStringLiteral("was decoded"))
                    .arg(pasted.width())
                    .arg(pasted.height())
                    .arg(failure);
        return false;
      }
    }
  }

  // Turin.app turns Qt's own limit off (0) for the tall images it opens;
  // the clipboard still keeps a ceiling. A 16384 px square, a gigabyte
  // decoded, is refused from a tiny PNG whichever decoder reads it, and a
  // picture of ordinary size still pastes.
  {
    const int limit = QImageReader::allocationLimit();
    const auto restoreLimit = qScopeGuard([limit] { QImageReader::setAllocationLimit(limit); });
    QImageReader::setAllocationLimit(0);
    QByteArray bomb;
    {
      QImage huge(16384, 16384, QImage::Format_Mono);
      huge.fill(0);
      QBuffer buffer(&bomb);
      if (!buffer.open(QIODevice::WriteOnly) || !huge.save(&buffer, "PNG")) {
        error = QStringLiteral("Could not encode the oversized PNG fixture");
        return false;
      }
    }
    send<long>(board, "clearContents");
    if (!put(bomb, QStringLiteral("public.png"))) {
      error = QStringLiteral("Could not put the oversized PNG on the private pasteboard");
      return false;
    }
    if (const auto [pasted, failure] = paste();
        !pasted.isNull() || failure != QStringLiteral("Clipboard image could not be decoded")) {
      error = QStringLiteral("With Qt's limit off, a %1 byte PNG declaring 16384x16384 was "
                             "decoded (%2x%3): %4")
                  .arg(bomb.size())
                  .arg(pasted.width())
                  .arg(pasted.height())
                  .arg(failure);
      return false;
    }
    send<long>(board, "clearContents");
    if (!put(encodeWithImageIO(tiffPicture, CFSTR("public.tiff")), QStringLiteral("public.tiff"))) {
      error = QStringLiteral("Could not put the TIFF fixture back on the private pasteboard");
      return false;
    }
    if (const auto [pasted, failure] = paste(); !samePixels(pasted, tiffPicture)) {
      error =
          QStringLiteral("With Qt's limit off, an ordinary TIFF did not paste: %1").arg(failure);
      return false;
    }
  }

  // Finder's Open With offers what only ImageIO reads (a TIFF here, which
  // the bundle's Qt has no plugin for): loadImageFile() opens it.
  {
    const QString tiffPath = scratch.filePath(QStringLiteral("opened.tiff"));
    QFile tiffFile(tiffPath);
    const QByteArray tiffBytes = encodeWithImageIO(tiffPicture, CFSTR("public.tiff"));
    if (!tiffFile.open(QIODevice::WriteOnly) || tiffFile.write(tiffBytes) != tiffBytes.size()) {
      error = QStringLiteral("Could not write the TIFF file fixture");
      return false;
    }
    tiffFile.close();
    if (const auto [opened, failure] = onWorker([tiffPath] {
          QString loadError;
          QImage loaded = loadImageFile(tiffPath, loadError);
          return std::pair{loaded, loadError};
        });
        !samePixels(opened, tiffPicture)) {
      error = QStringLiteral("A TIFF file did not open: %1").arg(failure);
      return false;
    }
    const QString missing = scratch.filePath(QStringLiteral("none.png"));
    if (const auto [opened, failure] = onWorker([missing] {
          QString loadError;
          QImage loaded = loadImageFile(missing, loadError);
          return std::pair{loaded, loadError};
        });
        !opened.isNull() || !failure.startsWith(QStringLiteral("Could not load image: "))) {
      error = QStringLiteral("A missing file opened, or said nothing: %1").arg(failure);
      return false;
    }
  }

  // $OMACAP_PASTEBOARD naming the general pasteboard is refused, not used.
  // Pasting is what is tried, so a regression reads the user's clipboard
  // and never writes it.
  {
    qputenv("OMACAP_PASTEBOARD",
            QString::fromNSString(
                send<NSString *>(send(pasteboardClass, "generalPasteboard"), "name"))
                .toUtf8());
    const auto backToPrivate = qScopeGuard([board] {
      qputenv("OMACAP_PASTEBOARD", QString::fromNSString(send<NSString *>(board, "name")).toUtf8());
    });
    if (const auto [pasted, failure] = paste();
        !pasted.isNull() || !failure.contains(QStringLiteral("general pasteboard"))) {
      error = QStringLiteral("OMACAP_PASTEBOARD naming the general pasteboard was not refused: %1")
                  .arg(failure);
      return false;
    }
  }

  if (const long generalAfter =
          send<long>(send(pasteboardClass, "generalPasteboard"), "changeCount");
      generalAfter != generalBefore) {
    error = QStringLiteral("The user's clipboard changed (change count %1 to %2)")
                .arg(generalBefore)
                .arg(generalAfter);
    return false;
  }
  return true;
}

/// Rows are found before each is read left to right: a tall line whose top
/// falls between a heading's and its smaller label's, level with both, still
/// leaves the two on one row.
bool checkReadingOrder(QString &error) {
  const QString order = ocrReadingOrder({
      {QRectF(0.05, 0.30, 0.40, 0.10), QStringLiteral("Quarterly report")},
      {QRectF(0.70, 0.38, 0.10, 0.02), QStringLiteral("Page 7")},
      {QRectF(0.50, 0.36, 0.10, 0.44), QStringLiteral("Sidebar")},
  });
  if (const QString wanted = QStringLiteral("Quarterly report Page 7\nSidebar"); order != wanted) {
    error = QStringLiteral("Lines read as \"%1\", expected \"%2\"").arg(order, wanted);
    return false;
  }
  return true;
}

/// Vision reads rendered text from a worker, in reading order: rows top to
/// bottom, each left to right.
bool checkTextRecognition(QString &error) {
  QImage page(1400, 280, QImage::Format_ARGB32_Premultiplied);
  page.fill(Qt::white);
  {
    QPainter painter(&page);
    painter.setPen(Qt::black);
    QFont font = annotationTextFont(0, TextFont::InterDisplay);
    font.setPixelSize(44);
    painter.setFont(font);
    painter.drawText(QPointF(1000, 90), QStringLiteral("Page 7"));
    painter.drawText(QPointF(40, 210), QStringLiteral("Revenue grew steadily"));
    painter.drawText(QPointF(40, 90), QStringLiteral("Quarterly report"));
  }
  const QString wanted = QStringLiteral("Quarterly report Page 7\nRevenue grew steadily");
  if (const auto [text, failure] = onWorker([page] {
        QString recognizeError;
        QString recognized = recognizeText(page, recognizeError);
        return std::pair{recognized, recognizeError};
      });
      text != wanted) {
    error = QStringLiteral("Vision read \"%1\" (%2), expected \"%3\"").arg(text, failure, wanted);
    return false;
  }

  QImage blank(400, 200, QImage::Format_RGB32);
  blank.fill(Qt::white);
  if (const auto [text, failure] = onWorker([blank] {
        QString recognizeError;
        QString recognized = recognizeText(blank, recognizeError);
        return std::pair{recognized, recognizeError};
      });
      !text.isEmpty() || failure != QStringLiteral("No text found in selection")) {
    error = QStringLiteral("A blank image read as \"%1\" (%2)").arg(text, failure);
    return false;
  }
  return true;
}

/// Counts NSWorkspace's desktopImageURLForScreen: calls while it lives, and
/// those made off the main thread, which AppKit forbids.
class DesktopReadProbe {
public:
  DesktopReadProbe()
      : method_(class_getInstanceMethod(objc_getClass("NSWorkspace"),
                                        sel_registerName("desktopImageURLForScreen:"))) {
    if (method_)
      original_ = method_setImplementation(method_, reinterpret_cast<IMP>(&record));
  }
  ~DesktopReadProbe() {
    if (method_)
      method_setImplementation(method_, original_);
  }
  DesktopReadProbe(const DesktopReadProbe &) = delete;
  DesktopReadProbe &operator=(const DesktopReadProbe &) = delete;

  [[nodiscard]] bool installed() const { return method_ != nullptr; }
  [[nodiscard]] int reads() const { return reads_; }
  [[nodiscard]] int offMain() const { return offMain_; }

private:
  static id record(id workspace, SEL selector, id screen) {
    ++reads_;
    if (!pthread_main_np())
      ++offMain_;
    return reinterpret_cast<id (*)(id, SEL, id)>(original_)(workspace, selector, screen);
  }

  Method method_;
  static inline IMP original_ = nullptr;
  static inline std::atomic<int> reads_ = 0;
  static inline std::atomic<int> offMain_ = 0;
};

/// The desktop picture, given as $OMACAP_THEME_ROOT's `background`: a small
/// sRGB picture Qt reads passes as it is; a large PNG, a HEIC and a small
/// Display P3 PNG become one cached sRGB JPEG each, made once per version of
/// the file, even one rewritten in place; links in the cache are replaced,
/// never followed; a dynamic desktop and a folder give none. Unset, AppKit is
/// asked only on the main thread, a worker waits for it within a bound, and
/// the answer is none or a picture Qt reads at backdrop size.
bool checkWallpaper(QString &error) {
  const QByteArray previousTheme = qgetenv("OMACAP_THEME_ROOT");
  const auto restore = qScopeGuard([&previousTheme] {
    previousTheme.isNull() ? qunsetenv("OMACAP_THEME_ROOT")
                           : qputenv("OMACAP_THEME_ROOT", previousTheme);
  });
  QTemporaryDir theme;
  if (!theme.isValid()) {
    error = QStringLiteral("No temporary theme directory");
    return false;
  }
  qputenv("OMACAP_THEME_ROOT", theme.path().toUtf8());
  const QString background = QDir(theme.path()).filePath(QStringLiteral("background"));
  const auto wallpaper = [] { return onWorker([] { return currentWallpaperPath(); }); };
  const auto inode = [](const QString &path) {
    struct stat info{};
    return ::stat(QFile::encodeName(path).constData(), &info) == 0 ? info.st_ino : ino_t{};
  };
  const QString backdrops =
      QDir(qEnvironmentVariable("OMACAP_STATE_DIR")).filePath(QStringLiteral("omacap/backdrops"));
  // A cached JPEG in the backdrop store, downscaled to 3840 px and in sRGB.
  const auto transcoded = [&](const QString &path, const QString &what) {
    QFile file(path);
    const QImage image(path);
    const QString profile = colorProfile(path);
    if (QFileInfo(path).absolutePath() != backdrops ||
        !QFileInfo(path).fileName().startsWith(QStringLiteral("macos-wallpaper-")) ||
        !file.open(QIODevice::ReadOnly) || !file.read(3).startsWith("\xFF\xD8\xFF") ||
        std::max(image.width(), image.height()) != 3840 ||
        profile != QStringLiteral("sRGB IEC61966-2.1")) {
      error = QStringLiteral("%1 did not become a 3840 px sRGB JPEG in the backdrop store: %2 "
                             "(%3x%4, %5)")
                  .arg(what, path)
                  .arg(image.width())
                  .arg(image.height())
                  .arg(profile);
      return false;
    }
    return true;
  };

  QImage small(64, 64, QImage::Format_RGB32);
  small.fill(QColor(200, 30, 40));
  if (!small.save(background, "PNG") ||
      wallpaper() != QFileInfo(background).canonicalFilePath()) {
    error = QStringLiteral("A small PNG wallpaper did not pass as it is: %1").arg(wallpaper());
    return false;
  }

  // Red left, blue right, so the downscale is checked the right way round.
  QImage large(5000, 2500, QImage::Format_RGB32);
  large.fill(QColor(220, 20, 20));
  QPainter(&large).fillRect(2500, 0, 2500, 2500, QColor(20, 20, 220));
  QFile largeFile(background);
  if (!largeFile.open(QIODevice::WriteOnly) || !writePng(large, largeFile)) {
    error = QStringLiteral("Could not write the large wallpaper fixture");
    return false;
  }
  largeFile.close();
  const QString largeCached = wallpaper();
  if (!transcoded(largeCached, QStringLiteral("A 5000x2500 PNG")))
    return false;
  const QImage shown(largeCached);
  if (shown.size() != QSize(3840, 1920)) {
    error = QStringLiteral("A 5000x2500 wallpaper became %1x%2, not 3840x1920")
                .arg(shown.width())
                .arg(shown.height());
    return false;
  }
  const auto near = [](QRgb pixel, QColor wanted) {
    return std::abs(qRed(pixel) - wanted.red()) < 12 &&
           std::abs(qGreen(pixel) - wanted.green()) < 12 &&
           std::abs(qBlue(pixel) - wanted.blue()) < 12;
  };
  if (!near(shown.pixel(960, 960), QColor(220, 20, 20)) ||
      !near(shown.pixel(2880, 960), QColor(20, 20, 220))) {
    error = QStringLiteral("The transcoded wallpaper's colours are not the picture's");
    return false;
  }
  const ino_t made = inode(largeCached);
  if (wallpaper() != largeCached || inode(largeCached) != made) {
    error = QStringLiteral("An unchanged wallpaper was transcoded again");
    return false;
  }

  // Apple's own HEIC, 6016 px square, one in Display P3 where there is one;
  // else one made here.
  QString heic;
  const QDir pictures(QStringLiteral("/System/Library/Desktop Pictures"));
  for (const QString &name : pictures.entryList({QStringLiteral("*.heic")}, QDir::Files)) {
    heic = pictures.filePath(name);
    if (colorProfile(heic).contains(QStringLiteral("P3")))
      break;
  }
  if (heic.isEmpty()) {
    QImage made(4000, 3000, QImage::Format_RGB32);
    made.fill(QColor(30, 140, 90));
    const QByteArray bytes = encodeWithImageIO(made, CFSTR("public.heic"));
    heic = theme.filePath(QStringLiteral("made.heic"));
    QFile file(heic);
    if (bytes.isEmpty() || !file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) {
      error = QStringLiteral("Could not make a HEIC wallpaper fixture");
      return false;
    }
  }
  if (!QFile::remove(background) || !QFile::link(heic, background)) {
    error = QStringLiteral("Could not point the wallpaper at %1").arg(heic);
    return false;
  }
  const QString heicCached = wallpaper();
  if (!transcoded(heicCached,
                  QStringLiteral("%1 (%2)").arg(QFileInfo(heic).fileName(), colorProfile(heic))))
    return false;
  if (heicCached == largeCached) {
    error = QStringLiteral("A different wallpaper reused the last one's JPEG");
    return false;
  }

  // A small PNG in Display P3 is redrawn in sRGB, not passed as it is: Qt
  // would paint its P3 numbers as sRGB ones. Both fixtures are padded to one
  // length past IEND, which readers ignore, for the rewrite below.
  const QColor warm(204, 102, 51);
  const QColor cool(51, 102, 204);
  QByteArray warmPng = displayP3Png(64, warm);
  QByteArray coolPng = displayP3Png(64, cool);
  const qsizetype padded = std::max(warmPng.size(), coolPng.size());
  warmPng.resize(padded, '\0');
  coolPng.resize(padded, '\0');
  const auto writeFile = [](const QString &path, const QByteArray &bytes) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
  };
  // Why `path` is not a 64 px sRGB JPEG in the backdrop store showing `p3`
  // as ColorSync converts it; empty when it is.
  const auto notInSrgb = [&](const QString &path, QColor p3) {
    const QImage image(path);
    const QColor wanted = displayP3InSrgb(p3);
    const QColor shown = image.isNull() ? QColor() : image.pixelColor(32, 32);
    if (QFileInfo(path).absolutePath() == backdrops &&
        colorProfile(path) == QStringLiteral("sRGB IEC61966-2.1") &&
        image.size() == QSize(64, 64) && channelDistance(shown, wanted) <= 4)
      return QString();
    return QStringLiteral("%1 (%2, %3x%4, %5 where %6 was wanted)")
        .arg(path, colorProfile(path))
        .arg(image.width())
        .arg(image.height())
        .arg(shown.name(), wanted.name());
  };
  if (channelDistance(displayP3InSrgb(warm), warm) < 10 ||
      channelDistance(displayP3InSrgb(cool), cool) < 10) {
    error = QStringLiteral("The Display P3 fixtures' colours look the same in sRGB");
    return false;
  }
  if (!QFile::remove(background) || warmPng.isEmpty() || !writeFile(background, warmPng)) {
    error = QStringLiteral("Could not write the Display P3 wallpaper fixture");
    return false;
  }
  const QString warmCached = wallpaper();
  if (const QString wrong = notInSrgb(warmCached, warm); !wrong.isEmpty()) {
    error = QStringLiteral("A small Display P3 PNG was not redrawn in sRGB: %1").arg(wrong);
    return false;
  }

  // Rewritten in place with the same length and modification time, it is
  // redrawn: its inode and change time name the cached JPEG too.
  const QByteArray backgroundName = QFile::encodeName(background);
  struct stat before{};
  struct stat after{};
  if (::stat(backgroundName.constData(), &before) != 0 || !writeFile(background, coolPng)) {
    error = QStringLiteral("Could not rewrite the Display P3 wallpaper in place");
    return false;
  }
  const timespec sameModification[] = {{0, UTIME_OMIT}, before.st_mtimespec};
  if (::utimensat(AT_FDCWD, backgroundName.constData(), sameModification, 0) != 0 ||
      ::stat(backgroundName.constData(), &after) != 0 || after.st_ino != before.st_ino ||
      after.st_size != before.st_size ||
      after.st_mtimespec.tv_sec != before.st_mtimespec.tv_sec ||
      after.st_mtimespec.tv_nsec != before.st_mtimespec.tv_nsec) {
    error = QStringLiteral("The rewritten wallpaper did not keep its inode, size and "
                           "modification time");
    return false;
  }
  const QString coolCached = wallpaper();
  if (const QString wrong = notInSrgb(coolCached, cool);
      coolCached == warmCached || !wrong.isEmpty()) {
    error = QStringLiteral("A wallpaper rewritten in place kept its old JPEG: %1")
                .arg(wrong.isEmpty() ? coolCached : wrong);
    return false;
  }

  // A link in the backdrop store is replaced, never followed: a cached JPEG
  // linked to a file outside it leaves that file untouched, and a link to
  // nothing creates nothing there.
  QTemporaryDir outside;
  const QString target = outside.filePath(QStringLiteral("target.jpg"));
  const QByteArray targetName = QFile::encodeName(target);
  const timespec longAgo[] = {{978307200, 0}, {978307200, 0}};
  struct stat targetBefore{};
  if (!outside.isValid() || !writeFile(target, QByteArrayLiteral("not a wallpaper")) ||
      ::utimensat(AT_FDCWD, targetName.constData(), longAgo, 0) != 0 ||
      ::stat(targetName.constData(), &targetBefore) != 0) {
    error = QStringLiteral("Could not write the file outside the backdrop store");
    return false;
  }
  const auto regularFile = [](const QString &path) {
    struct stat info{};
    return ::lstat(QFile::encodeName(path).constData(), &info) == 0 && S_ISREG(info.st_mode);
  };
  if (!QFile::remove(coolCached) || !QFile::link(target, coolCached)) {
    error = QStringLiteral("Could not link the cached JPEG outside the backdrop store");
    return false;
  }
  const QString relinked = wallpaper();
  struct stat targetAfter{};
  QFile targetFile(target);
  if (relinked != coolCached || !regularFile(relinked) || !notInSrgb(relinked, cool).isEmpty() ||
      ::stat(targetName.constData(), &targetAfter) != 0 ||
      targetAfter.st_mtimespec.tv_sec != targetBefore.st_mtimespec.tv_sec ||
      !targetFile.open(QIODevice::ReadOnly) ||
      targetFile.readAll() != QByteArrayLiteral("not a wallpaper")) {
    error = QStringLiteral("A link in place of a cached JPEG was followed: %1 gave %2")
                .arg(coolCached, relinked);
    return false;
  }
  const QString missing = outside.filePath(QStringLiteral("missing.jpg"));
  struct stat missingInfo{};
  if (!QFile::remove(coolCached) || !QFile::link(missing, coolCached)) {
    error = QStringLiteral("Could not leave a dangling link in the backdrop store");
    return false;
  }
  if (const QString remade = wallpaper();
      remade != coolCached || !regularFile(remade) || !notInSrgb(remade, cool).isEmpty() ||
      ::lstat(QFile::encodeName(missing).constData(), &missingInfo) == 0) {
    error = QStringLiteral("A dangling link in place of a cached JPEG was written through: "
                           "%1 gave %2")
                .arg(coolCached, remade);
    return false;
  }
  if (const QStringList parts = QDir(backdrops).entryList({QStringLiteral("*.part")});
      !parts.isEmpty()) {
    error = QStringLiteral("Partial JPEGs were left in the backdrop store: %1")
                .arg(parts.join(u", "));
    return false;
  }

  // A dynamic desktop is a property list naming pictures, not a picture.
  QFile::remove(background);
  QFile dynamic(background);
  if (!dynamic.open(QIODevice::WriteOnly) ||
      dynamic.write("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
                    "<key>isDynamic</key><true/></dict></plist>\n") < 0) {
    error = QStringLiteral("Could not write the dynamic desktop fixture");
    return false;
  }
  dynamic.close();
  if (const QString shownPath = wallpaper(); !shownPath.isEmpty()) {
    error = QStringLiteral("A dynamic desktop gave a wallpaper: %1").arg(shownPath);
    return false;
  }
  if (!QFile::remove(background) || !QDir().mkpath(background) || !wallpaper().isEmpty()) {
    error = QStringLiteral("A folder of desktop pictures gave a wallpaper");
    return false;
  }

  // The live desktop. AppKit is asked only on the main thread: a worker has
  // it asked there while the event loop turns, as under the editor...
  qunsetenv("OMACAP_THEME_ROOT");
  const DesktopReadProbe probe;
  if (!probe.installed()) {
    error = QStringLiteral("NSWorkspace has no desktopImageURLForScreen: to watch");
    return false;
  }
  const QFuture<QString> asked = QtConcurrent::run([] { return currentWallpaperPath(); });
  if (!QTest::qWaitFor([&asked] { return asked.isFinished(); }, 5000)) {
    error = QStringLiteral("A worker asking for the live wallpaper did not finish");
    return false;
  }
  const QString live = currentWallpaperPath();
  // ...and while the main thread is blocked on it, gives up within its bound
  // and answers from the main thread's last reading.
  std::promise<QString> answer;
  std::future<QString> answered = answer.get_future();
  QElapsedTimer blockedFor;
  blockedFor.start();
  QThreadPool::globalInstance()->start([&answer] { answer.set_value(currentWallpaperPath()); });
  const QString blocked = answered.get();
  const qint64 waited = blockedFor.elapsed();
  const auto screens = send<unsigned long>(send(objcClass("NSScreen"), "screens"), "count");
  if (probe.offMain() > 0 || (screens > 0 && probe.reads() == 0)) {
    error = QStringLiteral("AppKit was asked for the desktop picture %1 times off the main "
                           "thread and %2 in all, with %3 screens")
                .arg(probe.offMain())
                .arg(probe.reads())
                .arg(screens);
    return false;
  }
  if (asked.result() != live || blocked != live || waited > 3000) {
    error = QStringLiteral("The live wallpaper was \"%1\" on the main thread, \"%2\" from a "
                           "worker and \"%3\" from one it blocked for %4 ms")
                .arg(live, asked.result(), blocked)
                .arg(waited);
    return false;
  }
  if (!live.isEmpty()) {
    const QSize size = QImageReader(live).size();
    if (!size.isValid() || std::max(size.width(), size.height()) > 3840) {
      error = QStringLiteral("The desktop's wallpaper is not a picture Qt reads at backdrop "
                             "size: %1")
                  .arg(live);
      return false;
    }
  }
  return true;
}
} // namespace

bool runMacPlatformSmoke(QString &error) {
  return checkKeyText(error) && checkPaths(error) && checkRuntimeDirectorySafety(error) &&
         checkStatusKeyText(error) && checkRefusals(error) && checkClipboard(error) &&
         checkReadingOrder(error) && checkTextRecognition(error) && checkWallpaper(error);
}
