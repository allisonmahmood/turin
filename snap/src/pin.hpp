#pragma once

#include <QImage>
#include <QString>

#include <functional>

class QWidget;

enum class PinLifetime { Timed, Persistent };

/** Opens a detached pinned-image window in this Turin process without
 *  running the event loop; it shows once the desktop's pin rules are in
 *  place. The caller owns the window. Null when the image cannot be loaded or
 *  locked. If the desktop refuses the rules, the pin stays hidden and
 *  `onPrepareFailed` gets it, from the event loop: it may close() or
 *  deleteLater() the pin, but not delete it. A pin closed before its rules are
 *  in place never shows and never fails. */
[[nodiscard]] QWidget *openPinnedCapture(const QString &path, PinLifetime lifetime,
                                         std::function<void(QWidget &pin)> onPrepareFailed);

/** openPinnedCapture() for a screenshot still being written: `card` is what it
 *  shows (pinDisplayImage()). Until completePendingPin() it does not expire,
 *  and a button waits for the file it acts on. */
[[nodiscard]] QWidget *openPendingPin(const QImage &card, PinLifetime lifetime,
                                      std::function<void(QWidget &pin)> onPrepareFailed);
/** Gives a pending pin the snapshot launchPinnedCapture() wrote at `path`,
 *  which goes with it. `pin` may have been closed meanwhile (null): the
 *  snapshot then goes at once. */
void completePendingPin(QWidget *pin, const QString &path);

/** Runs a detached pinned-image window in this Turin process. */
[[nodiscard]] int runPinnedCapture(const QString &path, PinLifetime lifetime);
