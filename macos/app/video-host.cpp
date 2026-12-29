/** @fileoverview video-host.hpp. turin-video is asked things over its socket
 *  (src/video-ipc.h), as on Linux, from a worker: it answers some only once
 *  the user has. What it tells this app comes as JSON lines on its stdout:
 *    {"event":"phase","phase":…}     its phase changed (docs/architecture.md)
 *    {"event":"notify","message":…}  something to tell the user */
#include "video-host.hpp"

#include "capture.hpp"
#include "sessions.h"
#include "video-ipc.h"

#include <QCoreApplication>
#include <QDir>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>
#include <QtLogging>

#include <algorithm>
#include <optional>
#include <utility>

using namespace Qt::StringLiterals;

namespace {
/// A recording takes a moment to complete, and a long one a little longer.
constexpr int kEndMs = 10000;
/// How long turin-video may take to start listening, and how often it is
/// asked meanwhile.
constexpr int kStartMs = 15000;
constexpr int kAskAgainMs = 100;
} // namespace

QString videoProgram() {
  return QDir(QCoreApplication::applicationDirPath()).filePath(u"turin-video"_s);
}

VideoHost::VideoHost(QObject *parent) : QObject(parent) {}

VideoHost::~VideoHost() {
  for (QProcess *program : std::as_const(programs_)) {
    program->disconnect(this);
    program->terminate();
  }
  for (QProcess *program : std::as_const(programs_))
    if (!program->waitForFinished(kEndMs))
      program->kill();
}

void VideoHost::recordKey(std::function<void()> pick) {
  if (asking_)
    return;
  // With nothing running there is no one to ask.
  if (programs_.isEmpty()) {
    // An edit left behind is offered first; the shortcut then picks as usual.
    if (!recoverableSession(scratchRoot()).isEmpty())
      return run({});
    return pick();
  }
  asking_ = true;
  ask(std::move(pick), QDeadlineTimer(kStartMs));
}

void VideoHost::ask(std::function<void()> pick, QDeadlineTimer patience) {
  QtConcurrent::run([] {
    return askVideoOwner({{u"cmd"_s, u"record-key"_s}}, answerTimeoutMs);
  }).then(this, [this, pick = std::move(pick), patience](const std::optional<QJsonObject> &reply) {
    if (!reply && !programs_.isEmpty() && !patience.hasExpired()) {
      QTimer::singleShot(kAskAgainMs, this, [this, pick, patience] { ask(pick, patience); });
      return;
    }
    asking_ = false;
    // Without an answer or a program, it was on its way out: nothing of it
    // is left to lose. One that runs and says nothing is stuck.
    if (reply ? (*reply)[u"action"_s] == u"pick"_s : programs_.isEmpty())
      pick();
    else if (!reply)
      sendCaptureNotification(u"Turin's recorder is not answering. Quit Turin and open it again."_s);
  });
}

void VideoHost::run(const QStringList &arguments) {
  auto *program = new QProcess(this);
  program->setProcessChannelMode(QProcess::ForwardedErrorChannel);
  programs_.append(program);
  connect(program, &QProcess::readyReadStandardOutput, this, [this, program] { hear(program); });
  const auto gone = [this, program] {
    if (!programs_.removeOne(program))
      return;
    program->deleteLater();
    if (programs_.isEmpty())
      setRecording(false);
  };
  connect(program, &QProcess::finished, this, [this, program, gone](int, QProcess::ExitStatus status) {
    hear(program);
    if (status == QProcess::CrashExit)
      sendCaptureNotification(recording_ ? u"Turin's recorder stopped unexpectedly. What it recorded is "
                                           u"in Movies."_s
                                         : u"Turin's video editor stopped unexpectedly. Your edit is "
                                           u"kept: record again to get it back."_s);
    gone();
  });
  connect(program, &QProcess::errorOccurred, this, [gone](QProcess::ProcessError error) {
    if (error != QProcess::FailedToStart)
      return;
    sendCaptureNotification(u"Turin could not start its video program. Reinstall Turin."_s);
    gone();
  });
  program->start(videoProgram(), arguments);
}

void VideoHost::stop() {
  if (recording_)
    recordKey([] {});
}

void VideoHost::hear(QProcess *program) {
  while (program->canReadLine()) {
    const QJsonObject said = QJsonDocument::fromJson(program->readLine()).object();
    const QString event = said[u"event"_s].toString();
    if (event == u"phase"_s) {
      const QString phase = said[u"phase"_s].toString();
      setRecording(phase == u"countdown"_s || phase == u"recording"_s);
    } else if (event == u"notify"_s) {
      sendCaptureNotification(said[u"message"_s].toString());
    }
  }
}

void VideoHost::setRecording(bool recording) {
  if (std::exchange(recording_, recording) != recording)
    emit recordingChanged(recording);
}
