#pragma once
#include <QByteArray>
#include <optional>

// Turin's side of a local socket, without Qt Network: the picker opens while the user waits,
// and that library alone would add to it.

// A connection to the socket at `path`, non-blocking; -1 when nothing listens there. The
// caller closes it.
int connectUnixSocket(const QByteArray &path);

// When an answer is complete: at its first newline, or once the other side closes.
enum class Answer { Line, UntilClosed };
// Sends `request` to the socket at `path` and returns the answer, without a Line's newline.
// Nothing when no one listens there, or the answer isn't complete within `timeoutMs`. Blocks
// the calling thread until then.
std::optional<QByteArray> askUnixSocket(const QByteArray &path, const QByteArray &request,
                                        Answer answer, int timeoutMs);
