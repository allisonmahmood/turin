/** @fileoverview The recording side of Turin.app: starts turin-video, the
 *  program beside this one that records, shows the card and the editor, and
 *  exports. As this app's child it records with this app's permissions. It
 *  stays while it has anything to do; one asked for more meanwhile hands
 *  that to the one running (src/video-main.cpp). */
#pragma once

#include <QDeadlineTimer>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>

#include <functional>

/// GUI thread.
class VideoHost final : public QObject {
  Q_OBJECT
public:
  explicit VideoHost(QObject *parent = nullptr);
  /// Ends turin-video as a signal does: a recording is completed, and an
  /// edit stays recoverable. Waits for that, a few seconds at the most.
  ~VideoHost() override;

  /// The record shortcut. Stops what is being recorded; otherwise, once the
  /// user has settled an edit that would be lost, offers one a crash left
  /// behind, or calls `pick` to open the picker in record mode.
  void recordKey(std::function<void()> pick);
  /// Runs turin-video with `arguments`: --record-request, or a video.
  void run(const QStringList &arguments);

  /// Whether turin-video runs at all, which an update must not replace.
  [[nodiscard]] bool busy() const { return !programs_.isEmpty() || asking_; }
  /// Whether the countdown or a recording runs, which stop() ends.
  [[nodiscard]] bool recording() const { return recording_; }
  void stop();

signals:
  void recordingChanged(bool recording);

private:
  /// Asks turin-video what the shortcut means now, for as long as one runs:
  /// one that is starting listens only after a moment.
  void ask(std::function<void()> pick, QDeadlineTimer patience);
  void hear(QProcess *program);
  void setRecording(bool recording);

  QList<QProcess *> programs_;
  bool recording_ = false;
  /// The shortcut was pressed and its answer is not in yet.
  bool asking_ = false;
};

/// turin-video, beside this program.
[[nodiscard]] QString videoProgram();
