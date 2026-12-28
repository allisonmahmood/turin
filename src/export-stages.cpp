#include "export-stages.h"
#include "child-process.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#ifndef Q_OS_MACOS
#include <sys/mman.h>
#endif
#include <unistd.h>
#include <utility>

namespace {
struct Pipe {
    int read = -1, write = -1;
};
Pipe makePipe() {
    int fds[2];
    if (!openPipe(fds))
        throw std::runtime_error("Could not create a pipe to FFmpeg");
#ifdef F_SETPIPE_SZ
    // A pipe takes 64 KiB by default, a few rows of a frame: each side would spend its time
    // waking the other. This is the most an unprivileged process may ask for. macOS has no such
    // setting.
    ::fcntl(fds[1], F_SETPIPE_SZ, 1 << 20);
#endif
    return {fds[0], fds[1]};
}
// An open file no one else can see, which goes with its descriptor; -1 when there is none.
int privateFile() {
#ifdef Q_OS_MACOS
    QByteArray path = qgetenv("TMPDIR");
    path = (path.isEmpty() ? QByteArray("/tmp") : path) + "/turin-ffmpeg-XXXXXX";
    const int file = ::mkstemp(path.data());
    if (file >= 0) {
        ::unlink(path.constData());
        ::fcntl(file, F_SETFD, FD_CLOEXEC);
    }
    return file;
#else
    return ::memfd_create("ffmpeg", MFD_CLOEXEC);
#endif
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

Ffmpeg::Ffmpeg() : said(privateFile()) {
    if (said < 0)
        throw std::runtime_error("Could not prepare to run FFmpeg");
}

Ffmpeg::~Ffmpeg() {
    stop();
    ::close(said);
}

void Ffmpeg::start(const QStringList &args, std::function<void()> inChild) {
    dieWithParent(process, SIGKILL, [this, inChild = std::move(inChild)] {
        ::signal(SIGPIPE, SIG_DFL);
        ::dup2(said, STDERR_FILENO);
        if (inChild)
            inChild();
    });
    process.start("ffmpeg", args);
    if (!process.waitForStarted(5000))
        throw std::runtime_error("Could not start FFmpeg");
}

// No timeout: long exports take as long as they take, and cancelling terminates this worker,
// and FFmpeg goes with it (dieWithParent()).
void Ffmpeg::finish() {
    // Waiting for one that has ended already fails, whatever came of it.
    while (process.state() != QProcess::NotRunning)
        process.waitForFinished(-1);
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        fail("FFmpeg");
}

void Ffmpeg::stop() {
    if (process.state() == QProcess::NotRunning)
        return;
    process.kill();
    process.waitForFinished();
}

void Ffmpeg::fail(const char *what) {
    // It may still be on its last words.
    if (process.state() != QProcess::NotRunning)
        process.waitForFinished(5000);
    QByteArray words(3000, '\0');
    const off_t end = ::lseek(said, 0, SEEK_END);
    const ssize_t size =
        ::pread(said, words.data(), size_t(words.size()), std::max<off_t>(end - words.size(), 0));
    words.truncate(std::max<ssize_t>(size, 0));
    throw std::runtime_error((QByteArray(what) + ": " + words).toStdString());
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
        ffmpeg.start(args, [fd = pipe.write] { ::dup2(fd, STDOUT_FILENO); });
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
    frames.cancel();
    ffmpeg.stop();
    reader.join();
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
            // isDetached() does not order the other side's last reads before our writes.
            std::atomic_thread_fence(std::memory_order_acquire);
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
    if (auto frame = frames.pop(ffmpegPatience))
        return *std::move(frame);
    ffmpeg.fail("Video decode failed");
}

FrameSink::FrameSink(const QStringList &args, qsizetype frameBytes) : frameBytes(frameBytes) {
    // FFmpeg failing shows as a write that does.
    ::signal(SIGPIPE, SIG_IGN);
    const Pipe pipe = makePipe();
    try {
        ffmpeg.start(args, [fd = pipe.read] { ::dup2(fd, STDIN_FILENO); });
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
    ffmpeg.stop();
    if (writer.joinable())
        writer.join();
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
    if (!frames.push(std::move(frame), ffmpegPatience))
        ffmpeg.fail("FFmpeg");
}

void FrameSink::repeat() {
    if (!frames.push({}, ffmpegPatience))
        ffmpeg.fail("FFmpeg");
}

void FrameSink::finish() {
    frames.close();
    writer.join();
    ffmpeg.finish();
}
