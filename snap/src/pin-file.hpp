/** @fileoverview Owns locks for pinned snapshot files. */
#pragma once

#include <QString>
#include <memory>
#include <utility>

struct OperationLog;
/** Tracks a pinned snapshot while its window is open. */
class PinSnapshotFile {
public:
  explicit PinSnapshotFile(QString path);
  ~PinSnapshotFile();

  PinSnapshotFile(const PinSnapshotFile &) = delete;
  PinSnapshotFile &operator=(const PinSnapshotFile &) = delete;

  [[nodiscard]] bool isLocked() const;
  [[nodiscard]] QString path() const { return path_; }
  [[nodiscard]] QString previewPath() const { return path_ + QStringLiteral(".preview.png"); }
  [[nodiscard]] static QString thumbnailPath(const QString &path) {
    return path + QStringLiteral(".thumb.png");
  }
  [[nodiscard]] static bool isOwnedPath(const QString &path);
  void preserveForEditor();
  /** Retires the originating preview after its saved replacement is ready.
   *  Call on the output worker, before publishing completion. */
  void finishSavedPreview(const OperationLog &log, const QString &savedPath);

private:
  QString path_;
  int fd_ = -1;
  bool preserve_ = false;
};

/** A snapshot written for a pin that has not taken it yet. If none does, as when
 *  the process is told to quit first, it is removed with this. */
class UnclaimedPinSnapshot {
public:
  explicit UnclaimedPinSnapshot(QString path) : path_(std::move(path)) {}
  ~UnclaimedPinSnapshot() {
    if (!path_.isEmpty())
      const PinSnapshotFile discarded(path_);
  }

  UnclaimedPinSnapshot(const UnclaimedPinSnapshot &) = delete;
  UnclaimedPinSnapshot &operator=(const UnclaimedPinSnapshot &) = delete;

  /// The path, for a pin that removes the file from here on.
  [[nodiscard]] QString claim() { return std::exchange(path_, {}); }

private:
  QString path_;
};

/** Private, editable copy of a pin. Call on a worker; user files stay untouched. */
[[nodiscard]] std::shared_ptr<PinSnapshotFile>
copyPinDocument(const QString &path, QString &error);
