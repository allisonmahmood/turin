/** @fileoverview Declares screenshot capture, rendering, and output types. */
#pragma once

#include "cut.hpp"
#include "look.hpp"
#include "pin.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include <QFileDevice>
#include <QPainterPath>
#include <QColor>
#include <QImage>
#include <QPointF>
#include <QPoint>
#include <QRect>
#include <QRectF>
#include <QString>
#include <QTemporaryFile>
#include <QVector>

class QFont;
class QPainter;
class QProcess;

struct MonitorInfo {
  QString name;
  QRect geometry;
  QSize pixelSize;
  qreal scale = 1.0;
  /// Hyprland's output transform, 0–7.
  int transform = 0;
  int workspaceId = 0;
  /// macOS's CGDirectDisplayID, which tells twin monitors apart where their
  /// names do not; 0 on Linux and for an image's monitor.
  quint32 displayId = 0;
};

struct WindowTarget {
  QRect rect;
  QString stableId;
  QString title;
  /** Hyprland window class (e.g. `firefox`, `org.gnome.Nautilus`). */
  QString appClass;
  /** macOS, unless the user prefers what the screen shows: picking this window
   *  takes all of it, whatever covers it, and records it wherever it goes. */
  bool whole = false;
  /** Of a `whole` one: others cover part of it on the captured screen, so its
   *  pixels there are not all its own (captureWindowPixels()). */
  bool covered = false;
};

struct CaptureData {
  MonitorInfo monitor;
  QImage source;
  /** Logical size the native source image is presented at. */
  QSize previewSize;
  QVector<WindowTarget> windows;
  /** Loaded documents retain their exact pixel dimensions during rendering. */
  bool preserveSourceResolution = false;
};

enum class QuickOutputMode { None, Copy, Save, Both, CopyAndPreview };

enum class SpotlightShape { Ellipse, Rectangle, RoundedRectangle };
enum class RedactionStyle { Solid, Pixelate };
enum class TextBackground { Plain, Pill, Outline };
enum class TextFont { Neucha, JetBrainsMono, InterDisplay };
enum class ArrowStyle { Standard, Pointy, Curved, Double };

struct Annotation {
  enum class Kind {
    Arrow,
    Line,
    Freehand,
    Highlighter,
    Marker,
    Rectangle,
    Ellipse,
    Text,
    Redaction,
    Spotlight
  };

  Kind kind = Kind::Arrow;
  QPointF start;
  QPointF end;
  QString text;
  QColor color;
  qreal size = 4.0;
  int number = 0;
  QVector<QPointF> points;
  bool filled = false;
  qreal cornerRadius = 0.0;
  RedactionStyle redactionStyle = RedactionStyle::Pixelate;
  qreal magnification = 2.0;
  SpotlightShape spotlightShape = SpotlightShape::Ellipse;
  quint32 redactionSeed = 0;
  TextBackground textBackground = TextBackground::Pill;
  /// Typeface is a layer property so reopened and duplicated labels keep it.
  TextFont textFont = TextFont::Neucha;
  ArrowStyle arrowStyle = ArrowStyle::Standard;
  quint64 id = 0;
  /** Explicit quadratic Bezier control for Curved/Double arrows. Empty uses
   *  the calibrated perpendicular-offset curve. */
  std::optional<QPointF> curveControl = std::nullopt;
  /// Wrap width for text layers in image px; 0 leaves the layer unbounded.
  qreal textWidth = 0.0;
  /// Raw pointer geometry retained so smoothing changes never compound.
  QVector<QPointF> rawPoints{};
  /// Pen post-stroke smoothing level (0--6); unused by other layer kinds.
  int smoothingLevel = 0;

  bool operator==(const Annotation &) const = default;
};

struct Operation {
  enum class Type {
    Crop,
    /// The whole look, replacing the one before it.
    Look,
    CanvasBoundary,
    Annotate,
    Patch,
    Delete,
    Cut
  };

  Type type = Type::Annotate;
  QRectF crop;
  CaptureLook look;
  CanvasBoundaryMode canvasBoundary = CanvasBoundaryMode::Framed;
  QVector<Annotation> annotations;
  QVector<quint64> ids;
  CutOp cut;

  bool operator==(const Operation &) const = default;
};

struct OperationLog {
  QVector<Operation> ops;
  int index = 0;
  quint64 nextId = 1;
  int nextMarker = 1;
  /// Logical size the source was presented at when the log was written. Op
  /// coordinates live in that space, so a source captured on a scaled
  /// monitor reopens at the same scale. Invalid when unknown.
  QSize previewSize;
  /// Identity shared by a capture's recent entry, preview, and editor handoffs.
  QString recentId = {};
  /// Durable PNG represented by a rendered preview. A returned pin document
  /// sets this only after its replacement saved preview has been launched.
  QString savedPath = {};

  bool operator==(const OperationLog &) const = default;
};

enum class AnnotationLayer { Redaction, Default };

[[nodiscard]] constexpr AnnotationLayer annotationLayer(Annotation::Kind kind) {
  return kind == Annotation::Kind::Redaction ? AnnotationLayer::Redaction
                                             : AnnotationLayer::Default;
}

[[nodiscard]] bool loadCaptureFonts();
/** User-facing name for a bundled annotation typeface. */
[[nodiscard]] QString annotationTextFontName(TextFont textFont);
/** Bundled annotation font at the editor's logical text size. */
[[nodiscard]] QFont annotationTextFont(qreal size,
                                       TextFont textFont = TextFont::Neucha);
/**
 * Discovers the focused monitor (name, geometry, scale). Fast: only one
 * question to Hyprland. Safe to call on the main thread to position the
 * overlay after the pixel capture has already produced a frozen frame.
 */
[[nodiscard]] bool probeFocusedMonitor(MonitorInfo &monitor, QString &error);
/** The monitor containing `at`, in Hyprland's layout coordinates. Like
 *  probeFocusedMonitor(), one question to Hyprland. */
[[nodiscard]] bool probeMonitorAt(QPoint at, MonitorInfo &monitor, QString &error);
/** The pointer in Hyprland's layout coordinates, asked of Hyprland, which may
 *  be busy with a frame: keep it off the main thread. */
[[nodiscard]] std::optional<QPoint> probePointer();
/**
 * Captures the focused monitor's pixels onto the given monitor, and its window
 * list when `includeWindows` is set, which callers that never show the overlay
 * should skip. Pure I/O and image work (no GUI objects): safe on any thread.
 * `beforeFrame` runs once everything is ready, just before the pixels are
 * asked for, and may wait.
 */
[[nodiscard]] bool captureMonitorPixels(const MonitorInfo &monitor,
                                        CaptureData &capture,
                                        bool includeWindows, QString &error,
                                        const std::function<void()> &beforeFrame = {});
/** `window`'s own pixels as `monitor` would show them with nothing in front:
 *  the size of its rect there in native pixels, transparent where it is.
 *  Only for a `covered` one. Takes a few dozen milliseconds: any thread. */
[[nodiscard]] bool captureWindowPixels(const MonitorInfo &monitor,
                                       const WindowTarget &window,
                                       QImage &image, QString &error);
/** What a capture made on another thread came to. */
struct ScreenCapture {
  bool ok = false;
  CaptureData capture;
  QString error;
};
/** Convenience: probes the focused monitor, then captures its pixels. */
[[nodiscard]] bool captureFocusedMonitor(CaptureData &capture,
                                         bool includeWindows, QString &error);
/** Bounds of a text layer's glyph box, or of its readability pill when it
 *  has one; `start` is the baseline origin. */
/// Narrowest wrap width worth producing; below this a line would be a sliver,
/// so the text stays on one line instead.
inline constexpr qreal kMinimumTextWrapWidth = 48.0;
/** Width a text layer wraps to: its own `textWidth`, else the room left
 *  before an optional right edge (`canvasWidth`, 0 = unbounded). The editor
 *  supplies that edge while typing, then stores an explicit width only when
 *  the draft actually wrapped. */
[[nodiscard]] qreal annotationTextWrapWidth(const Annotation &annotation,
                                            qreal canvasWidth);
/** The display lines of a text layer: hard newlines first, then each of those
 *  word-wrapped to annotationTextWrapWidth(). */
[[nodiscard]] QStringList annotationTextLines(const Annotation &annotation,
                                              qreal canvasWidth = 0.0);
[[nodiscard]] QRectF annotationTextBounds(const Annotation &annotation,
                                          qreal canvasWidth = 0.0);
/** Whether a spotlight has an opening inside `bounds`. The first one that
 *  does dims everything else there, so it changes far more than its own
 *  rectangle. */
[[nodiscard]] bool spotlightOpens(const Annotation &annotation,
                                  const QRectF &bounds);
/** Width of the pen a layer's outline is stroked with; 0 when it has none. */
[[nodiscard]] qreal annotationPenWidth(const Annotation &annotation);
/**
 * Extent of everything a layer paints, in annotation space, antialiasing
 * included. Canvas growth and the editor's repaint damage both read it, so a
 * layer can never paint outside what either of them allows for. Empty for a
 * redaction, which only ever replaces source pixels.
 */
[[nodiscard]] QRectF annotationPaintedBounds(const Annotation &annotation);
/** Union of what `annotations` paint (annotationPaintedBounds); null when
 *  none paints anything. */
[[nodiscard]] QRectF annotationsPaintedBounds(
    const QVector<Annotation> &annotations);
/**
 * The shared layout (look.hpp) for a screenshot and its layers. The source
 * always starts at 0,0; a negative canvas top/left means backdrop was added
 * before it. Keeping this derived avoids translating layers or repeatedly
 * copying the source.
 */
[[nodiscard]] CaptureLayout
captureLayout(const QSizeF &sourceFrameSize,
              const QVector<Annotation> &annotations,
              CanvasBoundaryMode boundaryMode = CanvasBoundaryMode::Framed,
              const CaptureLook &look = CaptureLook::plain());
/** Captures the named output through ext-image-copy-capture. */
/** A live native capture session for one output (`MonitorInfo::name`, e.g.
 *  "DP-3") over its own Wayland connection: open once, then grab frames
 *  repeatedly into the same buffer: a scroll capture takes many per second
 *  and must not pay a process spawn or a session handshake for each. Frames
 *  are captured without the cursor and returned upright in output pixels. */
class OutputCapture {
public:
  OutputCapture();
  ~OutputCapture();
  OutputCapture(const OutputCapture &) = delete;
  OutputCapture &operator=(const OutputCapture &) = delete;
  [[nodiscard]] bool open(const QString &outputName, QString &error);
  /// Grab the next frame. `timeoutMs` bounds the wait for the compositor to
  /// deliver damage (a fully static output would otherwise block up to 2 s).
  /// Returns false on timeout as well as on real failures, and `error` is set
  /// either way; poll sessionStopped() to tell a dead session from a quiet
  /// screen and simply retry the rest.
  [[nodiscard]] bool grab(QImage &image, QString &error, int timeoutMs = 2000);
  [[nodiscard]] bool isOpen() const;
  /// True once the compositor has stopped the session (output gone, mode
  /// change it will not resume from); further grabs cannot succeed.
  [[nodiscard]] bool sessionStopped() const;
  /** Pixel size the compositor announced for frames (empty until open). */
  [[nodiscard]] QSize bufferSize() const;
  void close();

private:
  struct State;
  std::unique_ptr<State> state_;
};

/** `monitor`'s next frame. `beforeFrame` as for captureMonitorPixels(). */
[[nodiscard]] bool captureOutputSurface(const MonitorInfo &monitor,
                                        QImage &image, QString &error,
                                        const std::function<void()> &beforeFrame = {});
[[nodiscard]] QString operationLogPath(const QString &imagePath);
[[nodiscard]] bool saveOperationLog(const QString &path, const OperationLog &log,
                                    QString &error);
[[nodiscard]] bool loadOperationLog(const QString &path, OperationLog &log,
                                    QString &error);
/** Restore a document's logical size from its operation log or, for flattened
 *  exports, its PNG metadata. Untagged images use their pixel dimensions. */
void describeFileCapture(CaptureData &capture, QImage image,
                         const OperationLog &log);
/** Returns an upright image for captured Wayland buffer contents. */
[[nodiscard]] QImage normalizeWaylandCapture(const QImage &image,
                                             std::uint32_t transform);
/** Flattens a document at the source's native pixels. `picture` is what
 *  the look's backdrop shows (CaptureLook::pictureId()), when it shows one. */
[[nodiscard]] QImage renderCapture(const CaptureData &capture,
                                   const QRectF &selection,
                                   const QVector<Annotation> &annotations,
                                   const CaptureLook &look,
                                   CanvasBoundaryMode boundaryMode =
                                       CanvasBoundaryMode::Framed,
                                   const QImage &picture = {});
/** Logical size of a flattened render, including backdrop and canvas growth,
 *  using the same pixel scale as renderCapture. */
[[nodiscard]] QSize renderedCaptureLogicalSize(const CaptureData &capture,
                                                const QSize &renderedSize);
/** Loads the current Wayland clipboard image. */
[[nodiscard]] bool loadClipboardImage(QImage &image, QString &error);
[[nodiscard]] bool copyPngFileToClipboard(const QString &path, QString &error);
[[nodiscard]] bool copyImageToClipboard(const QImage &image, QString &error);
/** Puts already-encoded PNG bytes on the clipboard, for a caller that has
 *  more to check between the encode and the write. */
[[nodiscard]] bool copyPngToClipboard(const QByteArray &png, QString &error);
/** Copies and/or saves a capture without the editor. `cancelled`, asked
 *  before each write (recents, clipboard, Screenshots) and after the encode
 *  each one needs, stops the rest once it says yes, for a host whose request
 *  was superseded meanwhile. */
[[nodiscard]] bool quickOutput(QImage image, QuickOutputMode mode,
                               QString &error, const QSize &logicalSize = {},
                               const std::function<bool()> &cancelled = {});
[[nodiscard]] bool copyTextToClipboard(const QString &text, QString &error);
/** Paints one annotation. `arrowDisplayScale` affects only the on-screen tail
 *  legibility floor for Standard/Pointy arrows; exports use the default 1.0. */
void paintAnnotation(QPainter &painter, const Annotation &annotation,
                     qreal arrowDisplayScale = 1.0);
/** Visual extent of an arrow, including its head and stroke. The optional
 *  display scale matches the preview-only Standard/Pointy tail floor; canvas
 *  growth and exports use the natural 1.0 default. */
[[nodiscard]] QRectF arrowVisualBounds(const Annotation &annotation,
                                       qreal displayScale = 1.0);
/** The on-curve midpoint handle used to reshape Curved/Double arrows. */
[[nodiscard]] QPointF arrowCurveHandlePoint(const Annotation &annotation);
/** Shape-aware arrow hit test in annotation-space pixels. */
[[nodiscard]] bool arrowContainsPoint(const Annotation &annotation,
                                      const QPointF &point,
                                      qreal tolerance = 0.0);
[[nodiscard]] QPainterPath spotlightPath(const Annotation &annotation);
/**
 * Pixels of a composed canvas that the spotlights among `annotations`
 * magnify, when all of that canvas (`sourceRect`) maps onto `targetBounds`.
 * Lenses read a fraction of their own area, so a caller that composes the
 * canvas on every paint needs only this much of it. Null when none opens.
 */
[[nodiscard]] QRectF spotlightSampleBounds(const QVector<Annotation> &annotations,
                                           const QRectF &targetBounds,
                                           const QRectF &sourceRect);
/** `sourceRect` is the whole composed canvas in source pixels. `source` holds
 *  all of it, or only the part that starts at `sourceOrigin` within it. */
void paintSpotlights(QPainter &painter, const QImage &source,
                     const QRectF &targetBounds, const QRectF &sourceRect,
                     const QVector<Annotation> &annotations,
                     const QPoint &sourceOrigin = {});
/**
 * Paints the default annotation layer (spotlights, then vectors) in selection
 * space. Spotlights sample `redacted`, which must already include the
 * redaction layer so a loupe cannot magnify source pixels. A null
 * `sourceRect` means `redacted` is the whole canvas; otherwise the two follow
 * paintSpotlights().
 */
void paintDefaultLayer(QPainter &painter, const QImage &redacted,
                       const QRectF &logicalBounds,
                       const QVector<Annotation> &annotations,
                       qreal arrowDisplayScale = 1.0,
                       const QRectF &sourceRect = {},
                       const QPoint &sourceOrigin = {});
/**
 * Renders the selection region at `targetSize` for the redaction layer. The
 * result carries no annotations; callers overlay redactions with
 * applyRedactionsScaled and cache it while the selection is unchanged.
 */
[[nodiscard]] QImage renderSelectionBase(const CaptureData &capture,
                                         const QRectF &selection,
                                         const QSize &targetSize);
/**
 * Paints redaction annotations over a display-resolution selection image. The
 * source image MUST be the exact selection region scaled to `targetSize`;
 * annotations are selection-relative, spanning 0..`selection` size.
 */
QImage applyRedactionsScaled(QImage image, const QVector<Annotation> &redactions,
                             const QRectF &selection, const QSizeF &targetSize);
/** Creates or repairs a private directory owned by the current user. */
[[nodiscard]] bool ensurePrivateDirectory(const QString &path);
/** Turin's private screenshot runtime directory, `turinRuntimeDir()/snap`,
 *  or empty on failure. */
[[nodiscard]] QString secureRuntimeDirectory();
/**
 * Filename-safe token for a window class: lowercase, `[a-z0-9-]` only,
 * last segment of a reverse-DNS class, at most 24 characters. Empty when
 * nothing usable remains.
 */
[[nodiscard]] QString appFilenameSlug(const QString &appClass);
/**
 * Class of the window covering most of `selection` (preview coordinates),
 * or empty when no window overlaps it.
 */
[[nodiscard]] QString dominantAppClass(const QVector<WindowTarget> &windows,
                                       const QRectF &selection);
/** Suggested PNG destination from output config, without creating files.
 * Reads config: call on a worker. */
[[nodiscard]] QString suggestedScreenshotPath(const QString &appSlug = {});
/** Atomically saves flattened PNG pixels, preserving an existing file on
 * failure. The file gets `permissions` if given; otherwise a new file gets
 * the umask's, as any file the user makes would, and a replaced one keeps its
 * own. PNG encoding and disk I/O must run on a worker. */
[[nodiscard]] bool savePngFile(const QImage &image, const QString &path,
                              QString &error,
                              QFileDevice::Permissions permissions = {});
/**
 * A finished PNG on its way into the screenshots directory. It is written there
 * out of sight, so that whatever may still fail can do so before publish()
 * names it `turin-<yyyy-MM-dd_HH-mm-ss>[-<appSlug>].png`: other programs watch
 * that folder, and a file they have seen is no longer Turin's to take back. The
 * date leads so the folder always sorts chronologically. Without publish() the
 * file goes with this.
 */
class StagedScreenshot final {
public:
  explicit StagedScreenshot(const QByteArray &png, const QString &appSlug = {});
  /// The screenshot's path, or empty with `error` set.
  [[nodiscard]] QString publish(QString &error);

private:
  QString appSlug_;
  QTemporaryFile file_;
  QString error_;
};
/** Stages a PNG and publishes it at once. */
[[nodiscard]] QString savePngToScreenshots(const QByteArray &png, QString &error,
                                           const QString &appSlug = {});
/** Saves an already-rendered PNG without consuming the live pin's source,
 *  with the umask's permissions. */
[[nodiscard]] QString copySnapshotToScreenshots(const QString &sourcePath,
                                                QString &error);
/** A private PNG path in the runtime directory that no other call in this
 *  process returns. Keep it to overwrite one working file. */
[[nodiscard]] QString temporarySnapshotPath();
[[nodiscard]] QString pinnedSnapshotPath(int index);
void prunePinnedSnapshots();
/** Private runtime path for handing a live edit to the other editor
 *  presentation (overlay to window or back). */
[[nodiscard]] QString editorHandoffPath();
void pruneEditorHandoffs();
/** Writes a private handoff and an ownership marker for the receiving editor. */
bool saveEditorHandoff(const QImage &source, const QString &path,
                       const OperationLog &log, const QString &token,
                       QString &error);
/** Consumes only a handoff whose ownership marker matches the launch token. */
bool removeEditorHandoff(const QString &path, const QString &token);
/** Window size for a windowed editor: the capture at its logical size
 *  plus the chrome, where `legendHeight` is the measured key guide band,
 *  scaled down to fit inside `available` with a little margin, never
 *  smaller than a usable floor. */
[[nodiscard]] QSize editorWindowSize(const QSize &preview,
                                     const QSize &available,
                                     int legendHeight);
/** Saves a pinned snapshot plus a sidecar log recording the logical size,
 *  so editing the pin later reopens at the captured scale. */
[[nodiscard]] bool savePinnedSnapshot(QImage image, const QString &path,
                                      const QSize &logicalSize, QString &error,
                                      const QString &recentId = {},
                                      const QString &savedPath = {});
/** A finished screenshot, for a pin to show. */
struct PinnedCapture {
  /// Flattened, with its logical size noted in it (setPngLogicalSize()).
  QByteArray png;
  /// What the pin's process shows first (pinDisplayImage()); none for a pin
  /// that is up already.
  QImage card = {};
  QSize logicalSize = {};
  QString recentId = {};
  /// The user's own file of it, if it was saved.
  QString savedPath = {};
};
/** Writes a private snapshot of `capture` and launches a pin on it. Call on a
 *  worker. Returns the snapshot's path, or removes it on failure. */
[[nodiscard]] QString launchPinnedCapture(
    const PinnedCapture &capture, PinLifetime lifetime, QString &error,
    const std::function<bool(const QString &, const QStringList &)> &launcher = {});
/** Atomically writes a lossless PNG into the private runtime directory. */
[[nodiscard]] bool saveTemporarySnapshot(const QImage &image, QString path,
                                         QString &error);
[[nodiscard]] QString recognizeText(const QImage &image, QString &error);
/** What a capture notification hands the desktop. Linux: the
 *  omarchy-notification-send argv, the summary "Turin" and the message as
 *  the body; with an image, the click command follows --exec as separate
 *  words (program, then file URL) and nothing else comes after it, since
 *  --exec consumes the rest of the line unparsed. macOS: the toast's message,
 *  then the image a click opens. */
[[nodiscard]] QStringList
captureNotificationArguments(const QString &message,
                             const QString &imagePath = {});
/** Tells the user: a desktop notification on Linux, a toast on macOS. Linux
 *  also lists it in Turin's notifications file, so a recording that starts
 *  soon after can take it down, and while Turin records logs the message
 *  instead. Never waits. Any thread. */
void sendCaptureNotification(const QString &message,
                             const QString &imagePath = {});
