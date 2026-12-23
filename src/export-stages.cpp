#include "export-stages.h"
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <sys/prctl.h>
#include <unistd.h>
#include <utility>

namespace {
// A pipe takes 64 KiB by default, a few rows of a frame: each side would spend its time
// waking the other. This is the most an unprivileged process may ask for.
constexpr int pipeBytes = 1 << 20;

struct Pipe {
    int read = -1, write = -1;
};
Pipe makePipe() {
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0)
        throw std::runtime_error("Could not create a pipe to FFmpeg");
    ::fcntl(fds[1], F_SETPIPE_SZ, pipeBytes);
    return {fds[0], fds[1]};
}
// Whether all of `bytes` came through; false at the end of the stream.
bool readAll(int fd, uchar *data, qsizetype bytes) {
    while (bytes > 0) {
        const ssize_t part = ::read(fd, data, size_t(bytes));
        if (part == 0 || (part < 0 && errno != EINTR))
            return false;
        data += std::max<ssize_t>(part, 0);
        bytes -= std::max<ssize_t>(part, 0);
    }
    return true;
}
bool writeAll(int fd, const char *data, qsizetype bytes) {
    while (bytes > 0) {
        const ssize_t part = ::write(fd, data, size_t(bytes));
        if (part < 0 && errno != EINTR)
            return false;
        data += std::max<ssize_t>(part, 0);
        bytes -= std::max<ssize_t>(part, 0);
    }
    return true;
}
} // namespace

void startFfmpeg(QProcess &process, const QStringList &args, std::function<void()> inChild) {
    process.setChildProcessModifier([inChild = std::move(inChild)] {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        ::signal(SIGPIPE, SIG_DFL);
        if (inChild)
            inChild();
    });
    process.start("ffmpeg", args);
    if (!process.waitForStarted(5000))
        throw std::runtime_error("Could not start FFmpeg");
}

// No timeout: long exports take as long as they take, and cancelling terminates this worker,
// which kills FFmpeg through PDEATHSIG.
void finishFfmpeg(QProcess &process) {
    // Waiting for one that has ended already fails, whatever came of it.
    while (process.state() != QProcess::NotRunning)
        process.waitForFinished(-1);
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        throw std::runtime_error(
            ("FFmpeg: " + process.readAllStandardError().right(3000)).toStdString());
}

QImage rgbaImage(const QByteArray &pixels, QSize size) {
    auto *kept = new QByteArray(pixels);
    return QImage(
        reinterpret_cast<const uchar *>(kept->constData()), size.width(), size.height(),
        qsizetype(size.width()) * 4, QImage::Format_RGBA8888,
        [](void *held) { delete static_cast<QByteArray *>(held); }, kept);
}

FrameSource::FrameSource(const QStringList &args, qsizetype frameBytes, Prepare prepare) {
    const Pipe pipe = makePipe();
    try {
        startFfmpeg(process, args, [fd = pipe.write] { ::dup2(fd, STDOUT_FILENO); });
    } catch (...) {
        ::close(pipe.read);
        ::close(pipe.write);
        throw;
    }
    ::close(pipe.write);
    reader = std::jthread([this, fd = pipe.read, frameBytes, prepare = std::move(prepare)] {
        read(fd, frameBytes, prepare);
        ::close(fd);
    });
}

FrameSource::~FrameSource() {
    // Unblocks the reader, wherever it waits.
    process.kill();
    frames.cancel();
    reader.join();
    process.waitForFinished();
}

void FrameSource::read(int fd, qsizetype frameBytes, const Prepare &prepare) {
    try {
        DecodedFrame last;
        // Fresh memory for every frame costs as much as reading it: take back what the other
        // side is done with.
        QList<QByteArray> buffers;
        for (;;) {
            const auto idle = std::ranges::find_if(
                buffers, [](const QByteArray &buffer) { return buffer.isDetached(); });
            QByteArray pixels = idle != buffers.end() ? std::exchange(*idle, QByteArray())
                                                      : QByteArray(frameBytes, Qt::Uninitialized);
            if (!readAll(fd, reinterpret_cast<uchar *>(pixels.data()), frameBytes))
                break;
            last.repeated = pixels == last.pixels;
            if (!last.repeated) {
                std::swap(last.pixels, pixels);
                if (prepare)
                    last.image = prepare(last.pixels);
            }
            buffers.removeIf([](const QByteArray &buffer) { return buffer.isNull(); });
            if (!pixels.isEmpty())
                buffers.push_back(std::move(pixels));
            if (!frames.push(last))
                break;
        }
        frames.close();
    } catch (...) {
        frames.close(std::current_exception());
    }
}

DecodedFrame FrameSource::next() {
    if (auto frame = frames.pop())
        return *std::move(frame);
    process.waitForFinished(5000);
    throw std::runtime_error(
        ("Video decode failed: " + process.readAllStandardError().right(1500)).toStdString());
}

FrameSink::FrameSink(const QStringList &args, qsizetype frameBytes) : frameBytes(frameBytes) {
    // FFmpeg failing shows as a write that does.
    ::signal(SIGPIPE, SIG_IGN);
    const Pipe pipe = makePipe();
    try {
        startFfmpeg(process, args, [fd = pipe.read] { ::dup2(fd, STDIN_FILENO); });
    } catch (...) {
        ::close(pipe.read);
        ::close(pipe.write);
        throw;
    }
    ::close(pipe.read);
    writer = std::jthread([this, fd = pipe.write] {
        send(fd);
        ::close(fd);
    });
}

FrameSink::~FrameSink() {
    frames.cancel();
    if (process.state() != QProcess::NotRunning)
        process.kill();
    if (writer.joinable())
        writer.join();
    process.waitForFinished();
}

void FrameSink::send(int fd) {
    QByteArray last;
    while (auto frame = frames.pop()) {
        if (!frame->isEmpty()) {
            if (!last.isEmpty()) {
                const std::scoped_lock lock(spareMutex);
                spares.push_back(std::move(last));
            }
            last = *std::move(frame);
        }
        if (!writeAll(fd, last.constData(), last.size())) {
            frames.cancel();
            return;
        }
    }
}

QByteArray FrameSink::buffer() {
    {
        const std::scoped_lock lock(spareMutex);
        if (!spares.isEmpty())
            return spares.takeLast();
    }
    return QByteArray(frameBytes, Qt::Uninitialized);
}

void FrameSink::write(QByteArray frame) {
    if (!frames.push(std::move(frame)))
        fail();
}

void FrameSink::repeat() {
    if (!frames.push({}))
        fail();
}

void FrameSink::fail() {
    process.waitForFinished(5000);
    throw std::runtime_error(
        ("FFmpeg: " + process.readAllStandardError().right(3000)).toStdString());
}

void FrameSink::finish() {
    frames.close();
    writer.join();
    finishFfmpeg(process);
}
