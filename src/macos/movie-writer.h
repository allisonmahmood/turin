#pragma once
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <QSize>
#include <QString>
#include <dispatch/dispatch.h>
#include <functional>
#include <memory>

// Writes a recording as a QuickTime movie: the screen, and a camera, a microphone and desktop
// audio when there are, each a track of its own named for what it holds, which is how Turin knows
// them when it opens the movie again.
//
// Every time is on the host clock (CMClockGetHostTimeClock()). The movie holds what happened from
// begin() up to end(), and nothing else, on every track:
//  - A picture shows until the next one. The newest from before begin() opens the movie, and the
//    last one lasts until end(), so a screen where nothing moves loses neither end. One that
//    arrives late shows from the first moment still free, never not at all: nothing may follow it.
//  - Sound is placed by its timestamps. A gap becomes silence and an overlap is dropped once either
//    passes what jitter explains, and a device whose clock runs a little fast or slow is held in
//    step a sample at a time, so no track leaves the others however long the movie.
// The movie is written in fragments of a second or two, so one cut short by a crash opens too.
//
// Every call comes on `queue`, a serial one. The file is complete once finish() says so.
class MovieWriter {
  public:
    enum class Sound { Microphone, Desktop };
    struct Sources {
        bool camera = false, microphone = false, desktop = false;
    };
    MovieWriter(dispatch_queue_t queue, const QString &path, QSize screen, Sources sources);
    ~MovieWriter();
    MovieWriter(const MovieWriter &) = delete;

    void showScreen(CVPixelBufferRef picture, CMTime at);
    void showCamera(CVPixelBufferRef picture, CMTime at);
    void hear(Sound sound, CMSampleBufferRef samples);

    // The source that has delivered nothing yet, as a user would name it; empty once all have.
    // Desktop audio isn't waited for: with nothing playing there may be none.
    QString missing() const;
    // Makes the file. Call once nothing is missing(). Returns what went wrong, or nothing.
    QString open();
    void begin(CMTime at);
    bool begun() const;
    // Repeats a picture that has been still for a while, so that every fragment holds one. Call
    // about twice a second.
    void tick(CMTime now);
    // Keeps nothing from `at` on. What happened before may still arrive.
    void end(CMTime at);
    // Whether every sound track has reached the end.
    bool settled() const;
    // After end(): completes the movie, then calls `done` with what went wrong, or nothing.
    void finish(std::function<void(const QString &)> done);
    // Why the movie can't be written any further; empty while it can.
    QString failure() const;

  private:
    struct State;
    std::shared_ptr<State> state;
};
