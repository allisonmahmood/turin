#include "unix-socket.h"
#include <QDeadlineTimer>
#include <QScopeGuard>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
// A socket that programs started later don't inherit and that never blocks. -1 when there is none.
int openSocket() {
#ifdef Q_OS_MACOS
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    ::fcntl(fd, F_SETFL, O_NONBLOCK);
    const int on = 1; // what MSG_NOSIGNAL asks of each send elsewhere
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
    return fd;
#else
    return ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
#endif
}
#ifdef Q_OS_MACOS
constexpr int sendFlags = 0;
#else
constexpr int sendFlags = MSG_NOSIGNAL;
#endif
} // namespace

int connectUnixSocket(const QByteArray &path) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.isEmpty() || path.size() >= qsizetype(sizeof address.sun_path))
        return -1;
    std::memcpy(address.sun_path, path.constData(), size_t(path.size()) + 1);
    const int fd = openSocket();
    if (fd < 0)
        return -1;
    if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

std::optional<QByteArray> askUnixSocket(const QByteArray &path, const QByteArray &request,
                                        Answer answer, int timeoutMs) {
    const int fd = connectUnixSocket(path);
    if (fd < 0)
        return std::nullopt;
    const auto closed = qScopeGuard([fd] { ::close(fd); });
    const QDeadlineTimer deadline(timeoutMs);
    // Whether to try again after a call that failed: at once when a signal interrupted it, or
    // once `events` came for one that would have blocked.
    const auto retry = [&](short events) {
        if (errno == EINTR)
            return true;
        if (errno != EAGAIN)
            return false;
        pollfd waiting{fd, events, 0};
        int polled;
        do
            polled = ::poll(&waiting, 1, int(deadline.remainingTime()));
        while (polled < 0 && errno == EINTR);
        return polled > 0;
    };
    for (qsizetype sent = 0; sent < request.size();) {
        const ssize_t part =
            ::send(fd, request.constData() + sent, size_t(request.size() - sent), sendFlags);
        if (part >= 0)
            sent += part;
        else if (!retry(POLLOUT))
            return std::nullopt;
    }
    QByteArray received;
    for (;;) {
        char part[16384];
        const ssize_t size = ::recv(fd, part, sizeof part, 0);
        if (size > 0) {
            received.append(part, size);
            if (const qsizetype end = received.indexOf('\n'); answer == Answer::Line && end >= 0)
                return received.first(end);
        } else if (size == 0) {
            return answer == Answer::UntilClosed ? std::optional(received) : std::nullopt;
        } else if (!retry(POLLIN)) {
            return std::nullopt;
        }
    }
}
