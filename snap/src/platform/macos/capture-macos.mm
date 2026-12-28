/** @fileoverview macOS behind capture.hpp's monitor, pointer and pixel
 *  probes, platform.hpp's platformScreenForMonitor() and platformDisplayId(),
 *  and prewarmScreenCapture() (screen-permission.hpp), which warms the
 *  ScreenCaptureKit content kept here.
 *
 *  A display is its CGDirectDisplayID, which MonitorInfo::displayId carries:
 *  twin monitors share a name, never an ID. Geometry is CoreGraphics' global
 *  top-left points, the space Qt's screen geometry and the pointer share,
 *  negative origins included. Pixels come from SCScreenshotManager alone:
 *  the CGWindowList and CGDisplay image calls are gone at our macOS 15 floor.
 *  Probes and captures are safe on any thread: Qt's screens are read on the
 *  GUI thread alone (rememberScreenNames()), and a capture waits on nothing
 *  but its own ScreenCaptureKit requests. */
#include "capture.hpp"
#include "output-config.hpp"
#include "platform.hpp"
#include "screen-permission.hpp"
#include "startup-timing.hpp"

#include <QGuiApplication>
#include <QHash>
#include <QScreen>
#include <QThread>
#include <QtEnvironmentVariables>
#include <QtGui/qscreen_platform.h>

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace {
/// How long a capture may wait on ScreenCaptureKit in all: listing the
/// displays, the screenshot and a retry share it.
constexpr std::int64_t kScreenCaptureKitTimeout = 5 * NSEC_PER_SEC;
/// Windows narrower or shorter than this, in points, are helpers, never
/// something to pick.
constexpr CGFloat kMinimumWindowExtent = 8;

const QString kPermissionError = QStringLiteral(
    "Screen capture failed: Turin needs the Screen Recording permission. Turn "
    "it on in System Settings > Privacy & Security > Screen Recording, then "
    "reopen Turin.");
const QString kTimeoutError =
    QStringLiteral("Screen capture failed: ScreenCaptureKit did not answer within 5 s");
const QString kDisplayChangedError =
    QStringLiteral("Screen capture failed: the display changed; try capturing again.");

// Displays

/// QScreen names by display. Remembered on the GUI thread, so a probe on a
/// worker names a display without touching Qt's screens there.
struct ScreenNames {
  std::mutex mutex;
  QHash<CGDirectDisplayID, QString> byDisplay;
};

/// Never destroyed, like contentCache(): a capture on a worker may still
/// name a display while the process exits.
ScreenNames &screenNames() {
  static ScreenNames *const names = new ScreenNames;
  return *names;
}

/// The display `screen` shows; none under the offscreen platform, whose
/// screens are no display. GUI thread.
std::optional<CGDirectDisplayID> displayOf(QScreen *screen) {
  const auto *cocoa = screen->nativeInterface<QNativeInterface::QCocoaScreen>();
  NSNumber *display = cocoa ? cocoa->nativeScreen().deviceDescription[@"NSScreenNumber"] : nil;
  return display ? std::optional(CGDirectDisplayID(display.unsignedIntValue)) : std::nullopt;
}

/// Refreshes screenNames() from Qt. Does nothing off the GUI thread, so every
/// entry point calls it.
void rememberScreenNames() {
  if (!QThread::isMainThread())
    return;
  QHash<CGDirectDisplayID, QString> byDisplay;
  for (QScreen *screen : QGuiApplication::screens())
    if (const auto display = displayOf(screen))
      byDisplay.insert(*display, screen->name());
  ScreenNames &names = screenNames();
  const std::scoped_lock lock(names.mutex);
  names.byDisplay = std::move(byDisplay);
}

/// MonitorInfo::name: the display's QScreen name, which the editor finds its
/// screen by, or the display's ID where Qt names it nothing (virtual
/// displays).
QString displayName(CGDirectDisplayID display) {
  ScreenNames &names = screenNames();
  const std::scoped_lock lock(names.mutex);
  const QString name = names.byDisplay.value(display);
  return name.isEmpty() ? QString::number(display) : name;
}

QRect displayGeometry(CGDirectDisplayID display) {
  return QRectF::fromCGRect(CGDisplayBounds(display)).toRect();
}

/// The active displays, each mirror folded into the display it mirrors.
std::vector<CGDirectDisplayID> activeDisplays() {
  std::uint32_t count = 0;
  if (CGGetActiveDisplayList(0, nullptr, &count) != kCGErrorSuccess)
    return {};
  std::vector<CGDirectDisplayID> displays(count);
  if (CGGetActiveDisplayList(count, displays.data(), &count) != kCGErrorSuccess)
    return {};
  displays.resize(count);
  std::ranges::transform(displays, displays.begin(), &CGDisplayPrimaryDisplay);
  std::ranges::sort(displays);
  const auto duplicates = std::ranges::unique(displays);
  displays.erase(duplicates.begin(), duplicates.end());
  return displays;
}

std::optional<CGDirectDisplayID> displayAt(CGPoint point) {
  CGDirectDisplayID display = kCGNullDirectDisplay;
  std::uint32_t count = 0;
  if (CGGetDisplaysWithPoint(point, 1, &display, &count) != kCGErrorSuccess || count == 0)
    return std::nullopt;
  return CGDisplayPrimaryDisplay(display);
}

bool describeDisplay(CGDirectDisplayID display, MonitorInfo &monitor, QString &error) {
  const QRect geometry = displayGeometry(display);
  if (geometry.isEmpty()) {
    error = QStringLiteral("Display %1 reported an empty geometry").arg(display);
    return false;
  }
  // The mode's pixel size is the backing store ScreenCaptureKit captures
  // (points times the backing scale, scaled Retina modes included), and
  // unlike NSScreen it can be asked for off the GUI thread.
  QSize pixels;
  if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display)) {
    pixels = QSize(static_cast<int>(CGDisplayModeGetPixelWidth(mode)),
                   static_cast<int>(CGDisplayModeGetPixelHeight(mode)));
    CGDisplayModeRelease(mode);
  }
  // Modes are unrotated; the bounds and the capture are not.
  if (qRound(CGDisplayRotation(display)) % 180 == 90)
    pixels.transpose();
  if (pixels.isEmpty())
    pixels = geometry.size();
  monitor = {.name = displayName(display),
             .geometry = geometry,
             .pixelSize = pixels,
             .scale = static_cast<qreal>(pixels.width()) / geometry.width(),
             .displayId = display};
  return true;
}

/// The display `monitor` describes, while it still looks as it did to the
/// probe that made `monitor`: the same display (by name for a monitor no
/// probe made), at the same geometry with the same pixels. Nullopt once it
/// moved, changed mode, swapped places with its twin or left: pixels sized
/// and windows placed by `monitor` would come out stretched or off.
std::optional<CGDirectDisplayID> displayFor(const MonitorInfo &monitor) {
  for (const CGDirectDisplayID display : activeDisplays()) {
    MonitorInfo now;
    QString ignored;
    const bool same = monitor.displayId != 0 ? display == monitor.displayId
                                             : displayName(display) == monitor.name;
    if (same && describeDisplay(display, now, ignored) && now.geometry == monitor.geometry &&
        now.pixelSize == monitor.pixelSize)
      return display;
  }
  return std::nullopt;
}

std::optional<CGPoint> pointerLocation() {
  CGEventRef event = CGEventCreate(nullptr);
  if (!event)
    return std::nullopt;
  const CGPoint location = CGEventGetLocation(event);
  CFRelease(event);
  return location;
}

// Windows

/// Every on-screen window, frontmost first, the desktop's own left out.
NSArray<NSDictionary *> *onScreenWindows() {
  return CFBridgingRelease(CGWindowListCopyWindowInfo(
      kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
      kCGNullWindowID));
}

/// Whether one of Turin's own windows (a pin, an overlay, a toast) shows
/// on `monitor`, where a capture of it would catch it. Its menu bar item is
/// none: the menu bar is no window's content, and the item shows on every
/// display with one.
bool hasOwnWindowOnDisplay(NSArray<NSDictionary *> *windows, const MonitorInfo &monitor) {
  const pid_t turin = getpid();
  const int statusLayer = CGWindowLevelForKey(kCGStatusWindowLevelKey);
  for (NSDictionary *window in windows) {
    CGRect frame;
    if ([window[(__bridge id)kCGWindowOwnerPID] intValue] == turin &&
        [window[(__bridge id)kCGWindowLayer] intValue] != statusLayer &&
        [window[(__bridge id)kCGWindowAlpha] doubleValue] > 0 &&
        CGRectMakeWithDictionaryRepresentation(
            (__bridge CFDictionaryRef)window[(__bridge id)kCGWindowBounds], &frame) &&
        QRectF::fromCGRect(frame).intersects(monitor.geometry))
      return true;
  }
  return false;
}

/// The windows on `monitor` the picker offers, in the monitor's logical
/// coordinates and backmost first: the editor takes the last one under the
/// pointer as the one on top.
QVector<WindowTarget> windowTargets(NSArray<NSDictionary *> *windows,
                                    const MonitorInfo &monitor) {
  QVector<WindowTarget> targets;
  QHash<pid_t, QString> bundles;
  const pid_t turin = getpid();
  const QRect bounds(QPoint(), monitor.geometry.size());
  const bool whole = loadWholeWindows(defaultConfigPath());
  // Where the windows gone through so far, which are in front, are.
  std::vector<CGRect> inFront;
  for (NSDictionary *window in windows) {
    const pid_t owner = [window[(__bridge id)kCGWindowOwnerPID] intValue];
    // Apps' windows sit on layer 0, and their panels a little above. From the
    // Dock up are the system's, some of them clear and as large as the screen.
    const int layer = [window[(__bridge id)kCGWindowLayer] intValue];
    if (owner == turin || layer < 0 || layer >= CGWindowLevelForKey(kCGDockWindowLevelKey) ||
        [window[(__bridge id)kCGWindowAlpha] doubleValue] <= 0)
      continue;
    CGRect frame;
    if (!CGRectMakeWithDictionaryRepresentation(
            (__bridge CFDictionaryRef)window[(__bridge id)kCGWindowBounds], &frame) ||
        frame.size.width < kMinimumWindowExtent || frame.size.height < kMinimumWindowExtent)
      continue;
    const bool covered = std::ranges::any_of(
        inFront, [&frame](const CGRect &other) { return CGRectIntersectsRect(frame, other); });
    inFront.push_back(frame);
    if (layer != 0)
      continue;
    const QRect rect =
        QRectF::fromCGRect(frame).translated(-monitor.geometry.topLeft()).toAlignedRect() &
        bounds;
    if (rect.isEmpty())
      continue;

    auto bundle = bundles.constFind(owner);
    if (bundle == bundles.cend())
      bundle = bundles.insert(
          owner, QString::fromNSString(
                     [NSRunningApplication runningApplicationWithProcessIdentifier:owner]
                         .bundleIdentifier));
    const QString ownerName = QString::fromNSString(window[(__bridge id)kCGWindowOwnerName]);
    const QString appClass = bundle->isEmpty() ? ownerName : *bundle;
    QString title = QString::fromNSString(window[(__bridge id)kCGWindowName]);
    if (title.isEmpty())
      title = !ownerName.isEmpty() ? ownerName
              : !appClass.isEmpty() ? appClass
                                    : QStringLiteral("window");
    targets.push_back({rect, QString::number([window[(__bridge id)kCGWindowNumber] unsignedIntValue]),
                       std::move(title), appClass, whole, whole && covered});
  }
  std::ranges::reverse(targets);
  return targets;
}

// ScreenCaptureKit

QString describeFailure(NSError *error) {
  if ([error.domain isEqualToString:SCStreamErrorDomain] &&
      error.code == SCStreamErrorUserDeclined)
    return kPermissionError;
  return QStringLiteral("Screen capture failed: %1")
      .arg(error ? QString::fromNSString(error.localizedDescription)
                 : QStringLiteral("ScreenCaptureKit returned nothing"));
}

/// Asks ScreenCaptureKit for the displays and apps it can capture, waiting
/// until `deadline`. Nil, with `error` set, on failure.
SCShareableContent *fetchContent(dispatch_time_t deadline, QString &error) {
  // Shared with the handler, which may still run after the wait gave up.
  struct Answer {
    SCShareableContent *content = nil;
    NSError *error = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
  };
  const auto answer = std::make_shared<Answer>();
  [SCShareableContent
      getShareableContentExcludingDesktopWindows:YES
                             onScreenWindowsOnly:YES
                               completionHandler:^(SCShareableContent *content,
                                                   NSError *failure) {
                                 answer->content = content;
                                 answer->error = failure;
                                 dispatch_semaphore_signal(answer->done);
                               }];
  if (dispatch_semaphore_wait(answer->done, deadline) != 0) {
    error = kTimeoutError;
    return nil;
  }
  if (!answer->content)
    error = describeFailure(answer->error);
  return answer->content;
}

/// The last content fetched, kept while display changes are watched, which
/// prewarmScreenCapture() starts. A capture then skips the slow fetch.
struct ContentCache {
  /// Guards `content` and `fetchedIn`, and is never held across a request.
  std::mutex mutex;
  SCShareableContent *content = nil;
  std::uint64_t fetchedIn = 0;
  /// 0 while display changes go unwatched, then bumped by each one: content
  /// is current only in the generation it was fetched in, and a capture that
  /// spans a bump may hold the layout before it.
  std::atomic<std::uint64_t> generation = 0;
  /// Whether a warmup runs, and whether another was asked for since it began
  /// (warmContent()).
  std::atomic<bool> warming = false;
  std::atomic<bool> warmAgain = false;
};

/// Never destroyed: a ScreenCaptureKit answer or a display change may still
/// arrive while the process exits, after static destructors ran.
ContentCache &contentCache() {
  static ContentCache *const cache = new ContentCache;
  return *cache;
}

/// The kept content, if it is current.
SCShareableContent *keptContent() {
  ContentCache &cache = contentCache();
  const std::scoped_lock lock(cache.mutex);
  return cache.fetchedIn == cache.generation.load() ? cache.content : nil;
}

/// Keeps `content`, fetched in `generation`, unless display changes go
/// unwatched or one came since.
void keepContent(SCShareableContent *content, std::uint64_t generation) {
  ContentCache &cache = contentCache();
  const std::scoped_lock lock(cache.mutex);
  if (generation != 0 && cache.generation.load() == generation) {
    cache.content = content;
    cache.fetchedIn = generation;
  }
}

SCDisplay *findDisplay(SCShareableContent *content, CGDirectDisplayID display) {
  for (SCDisplay *candidate in content.displays) {
    if (candidate.displayID == display)
      return candidate;
  }
  return nil;
}

SCRunningApplication *findTurin(SCShareableContent *content) {
  const pid_t turin = getpid();
  for (SCRunningApplication *application in content.applications) {
    if (application.processID == turin)
      return application;
  }
  return nil;
}

void warmOnce();

/// Ends a warmup, and starts the one a request during it asked for.
void warmupDone() {
  ContentCache &cache = contentCache();
  cache.warming.store(false);
  if (cache.warmAgain.load() && !cache.warming.exchange(true))
    warmOnce();
}

/// One warmup: content asked for without waiting on it, unless the kept
/// content is current. ScreenCaptureKit's answer ends it.
void warmOnce() {
  ContentCache &cache = contentCache();
  cache.warmAgain.store(false);
  if (keptContent() || !hasScreenCapturePermission()) {
    warmupDone();
    return;
  }
  const std::uint64_t generation = cache.generation.load();
  [SCShareableContent
      getShareableContentExcludingDesktopWindows:YES
                             onScreenWindowsOnly:YES
                               completionHandler:^(SCShareableContent *content,
                                                   NSError *failure) {
                                 if (content)
                                   keepContent(content, generation);
                                 else
                                   qWarning().noquote()
                                       << "Could not warm screen capture:"
                                       << QString::fromNSString(failure.localizedDescription);
                                 warmupDone();
                               }];
}

/// Fetches content in the background unless the kept content is current.
/// One warmup runs at a time, and any number of requests during it make one
/// more after it. A capture never waits on either: it fetches for itself.
void warmContent() {
  ContentCache &cache = contentCache();
  cache.warmAgain.store(true);
  if (!cache.warming.exchange(true))
    warmOnce();
}

/// Each display reports a change twice, before and after: both outdate the
/// kept content, and after it the new layout is warmed.
void displaysChanged(CGDirectDisplayID, CGDisplayChangeSummaryFlags flags, void *) {
  contentCache().generation.fetch_add(1);
  if (!(flags & kCGDisplayBeginConfigurationFlag))
    warmContent();
}

/// SCScreenshotManager's answer. Shared with its handler, which may still
/// run after awaitScreenshot() gave up.
struct ScreenshotAnswer {
  /// A CGImage: ARC keeps it alive.
  id image = nil;
  NSError *error = nil;
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
};

/// Starts capturing what `filter` lets through at `pixels`.
std::shared_ptr<ScreenshotAnswer> startScreenshot(SCContentFilter *filter, QSize pixels) {
  SCStreamConfiguration *configuration = [[SCStreamConfiguration alloc] init];
  configuration.width = static_cast<size_t>(pixels.width());
  configuration.height = static_cast<size_t>(pixels.height());
  configuration.scalesToFit = YES;
  configuration.captureResolution = SCCaptureResolutionBest;
  configuration.pixelFormat = kCVPixelFormatType_32BGRA;
  // What Qt paints in. A wide-gamut display's own space would read as sRGB
  // downstream and come out oversaturated.
  configuration.colorSpaceName = kCGColorSpaceSRGB;
  configuration.showsCursor = NO;
  // Of a window alone: no room for its shadow, but its sheets are part of it.
  configuration.ignoreShadowsSingleWindow = YES;
  configuration.includeChildWindows = YES;

  auto answer = std::make_shared<ScreenshotAnswer>();
  [SCScreenshotManager captureImageWithFilter:filter
                                configuration:configuration
                            completionHandler:^(CGImageRef image, NSError *failure) {
                              answer->image = (__bridge id)image;
                              answer->error = failure;
                              dispatch_semaphore_signal(answer->done);
                            }];
  return answer;
}

/// `image` in Qt's ARGB32 premultiplied layout and in sRGB, whatever layout
/// and color space it came in.
QImage toQImage(CGImageRef image) {
  QImage converted(static_cast<int>(CGImageGetWidth(image)),
                   static_cast<int>(CGImageGetHeight(image)),
                   QImage::Format_ARGB32_Premultiplied);
  if (converted.isNull())
    return {};
  CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  // ARGB in host-order words: the BGRA bytes Qt's format keeps.
  CGContextRef context = CGBitmapContextCreate(
      converted.bits(), static_cast<size_t>(converted.width()),
      static_cast<size_t>(converted.height()), 8,
      static_cast<size_t>(converted.bytesPerLine()), srgb,
      static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst) | kCGBitmapByteOrder32Host);
  CGColorSpaceRelease(srgb);
  if (!context)
    return {};
  CGContextSetBlendMode(context, kCGBlendModeCopy);
  // Bitmap rows run top-down, so the image lands upright.
  CGContextDrawImage(context, CGRectMake(0, 0, converted.width(), converted.height()), image);
  CGContextRelease(context);
  return converted;
}

QImage awaitScreenshot(const ScreenshotAnswer &answer, dispatch_time_t deadline,
                       QString &error) {
  if (dispatch_semaphore_wait(answer.done, deadline) != 0) {
    error = kTimeoutError;
    return {};
  }
  if (!answer.image) {
    error = describeFailure(answer.error);
    return {};
  }
  QImage image = toQImage((__bridge CGImageRef)answer.image);
  if (image.isNull())
    error = QStringLiteral("Screen capture failed: the captured image could not be read");
  return image;
}

enum class Attempt { Captured, Failed, DisplayChanged };

/// One try at `monitor`'s pixels, and its windows when `includeWindows` is
/// set, giving up at `deadline`. DisplayChanged when a display changed while
/// it ran: what it got may show the layout before.
Attempt captureOnce(const MonitorInfo &monitor, CaptureData &capture, bool includeWindows,
                    dispatch_time_t deadline, QString &error) {
  ContentCache &cache = contentCache();
  const std::uint64_t generation = cache.generation.load();
  const std::optional<CGDirectDisplayID> display = displayFor(monitor);
  if (!display) {
    error = kDisplayChangedError;
    return Attempt::Failed;
  }

  // ScreenCaptureKit lists only apps with windows on screen: content kept
  // from before a pin or a toast appeared may not know Turin, and would let
  // its windows into the capture. Such content is fetched anew.
  SCShareableContent *content = keptContent();
  if (!content || !findDisplay(content, *display) || !findTurin(content)) {
    content = fetchContent(deadline, error);
    if (!content)
      return Attempt::Failed;
    if (cache.generation.load() != generation)
      return Attempt::DisplayChanged;
    keepContent(content, generation);
  }
  SCDisplay *target = findDisplay(content, *display);
  if (!target) {
    error = QStringLiteral("Screen capture failed: ScreenCaptureKit cannot capture display %1")
                .arg(monitor.name);
    return Attempt::Failed;
  }
  // Listed after the content and just before the screenshot starts, so a
  // window shown during the fetch counts.
  NSArray<NSDictionary *> *windows = onScreenWindows();
  SCRunningApplication *turin = findTurin(content);
  if (!turin && hasOwnWindowOnDisplay(windows, monitor)) {
    error = QStringLiteral("Screen capture failed: ScreenCaptureKit did not list Turin, so "
                           "its own windows would show; try capturing again.");
    return Attempt::Failed;
  }
  const std::shared_ptr<ScreenshotAnswer> screenshot = startScreenshot(
      // Turin's own windows are left out.
      [[SCContentFilter alloc] initWithDisplay:target
                         excludingApplications:turin ? @[ turin ] : @[]
                              exceptingWindows:@[]],
      monitor.pixelSize);

  // While ScreenCaptureKit works.
  if (includeWindows) {
    capture.windows = windowTargets(windows, monitor);
    startupTimingMark("windows listed");
  }
  QImage image = awaitScreenshot(*screenshot, deadline, error);
  if (image.isNull())
    return Attempt::Failed;
  if (cache.generation.load() != generation || displayFor(monitor) != display)
    return Attempt::DisplayChanged;
  capture.source = std::move(image);
  return Attempt::Captured;
}
} // namespace

bool probeFocusedMonitor(MonitorInfo &monitor, QString &error) {
  StartupTimingScope timing("display probe");
  rememberScreenNames();
  // Hyprland's focus follows the pointer between monitors; here the pointer
  // picks the display, and the main display stands in without one.
  const CGDirectDisplayID display =
      pointerLocation().and_then(displayAt).value_or(CGMainDisplayID());
  return describeDisplay(display, monitor, error);
}

bool probeMonitorAt(QPoint at, MonitorInfo &monitor, QString &error) {
  rememberScreenNames();
  const std::optional<CGDirectDisplayID> display = displayAt(CGPointMake(at.x(), at.y()));
  if (!display) {
    error = QStringLiteral("No display contains %1, %2").arg(at.x()).arg(at.y());
    return false;
  }
  return describeDisplay(*display, monitor, error);
}

std::optional<QPoint> probePointer() {
  return pointerLocation().transform([](CGPoint location) {
    return QPoint(static_cast<int>(std::floor(location.x)),
                  static_cast<int>(std::floor(location.y)));
  });
}

bool captureMonitorPixels(const MonitorInfo &monitor, CaptureData &capture,
                          bool includeWindows, QString &error,
                          const std::function<void()> &beforeFrame) {
  StartupTimingScope timing("monitor pixels + window discovery");
  if (beforeFrame)
    beforeFrame();
  @autoreleasepool {
    rememberScreenNames();
    capture.monitor = monitor;
    capture.preserveSourceResolution = false;
    if (monitor.geometry.size().isEmpty()) {
      error = QStringLiteral("Focused monitor reported an empty geometry");
      return false;
    }

    const QString testCapture = qEnvironmentVariable("OMACAP_TEST_CAPTURE");
    if (!testCapture.isEmpty()) {
      if (!capture.source.load(testCapture)) {
        error = QStringLiteral("Screen capture failed: could not load test capture %1")
                    .arg(testCapture);
        return false;
      }
      if (includeWindows) {
        capture.windows = windowTargets(onScreenWindows(), monitor);
        startupTimingMark("windows listed");
      }
    } else {
      if (!hasScreenCapturePermission()) {
        error = kPermissionError;
        return false;
      }
      const dispatch_time_t deadline =
          dispatch_time(DISPATCH_TIME_NOW, kScreenCaptureKitTimeout);
      // A display change during the first try earns one more, if `monitor`
      // still fits its display; past that the caller probes again.
      Attempt attempt = captureOnce(monitor, capture, includeWindows, deadline, error);
      if (attempt == Attempt::DisplayChanged)
        attempt = captureOnce(monitor, capture, includeWindows, deadline, error);
      if (attempt == Attempt::DisplayChanged)
        error = kDisplayChangedError;
      if (attempt != Attempt::Captured)
        return false;
    }
    startupTimingMark("output pixels available");
    capture.previewSize = monitor.geometry.size();
    return true;
  }
}

bool captureWindowPixels(const MonitorInfo &monitor, const WindowTarget &window, QImage &image,
                         QString &error) {
  StartupTimingScope timing("window pixels");
  @autoreleasepool {
    const dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, kScreenCaptureKitTimeout);
    const CGWindowID wanted = window.stableId.toUInt();
    // Asked for anew: the kept content is of the displays, and its windows
    // are those of when it was fetched.
    SCShareableContent *content = fetchContent(deadline, error);
    if (!content)
      return false;
    SCWindow *found = nil;
    for (SCWindow *candidate in content.windows)
      if (candidate.windowID == wanted)
        found = candidate;
    if (!found) {
      error = QStringLiteral("the window has gone");
      return false;
    }
    const QSizeF size = QSizeF::fromCGSize(found.frame.size) * monitor.scale;
    const std::shared_ptr<ScreenshotAnswer> answer = startScreenshot(
        [[SCContentFilter alloc] initWithDesktopIndependentWindow:found],
        QSize(qRound(size.width()), qRound(size.height())));
    const QImage all = awaitScreenshot(*answer, deadline, error);
    if (all.isNull())
      return false;
    // The part of it on this monitor, which `window` is.
    const QPointF origin = QPointF(window.rect.topLeft() + monitor.geometry.topLeft()) -
                           QPointF::fromCGPoint(found.frame.origin);
    const QRect part((origin * monitor.scale).toPoint(), window.rect.size() * monitor.scale);
    if (!all.rect().adjusted(-1, -1, 1, 1).contains(part)) {
      error = QStringLiteral("the window moved");
      return false;
    }
    image = all.copy(part);
    return true;
  }
}

QScreen *platformScreenForMonitor(const MonitorInfo &monitor) {
  const QList<QScreen *> screens = QGuiApplication::screens();
  if (monitor.displayId != 0) {
    bool identified = false;
    for (QScreen *screen : screens) {
      const auto display = displayOf(screen);
      identified = identified || display.has_value();
      if (display == monitor.displayId)
        return screen;
    }
    // That display has gone: a screen of the same name may be its twin.
    if (identified)
      return nullptr;
  }
  // A monitor no probe made (an image's), or screens that are no display.
  const auto named = std::ranges::find(screens, monitor.name, &QScreen::name);
  if (named != screens.end())
    return *named;
  const auto placed = std::ranges::find(screens, monitor.geometry, &QScreen::geometry);
  return placed != screens.end() ? *placed : nullptr;
}

quint32 platformDisplayId(QScreen *screen) {
  return screen ? displayOf(screen).value_or(0) : 0;
}

void prewarmScreenCapture() {
  // Before the permission, so a probe on a worker names displays as Qt does
  // from the start, whatever it may capture.
  rememberScreenNames();
  if (!hasScreenCapturePermission())
    return;
  // GUI thread only, so registering once needs no lock. Content is kept, and
  // so worth warming, only while display changes are watched.
  ContentCache &cache = contentCache();
  if (cache.generation.load() == 0 &&
      CGDisplayRegisterReconfigurationCallback(&displaysChanged, nullptr) == kCGErrorSuccess)
    cache.generation.store(1);
  if (cache.generation.load() != 0)
    warmContent();
}
