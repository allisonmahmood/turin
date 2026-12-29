#include "child-process.h"
#include <QProcess>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#include <utility>
#ifdef Q_OS_MACOS
#include <sys/event.h>
#include <thread>
#else
#include <sys/prctl.h>
#endif

#ifdef Q_OS_MACOS
void dieWithParent(QProcess &process, int, std::function<void()> inChild) {
    if (inChild)
        process.setChildProcessModifier(std::move(inChild));
}

void runAsWorker(QProcess &process, int) {
    process.setChildProcessModifier([] { ::setpgid(0, 0); });
}

void whenParentExits(std::function<void()> then) {
    const pid_t parent = ::getppid();
    std::thread([parent, then = std::move(then)] {
        const int queue = ::kqueue();
        struct kevent exited;
        EV_SET(&exited, uintptr_t(parent), EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
        // Registering fails for a parent that has gone already, which is news as good as its exit.
        // Its place is then launchd's, whose exit would never come.
        struct kevent event;
        int seen = 0;
        if (parent != 1)
            do
                seen = ::kevent(queue, &exited, 1, &event, 1, nullptr);
            while (seen < 0 && errno == EINTR);
        ::close(queue);
        then();
    }).detach();
}

void endWithParent() {
    if (::getpgrp() != ::getpid())
        return;
    // The whole group, this process included.
    ::signal(SIGTERM, [](int) { ::kill(0, SIGKILL); });
    whenParentExits([] { ::kill(0, SIGKILL); });
}
#else
void dieWithParent(QProcess &process, int signal, std::function<void()> inChild) {
    process.setChildProcessModifier([signal, inChild = std::move(inChild)] {
        ::prctl(PR_SET_PDEATHSIG, signal);
        if (inChild)
            inChild();
    });
}

void runAsWorker(QProcess &process, int signal) { dieWithParent(process, signal); }

void endWithParent() {}
#endif

bool openPipe(int (&fds)[2], bool nonBlocking) {
#ifdef Q_OS_MACOS
    if (::pipe(fds) != 0)
        return false;
    for (const int fd : fds) {
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        if (nonBlocking)
            ::fcntl(fd, F_SETFL, O_NONBLOCK);
    }
    return true;
#else
    return ::pipe2(fds, O_CLOEXEC | (nonBlocking ? O_NONBLOCK : 0)) == 0;
#endif
}
