#pragma once
#include <QByteArray>
#include <QFuture>
#include <QImage>
#include <QProcess>
#include <QSize>
#include <QStringList>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

// The stages of an export that run beside the one rendering: FFmpeg decoding the recording,
// and FFmpeg encoding what was rendered. Each has a thread moving frames through a pipe, so
// decoding, rendering and encoding overlap instead of taking turns.

// How long rendering waits for FFmpeg to take or give a frame before it counts as stuck.
constexpr std::chrono::seconds ffmpegPatience{15};

// Hands `T`s from one thread to another, holding at most `room`.
template <typename T> class Channel {
    static constexpr std::chrono::hours noLimit{24 * 365};

  public:
    explicit Channel(size_t room) : room(room) {}
    // Waits for room, at most `patience`. False without any, and once the other side has
    // closed it: stop sending.
    bool push(T value, std::chrono::seconds patience = noLimit) {
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, patience, [&] { return closed || items.size() < room; }) ||
            closed)
            return false;
        items.push_back(std::move(value));
        changed.notify_all();
        return true;
    }
    // Waits for the next one, at most `patience`. Nothing without one, and once it is closed
    // and empty; throws what it was closed with, if that was an error.
    std::optional<T> pop(std::chrono::seconds patience = noLimit) {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, patience, [&] { return closed || !items.empty(); });
        if (items.empty()) {
            if (error)
                std::rethrow_exception(error);
            return std::nullopt;
        }
        T value = std::move(items.front());
        items.pop_front();
        changed.notify_all();
        return value;
    }
    void close(std::exception_ptr why = {}) {
        const std::scoped_lock lock(mutex);
        closed = true;
        if (why && !error)
            error = why;
        changed.notify_all();
    }
    // Closes it and drops what is left, so neither side waits any longer.
    void cancel() {
        const std::scoped_lock lock(mutex);
        closed = true;
        items.clear();
        changed.notify_all();
    }

  private:
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<T> items;
    const size_t room;
    bool closed = false;
    std::exception_ptr error;
};

// An FFmpeg run. What it complains about goes to a private file, not to a pipe: nobody reads that
// before the end, and over a damaged recording FFmpeg says enough to fill a pipe, where it
// would wait for good.
class Ffmpeg {
  public:
    Ffmpeg();
    ~Ffmpeg();
    Ffmpeg(const Ffmpeg &) = delete;
    // Killed when this thread or process ends: an export that is cancelled takes it along.
    // `inChild` runs in the new process, before FFmpeg does.
    void start(const QStringList &args, std::function<void()> inChild = {});
    // Waits for it to end, however long that takes; throws what it said when it failed.
    void finish();
    // Ends it, and waits until it has.
    void stop();
    // Throws `what` it could not do, with the end of what it said about it.
    [[noreturn]] void fail(const char *what);

  private:
    QProcess process;
    int said;
};

// A frame of a recording. `repeated` when it is the one before it again, which screens mostly
// are: nothing moved.
struct DecodedFrame {
    QByteArray pixels;
    QFuture<QImage> image; // of them, from a source that prepares one
    bool repeated = false;
};
// `pixels`, RGBA without gaps, as an image that keeps them.
QImage rgbaImage(const QByteArray &pixels, QSize size);

// FFmpeg decoding one run of a recording. Made and destroyed on one thread; frames are read
// ahead on its own.
class FrameSource {
  public:
    using Prepare = std::function<QFuture<QImage>(const QByteArray &)>;
    // `args` write raw frames of `frameBytes` each to pipe:1; `prepare` runs on each new one.
    FrameSource(const QStringList &args, qsizetype frameBytes, Prepare prepare = {});
    ~FrameSource();
    FrameSource(const FrameSource &) = delete;
    // The next frame. Throws when there is none.
    DecodedFrame next();

  private:
    void read(int fd, qsizetype frameBytes, const Prepare &prepare);
    Ffmpeg ffmpeg;
    Channel<DecodedFrame> frames{8};
    std::jthread reader;
};

// FFmpeg encoding frames of `frameBytes` each, taken from pipe:0.
class FrameSink {
  public:
    FrameSink(const QStringList &args, qsizetype frameBytes);
    ~FrameSink();
    FrameSink(const FrameSink &) = delete;
    // A buffer to fill for write(): one it is done with, when there is.
    QByteArray buffer();
    void write(QByteArray frame);
    // The last frame again.
    void repeat();
    // Waits until all is encoded. Throws what went wrong.
    void finish();

  private:
    void send(int fd);
    const qsizetype frameBytes;
    Ffmpeg ffmpeg;
    Channel<QByteArray> frames{3}; // empty for the last one again
    std::mutex spareMutex;
    QList<QByteArray> spares;
    std::jthread writer;
};
