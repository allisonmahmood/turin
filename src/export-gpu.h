#pragma once
#include <QByteArray>
#include <QQuickWindow>
#include <QSize>
#include <functional>
#include <memory>
#include <optional>
class QQmlEngine;

// How YUV and RGB relate: what FFmpeg assumes of a video that doesn't say, or BT.709.
enum class YuvMatrix { Bt601, Bt709 };

// The GPU an export renders the composition with, off screen: OpenGL on Linux (export-gl.*),
// Metal on macOS (macos/export-gpu-metal.mm). Throws when there is none to be had. Used from one
// thread.
class ExportGpu {
  public:
    // `rgba`: the encoder needs whole pixels, as a GIF's does.
    ExportGpu(QSize size, bool rgba);
    // Takes the scene in window() down with it: delete its items first.
    ~ExportGpu();
    ExportGpu(const ExportGpu &) = delete;
    // The scene to render goes in here.
    QQuickWindow &window();

    // What rendered frames come as: FFmpeg's name for the format, and the bytes in each.
    const char *format() const;
    qsizetype frameBytes() const;

    // Whether decoded yuv420p frames can be shown as they are, as showPicture() does. Asks the
    // recording only when the GPU can. False means they have to be RGBA images.
    bool takesYuv(QQmlEngine &engine, QSize picture, const std::function<std::optional<YuvMatrix>()> &matrix);
    // Shows `frame` from now on as image://picture/<anything new>.
    void showPicture(const QByteArray &frame);

    // Renders the scene as it is; the frame is for take() to fetch.
    void render();
    // The last frame again, in its turn.
    void repeat();
    // The next frame in order, in memory `buffer` gives; empty for the last one again. None while
    // the next is still on its way, unless `all` are wanted.
    std::optional<QByteArray> take(bool all, const std::function<QByteArray()> &buffer);

  private:
    struct State;
    std::unique_ptr<State> state;
};
