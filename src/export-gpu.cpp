// ExportGpu with OpenGL. See export-gpu.h.
#include "export-gpu.h"
#include "export-gl.h"
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QQmlEngine>
#include <QQuickGraphicsDevice>
#include <QQuickRenderControl>
#include <QQuickRenderTarget>
#include <stdexcept>

struct ExportGpu::State {
    QOpenGLContext context;
    QOffscreenSurface surface;
    std::optional<QOpenGLFramebufferObject> fbo;
    QQuickRenderControl control;
    QQuickWindow window{&control};
    bool modern = false;
    std::optional<Readback> readback;
    std::optional<YuvPicture> picture;
};

ExportGpu::ExportGpu(QSize size, bool rgba) {
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    state = std::make_unique<State>();
    State &s = *state;
    QSurfaceFormat fmt;
    fmt.setDepthBufferSize(24);
    fmt.setStencilBufferSize(8);
    s.context.setFormat(fmt);
    if (!s.context.create())
        throw std::runtime_error("No OpenGL context");
    s.surface.setFormat(s.context.format());
    s.surface.create();
    if (!s.context.makeCurrent(&s.surface))
        throw std::runtime_error("Offscreen graphics failed");
    s.fbo.emplace(size, QOpenGLFramebufferObject::CombinedDepthStencil);
    s.window.setGraphicsDevice(QQuickGraphicsDevice::fromOpenGLContext(&s.context));
    s.window.setGeometry(QRect(QPoint(), size));
    if (!s.control.initialize())
        throw std::runtime_error("Renderer initialization failed");
    // Top row first, as the encoder takes them.
    auto target = QQuickRenderTarget::fromOpenGLTexture(s.fbo->texture(), size);
    target.setMirrorVertically(true);
    s.window.setRenderTarget(target);
    // GLSL 1.30, integers and all, came with OpenGL 3.
    s.modern = !s.context.isOpenGLES() && s.context.format().majorVersion() >= 3;
    s.readback.emplace(size, s.modern && !rgba);
}

ExportGpu::~ExportGpu() {
    state->context.makeCurrent(&state->surface);
    state->control.invalidate();
}

QQuickWindow &ExportGpu::window() { return state->window; }
const char *ExportGpu::format() const { return state->readback->yuv() ? "yuv420p" : "rgba"; }
qsizetype ExportGpu::frameBytes() const { return state->readback->frameBytes(); }

bool ExportGpu::takesYuv(QQmlEngine &engine, QSize size,
                         const std::function<std::optional<YuvMatrix>()> &matrix) {
    const auto known = state->modern ? matrix() : std::nullopt;
    if (!known)
        return false;
    auto pictures = new PictureProvider;
    engine.addImageProvider("picture", pictures);
    state->context.makeCurrent(&state->surface);
    pictures->picture = &state->picture.emplace(size, *known);
    return true;
}

void ExportGpu::showPicture(const QByteArray &frame) {
    state->context.makeCurrent(&state->surface);
    state->picture->upload(frame);
}

void ExportGpu::render() {
    State &s = *state;
    s.context.makeCurrent(&s.surface);
    s.control.beginFrame();
    s.control.polishItems();
    s.control.sync();
    s.control.render();
    s.control.endFrame();
    s.readback->start(s.fbo->handle(), s.fbo->texture());
}

void ExportGpu::repeat() { state->readback->repeat(); }

std::optional<QByteArray> ExportGpu::take(bool all, const std::function<QByteArray()> &buffer) {
    return state->readback->take(all, buffer);
}
