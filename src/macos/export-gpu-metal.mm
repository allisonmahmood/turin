// ExportGpu with Metal. See export-gpu.h.
#include "export-gpu.h"
#include <QQuickGraphicsDevice>
#include <QQuickRenderControl>
#include <QQuickRenderTarget>
#include <deque>
#include <stdexcept>
#import <Metal/Metal.h>

struct ExportGpu::State {
    QSize size;
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLTexture> target = nil;
    QQuickRenderControl control;
    QQuickWindow window{&control};
    // Rendered, or the last one again. The memory is the GPU's too, so there is nothing to fetch
    // but the texture, which holds one frame: a rendered one is taken before the next.
    std::deque<bool> order;
};

// Qt declares Metal's protocols as classes, to name them without its headers. Hence the casts by way
// of id.
ExportGpu::ExportGpu(QSize size, bool) {
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Metal);
    state = std::make_unique<State>();
    State &s = *state;
    s.size = size;
    s.device = MTLCreateSystemDefaultDevice();
    s.queue = [s.device newCommandQueue];
    MTLTextureDescriptor *described =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:NSUInteger(size.width())
                                                          height:NSUInteger(size.height())
                                                       mipmapped:NO];
    described.storageMode = MTLStorageModeShared;
    described.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    s.target = [s.device newTextureWithDescriptor:described];
    if (!s.queue || !s.target)
        throw std::runtime_error("No Metal device");
    s.window.setGraphicsDevice(QQuickGraphicsDevice::fromDeviceAndCommandQueue(
        (MTLDevice *)(id)s.device, (MTLCommandQueue *)(id)s.queue));
    s.window.setGeometry(QRect(QPoint(), size));
    if (!s.control.initialize())
        throw std::runtime_error("Renderer initialization failed");
    s.window.setRenderTarget(
        QQuickRenderTarget::fromMetalTexture((MTLTexture *)(id)s.target, size));
}

ExportGpu::~ExportGpu() { state->control.invalidate(); }

QQuickWindow &ExportGpu::window() { return state->window; }
const char *ExportGpu::format() const { return "rgba"; }
qsizetype ExportGpu::frameBytes() const {
    return qsizetype(state->size.width()) * state->size.height() * 4;
}

// FFmpeg converts them: an export here is already several times faster than playback.
bool ExportGpu::takesYuv(QQmlEngine &, QSize, const std::function<std::optional<YuvMatrix>()> &) {
    return false;
}
void ExportGpu::showPicture(const QByteArray &) {}

void ExportGpu::render() {
    @autoreleasepool {
        State &s = *state;
        s.control.beginFrame();
        s.control.polishItems();
        s.control.sync();
        s.control.render();
        s.control.endFrame();
        // Commands run in order, so once this one has, so has the frame.
        id<MTLCommandBuffer> last = [s.queue commandBuffer];
        [last commit];
        [last waitUntilCompleted];
        s.order.push_back(true);
    }
}

void ExportGpu::repeat() { state->order.push_back(false); }

std::optional<QByteArray> ExportGpu::take(bool, const std::function<QByteArray()> &buffer) {
    State &s = *state;
    if (s.order.empty())
        return std::nullopt;
    const bool rendered = s.order.front();
    s.order.pop_front();
    if (!rendered)
        return QByteArray();
    QByteArray frame = buffer();
    [s.target getBytes:frame.data()
           bytesPerRow:NSUInteger(s.size.width()) * 4
            fromRegion:MTLRegionMake2D(0, 0, NSUInteger(s.size.width()), NSUInteger(s.size.height()))
           mipmapLevel:0];
    return frame;
}
