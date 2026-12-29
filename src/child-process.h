#pragma once
#include <functional>
class QProcess;

// Ends `process` with `signal` when this process dies, however it dies. `inChild` also runs in
// the new process, before its program does: async-signal-safe calls only. Call before start().
//
// macOS has no such signal. FFmpeg started here ends there by itself, once it is done or its
// pipe closes, and the export worker takes its FFmpegs along (endWithParent()).
void dieWithParent(QProcess &process, int signal, std::function<void()> inChild = {});

// Runs `process`, an export worker, in a process group of its own, which endWithParent() ends as
// one. Only macOS needs it; elsewhere this is dieWithParent().
void runAsWorker(QProcess &process, int signal);

// macOS only: calls `then` on a thread of its own once the process that started this one has gone.
void whenParentExits(std::function<void()> then);

// For the worker runAsWorker() started, first of all: ends it, and every FFmpeg it runs, when it
// is told to terminate or the process that started it dies. Nothing to do on Linux, where the
// kernel does this, nor for an export started from a script, which leads no group.
void endWithParent();

// A pipe that programs started from now on don't inherit: fds[0] reads, fds[1] writes. False,
// with errno set, when there is none to be had.
bool openPipe(int (&fds)[2], bool nonBlocking = false);
