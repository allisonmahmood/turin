#pragma once
#include "movie-writer.h"
#include "record-request.h"
#include <functional>
#include <memory>

// What a recording is made of: it feeds a MovieWriter from start() until stop(). Everything it
// reports comes on `queue`, the writer's own.
class CaptureSources {
  public:
    struct Events {
        // The size the pictures will have, once it is known, and how round their corners are, as a
        // share of the width. The caller makes the writer then.
        std::function<std::shared_ptr<MovieWriter>(QSize, double corner)> sized;
        // Capturing ended by itself, or never began. `problem` says why, for the user; empty when
        // they ended it themselves, from macOS's own menu.
        std::function<void(const QString &problem)> ended;
    };
    virtual ~CaptureSources() = default;
    virtual void start(Events events) = 0;
    // Delivers nothing more. Any number of times.
    virtual void stop() = 0;
};

// The screen, or a window, and devices that `request` names.
std::shared_ptr<CaptureSources> liveSources(dispatch_queue_t queue, const RecordRequest &request);
// When a picture that ScreenCaptureKit stamped `stamped`, and handed over at `arrived`, was drawn.
// `previous` is the stamp of the one before it; invalid for the first.
CMTime drawnAt(CMTime stamped, CMTime arrived, CMTime previous);
// Moving pictures and tones of `request`'s size, for tests: nothing is captured and no device or
// permission is asked for.
std::shared_ptr<CaptureSources> syntheticSources(dispatch_queue_t queue, const RecordRequest &request);
