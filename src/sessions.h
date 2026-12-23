#pragma once
#include <QJsonObject>
#include <QString>

// Video sessions on disk: what the video process edits, and what the screenshot side checks
// before it offers the picker. Safe before any QApplication exists.

// Qt's storage keys, from before the rename, so preferences and unfinished edits survive it.
void nameVideoApp();
// Where sessions live while they are edited. Discarding one removes it; one left behind by a
// crash is offered for recovery.
QString scratchRoot();
// The newest session under `root` that left something to recover: an unfinished edit, or a
// capture the editor never opened. Empty when there is none.
QString recoverableSession(const QString &root);
// Where a session's capture was written. Older sessions kept it inside the session.
QString capturedRecording(const QString &session);
// Sessions from before screenshots moved to the capture overlay can't be reopened here.
bool screenshotSession(const QString &session);
// The JSON object in `path`; empty when there is none.
QJsonObject readJson(const QString &path);
