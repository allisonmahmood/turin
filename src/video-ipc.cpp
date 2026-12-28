#include "video-ipc.h"
#include "unix-socket.h"
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThread>
#include <algorithm>
#include <cerrno>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#ifdef Q_OS_MACOS
#include <sys/sysctl.h>
#else
#include <sys/syscall.h>
#endif
#include <unistd.h>

// macOS: turinRuntimeDir() is with Turin's other directories (snap/src/platform/macos), and
// Turin.app shows notifications itself, which no recording ever holds.
#ifndef Q_OS_MACOS
namespace {
// Opens notificationIdsPath() and locks it, waiting up to `timeoutMs`. Closing it unlocks.
// False when it can't be opened or stays locked; it may be open then all the same.
bool lockNotificationIds(QFile &file, int timeoutMs) {
    if (!file.open(QIODevice::ReadWrite))
        return false;
    const QDeadlineTimer deadline(timeoutMs);
    while (::flock(file.handle(), LOCK_EX | LOCK_NB) != 0) {
        if ((errno != EWOULDBLOCK && errno != EINTR) || deadline.hasExpired())
            return false;
        QThread::msleep(5);
    }
    return true;
}
} // namespace

QString turinRuntimeDir() {
    // OMACAP_RUNTIME_DIR isolates test runs from a running Turin.
    const QString override = qEnvironmentVariable("OMACAP_RUNTIME_DIR");
    const QString dir =
        !override.isEmpty()
            ? override
            : QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/omacap";
    QDir().mkpath(dir);
    QFile::setPermissions(dir,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    return dir;
}
#endif

QString videoOwnerSocketPath() {
    return turinRuntimeDir() + "/video.sock";
}

QString recordingMarkerPath() {
    return turinRuntimeDir() + "/recording";
}

QList<qint64> recordingMarkerPids() {
    QFile marker(recordingMarkerPath());
    if (!marker.open(QIODevice::ReadOnly))
        return {};
    QList<qint64> pids;
    for (const QByteArray &line : marker.readAll().split('\n')) {
        bool ok = false;
        if (const qint64 pid = line.trimmed().toLongLong(&ok); ok && pid > 0)
            pids << pid;
    }
    return pids;
}

QString publishRecordingMarker(const QList<qint64> &pids) {
    QSaveFile marker(recordingMarkerPath());
    if (marker.open(QIODevice::WriteOnly)) {
        for (const qint64 pid : pids)
            marker.write(QByteArray::number(pid) + '\n');
        if (marker.commit())
            return {};
    }
    return QString("%1 could not be written (%2).").arg(marker.fileName(), marker.errorString());
}

void removeRecordingMarker() {
    QFile::remove(recordingMarkerPath());
}

#ifndef Q_OS_MACOS
QString notificationIdsPath() {
    return turinRuntimeDir() + "/notifications";
}

bool sendNotification(const QStringList &args) {
    // Under the lock, a recording that starts now either has its marker seen here, or finds
    // this notification listed once it takes the list.
    QFile ids(notificationIdsPath());
    if (!lockNotificationIds(ids, 3000) ||
        std::ranges::any_of(recordingMarkerPids(), processRunning))
        return false;
    // Listed before it is sent, so one that may be up is never missing from the list.
    const qint64 listed = ids.size();
    if (!ids.seek(listed) || ids.write("?\n") != 2 || !ids.flush())
        return false;
    QProcess send;
    send.start("omarchy-notification-send", QStringList{"-p"} + args);
    const bool finished = send.waitForFinished(notificationSendMs);
    if (send.error() == QProcess::FailedToStart ||
        (finished && send.exitStatus() == QProcess::NormalExit && send.exitCode() != 0)) {
        ids.resize(listed); // nothing was shown
        return false;
    }
    // One that ran out of time, crashed or printed no id may be up all the same: its `?`
    // stays. QProcess's destructor kills a send still running, before the lock goes.
    if (!finished || send.exitStatus() != QProcess::NormalExit)
        return false;
    bool ok = false;
    if (const quint32 id = send.readAllStandardOutput().trimmed().toUInt(&ok); ok && id)
        ids.write(QByteArray::number(id) + '\n');
    return true;
}

std::optional<ShownNotifications> takeShownNotifications() {
    // A sender holds the lock for notificationSendMs and a little more (snap's, half a second).
    QFile file(notificationIdsPath());
    if (!lockNotificationIds(file, notificationSendMs + 1500))
        return std::nullopt;
    ShownNotifications shown;
    bool pending = false; // a `?` no id has followed yet
    for (const QByteArray &line : file.readAll().split('\n')) {
        const QByteArray entry = line.trimmed();
        bool ok = false;
        if (const quint32 id = entry.toUInt(&ok); ok && id) {
            shown.ids << id;
            pending = false;
        } else if (entry == "?") {
            shown.unnamed |= pending;
            pending = true;
        } else if (!entry.isEmpty()) {
            shown.unnamed = true;
        }
    }
    shown.unnamed |= pending;
    if (!shown.ids.isEmpty() || shown.unnamed)
        shown.newest = QFileInfo(file).lastModified();
    file.resize(0);
    return shown;
}
#endif

bool processRunning(qint64 pid) {
    if (pid <= 0)
        return false;
#ifdef Q_OS_MACOS
    int query[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, int(pid)};
    kinfo_proc process{};
    size_t size = sizeof process;
    return ::sysctl(query, 4, &process, &size, nullptr, 0) == 0 && size > 0 &&
           process.kp_proc.p_stat != SZOMB;
#else
    // A pidfd turns readable once the process exits, even before it is reaped, where kill(pid,
    // 0) would still succeed.
    const int fd = int(::syscall(SYS_pidfd_open, pid, 0));
    if (fd < 0)
        return errno != ESRCH && (::kill(pid_t(pid), 0) == 0 || errno == EPERM);
    pollfd exited{fd, POLLIN, 0};
    const bool running = ::poll(&exited, 1, 0) == 0;
    ::close(fd);
    return running;
#endif
}

std::optional<QJsonObject> askVideoOwner(const QJsonObject &command, int timeoutMs) {
    const auto line = askUnixSocket(QFile::encodeName(videoOwnerSocketPath()),
                                    QJsonDocument(command).toJson(QJsonDocument::Compact) + '\n',
                                    Answer::Line, timeoutMs);
    const auto reply = QJsonDocument::fromJson(line.value_or(QByteArray()));
    return reply.isObject() ? std::optional(reply.object()) : std::nullopt;
}

QString videoArgument(const QStringList &args) {
    static const QStringList extensions{".mp4", ".mkv", ".webm", ".mov", ".m4v", ".avi", ".gif"};
    for (const auto &arg : args)
        if (!arg.startsWith("--") && std::ranges::any_of(extensions, [&](const QString &e) {
                return arg.endsWith(e, Qt::CaseInsensitive);
            }))
            return QFileInfo(arg).absoluteFilePath();
    return {};
}
