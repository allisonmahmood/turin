/** @fileoverview Where Turin keeps its files on macOS: state and config in
 *  Application Support, runtime files in a private directory under Caches,
 *  never ~/Library/Preferences. The video process's directories, which
 *  video-ipc.h and sessions.h declare, are among them. */
#include "platform-traits.hpp"

#include "capture.hpp"
#include "sessions.h"
#include "video-ipc.h"

#include <QDir>
#include <QtEnvironmentVariables>

#import <Foundation/Foundation.h>

namespace {
/// The user's `directory` (Application Support, Caches), or empty.
QString userDirectory(NSSearchPathDirectory directory) {
  NSURL *url = [NSFileManager.defaultManager URLsForDirectory:directory
                                                    inDomains:NSUserDomainMask]
                   .firstObject;
  return url ? QString::fromNSString(url.path) : QString();
}
} // namespace

QString platformStateRoot() {
  // OMACAP_STATE_DIR keeps tests and checks out of the user's Library.
  const QString override = qEnvironmentVariable("OMACAP_STATE_DIR");
  return override.isEmpty() ? userDirectory(NSApplicationSupportDirectory) : override;
}

QString platformConfigRoot() { return platformStateRoot(); }

QString runtimeDirUnder(const QString &caches) {
  if (caches.isEmpty())
    return {};
  // Ours from the app's own directory down: ensurePrivateDirectory() refuses
  // a link only as the last component, and one at `omacap` would put the
  // agent socket wherever it points.
  const QString app = QDir(caches).filePath(QStringLiteral("omacap"));
  const QString run = QDir(app).filePath(QStringLiteral("run"));
  return ensurePrivateDirectory(app) && ensurePrivateDirectory(run) ? QDir::cleanPath(run)
                                                                    : QString();
}

QString turinRuntimeDir() {
  // OMACAP_RUNTIME_DIR isolates test runs from a running Turin. macOS has
  // no XDG_RUNTIME_DIR; Caches is per user and never backed up.
  const QString override = qEnvironmentVariable("OMACAP_RUNTIME_DIR");
  if (override.isEmpty())
    return runtimeDirUnder(userDirectory(NSCachesDirectory));
  // Relative, it would name a different directory in every working
  // directory: the agent lock and socket of one Turin would not be where
  // another looks.
  if (!QDir::isAbsolutePath(override))
    return {};
  // Empty, so callers fail closed, when the directory is a symlink, someone
  // else's, or cannot be made 0700.
  return ensurePrivateDirectory(override) ? QDir::cleanPath(override) : QString();
}

QString scratchRoot() {
  return QDir(platformStateRoot()).filePath(QStringLiteral("omacap/scratch"));
}
