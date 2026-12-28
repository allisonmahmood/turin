#include <functional>
#pragma once

#include "capture.hpp"
#include "cut.hpp"
#include "overlay-chrome.hpp"
#include "palette-config.hpp"
#include "record-picker.hpp"
#include "recent-snaps.hpp"
#include "stroke-smoothing.hpp"

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QPlainTextEdit>
#include <QPixmap>
#include <QPointer>
#include <QRegion>
#include <QLineF>
#include <QTimer>
#include <QWidget>

#include <array>
#include <optional>
#include <memory>

class QDialog;
class QKeyEvent;
class QCloseEvent;
class QEnterEvent;
class QMouseEvent;
class QPaintEvent;
class QWheelEvent;

class QPainter;

class InlineTextEdit;
class ShortcutGuide;
class ScrollCapturePanel;
class PinSnapshotFile;
class UnclaimedPinSnapshot;
class OverlaySurface;
/// Corner radius for the dashed selection box around `annotation`, drawn
/// `inset` px outside its bounds. A rounded rectangle or text pill inside a
/// square box reads as a mistake, and while the radius is being set the box
/// is the only thing large enough to see it change on. 0 for every other kind.
[[nodiscard]] qreal selectionBoundsRadius(const Annotation &annotation,
                                          qreal inset);
/// Status text for a spotlight's magnification; 1x reads as "no zoom".
/// Status text for a spotlight: shape, zoom and ring, whichever one moved.
[[nodiscard]] QString spotlightStatusForTest(SpotlightShape shape,
                                             qreal magnification, qreal border);

/// The edit-phase key guide entries, shared by painting and by the
/// windowed layout that reserves room for the guide.
[[nodiscard]] QVector<QPair<QString, QString>> editorHotkeyEntries();

class CaptureEditor final : public QWidget {
  Q_OBJECT
public:
  enum class CaptureMode { Smart, Region, Scroll, Window, Fullscreen, File };

  /// windowedHandoff applies to fresh captures once they enter the edit phase.
  explicit CaptureEditor(CaptureData capture,
                         CaptureMode mode = CaptureMode::Region,
                         QuickOutputMode quickOutput = QuickOutputMode::None,
                         OperationLog log = {},
                         QWidget *parent = nullptr,
                         bool windowedHandoff = false);
  ~CaptureEditor() override;

signals:
  /** Emitted (GUI thread) after a background monitor capture finishes. */
  void captureReady(bool ok, const QString &error);
  /** The editor closed for good; its workers may still be writing. */
  void closed();
  /** Copying or saving the screenshot failed, and the editor is back with it. */
  void outputFailed(const QString &error);

public:
  /**
   * Kicks off the monitor pixel capture in the background. The overlay stays
   * interactive (showing a "Capturing…" state) until it lands, then emits
   * captureReady. Safe to call once, before entering the event loop. Window
   * discovery runs alongside the grab and is skipped when `includeWindows` is
   * false, for callers that never show the overlay.
   */
  void startCapture(CaptureMode mode, bool includeWindows);
  /**
   * startCapture() for a capture already under way. An editor not yet shown
   * paints nothing until it lands, so it can be shown, and its surface set up,
   * without getting into the capture.
   */
  void awaitCapture(CaptureMode mode, const QFuture<ScreenCapture> &capture);
  /** Does what the picker's first paint needs besides the screen itself, while
   *  that is still on its way: memory to paint into, and the fonts. */
  void prepareFirstPaint();
  /**
   * Moves the picker to the monitor under the pointer, when that is another
   * one and nothing has been picked yet: that monitor is captured on a worker,
   * then the overlay reopens there with it. The pointer leaving the overlay
   * leads to it: through askPointer() on Hyprland 0.57 and later, which send a
   * leave, and through motion outside the overlay before that.
   */
  void followPointer();
  /// Whether a followPointer() capture is in flight. Test accessor.
  [[nodiscard]] bool followingPointerForTest() const { return following_; }
  /// Whether Hyprland has been asked for the pointer and the answer is not
  /// yet handled. Test accessor.
  [[nodiscard]] bool askingPointerForTest() const { return asking_; }
  /**
   * Blocks until the in-flight snapshot persistence has drained, letting the
   * event loop run meanwhile. Returns whether the last write succeeded.
   * Headless smoke suite only.
   */
  bool waitForSnapshot();
  /**
   * Blocks until an in-flight export (finish) has completed, letting the
   * event loop run so completeFinish() can act. Headless smoke suite only.
   */
  void waitForExport();
  /**
   * Blocks until an in-flight recents-shelf reopen has completed, letting
   * the event loop run. Headless smoke suite only.
   */
  void waitForReopen();
  /** Renders the current selection and layer data for headless verification. */
  [[nodiscard]] QImage renderCurrentOutput() const;
  /**
   * Native-pixel readout drawn next to the pointer: the size of whatever frame
   * is being drawn, or the pointer position while no frame exists yet. Empty
   * when nothing is being measured. Public so the smoke suite can read the
   * number without scraping it back out of the rendered overlay.
   */
  [[nodiscard]] QString measurementText() const;
  /** Current monitor data (background capture may be in flight). */
  const CaptureData &captureData() const { return capture_; }
  [[nodiscard]] QRectF currentSelection() const { return selection_; }
  /** Annotation-space canvas, including any strips grown past the source. */
  [[nodiscard]] QRectF currentCanvasForTest() const { return layout_.canvas; }
  [[nodiscard]] const CaptureLook &currentLookForTest() const { return look_; }
  /** Applies a look as one undoable step, as the look popovers do. */
  void setLookForTest(const CaptureLook &look) { commitLook(look); }
  /** Canvas the edit view shows right now: the settled one, or the preview a
   *  carried layer or a label being typed gives it. */
  [[nodiscard]] QRectF liveCanvasForTest() const {
    return liveCanvas(liveLayers(cursor_)).rect;
  }
  [[nodiscard]] CanvasBoundaryMode currentCanvasBoundaryForTest() const {
    return canvasBoundaryMode_;
  }
  /** Fitted canvas and source-frame geometry used by headless interactions. */
  [[nodiscard]] QRectF sourceFrameWidgetRectForTest() const {
    return sourceFrameWidgetRect();
  }
  [[nodiscard]] QPointF annotationPointToWidgetForTest(
      const QPointF &point) const {
    return sourceFrameWidgetRect().topLeft() + point * editScale();
  }
  [[nodiscard]] const QVector<Annotation> &currentAnnotationsForTest() const {
    return annotations_;
  }
  [[nodiscard]] const QVector<Operation> &operationLog() const { return ops_; }
  [[nodiscard]] int operationIndex() const { return opIndex_; }
  [[nodiscard]] QString workingSourcePath() const { return snapshotPath_; }
  [[nodiscard]] QString workingLogPath() const;
  bool restoreOperationLog(const QString &path, QString &error);
  /** Return edits to the originating pin when dismissing this document. */
  void setPinDocument(std::shared_ptr<PinSnapshotFile> document) {
    pinDocument_ = std::move(document);
  }

  /**
   * Disables working-snapshot persistence. The hidden editor behind instant
   * fullscreen quick output has no overlay to check, so persisting a snapshot
   * for it would render the full capture for nothing and stall process exit.
   */
  void setSuppressSnapshots(bool suppress) { suppressSnapshots_ = suppress; }

protected:
  bool eventFilter(QObject *watched, QEvent *event) override;
  void closeEvent(QCloseEvent *event) override;
  void keyPressEvent(QKeyEvent *event) override;
  bool focusNextPrevChild(bool next) override;
  void keyReleaseEvent(QKeyEvent *event) override;
  void showEvent(QShowEvent *event) override;
  void hideEvent(QHideEvent *event) override;
  void enterEvent(QEnterEvent *event) override;
  void leaveEvent(QEvent *event) override;
  void mouseMoveEvent(QMouseEvent *event) override;
  void mouseDoubleClickEvent(QMouseEvent *event) override;
  void mousePressEvent(QMouseEvent *event) override;
  void mouseReleaseEvent(QMouseEvent *event) override;
  void paintEvent(QPaintEvent *event) override;
  void resizeEvent(QResizeEvent *event) override;
  void wheelEvent(QWheelEvent *event) override;

public:
  enum class Tool {
    Select,
    Arrow,
    Line,
    Freehand,
    Highlighter,
    Spotlight,
    Marker,
    Rectangle,
    Ellipse,
    Redact,
    Cut,
    Text,
    Ocr,
    Eyedropper
  };

private:
  /// Record: an area is picked in record mode and the record bar is up.
  enum class Phase { Select, Export, Edit, Record };
  enum class OutputMode { Copy, Save, Both, CopyAndPreview };
  enum class HighlighterMode { Snap, Normal };
public:
  enum class Interaction {
    None,
    Move,
    /// The two ends of a line or arrow, and the single handle on the kinds
    /// that have only one (a text's wrap width).
    ResizeStart,
    ResizeEnd,
    /// The on-curve midpoint handle that bends a Curved/Double arrow.
    ResizeControl,
    /// A box's eight handles, in the same clockwise order as the crop ones.
    ResizeTopLeft,
    ResizeTop,
    ResizeTopRight,
    ResizeRight,
    ResizeBottomRight,
    ResizeBottom,
    ResizeBottomLeft,
    ResizeLeft,
    CropTopLeft,
    CropTop,
    CropTopRight,
    CropRight,
    CropBottomRight,
    CropBottom,
    CropBottomLeft,
    CropLeft
  };

private:

  struct ToolbarButton {
    QRectF rect;
    QString action;
    QString label;
    QString tooltip;
    QColor color;
  };

  struct OcrResult {
    QString text;
    QString error;
  };
  /// What the export worker hands back: the saved path (Save/Both) or an
  /// error. Rendering, PNG encoding and the clipboard round trip all run off
  /// the UI thread; a tall scroll capture takes seconds to encode.
  struct FinishResult {
    OutputMode mode = OutputMode::Copy;
    QString saved;
    QString error;
    bool snapshotsSuppressed = false;
    bool savedPreview = false;
    /// Set on a result that comes ahead of the final one: what the preview
    /// shows, before anything is encoded (setPreviewOpener()).
    QImage card = {};
    /// The snapshot that preview gets, on the final one.
    std::shared_ptr<UnclaimedPinSnapshot> preview = {};
  };
  /// What reopening a shelved capture reads off disk: the full-resolution
  /// source plus its operation log. Loaded on the worker pool, not the UI
  /// thread, since a shelved stitched capture can be tens of megapixels.
  struct ReopenResult {
    RecentSnap recent;
    QImage image;
    OperationLog log;
    QString error;
  };

  struct EditState {
    QVector<Annotation> annotations;
    CaptureLook look = CaptureLook::plain();
    CanvasBoundaryMode canvasBoundary = CanvasBoundaryMode::Framed;
    QRectF selection;
    int selectedAnnotation = -1;
    QVector<int> selectedAnnotations;
    int nextMarker = 1;
    QVector<CutOp> cuts;
  };

  [[nodiscard]] QRectF annotationBounds(const Annotation &annotation) const;
  void selectAllAnnotations();
  [[nodiscard]] bool annotationSelected(int index) const;
  /// What a pointer event reports, or nothing until a key event has confirmed
  /// it. A binding with a modifier in it, such as the README's ALT + SHIFT + 4,
  /// leaves that modifier held as the overlay takes focus. Its release goes to
  /// the compositor's binding rather than to us, so Qt keeps reporting it
  /// held.
  [[nodiscard]] Qt::KeyboardModifiers
  heldModifiers(Qt::KeyboardModifiers reported) const {
    return modifiersSeen_ ? reported : Qt::KeyboardModifiers(Qt::NoModifier);
  }
  /// Every handle a layer offers, with what dragging it does: two ends for a
  /// line or arrow, four corners for a counter, eight for anything with a box
  /// (the four sides stretch one axis), one for a text's wrap width.
  [[nodiscard]] QVector<QPair<QPointF, Interaction>>
  annotationHandles(const Annotation &annotation) const;
  /// Which handle of the selected layer is under `point`, if any. Asked
  /// before what shape is under the pointer, since a handle can sit outside
  /// the layer it belongs to.
  [[nodiscard]] Interaction selectedHandleAt(const QPointF &point) const;
  [[nodiscard]] Interaction pointerHandle() const;
  [[nodiscard]] bool draggingPointHandle() const;
  [[nodiscard]] Qt::CursorShape handleCursorShape(Interaction handle) const;
  /// Moves the edges a box handle owns, keeping the opposite ones put; Shift
  /// on a corner keeps the proportions.
  void applyBoxResize(Annotation &annotation, Interaction handle,
                      const QPointF &point, const QRectF &original);
public:
  /// Number of annotation layers. Test accessor.
  [[nodiscard]] int annotationCountForTest() const {
    return static_cast<int>(annotations_.size());
  }
  /// Currently armed tool. Test accessor: cursor shape is a poor proxy, since
  /// what is under the pointer changes it.
  [[nodiscard]] Tool armedToolForTest() const { return tool_; }
  /// Apply a cut as if the user had dragged that band. Test hook: operate on
  /// a fixture raster without going through widget coordinates.
  void applyCutForTest(CutOp cut) { commitCut(std::move(cut)); }
  /// Composed source after cuts. Test accessor: insert-band smoke checks
  /// the transparent gap on the working image, not the flattened export.
  [[nodiscard]] QImage composedSourceForTest() const { return capture_.source; }
  /// Number of selected layers. Test accessor.
  [[nodiscard]] int selectedCountForTest() const {
    return static_cast<int>(selectedAnnotations_.size());
  }
  /** The editor runs as a normal compositor window, not the overlay. */
  void setWindowedPresentation(bool windowed) {
    windowedPresentation_ = windowed;
  }
  /** A windowed editor's backdrop: solid, or the overlay's see-through
   *  dim. Solid also drops the translucent surface: an alpha window shows
   *  the desktop through any repaint gap while resizing or zooming. */
  void setWindowedBackdropOpaque(bool opaque) {
    windowedBackdropOpaque_ = opaque;
    if (windowedPresentation_ && opaque)
      setAttribute(Qt::WA_TranslucentBackground, false);
  }
  /** Top of the content band (below the pinned chrome in a window). */
  [[nodiscard]] qreal contentBandTop() const;
  void setOcrOverlayForTest(const QRectF &region, const QString &text) {
    ocrRegion_ = region;
    ocrResultText_ = text;
    ocrClock_.restart();
    update();
  }
  /// Holds persistence open during the handoff smoke test.
  void setSnapshotFutureForTest(const QFuture<bool> &future) {
    snapshotBusy_ = true;
    snapshotWatcher_.setFuture(future);
  }
  /// Starts a new selection without invoking live scrolling capture.
  void returnToSelectForTest() { returnToSelect(); }
  /// Blocks until the backdrop pictures this document refers to are loaded.
  void waitForPictures();
  /// Holds output open to verify destruction preserves worker-owned files.
  void setFinishFutureForTest(QFuture<bool> future) {
    finishWatcher_.setFuture(future.then([](bool) { return FinishResult{}; }));
  }
  /// Exercises output/handoff without starting another smoke-test process.
  /** Opens a preview in the host's own process, showing `card`; null when it
   *  cannot. With one set, a preview shows as soon as its capture is rendered,
   *  while that is still being saved and copied. Otherwise it is a process
   *  started once both are done. */
  using PreviewOpener = std::function<QWidget *(const QImage &card)>;
  void setPreviewOpener(PreviewOpener opener) { previewOpener_ = std::move(opener); }
  void setProcessLauncherForTest(
      std::function<bool(const QString &, const QStringList &)> launcher) {
    processLauncher_ = std::move(launcher);
  }
  /** Re-presents this edit in the other editor (window or overlay) by
   *  spawning it on the handoff document and closing this one once that is
   *  launched; on macOS, once it is ready, so a failure keeps this one. */
  void handOffEditor(bool toWindow);
  /// The overlay surface this editor lives on; null in a window or a test.
  /// The scroll state toggles its keyboard while the page underneath is live.
  void setOverlaySurface(OverlaySurface *overlay) { overlay_ = overlay; }
  /// Closes as Escape finally does, for a host replacing the editor: an
  /// edited capture goes to the recents shelf, or back to its pin, first,
  /// and an open Save As is cancelled. An export, handoff, pin or dismissal
  /// already under way closes it when done; a failed one leaves it open.
  void dismiss();
  /// Whether nothing the destructor waits for still runs, so a host that
  /// outlives editors can delete a closed one without its GUI thread waiting.
  /// Whether a screenshot is on its way out: picked, and not copied and saved
  /// yet. Quitting now would lose its preview.
  [[nodiscard]] bool outputting() const { return finishing_ || phase_ == Phase::Export; }
  [[nodiscard]] bool workersIdle() const;
  /// Whether the select phase is in scroll mode. Test accessor.
  [[nodiscard]] bool scrollModeForTest() const { return scrollMode_; }
  /// Hands a stitched image to the editor as the scroll panel would. Test hook.
  void adoptStitchedForTest(const QImage &image) { adoptStitched(image); }
  /// Whether the scroll panel is up. Test accessor.
  [[nodiscard]] bool scrollPanelActiveForTest() const {
    return scrollPanel_ != nullptr;
  }
  [[nodiscard]] QRectF scrollPillRectForTest() const {
    return scrollPillRect();
  }
  /// Blocks until the shelf has been listed; false when it is empty.
  bool waitForRecents();
  /// Whether the shelf is fanned out. Test accessor.
  [[nodiscard]] bool recentsOpenForTest() const { return recentsOpen_; }
  /// Widget rect of shelf card `index` at its settled position (fanned when
  /// open, stacked when not), or null. Test accessor.
  [[nodiscard]] QRectF recentCardRectForTest(int index) const;
  [[nodiscard]] int recentCountForTest() const {
    return static_cast<int>(recents_.size());
  }
  /// Current status line. Test accessor.
  [[nodiscard]] QString statusForTest() const { return status_; }
  /// Text-height I-beam in annotation coordinates, or an empty rect when the
  /// Snap highlighter has no text row near the pointer. Test accessor.
  [[nodiscard]] QRectF highlighterPreviewRectForTest() const;
  /// Whether the highlighter is in its default text-row snapping mode.
  [[nodiscard]] bool highlighterSnapModeForTest() const {
    return highlighterMode_ == HighlighterMode::Snap;
  }
  /// Active highlighter button geometry. Test accessor for repeated-tool
  /// behavior without duplicating the responsive toolbar layout.
  [[nodiscard]] QRectF highlighterToolbarRectForTest() const;
  [[nodiscard]] QRegion pointerMotionRegionForTest(const QPointF &point) const {
    return pointerMotionRegion(point);
  }
  [[nodiscard]] QRegion windowHoverDamageForTest(int oldIndex,
                                                  int newIndex) const {
    return windowHoverDamage(oldIndex, newIndex);
  }
  /// Whether the selection chrome is currently stepped back for an adjustment.
  /// Test accessor.
  [[nodiscard]] bool selectionFadedForTest() const {
    return adjustingSelection_;
  }
  [[nodiscard]] bool colorPaletteOpenForTest() const {
    return colorPaletteOpen_;
  }
  [[nodiscard]] bool customColorPickerOpenForTest() const {
    return customColorPickerOpen_;
  }
  [[nodiscard]] bool shapeMenuOpenForTest() const { return shapeMenuOpen_; }
  /// The look popover open under the toolbar, if any.
  enum class LookPopover { None, Backdrop, Frame, Glass };
  [[nodiscard]] LookPopover lookPopoverForTest() const { return lookPopover_; }
  [[nodiscard]] QRectF lookPopoverRectForTest() const { return lookPopoverRect(); }
  /// Center of a control in the open look popover ("aurora", "padding",
  /// "aspect-wide", …), or (-1,-1).
  [[nodiscard]] QPoint lookControlCenterForTest(const QString &id) const;
  [[nodiscard]] QRectF lookControlRectForTest(const QString &id) const;
  /// Whether window selection is active in the select phase. Test accessor.
  [[nodiscard]] bool windowModeForTest() const { return windowMode_; }
  /// Whether clicks are inferred as window/fullscreen while drags stay areas.
  [[nodiscard]] bool smartModeForTest() const { return smartMode_; }
  /// The aspect a dragged area is held to, as Tab cycles it. Test accessor.
  [[nodiscard]] QString regionAspectLabelForTest() const {
    return regionAspectLabel();
  }
  /// Where the image is drawn on screen right now (widget pixels), and the
  /// annotation-space-to-widget scale. Test accessor: lets a test compute
  /// exact click/expectation points from real geometry instead of hand math.
  [[nodiscard]] QRectF editImageRectForTest() const { return editImageRect(); }
  [[nodiscard]] QRectF editViewportRectForTest() const { return editViewportRect(); }
  [[nodiscard]] qreal editScaleForTest() const { return editScale(); }
  [[nodiscard]] QPointF toAnnotationPointForTest(const QPointF &widget) const {
    return toAnnotationPoint(widget);
  }
  /// Inverse of toAnnotationPoint: annotation-space → widget pixels.
  [[nodiscard]] QPointF toScreenPointForTest(const QPointF &annotation) const {
    const qreal scale = editScale();
    return editImageRect().topLeft() +
           annotation * (scale > 0.001 ? scale : 0.001);
  }
  /// Center of the toolbar button whose action is `action` (e.g.
  /// "tool-arrow"), or (-1,-1) if not found. Test accessor: a click position
  /// that survives the toolbar's own layout changing.
  [[nodiscard]] QPoint toolbarButtonCenterForTest(const QString &action) const {
    const QRectF button = toolbarButtonRectForTest(action);
    return button.isEmpty() ? QPoint(-1, -1) : button.center().toPoint();
  }
  [[nodiscard]] QRectF toolbarButtonRectForTest(const QString &action) const {
    for (const ToolbarButton &button : toolbarButtons())
      if (button.action == action || button.action.startsWith(action + '-'))
        return button.rect;
    return {};
  }
  [[nodiscard]] QRectF colorPaletteRectForTest() const {
    return colorPaletteRect();
  }
  [[nodiscard]] QRectF customColorPanelRectForTest() const {
    return customColorPanelRect();
  }
  [[nodiscard]] QRectF textSizePanelRectForTest() const {
    return textSizePanelRect();
  }
  /// Record mode: the picker hands its area to the video process instead of
  /// capturing it (`turin --record` opens it so). V toggles it.
  void setRecordMode(bool record);
  [[nodiscard]] bool recordModeForTest() const { return recordMode_; }
  [[nodiscard]] QPoint modeSwitchCenterForTest(bool record) const {
    return modeSwitchRects()[record ? 1 : 0].center().toPoint();
  }
  /// Whether an area is picked and the record bar is up. Test accessor.
  [[nodiscard]] bool recordBarShownForTest() const { return phase_ == Phase::Record; }
  [[nodiscard]] QRectF recordBarRectForTest() const { return recordBarRect(); }
  [[nodiscard]] QPoint recordBarItemCenterForTest(const QString &id) const;
  /// The request Enter would hand off now. Test accessor.
  [[nodiscard]] RecordRequest recordRequestForTest() const { return recordRequest(); }
  /// Replaces the video-process handoff, as the smoke suite cannot run one.
  void setRecordHandoffForTest(std::function<QString(const RecordRequest &)> handoff) {
    recordHandoff_ = std::move(handoff);
  }
  /// Replaces captureWindowPixels(), as no smoke suite has a covered window.
  using WindowPixels =
      std::function<bool(const MonitorInfo &, const WindowTarget &, QImage &, QString &)>;
  void setWindowPixelsForTest(WindowPixels pixels) { windowPixels_ = std::move(pixels); }
  /// Blocks until the record bar's devices are listed. Test accessor.
  void waitForRecordDevices();
  /// The handoff Enter started; finished once the video process has it.
  [[nodiscard]] QFuture<QString> recordHandoffForTest() const {
    return recordHandoffFuture_;
  }
  /// Whether the overlay is still in the select phase. Test accessor.
  [[nodiscard]] bool selectingForTest() const { return phase_ == Phase::Select; }
  /// Whether a confirmed quick capture is being exported without showing Edit.
  [[nodiscard]] bool exportingForTest() const { return phase_ == Phase::Export; }
  /// Whether the annotation editor is visible. Test accessor.
  [[nodiscard]] bool editingForTest() const { return phase_ == Phase::Edit; }
  [[nodiscard]] bool textSizeMenuOpenForTest() const { return textSizeMenuOpen_; }
  /// The toolbar tooltip the edit view shows now, if any. Test accessor.
  [[nodiscard]] QString toolbarTooltipForTest() const {
    return toolbarTooltip(toolbarButtons()).second;
  }

private:
  /// What the armed tool is currently set to, for the status line: shown on
  /// arming so its options are discoverable without trying them.
  [[nodiscard]] QString toolStatus() const;
  [[nodiscard]] QString highlighterStatus() const;
  [[nodiscard]] QString highlighterTooltip() const;
  /// The tooltip to show under the pointer, or for the armed tool, and the
  /// button it belongs to; none over an open popover or menu, which sits
  /// right where it would.
  [[nodiscard]] std::pair<QRectF, QString>
  toolbarTooltip(const QVector<ToolbarButton> &buttons) const;
  void activateHighlighter();
  [[nodiscard]] int annotationAt(const QPointF &point) const;
  /// Whether the armed tool picks a layer up rather than working over it.
  /// Moves a layer to the top of the stack, remapping every index that
  /// pointed into it. Returns where it ended up.
  int raiseAnnotation(int index);
  [[nodiscard]] bool toolGrabsLayer(int index) const;
  /// Whether a press here would grab a layer, which is what the cursor reads.
  [[nodiscard]] bool pointerGrabsLayer() const;
  /// Topmost layer whose *edge* is under `point`. Areas that a drawing tool
  /// should be able to draw across, such as redactions, spotlights and filled
  /// shapes, are grabbable only by their border, so their interiors stay
  /// canvas.
  [[nodiscard]] int annotationEdgeAt(const QPointF &point) const;
  [[nodiscard]] bool annotationContains(const Annotation &annotation,
                                        const QPointF &point,
                                        bool edgeOnly) const;
  [[nodiscard]] int hoveredSpotlightAt(const QPointF &position) const;
  [[nodiscard]] QRectF normalizedSelection(const QPointF &first,
                                           const QPointF &second) const;
  // Clear the toolbar group's padding, outline and shadow.
  static constexpr qreal kPopoverGap = 12;
  [[nodiscard]] QRectF colorPaletteRect() const;
  [[nodiscard]] QRectF customColorPanelRect() const;
  [[nodiscard]] QRectF shapeMenuRect() const;
  [[nodiscard]] QRectF textSizePanelRect() const;
  [[nodiscard]] QVector<QRectF> cropHandleRects() const;
  [[nodiscard]] int cropHandleAt(const QPointF &point) const;
  /// Fit-to-window rect for the selection (unaffected by the view zoom/pan).
  [[nodiscard]] QRectF baseImageRect() const;
  /// Top of the toolbar row: just under the tab strip's fixed bottom edge,
  /// independent of the image, so the two can never overlap.
  [[nodiscard]] QSizeF windowLegendSize() const;
  [[nodiscard]] QVector<QPair<QString, QString>> captureHotkeyEntries() const;
  [[nodiscard]] QString regionAspectLabel() const;
  void cycleRegionAspect(bool forward);
  mutable int legendWidth_ = -1;
  mutable QSizeF legendSize_;
  [[nodiscard]] qreal toolbarTop() const;
  /// How much vertical room the toolbar actually needs at the current window
  /// width — the image's top margin, not a guessed constant.
  [[nodiscard]] qreal imageTopMargin() const;
  /// editImageRect clipped to the viewport band. Zoomed past fit the image
  /// runs beyond the band; the chrome that frames it (crop outline, handles,
  /// shadow) frames what is visible, not the off-screen edges.
  [[nodiscard]] QRectF visibleEditImageRect() const;
  [[nodiscard]] QRectF editViewportRect() const;
  /// Top edge the chrome (toolbar, popovers) anchors above: the fit rect at
  /// zoom 1, the viewport band once zoomed (the content fills it then).
  [[nodiscard]] qreal chromeAnchorTop() const;
  /// baseImageRect transformed by the current view zoom and pan (content and
  /// annotations map through this). Crop drags hold the source mapping fixed
  /// until release. Otherwise equals baseImageRect at zoom 1.
  [[nodiscard]] QRectF editImageRect() const;
  /// Fullscreen content band where a canvas-growing tool may begin outside
  /// the current canvas, excluding the toolbar and bottom status chrome.
  [[nodiscard]] QRectF annotationWorkspaceRect() const;
  /// Whether the armed tool may start at this widget position: source-based
  /// tools stay on the screenshot, while paint-producing tools may use the
  /// canvas and its surrounding workspace.
  [[nodiscard]] bool canStartAnnotationAt(const QPointF &position) const;
  /// The unmodified screenshot's frame inside the possibly-grown canvas.
  [[nodiscard]] QRectF sourceFrameWidgetRect() const;
  [[nodiscard]] qreal editScale() const;
  /// Multiplier from the fit scale to the largest useful zoom (1 source px ->
  /// a few screen px); 1.0 when the image already fits comfortably.
  [[nodiscard]] qreal maxViewZoom() const;
  /// Set the view zoom (clamped to [1, maxViewZoom]) keeping `focus` (a widget
  /// point) over the same image pixel; then re-clamp the pan.
  void setViewZoom(qreal zoom, const QPointF &focus);
  void panView(const QPointF &delta);
  void resetView();
  void clampViewOffset();
  [[nodiscard]] QPointF toAnnotationPoint(const QPointF &position) const;
  [[nodiscard]] QPointF toUnclampedAnnotationPoint(const QPointF &position) const;
  /// Counters sit just ahead of the pointing-hand hotspot, as though its tip
  /// is placing them. The lead is screen-space so zooming never moves the
  /// counter closer to or farther from the cursor.
  [[nodiscard]] QPointF markerPlacementPoint(const QPointF &position) const;
  [[nodiscard]] bool selectedLayerAcceptsPoint(const QPointF &point) const;
  [[nodiscard]] QRectF sourceRect(const QRectF &logicalRect) const;
  [[nodiscard]] QPointF sourcePoint(const QPointF &logicalPoint) const;
  [[nodiscard]] QRectF mapWidgetToPreview(const QRectF &widgetRect) const;
  [[nodiscard]] QRectF mapPreviewToWidget(const QRectF &previewRect) const;
  [[nodiscard]] int windowAt(const QPointF &position) const;
  [[nodiscard]] int windowInDirection(int current, int key) const;
  /// Toolbar buttons laid out left to right in their logical groups
  /// (history, style, tools, actions). When `groupDividers` is non-null, the
  /// midpoint x of each gap between groups is appended to it, in widget
  /// space, for the divider lines drawn between clusters.
  [[nodiscard]] QVector<ToolbarButton>
  toolbarButtons(QVector<QRectF> *groups = nullptr,
                 bool includeSubmenus = true) const;
  [[nodiscard]] QRectF toolbarButtonRect(const QString &action) const;
  [[nodiscard]] QColor annotationColor() const;
  [[nodiscard]] QLineF creationSpan(const QPointF &rawEnd) const;
  [[nodiscard]] QPointF
  constrainedResizeEndpoint(const Annotation &annotation,
                            const QPointF &candidate, const QPointF &fixed,
                            const QPointF &originalMoving) const;

  /// Commits what is in the inline editor. `keepSelected` leaves the text
  /// layer selected afterwards (Esc), so Backspace or Del can remove it.
  void acceptText(bool keepSelected = false);
  void applyCustomColor(const QPointF &position);
  void applyEditState(const EditState &state);
  void cancelActiveDragForHistory();
  /// Opens the inline editor at `point` with room for `lineCapacity` lines:
  /// Enter moves to the next line while there is room, and commits on the
  /// last one; Shift+Enter always adds a line's room.
  void beginText(const QPointF &point, int annotationIndex = -1,
                 int lineCapacity = 1);
  void chooseWindow(int index);
  void setScrollMode(bool enabled);
  void selectFullscreen();
  /// Back from the editor to the select phase: the op log is dropped and the
  /// frozen screen is offered again for a new region or window.
  void returnToSelect();
  void dismissEditor(bool remember = true);
  [[nodiscard]] OperationLog currentOperationLog() const;
  void cancelEditInteraction();
  /// Scroll capture takes over the surface with `region` drawn.
  void startScrollCapture(const QRect &region);
  /// Tears the scroll panel down; the surface is whole again.
  void endScrollCapture();
  /// A stitched scroll capture becomes the image being edited.
  void adoptStitched(const QImage &image);
  /// The editor's other mode of working: not a region of the frozen screen
  /// but an image handed to it, with the op log it was last edited with.
  /// `kind` records which coordinate space produced it.
  void adoptImage(QImage image, OperationLog log, CaptureMode kind,
                  const QString &status);
  /// Leaves the select phase with a drawn region: edit it, or scroll it.
  void commitRegion(const QRectF &region, const QString &editStatus);
  /// Whether there is a live screen behind this capture to re-select from
  /// (not a file, clipboard image or stitched result).
  [[nodiscard]] bool hasLiveScreen() const;
  /// Small pill under the image in the edit phase offering scroll capture of
  /// the drawn region; null when not offered.
  [[nodiscard]] QRectF scrollPillRect() const;
  /// The shelf of earlier captures along the right edge of the select
  /// overlay: a stack of small cards that fans out under the pointer, each
  /// reopening its capture in place of taking a new one.
  struct RecentCard {
    QRectF rect;
    qreal rotation = 0.0;
  };
  void loadRecents();
  [[nodiscard]] QVector<RecentCard> recentCards(qreal fan) const;
  [[nodiscard]] QRectF recentsHotZone() const;
  [[nodiscard]] int recentAt(const QPointF &position) const;
  void setRecentsOpen(bool open);
  void trackRecentsHover();
  void paintRecents(QPainter &painter);
  void reopenRecent(int index);
  void completeReopenRecent(const ReopenResult &result);
  /// Starts a fresh document with the last-used look, the wallpaper it
  /// shows being the one resolved when this overlay opened.
  void seedLook();
  /// Gives every look without a wallpaper id this overlay's wallpaper, once
  /// it is resolved; resolves it now if nothing has asked for it yet (a
  /// reopened document that never showed one).
  void adoptWallpaper();
  /// Loads the pictures `ids` name, and with `resolveWallpaper` stores the
  /// current Omarchy wallpaper first, all on a worker.
  void requestPictures(QStringList ids, bool resolveWallpaper = false);
  /// Whatever the current look's backdrop shows is loaded (or known to be
  /// missing), and no look showing the wallpaper waits for its id, so an
  /// export can render it and the log can be kept.
  [[nodiscard]] bool picturesReady() const;
  /// Runs `action` now if picturesReady(), else once it is. A later call
  /// replaces an action still waiting.
  void whenPicturesReady(std::function<void()> action);
  /// The decoded picture `look`'s backdrop shows; null when it shows none or
  /// it is not loaded.
  [[nodiscard]] QImage lookPicture(const CaptureLook &look) const;
  /// Flattens the document as it stands now, on whatever thread calls it.
  [[nodiscard]] std::function<QImage()> renderer() const;
  void duplicateSelectedAnnotation();
  [[nodiscard]] EditState editState() const;
  void refreshCanvasRect();
  /** Whether `canvas` reaches past the source frame on any side. */
  [[nodiscard]] bool exceedsSourceFrame(const QRectF &canvas) const;
  void enterEdit(QString status);
  /// Routes a confirmed screen selection to quick export or the editor.
  void enterSelectedCapture(QString editStatus);
  /// A confirmed quick capture exports in place without exposing editor chrome.
  void enterExport();
  void ensureTextEditor();
  void layoutTextEditor();
  [[nodiscard]] bool textEditing() const;
public:

private:
  void scheduleSnapshot();
  void startSnapshotRender();
  void pinSnapshot();
  void commitOp(Operation op);
  void commitAnnotate(Annotation annotation);
  void commitPatch(const QVector<int> &indices);
  void commitDelete(const QVector<int> &indices);
  void commitCrop(const QRectF &crop);
  void commitCut(CutOp cut);
  [[nodiscard]] bool cutInsertHint() const;
  /// Replaces the look as one undoable step and remembers it for the next
  /// capture.
  void commitLook(const CaptureLook &look, const QString &status = {});
  void commitCanvasBoundary(CanvasBoundaryMode mode);
  void cycleCanvasBoundary(bool reverse);
  void cycleBackground();
  void replayLog();
  void redoEdit();
  void selectWindowInDirection(int key);
  friend bool runSaveAsSmoke(QString &error);
  void cancelSaveAs();
  void restoreSaveAsFocus();
  /// Shows a chooser the way every chooser over the overlay is shown: the
  /// overlay hides and gives up the keyboard so the floating dialog can take
  /// it, and returns once the dialog has fully closed. `done` then runs with
  /// whether it was accepted, unless a newer chooser or closing the editor
  /// made it stale.
  void openChooser(QDialog *dialog, std::function<void(bool accepted)> done);
  void saveAs();
  void showSaveAsDialog(const QString &suggested);
  void saveAsToPath(const QString &path);
  /// The Colour… and Image… backdrops: a floating chooser, then one Look.
  void chooseBackdropColour();
  void chooseBackdropImage();
  void finish(OutputMode mode);
  void completeFinish(const FinishResult &result);
  /// From finish() until its outcome is known.
  bool finishing_ = false;
  void handleEscape();
  void handleToolbar(const QString &action);
  void paintEdit(QPainter &painter);
  /// A control in a look popover: a backdrop swatch, a slider, one segment
  /// of a segmented row, or that row's label.
  struct LookControl {
    enum class Kind { Swatch, Slider, Segment, Label };
    Kind kind = Kind::Swatch;
    QRectF rect;
    QString id;
    QString label;
    bool selected = false;
  };
  [[nodiscard]] QRectF lookPopoverRect() const;
  [[nodiscard]] QVector<LookControl> lookControls() const;
  void paintLookPopover(QPainter &painter);
  /// Opens, keeps or closes the look popovers as the pointer moves, the way
  /// the palette does. Returns whether anything shown changed.
  bool trackLookPopover();
  /// A press inside the open popover. Returns whether it was consumed.
  bool pressLookPopover(const QPointF &point);
  /// A slider drag previews the look live and commits it once, on release,
  /// as one undo step.
  void dragLookSlider(const QPointF &point);
  void releaseLookSlider();
  void applyLookControl(const QString &id);
  [[nodiscard]] QString lookStatus(const CaptureLook &look) const;
  /// The picker's Screenshot | Record switch, and which segment is where.
  [[nodiscard]] std::array<QRectF, 2> modeSwitchRects() const;
  void paintModeSwitch(QPainter &painter);
  /// A control on the record bar or in its open device menu.
  struct RecordBarItem {
    QRectF rect;
    QString id;
    QString label;
    bool on = false;
  };
  [[nodiscard]] QRectF recordBarRect() const;
  [[nodiscard]] QVector<RecordBarItem> recordBarItems() const;
  [[nodiscard]] QVector<RecordBarItem> recordMenuItems() const;
  void paintRecordBar(QPainter &painter);
  /// The picked area, in logical pixels relative to the monitor.
  [[nodiscard]] QRectF recordArea() const;
  /// Whether the pick is a window recorded by itself, wherever it goes,
  /// rather than the part of the screen it is on.
  [[nodiscard]] bool recordsWindow() const;
  [[nodiscard]] RecordRequest recordRequest() const;
  /// An area was picked in record mode: show the bar rather than capture.
  void enterRecordSetup();
  bool pressRecordBar(const QPointF &point);
  bool recordKey(QKeyEvent *event);
  /// Hands the request to the video process and leaves.
  void startRecording();
  void cycleRecordDevice(bool camera);
  void paintSelect(QPainter &painter);
  void paintSelectChrome(QPainter &painter);
  void refreshBackdropCache();
  void refreshComposedCapture();
  void runOcr(const QRectF &localSelection = {});
  void dismissOcrOverlay();
  void paintOcrOverlay(QPainter &painter, const QRectF &image, qreal scale);
  /// Shows `status` in the status pill verbatim. A key hint goes through
  /// platformKeyText() as a literal, before .arg(), so the file names, window
  /// titles and errors interpolated into it stay as they are.
  void setStatus(QString status);
  /** Default-layer annotations as the edit view shows them right now. */
  struct LiveLayers {
    /// Committed layers, minus the one being typed into, plus `preview`.
    QVector<Annotation> annotations;
    /// Index of the layer in progress (a dragged-out shape or the counter
    /// ghost), or -1.
    int preview = -1;
    /// A drag or an off-canvas ghost may show layers past the settled canvas.
    bool carried = false;
  };
  /** What paintEdit() draws for the pointer at `pointer`; pointer damage
   *  reads the same layers so the two cannot drift apart. */
  [[nodiscard]] LiveLayers liveLayers(const QPointF &pointer) const;
  /** What paintEdit() fills beyond the layers themselves. */
  struct LiveCanvas {
    /// The settled canvas, or the bounds a carried layer would settle to.
    QRectF rect;
    /// `rect` is such a preview: the mat is laid over it instead of over the
    /// settled canvas while the layer is carried, whether that makes the mat
    /// larger or smaller.
    bool previews = false;
    /// The look's backdrop paints `rect`.
    bool backdrop = false;
    /// A spotlight has an opening in `rect`, so all the rest of it is dimmed.
    bool dimmed = false;
    bool operator==(const LiveCanvas &) const = default;
  };
  [[nodiscard]] LiveCanvas liveCanvas(const LiveLayers &live) const;
  /** The text layer the inline editor would commit right now, laid out as
   *  its cream pill shows it. Only meaningful while textEditing(). */
  [[nodiscard]] Annotation draftTextAnnotation() const;
  /** Pixels that depend on the pointer at `point`. `canvas`, when given,
   *  receives liveCanvas() for the same state. */
  [[nodiscard]] QRegion pointerMotionRegion(const QPointF &point,
                                            LiveCanvas *canvas = nullptr) const;
  /** Pixels repainted when the live canvas changes between two states. */
  [[nodiscard]] QRegion liveCanvasDamage(const LiveCanvas &before,
                                         const LiveCanvas &after) const;
  [[nodiscard]] QRegion windowHoverDamage(int oldIndex, int newIndex) const;
  void queuePointerRepaint(const QRegion &damage);
  void toggleShapeFill();
  void toggleTextBackground();
  void cycleTextFont();
  void cycleArrowStyle();
  void nudgeSelectedAnnotation(const QPointF &delta);
  void endNudgeRun();
  /// Wheel over a selected layer: weight, not size. Thickness for anything
  /// with a stroke, the counter or text's own size, magnification for a
  /// spotlight, extent for the one kind that is all fill.
  void adjustSelectedAnnotation(int step);
  /// Alt+wheel on the selected layer: a spotlight's ring or a pen stroke's
  /// smoothing. False when the layer has no second setting to move.
  bool adjustSelectedAnnotationRing(int step);
  /// Starts (or extends) the window in which the selection chrome steps back
  /// so a wheel adjustment can be seen. The handles sit exactly where a
  /// corner radius or a spotlight's ring changes, so at full strength they
  /// hide the thing being adjusted.
  void beginSelectionAdjust();
  void undoEdit();
  void updatePointerCursor();

  CaptureData capture_;
  // Untouched capture, kept alongside cuts_ so cuts can be recomposed from
  // scratch (undo/redo, in-progress cut preview) without accumulating error.
  QImage pristineSource_;
  QSize pristineLogicalSize_;
  QVector<CutOp> cuts_;
  bool windowedPresentation_ = false;
  ShortcutGuide *shortcutGuide_ = nullptr;
  std::function<bool(const QString &, const QStringList &)> processLauncher_;
  PreviewOpener previewOpener_;
  /// The preview opened ahead of this capture's output; it may be closed.
  QPointer<QWidget> earlyPreview_;
  bool previewOpenedEarly_ = false;
  bool windowedHandoffOnEdit_ = false;
  bool windowedBackdropOpaque_ = true;
  Phase phase_ = Phase::Select;
  Tool tool_ = Tool::Select;
  /// Set by the first key event, which carries a fresh modifier snapshot.
  bool modifiersSeen_ = false;
  /// What to hand back to once a color has been sampled: taking a color is
  /// not a change of tool.
  Tool toolBeforeEyedropper_ = Tool::Select;
  bool scrollMode_ = false;
  /// The image being edited was handed to the editor (stitched scroll,
  /// shelved capture) rather than cut from the frozen screen.
  bool handedImage_ = false;
  /// The monitor as captured, kept apart from capture_.monitor (which a
  /// stitched result replaces) so the screen can be captured again.
  MonitorInfo liveMonitor_;
  OverlaySurface *overlay_ = nullptr;
  ScrollCapturePanel *scrollPanel_ = nullptr;
  CaptureMode captureMode_ = CaptureMode::Region;
  /// Coordinate space used by the capture being edited.
  CaptureMode editedMode_ = CaptureMode::Region;
  std::optional<RecentSnap> editingRecent_;
  QString recentId_;
  QVector<RecentSnap> recents_;
  QFutureWatcher<QVector<RecentSnap>> recentsWatcher_;
  bool recentsLoading_ = false;
  bool recentsOpen_ = false;
  int hoveredRecent_ = -1;
  /// 0 = stacked, 1 = fanned; eased between the two by recentsAnimTimer_.
  qreal recentsFan_ = 0.0;
  qreal recentsFanFrom_ = 0.0;
  QElapsedTimer recentsAnimClock_;
  QTimer recentsAnimTimer_;
  QRectF selection_;
  // Annotation coordinates stay anchored to the source frame at 0,0. The
  // derived canvas expands around them without translating either the source
  // or existing layers; replaying the op log reconstructs it exactly.
  CaptureLayout layout_;
  QPointF dragStart_;
  QRectF originalSelection_;
  /// Source frame at crop press, anchoring pointer mapping and live painting.
  QRectF cropDragImageRect_;
  QRectF marqueeRect_;
  QPointF cursor_;
  bool dragging_ = false;
  bool creationConstraintActive_ = false;
  bool marqueeSelecting_ = false;
  bool marqueeAdditive_ = false;
  bool creationCenteredActive_ = false;
  bool resizeConstraintActive_ = false;
  Interaction interaction_ = Interaction::None;
  QVector<QPointF> freehandPoints_;
  struct HighlighterLock {
    qreal centerY = 0.0;
    qreal annotationSize = 0.0;
  };
  struct HighlighterProbeResult {
    quint64 generation = 0;
    QPointF annotationPoint;
    std::optional<HighlighterLock> lock;
  };
  void scheduleHighlighterProbe(const QPointF &annotationPoint);
  void completeHighlighterProbe();
  /// Set when a highlighter drag begins near a detected screenshot text row.
  /// Coordinates and size are selection-relative logical pixels, so the lock
  /// survives view zoom and native/fractional monitor scaling.
  std::optional<HighlighterLock> highlighterLock_;
  /// Detected row supplying the Snap cursor's height. Before mouse-down its
  /// center follows the pointer; during a locked drag it follows the row.
  std::optional<HighlighterLock> highlighterPreview_;
  std::optional<QPointF> highlighterPreviewPoint_;
  std::optional<QPointF> pendingHighlighterProbePoint_;
  quint64 highlighterProbeGeneration_ = 0;
  QFutureWatcher<HighlighterProbeResult> highlighterProbeWatcher_;
  HighlighterMode highlighterMode_ = HighlighterMode::Snap;
  // Cut tool live-drag state. cutDragStart_/cutBandLo_/cutBandHi_ and
  // liveCut_.orientation are in annotation space (selection-relative logical
  // px); the source stays untouched while a shaded removal band previews the
  // drag, and the cut is applied only when the pointer is released.
  bool cutDragActive_ = false;
  QPointF cutDragStart_;
  CutOp liveCut_;
  qreal cutBandLo_ = 0.0;
  qreal cutBandHi_ = 0.0;
  qreal cutDragRatio_ = 1.0;
  qreal cutDragOriginOffset_ = 0.0;
  /// The default picker: a drag is a region; a click is the window under the
  /// pointer, or the whole monitor when no window is there.
  bool smartMode_ = false;
  bool windowMode_ = false;
  /// Index into the region aspects Tab cycles: free, 1:1, 3:4, 16:9.
  int regionAspect_ = 0;
  CaptureLook look_ = CaptureLook::plain();
  CanvasBoundaryMode canvasBoundaryMode_ = CanvasBoundaryMode::Framed;
  /// The look fresh documents start with: the last one used, remembered
  /// across runs (capture-state.hpp), and the chain of writes doing so.
  CaptureLook lastLook_;
  QFuture<void> lookSaves_ = QtFuture::makeReadyVoidFuture();
  /// Decoded backdrop pictures by asset id.
  QHash<QString, QImage> pictures_;
  /// The Omarchy wallpaper as this overlay found it; empty until resolved,
  /// or when there is none.
  QString wallpaperId_;
  /// Pictures being decoded, and whether the wallpaper is still being
  /// resolved or has been. Exports wait only for what the look shows
  /// (picturesReady()).
  QSet<QString> pendingPictures_;
  bool wallpaperPending_ = false;
  bool wallpaperResolved_ = false;
  /// Some look in the log still waits for wallpaperId_ (adoptWallpaper()).
  bool lookAwaitsWallpaper_ = false;
  std::function<void()> pendingUntilPictures_;
  bool busy_ = false;
  bool colorPaletteOpen_ = false;
  bool customColorPickerOpen_ = false;
  bool shapeMenuOpen_ = false;
  bool textSizeMenuOpen_ = false;
  QPointF paletteIntentOrigin_;
  QPointF customColorIntentOrigin_;
  QPointF shapeIntentOrigin_;
  QPointF textSizeIntentOrigin_;
  bool usingCustomColor_ = false;
  int hoveredWindow_ = -1;
  int colorIndex_ = 0;
  PaletteConfig paletteConfig_ = defaultPaletteConfig();
  QColor customColor_;
  qreal customHue_ = 0.98;
  int nextMarker_ = 1;
  qreal annotationSize_ = 4.0;
  ArrowStyle arrowStyle_ = ArrowStyle::Standard;
  int freehandSmoothingLevel_ = stroke::defaultSmoothingLevel;
  bool fillShapes_ = false;
  qreal cornerRadius_ = 0.0;
  /// True while a wheel adjustment is in flight; the selection chrome draws
  /// faintly until it settles.
  bool adjustingSelection_ = false;
  QTimer adjustSettleTimer_;
  int textSizeIndex_ = 1;
  TextBackground textBackground_ = TextBackground::Pill;
  /// Typeface for the next label; Shift+T cycles it without changing Neucha's
  /// role as the session default.
  TextFont textFont_ = TextFont::Neucha;
  qreal spotlightMagnification_ = 2.0;
  /// Ring drawn around a spotlight's opening; 0 draws none.
  qreal spotlightBorder_ = 4.0;
  SpotlightShape spotlightShape_ = SpotlightShape::Ellipse;
  RedactionStyle redactionStyle_ = RedactionStyle::Pixelate;
  quint32 activeRedactionSeed_ = 0;
  QRectF cachedRedactionSelection_;
  QVector<Annotation> cachedCommittedRedactions_;
  // Committed redaction layer at display resolution. Live drag paints the
  // in-progress rect on a copy so committed blocks are not rebuilt per move.
  QImage redactionLayerCache_;
  // Display-resolution selection image reused across redaction drag frames.
  QImage redactionBase_;
  QSize redactionBaseSize_;
  bool redactionBaseStale_ = true;
  // Select-phase capture scaled and dimmed once per source, size, DPR, and theme.
  QPixmap dimmedBackdrop_;
  QColor backdropScrim_;
  QSize backdropSize_;
  qreal backdropRatio_ = 0.0;
  qint64 backdropKey_ = 0;
  // Background/gui-thread snapshot persistence with latest-wins coalescing.
  QFutureWatcher<bool> snapshotWatcher_;
  bool snapshotBusy_ = false;
  bool snapshotDirty_ = false;
  bool snapshotWriteOk_ = true;
  // Set once finish() runs: the working snapshot becomes the exported file and
  // is written at default PNG compression instead of the fast edit encoding.
  bool snapshotOutputRequested_ = false;
  bool suppressSnapshots_ = false;
  bool sourceWritten_ = false;
  // Pristine image owned by the in-flight or last snapshot write.
  qint64 snapshotSourceKey_ = 0;
  // Background monitor capture fed to CaptureEditor::CaptureMode dispatch.
  QFutureWatcher<ScreenCapture> captureWatcher_;
  // followPointer()'s capture of the monitor under the pointer, for the screen
  // followScreen_. A screen whose job or move fails joins unfollowable_.
  QFutureWatcher<ScreenCapture> followWatcher_;
  bool following_ = false;
  QString followScreen_;
  QStringList unfollowable_;
  // From moveToCapture() until the new surface's pointer enter: what turns a
  // position on the previous monitor's surface into one on this monitor.
  std::optional<QPointF> queuedOffset_;
  // Runs while a layer overlay is up without the pointer: from being shown,
  // moved or left until the pointer enters. Each tick asks Hyprland where the
  // pointer is (askPointer()), which nothing else says, and the first one
  // after a move ends the wait for that enter if it never comes.
  QTimer pointerAway_;
  // Whether the surface has moved monitors; its enter positions go unused since.
  bool remapped_ = false;
  // Hyprland's answer, asked when the pointer enters or leaves the overlay,
  // used unless a motion (motionSerial_) has come since it was asked
  // (pointerProbeSerial_).
  QFutureWatcher<std::optional<QPoint>> pointerWatcher_;
  quint64 motionSerial_ = 0;
  quint64 pointerProbeSerial_ = 0;
  // From askPointer() until its answer is handled.
  bool asking_ = false;
  /// Whether `point` (widget coordinates) is on this overlay's monitor.
  [[nodiscard]] bool onThisMonitor(QPointF point) const;
  [[nodiscard]] bool canFollowPointer() const;
  /// Asks Hyprland where the pointer is, on a worker. The answer becomes
  /// cursor_ and, on another monitor, is followed.
  void askPointer();
  /// The pointer in Hyprland's layout coordinates.
  [[nodiscard]] QPoint pointerOnLayout() const;
  /// False, changing nothing, when Qt has no screen for the capture's monitor.
  bool moveToCapture(CaptureData capture);
  bool capturePending_ = false;
  bool captureStarted_ = false;
  bool firstPaintReported_ = false;
  CaptureMode pendingMode_ = CaptureMode::Region;
  // Background render for --pin.
  /// Path on success, empty + error set on failure. The render and the PNG
  /// write and process launch happen in the worker; the GUI only handles
  /// completion or an error.
  struct PinResult {
    QString path;
    QString error;
  };
  QFutureWatcher<PinResult> pinWatcher_;
  bool pinPending_ = false;
  QVector<Annotation> annotations_;
  QVector<Operation> ops_;
  int opIndex_ = 0;
  quint64 nextAnnotationId_ = 1;
  int selectedAnnotation_ = -1;
  int editingAnnotation_ = -1;
  Annotation originalAnnotation_;
  EditState dragStartState_;
  bool dragStartStateValid_ = false;
  bool dragChanged_ = false;
  /// The working snapshot in use; empty before the first edit and once
  /// output or a new document retires it.
  QString snapshotPath_;
  /// This editor's snapshot path for its whole life, drawn on first use, so
  /// an editor alive beside it in one process (a macOS W handoff) never
  /// overwrites or removes its recovery files.
  QString ownSnapshotPath_;
  std::shared_ptr<PinSnapshotFile> pinDocument_;
  QuickOutputMode quickOutputMode_ = QuickOutputMode::None;
  // E/A can temporarily replace automatic output with annotation, then
  // restore the original destination (including explicit --copy/--save).
  QuickOutputMode captureOutputBeforeEdit_ = QuickOutputMode::CopyAndPreview;
  QString status_ = QStringLiteral("Drag to select an area");
  InlineTextEdit *textEditor_ = nullptr;
  QPointF textPoint_;
  QVector<Annotation> originalSelectedAnnotations_;
  QVector<int> selectedAnnotations_;
  qreal textSize_ = 4.0;
  /// Typeface held by the active inline draft (existing layer or next-label
  /// default), kept alongside textSize_ so its baseline does not jump.
  TextFont textEditFont_ = TextFont::Neucha;
  /// The inline editor's pill and caret are painted by the editor itself
  /// (the multiline editor stays transparent with its own caret hidden) so the
  /// caret follows the selected face's glyph box instead of its whole line box.
  bool textEditPill_ = false;
  /// How many lines the current text entry has room for (see beginText).
  int textLineCapacity_ = 1;
  /// Wrap width of the text being typed, in image px; 0 wraps at the canvas
  /// edge. Carried onto the layer when the text is committed.
  qreal textEditWrapWidth_ = 0.0;
  bool textCaretOn_ = true;
  QTimer textCaretTimer_;
  QElapsedTimer nudgeTimer_;
  QTimer nudgePersistTimer_;
  QTimer pointerRepaintTimer_;
  QRegion pendingPointerDamage_;
  /// View transform for navigating an oversized capture (e.g. a tall scroll
  /// stitch). `viewZoom_` multiplies the fit scale (1 = whole image visible);
  /// `viewOffset_` pans in widget pixels. Reset on entering edit.
  qreal viewZoom_ = 1.0;
  QPointF viewOffset_;
  bool panning_ = false;
  QPointF panAnchor_;
  QColor textColor_;
  QFutureWatcher<OcrResult> ocrWatcher_;
  QFutureWatcher<FinishResult> finishWatcher_;
  bool saveAsActive_ = false;
  quint64 saveAsRequest_ = 0;
  /// The open chooser (Save As, backdrop colour or image), if any.
  QPointer<QDialog> chooser_;
  LookPopover lookPopover_ = LookPopover::None;
  bool recordMode_ = false;
  /// What captureWindowPixels() made of a covered window.
  struct RaisedWindow {
    int index = -1;
    /// Where it was asked for: a window over two monitors shows another part
    /// of itself on each.
    quint32 displayId = 0;
    QRect rect;
    QString stableId;
    QImage image;
  };
  /// Fetches covered window `index` as it looks in front, unless it is here
  /// or on its way. The picker shows it so while it is pointed at.
  void raiseWindow(int index);
  /// Whether picking `index` has to wait for raiseWindow().
  [[nodiscard]] bool awaitsRaised(int index) const;
  /// The windows raised so far, by index. A null image is one that couldn't
  /// be: it is taken as the screen shows it.
  QHash<int, QImage> raised_;
  WindowPixels windowPixels_ = captureWindowPixels;
  QFutureWatcher<RaisedWindow> raiseWatcher_;
  /// From a fetch's start until its result is in raised_, which is later than
  /// the watcher stops running.
  bool raising_ = false;
  /// A window picked before it was raised, picked again once it is; or -1.
  int pickAfterRaise_ = -1;
  /// The window the selection is, while editedMode_ is Window; or -1.
  int chosenWindow_ = -1;
  /// The mode switch segment a press started on, or -1.
  int modeSwitchPress_ = -1;
  RecordDevices recordDevices_;
  bool recordDevicesListed_ = false;
  RecordChoices recordChoices_;
  /// "mic" or "camera" while that device menu is open.
  QString recordMenu_;
  QFutureWatcher<std::pair<RecordDevices, RecordChoices>> recordDevicesWatcher_;
  std::function<QString(const RecordRequest &)> recordHandoff_;
  QFuture<QString> recordHandoffFuture_;
  QPointF lookIntentOrigin_;
  /// The slider being dragged, and the look before the drag.
  QString lookSlider_;
  CaptureLook lookBeforeSlider_;
  QString saveAsDirectory_;
  QFuture<QString> saveAsFuture_;
  QFuture<QString> dismissFuture_;
  QFutureWatcher<ReopenResult> reopenWatcher_;
  bool reopenPending_ = false;
  /// The region being read (annotation coordinates). While tesseract runs a
  /// scan band sweeps it; once done the recognized text sits over it for a
  /// few seconds (or until the next click/key) so you can see what was copied.
  QRectF ocrRegion_;
  QString ocrResultText_;
  QElapsedTimer ocrClock_;
  QTimer ocrAnimTimer_;
  QTimer ocrResultTimer_;
};

[[nodiscard]] QPointF constrainedCreationEndpoint(CaptureEditor::Tool tool,
                                                  const QPointF &start,
                                                  const QPointF &end);
/** Start point that centers a drag-created shape on `center` given `end`. */
[[nodiscard]] QPointF centeredCreationStart(CaptureEditor::Tool tool,
                                            const QPointF &center,
                                            const QPointF &end);
