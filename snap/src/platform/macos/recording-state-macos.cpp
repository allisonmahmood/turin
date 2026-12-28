/** @fileoverview recording-state.hpp on macOS. ScreenCaptureKit leaves every
 *  window of Turin's out of a recording (src/macos/live-sources.mm), so
 *  nothing here hides from one: pins and previews stay up, and a screenshot
 *  can be taken while a recording runs. */
#include "recording-state.hpp"

#include <QSocketNotifier>
#include <QWidget>

bool recordingInProgress() { return false; }

RecordingWatcher::RecordingWatcher(QObject *parent) : QObject(parent) {}
RecordingWatcher::~RecordingWatcher() = default;

RecordingConcealment::RecordingConcealment(const RecordingWatcher &, QWidget *self)
    : self_(self) {}

bool RecordingConcealment::eventFilter(QObject *watched, QEvent *event) {
  return QObject::eventFilter(watched, event);
}
