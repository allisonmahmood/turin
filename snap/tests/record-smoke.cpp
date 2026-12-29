#include "record-smoke.hpp"

#include "capture-state.hpp"
#include "editor.hpp"
#include "record-picker.hpp"

#include <QApplication>
#include <QPainter>
#include <QScopeGuard>
#include <QtTest/QTest>

#include <atomic>

namespace {
/// Logical pixels relative to the monitor, edges rounded, clamped to it;
/// scale and transform travel so the video process can map the area onto
/// its stream.
bool checkRequestBuilding(QString &error) {
  MonitorInfo monitor;
  monitor.name = QStringLiteral("DP-3");
  monitor.geometry = {2560, 0, 1440, 2560};
  monitor.scale = 1.5;
  monitor.transform = 1;
  RecordChoices choices{QStringLiteral("mic-1"), QStringLiteral("/dev/video0"), true};
  const RecordRequest request = buildRecordRequest(
      monitor, QRectF(-10.0, 20.2, 300.4, 200.6), choices);
  if (request.monitor != QStringLiteral("DP-3") ||
      request.monitorLogical != monitor.geometry || request.scale != 1.5 ||
      request.transform != 1 || request.area != QRect(0, 20, 290, 201) ||
      request.nativeArea() != QRect(0, 30, 435, 302) ||
      request.mic != choices.mic || request.camera != choices.camera ||
      !request.desktopAudio) {
    error = QStringLiteral("The record request lost its monitor, area or "
                           "devices: %1,%2 %3x%4")
                .arg(request.area.x())
                .arg(request.area.y())
                .arg(request.area.width())
                .arg(request.area.height());
    return false;
  }
  const auto parsed = RecordRequest::fromJson(request.toJson());
  if (!parsed || parsed->area != request.area ||
      parsed->transform != request.transform || parsed->mic != request.mic) {
    error = QStringLiteral("The record request did not survive JSON");
    return false;
  }
  // A device that went away falls back rather than failing the recording.
  RecordDevices devices;
  devices.mics = {{QStringLiteral("mic-2"), QStringLiteral("Desk mic")}};
  devices.defaultMic = QStringLiteral("mic-2");
  const RecordChoices kept = availableChoices(choices, devices);
  if (kept.mic != QStringLiteral("mic-2") || !kept.camera.isEmpty() ||
      !kept.desktopAudio) {
    error = QStringLiteral("Missing record devices were not replaced");
    return false;
  }
  const RecordChoices before = loadRecordChoices();
  saveRecordChoices(choices);
  saveRecordChoices({.desktopAudio = false}, false);
  const RecordChoices after = loadRecordChoices();
  saveRecordChoices(before);
  if (after.mic != choices.mic || after.camera != choices.camera || after.desktopAudio) {
    error = QStringLiteral("Devices that could not be listed were forgotten");
    return false;
  }
  return true;
}

/// Picking an area in record mode shows the bar and captures nothing; Enter
/// hands the request off, remembers the choices and closes the overlay.
bool checkPicker(QApplication &application, QString &error) {
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {1200, 900};
  capture.monitor.scale = 1.5;
  capture.monitor.transform = 0;
  capture.previewSize = {800, 600};
  capture.source = QImage(1200, 900, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(Qt::darkGray);
  capture.windows = {{QRect(420, 300, 300, 200), QStringLiteral("w"),
                      QStringLiteral("Terminal"), QStringLiteral("foot")}};

  CaptureEditor editor(capture, CaptureEditor::CaptureMode::Smart,
                       QuickOutputMode::CopyAndPreview);
  QVector<RecordRequest> handed;
  editor.setRecordHandoffForTest([&handed](const RecordRequest &request) {
    handed.push_back(request);
    return QString();
  });
  editor.resize(800, 600);
  editor.show();
  editor.setRecordMode(true);
  editor.waitForRecordDevices();
  application.processEvents();

  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 120));
  QTest::mouseMove(&editor, QPoint(400, 320), 10);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(400, 320));
  application.processEvents();
  const RecordRequest dragged = editor.recordRequestForTest();
  if (!editor.recordBarShownForTest() || editor.exportingForTest() ||
      editor.editingForTest() || dragged.area != QRect(100, 120, 300, 200) ||
      dragged.scale != 1.5 || dragged.monitor != QStringLiteral("TEST")) {
    error = QStringLiteral("Dragging in record mode did not pick the area "
                           "for the bar");
    return false;
  }
  const QRectF bar = editor.recordBarRectForTest();
  if (bar.intersects(QRectF(100, 120, 300, 200))) {
    error = QStringLiteral("The record bar covers the picked area");
    return false;
  }

  // Pick again: a click on a window takes the window.
  QTest::mouseClick(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(500, 380));
  application.processEvents();
  if (!editor.recordBarShownForTest() ||
      editor.recordRequestForTest().area != QRect(420, 300, 300, 200)) {
    error = QStringLiteral("Clicking a window in record mode did not pick it");
    return false;
  }

  QTest::keyClick(&editor, Qt::Key_D);
  QTest::keyClick(&editor, Qt::Key_Return);
  const QFuture<QString> handoff = editor.recordHandoffForTest();
  while (!handoff.isFinished())
    application.processEvents();
  if (handed.size() != 1 || handed.constFirst().area != QRect(420, 300, 300, 200) ||
      !handed.constFirst().desktopAudio || editor.isVisible() ||
      !loadRecordChoices().desktopAudio) {
    error = QStringLiteral("Enter did not hand off the request, remember the "
                           "choices and close");
    return false;
  }
  saveRecordChoices({});

  // Until the devices are listed no device choice can be made: the listing
  // would replace it with the remembered one.
  CaptureEditor early(capture, CaptureEditor::CaptureMode::Smart,
                      QuickOutputMode::CopyAndPreview);
  early.resize(800, 600);
  early.show();
  early.setRecordMode(true);
  // No event is processed until waitForRecordDevices(), so nothing is
  // listed yet.
  QTest::mouseClick(&early, Qt::LeftButton, Qt::NoModifier, QPoint(500, 380));
  QTest::keyClick(&early, Qt::Key_D);
  const bool ignored = !early.recordRequestForTest().desktopAudio;
  early.waitForRecordDevices();
  QTest::keyClick(&early, Qt::Key_D);
  if (!early.recordBarShownForTest() || !ignored ||
      !early.recordRequestForTest().desktopAudio) {
    error = QStringLiteral("A device choice made before the devices were "
                           "listed was overwritten");
    return false;
  }
  early.close();

  // V turns a picked area into an ordinary screenshot instead.
  CaptureEditor instead(capture, CaptureEditor::CaptureMode::Smart,
                        QuickOutputMode::CopyAndPreview);
  instead.setProcessLauncherForTest([](const QString &, const QStringList &) {
    return true;
  });
  instead.resize(800, 600);
  instead.show();
  application.processEvents();
  // A click on the switch changes mode; a drag from it would select.
  QTest::mouseClick(&instead, Qt::LeftButton, Qt::NoModifier,
                    instead.modeSwitchCenterForTest(true));
  if (!instead.recordModeForTest() || !instead.selectingForTest()) {
    error = QStringLiteral("Clicking Record did not switch to record mode");
    return false;
  }
  instead.waitForRecordDevices();
  QTest::mouseClick(&instead, Qt::LeftButton, Qt::NoModifier, QPoint(60, 60));
  application.processEvents();
  QTest::keyClick(&instead, Qt::Key_V);
  if (instead.recordModeForTest() || !instead.exportingForTest()) {
    error = QStringLiteral("V did not screenshot the picked area instead");
    return false;
  }
  instead.waitForExport();
  return true;
}
/// Where the platform takes picked windows whole (macOS): one that others
/// cover shows in front as it is pointed at, a screenshot of it holds its own
/// pixels and nothing of what covered it, and a recording follows the window
/// rather than the place it is in. A window that can't be captured, and every
/// dragged area, stay what the screen shows.
bool checkWholeWindows(QApplication &application, QString &error) {
  const QColor screen(Qt::darkGray), cover(Qt::red), own(Qt::green);
  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {1600, 1200};
  capture.monitor.scale = 2;
  capture.monitor.displayId = 7;
  capture.previewSize = {800, 600};
  capture.source = QImage(1600, 1200, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(screen);
  {
    QPainter painter(&capture.source);
    painter.fillRect(QRect(600, 400, 600, 400), cover);
  }
  capture.windows = {
      {QRect(100, 100, 400, 300), QStringLiteral("41"), QStringLiteral("Behind"),
       QStringLiteral("behind"), true, true},
      {QRect(300, 200, 300, 200), QStringLiteral("42"), QStringLiteral("In front"),
       QStringLiteral("front"), true, false}};
  const QPoint behind(150, 150);     // of the covered window, in the open
  const QPoint covered(800, 600);    // of its pixels, under the other
  std::atomic<int> asked = 0;
  std::atomic<bool> possible = true;
  const auto pixels = [&](const MonitorInfo &monitor, const WindowTarget &window, QImage &image,
                          QString &problem) {
    ++asked;
    problem = QStringLiteral("made up");
    image = QImage(window.rect.size() * monitor.scale, QImage::Format_ARGB32_Premultiplied);
    image.fill(own);
    image.setPixelColor(image.width() - 1, image.height() - 1, Qt::transparent); // a round corner
    return possible.load() && window.stableId == QStringLiteral("41");
  };
  const auto open = [&](CaptureEditor &editor) {
    editor.setWindowPixelsForTest(pixels);
    editor.setProcessLauncherForTest([](const QString &, const QStringList &) { return true; });
    editor.resize(800, 600);
    editor.show();
    application.processEvents();
  };
  const auto fail = [&error](const char *what) {
    error = QString::fromLatin1(what);
    return false;
  };

  // Clicked before it could be fetched, it is waited for.
  CaptureEditor taken(capture, CaptureEditor::CaptureMode::Smart, QuickOutputMode::None);
  open(taken);
  QTest::mouseClick(&taken, Qt::LeftButton, Qt::NoModifier, behind);
  if (!QTest::qWaitFor([&] { return taken.editingForTest(); }, 5000))
    return fail("Clicking a covered window did not capture it");
  if (taken.composedSourceForTest().pixelColor(covered) != own ||
      taken.composedSourceForTest().pixelColor(1100, 700) != cover)
    return fail("A covered window's screenshot holds what covered it, or more than the window");
  if (taken.composedSourceForTest().pixelColor(999, 799).alpha() != 0)
    return fail("What covered a window shows outside its round corner");
  taken.close();

  // Pointed at, it shows in front, and one fetch is enough.
  asked = 0;
  CaptureEditor pointed(capture, CaptureEditor::CaptureMode::Smart, QuickOutputMode::None);
  open(pointed);
  QTest::mouseMove(&pointed, behind);
  const auto shown = [&] {
    const QImage view = pointed.grab().toImage();
    return view.pixelColor(QPointF(400, 350).toPoint() * view.devicePixelRatio());
  };
  if (!QTest::qWaitFor([&] { return shown() == own; }, 5000) || asked != 1) {
    error = QStringLiteral("A covered window did not show in front while pointed at: %1 after %2 fetches")
                .arg(shown().name())
                .arg(asked.load());
    return false;
  }
  // One nothing covers needs no fetch: the screen shows all of it.
  QTest::mouseMove(&pointed, QPoint(550, 300));
  QTest::qWait(50);
  if (asked != 1 || shown() != cover)
    return fail("A window that nothing covers was fetched, or the last one stayed in front");
  // An area over both is the screen as it was.
  QTest::mousePress(&pointed, Qt::LeftButton, Qt::NoModifier, QPoint(120, 120));
  QTest::mouseMove(&pointed, QPoint(480, 380), 10);
  QTest::mouseRelease(&pointed, Qt::LeftButton, Qt::NoModifier, QPoint(480, 380));
  application.processEvents();
  if (!pointed.editingForTest() || pointed.composedSourceForTest().pixelColor(covered) != cover)
    return fail("A dragged area is not what the screen showed");
  pointed.close();

  // One that can't be captured is taken as it shows, not refused.
  possible = false;
  CaptureEditor lost(capture, CaptureEditor::CaptureMode::Smart, QuickOutputMode::None);
  open(lost);
  QTest::mouseClick(&lost, Qt::LeftButton, Qt::NoModifier, behind);
  if (!QTest::qWaitFor([&] { return lost.editingForTest(); }, 5000) ||
      lost.composedSourceForTest().pixelColor(covered) != cover)
    return fail("A window that could not be captured was not taken as the screen shows it");
  lost.close();
  possible = true;

  CaptureEditor recording(capture, CaptureEditor::CaptureMode::Smart, QuickOutputMode::None);
  open(recording);
  recording.setRecordMode(true);
  recording.waitForRecordDevices();
  QTest::mouseClick(&recording, Qt::LeftButton, Qt::NoModifier, behind);
  application.processEvents();
  const RecordRequest window = recording.recordRequestForTest();
  const auto parsed = RecordRequest::fromJson(window.toJson());
  if (!recording.recordBarShownForTest() || window.window != 41 || window.display != 7 ||
      window.area != capture.windows.constFirst().rect || !parsed || parsed->window != 41 ||
      parsed->display != 7)
    return fail("Recording a window did not ask for the window itself");
  QTest::mousePress(&recording, Qt::LeftButton, Qt::NoModifier, QPoint(620, 420));
  QTest::mouseMove(&recording, QPoint(760, 560), 10);
  QTest::mouseRelease(&recording, Qt::LeftButton, Qt::NoModifier, QPoint(760, 560));
  application.processEvents();
  if (recording.recordRequestForTest().window != 0)
    return fail("Recording an area still asked for the window picked before it");
  recording.close();
  return true;
}
} // namespace

bool runRecordSmoke(QApplication &application, QString &error) {
  return checkRequestBuilding(error) && checkPicker(application, error) &&
         checkWholeWindows(application, error);
}
