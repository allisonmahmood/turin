#pragma once
#include <QByteArray>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QQuickImageProvider>
#include <QSize>
#include <array>
#include <deque>
#include <optional>

// The exporter's own work on the GPU, in the context it renders with: turning decoded frames
// into colours for the scene, and the finished picture into what the encoder takes. Video is
// YUV on both ends, a third of the bytes; converting it here instead of in FFmpeg is most of
// what an export used to wait for. Each class needs that context current, always.

// How YUV and RGB relate: what FFmpeg assumes of a video that doesn't say, or BT.709.
enum class YuvMatrix { Bt601, Bt709 };

// Draws one triangle over a framebuffer with a fragment shader of its own, leaving the state
// Qt Quick expects.
class GlPass {
  public:
    explicit GlPass(const char *fragment);
    ~GlPass();
    // `prepare` sets the program's uniforms and textures.
    template <typename Prepare> void draw(GLuint framebuffer, QSize size, Prepare prepare) {
        begin(framebuffer, size);
        prepare(program);
        end();
    }
    QOpenGLExtraFunctions &gl;

  private:
    void begin(GLuint framebuffer, QSize size);
    void end();
    QOpenGLShaderProgram program;
    QOpenGLVertexArrayObject vertices;
};

// A yuv420p frame as a texture the scene can show.
class YuvPicture {
  public:
    YuvPicture(QSize size, YuvMatrix matrix);
    ~YuvPicture();
    // `frame` is the three planes one after the other, as FFmpeg writes them.
    void upload(const QByteArray &frame);
    GLuint texture() const { return picture; }
    const QSize size;

  private:
    GlPass pass;
    const YuvMatrix matrix;
    std::array<GLuint, 3> planes{};
    GLuint picture = 0, framebuffer = 0;
};

// Gives QML a YuvPicture as image://picture/<anything>.
class PictureProvider : public QQuickImageProvider {
  public:
    PictureProvider() : QQuickImageProvider(Texture) {}
    QQuickTextureFactory *requestTexture(const QString &id, QSize *size, const QSize &) override;
    const YuvPicture *picture = nullptr;
};

// Reads rendered frames back without waiting for the GPU: each is asked for as soon as it is
// rendered and taken once it has arrived.
class Readback {
  public:
    // `yuv` gives yuv420p, else RGBA; top row first either way.
    Readback(QSize size, bool yuv);
    ~Readback();
    qsizetype frameBytes() const { return bytes; }
    // Asks for what `framebuffer`, showing `texture`, holds.
    void start(GLuint framebuffer, GLuint texture);
    // The last frame again, in its turn.
    void repeat() { order.push_back(false); }
    // The next frame in order, in memory `buffer` gives; empty for the last one again. None
    // while the next is still arriving, unless `all` are wanted or start() needs its place.
    template <typename Buffer> std::optional<QByteArray> take(bool all, Buffer buffer) {
        if (order.empty() || (order.front() && !all && !full() && !arrived()))
            return std::nullopt;
        const bool rendered = order.front();
        order.pop_front();
        if (!rendered)
            return QByteArray();
        QByteArray frame = buffer();
        copyNext(frame);
        return frame;
    }

  private:
    bool full() const { return started - taken == ring.size(); }
    bool arrived();
    void copyNext(QByteArray &frame);
    QOpenGLExtraFunctions &gl;
    const QSize size;
    std::optional<GlPass> pack; // for yuv
    GLuint packed = 0, packedFramebuffer = 0;
    qsizetype bytes = 0;
    struct Slot {
        GLuint buffer = 0;
        GLsync done = nullptr;
    };
    std::array<Slot, 3> ring;
    size_t started = 0, taken = 0;
    std::deque<bool> order; // rendered, or the last one again
};
