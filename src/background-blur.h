#pragma once
#include <QFuture>
#include <QImage>
#include <QThreadPool>
#include <future>
#include <memory>
#include <vector>
// Blurs what is behind the person in a camera frame, as video calls do. A small model finds the
// person (models/person.onnx, or on macOS Apple's own), and everything else is blurred. The editor's
// preview and the exporter both run frames through it, so what you see is what exports.
class BackgroundBlur {
  public:
    BackgroundBlur();
    ~BackgroundBlur();
    // `frame` with its background blurred by `amount`, from 0 (the frame as it is) to 1.
    // Give it a recording's frames in order: each steadies its outline with the one before.
    // The same frame again (a new amount while paused, or a slow camera in a fast export)
    // keeps the outline it had, and a frame left as it is ends the sequence. Throws
    // std::runtime_error when the model can't run.
    QImage apply(const QImage &frame, double amount);
    // The next frame does not follow the last one: the camera moved, or a cut was crossed.
    void reset();
    // The blur itself: `mask` says how much of each pixel is the person (Grayscale8, any
    // size). The person stays sharp and adds nothing to the blur around them.
    static QImage blend(const QImage &frame, const QImage &mask, double amount);

  private:
    friend class BlurAhead;
    // How much of each pixel is a person, for the model's square; for the frame alone, then
    // steadied by the one before it (empty for none).
    using Person = std::vector<float>;
    // The model takes and gives a square of this side, whatever the frame's shape.
    static constexpr int side = 256;
    // What finds the person: person-model.cpp, macos/person-model.mm. Any number of threads may
    // find with one at once. Both throw std::runtime_error.
    struct Model;
    static std::shared_ptr<Model> loadModel();
    static Person find(Model &model, const QImage &frame);
    static void steady(Person &person, const Person &before);
    static QImage maskOf(const Person &person);
    std::shared_ptr<Model> model; // loaded by the first frame that needs it
    Person previous;              // the last frame's, before its edge is drawn
    QImage lastFrame, lastMask;   // the last frame and the mask it was given
};
// BackgroundBlur::apply() for an export, which has the frames to come at hand: finding the
// person takes far longer than anything else done to a frame, so several are worked on at once.
// Each still waits for the one before it to steady its outline, so the frames come out as
// apply() gives them.
class BlurAhead {
  public:
    explicit BlurAhead(double amount);
    ~BlurAhead();
    // Give it a run's frames in order. Throws like apply(), from the future too.
    QFuture<QImage> apply(const QImage &frame);
    // The next frame does not follow the last one.
    void reset() { before = {}; }

  private:
    const double amount;
    std::shared_ptr<BackgroundBlur::Model> model;
    std::shared_future<BackgroundBlur::Person> before;
    QThreadPool pool;
};
