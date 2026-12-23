#include "export-gl.h"
#include <QOpenGLContext>
#include <QQuickOpenGLUtils>
#include <QQuickTextureFactory>
#include <QQuickWindow>
#include <QSGTexture>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace {
// Three corners that cover the framebuffer, from their numbers alone.
constexpr char triangle[] = R"(#version 130
void main() {
    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);
})";

// Limited-range YUV to RGB. Each chroma sample covers its four pixels alike, as FFmpeg has it:
// blending between them would soften coloured text, and again on the way back to 4:2:0.
constexpr char toRgb[] = R"(#version 130
uniform sampler2D planeY, planeU, planeV;
uniform vec4 matrix; // red from V, green from U and V, blue from U
out vec4 color;
void main() {
    ivec2 at = ivec2(gl_FragCoord.xy);
    float y = (texelFetch(planeY, at, 0).r * 255.0 - 16.0) / 219.0;
    float u = (texelFetch(planeU, at / 2, 0).r * 255.0 - 128.0) / 224.0;
    float v = (texelFetch(planeV, at / 2, 0).r * 255.0 - 128.0) / 224.0;
    color = vec4(y + matrix.x * v, y - matrix.y * u - matrix.z * v, y + matrix.w * u, 1.0);
})";

// RGB to the bytes of a yuv420p frame: rows of luma, then the U plane, then V, each packed
// as if the picture were one long line. BT.601, as FFmpeg converts RGB.
constexpr char toYuv[] = R"(#version 130
uniform sampler2D picture;
uniform ivec2 size;
out float value;
vec3 at(ivec2 place) { return texelFetch(picture, place, 0).rgb; }
void main() {
    ivec2 place = ivec2(gl_FragCoord.xy);
    if (place.y < size.y) {
        value = (16.0 + dot(at(place), vec3(65.481, 128.553, 24.966))) / 255.0;
        return;
    }
    ivec2 chroma = size / 2;
    int offset = (place.y - size.y) * size.x + place.x;
    bool second = offset >= chroma.x * chroma.y;
    if (second)
        offset -= chroma.x * chroma.y;
    ivec2 corner = ivec2(offset % chroma.x, offset / chroma.x) * 2;
    vec3 mean = (at(corner) + at(corner + ivec2(1, 0)) + at(corner + ivec2(0, 1)) +
                 at(corner + ivec2(1, 1))) / 4.0;
    value = (128.0 + dot(mean, second ? vec3(112.0, -93.786, -18.214)
                                      : vec3(-37.797, -74.203, 112.0))) / 255.0;
})";

QOpenGLExtraFunctions &functions() {
    return *QOpenGLContext::currentContext()->extraFunctions();
}

GLuint makeTexture(QOpenGLExtraFunctions &gl, GLint format, GLenum channels, QSize size) {
    GLuint texture = 0;
    gl.glGenTextures(1, &texture);
    gl.glBindTexture(GL_TEXTURE_2D, texture);
    for (const auto &[name, value] : {std::pair{GL_TEXTURE_MIN_FILTER, GL_LINEAR},
                                      {GL_TEXTURE_MAG_FILTER, GL_LINEAR},
                                      {GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE},
                                      {GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE}})
        gl.glTexParameteri(GL_TEXTURE_2D, name, value);
    gl.glTexImage2D(GL_TEXTURE_2D, 0, format, size.width(), size.height(), 0, channels,
                    GL_UNSIGNED_BYTE, nullptr);
    return texture;
}

GLuint makeFramebuffer(QOpenGLExtraFunctions &gl, GLuint texture) {
    GLuint framebuffer = 0;
    gl.glGenFramebuffers(1, &framebuffer);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    if (gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        throw std::runtime_error("Offscreen graphics failed");
    return framebuffer;
}

class PictureFactory : public QQuickTextureFactory {
  public:
    explicit PictureFactory(const YuvPicture &picture)
        : texture(picture.texture()), size(picture.size) {}
    QSGTexture *createTexture(QQuickWindow *window) const override {
        return QNativeInterface::QSGOpenGLTexture::fromNative(texture, window, size);
    }
    QSize textureSize() const override { return size; }
    int textureByteCount() const override { return size.width() * size.height() * 4; }

  private:
    const GLuint texture;
    const QSize size;
};
} // namespace

GlPass::GlPass(const char *fragment) : gl(functions()) {
    if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, triangle) ||
        !program.addShaderFromSourceCode(QOpenGLShader::Fragment, fragment) || !program.link())
        throw std::runtime_error(("Offscreen graphics failed: " + program.log()).toStdString());
    vertices.create();
}
GlPass::~GlPass() = default;
void GlPass::begin(GLuint framebuffer, QSize size) {
    gl.glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    gl.glViewport(0, 0, size.width(), size.height());
    for (const GLenum off :
         {GL_BLEND, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_CULL_FACE})
        gl.glDisable(off);
    gl.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    program.bind();
    vertices.bind();
}
void GlPass::end() {
    gl.glDrawArrays(GL_TRIANGLES, 0, 3);
    vertices.release();
    program.release();
    QQuickOpenGLUtils::resetOpenGLState();
}

YuvPicture::YuvPicture(QSize size, YuvMatrix matrix) : size(size), pass(toRgb), matrix(matrix) {
    planes = {makeTexture(pass.gl, GL_R8, GL_RED, size),
              makeTexture(pass.gl, GL_R8, GL_RED, size / 2),
              makeTexture(pass.gl, GL_R8, GL_RED, size / 2)};
    picture = makeTexture(pass.gl, GL_RGBA8, GL_RGBA, size);
    framebuffer = makeFramebuffer(pass.gl, picture);
}
YuvPicture::~YuvPicture() {
    pass.gl.glDeleteFramebuffers(1, &framebuffer);
    pass.gl.glDeleteTextures(1, &picture);
    pass.gl.glDeleteTextures(GLsizei(planes.size()), planes.data());
}
void YuvPicture::upload(const QByteArray &frame) {
    const char *plane = frame.constData();
    pass.gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (size_t i = 0; i < planes.size(); i++) {
        const QSize part = i == 0 ? size : size / 2;
        pass.gl.glBindTexture(GL_TEXTURE_2D, planes[i]);
        pass.gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, part.width(), part.height(), GL_RED,
                                GL_UNSIGNED_BYTE, plane);
        plane += qsizetype(part.width()) * part.height();
    }
    pass.gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    pass.draw(framebuffer, size, [&](QOpenGLShaderProgram &program) {
        for (size_t i = 0; i < planes.size(); i++) {
            pass.gl.glActiveTexture(GLenum(GL_TEXTURE0 + i));
            pass.gl.glBindTexture(GL_TEXTURE_2D, planes[i]);
        }
        program.setUniformValue("planeY", 0);
        program.setUniformValue("planeU", 1);
        program.setUniformValue("planeV", 2);
        program.setUniformValue("matrix", matrix == YuvMatrix::Bt709
                                              ? QVector4D(1.5748f, 0.1873f, 0.4681f, 1.8556f)
                                              : QVector4D(1.402f, 0.344136f, 0.714136f, 1.772f));
    });
}

QQuickTextureFactory *PictureProvider::requestTexture(const QString &, QSize *size, const QSize &) {
    if (!picture)
        return nullptr;
    if (size)
        *size = picture->size;
    return new PictureFactory(*picture);
}

Readback::Readback(QSize size, bool yuv) : gl(functions()), size(size) {
    bytes = qsizetype(size.width()) * size.height() * (yuv ? 3 : 8) / 2;
    if (yuv) {
        pack.emplace(toYuv);
        packed = makeTexture(gl, GL_R8, GL_RED, {size.width(), size.height() * 3 / 2});
        packedFramebuffer = makeFramebuffer(gl, packed);
    }
    for (Slot &slot : ring) {
        gl.glGenBuffers(1, &slot.buffer);
        gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.buffer);
        gl.glBufferData(GL_PIXEL_PACK_BUFFER, bytes, nullptr, GL_STREAM_READ);
    }
    gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}
Readback::~Readback() {
    for (const Slot &slot : ring) {
        gl.glDeleteSync(slot.done); // null is fine
        gl.glDeleteBuffers(1, &slot.buffer);
    }
    if (pack) {
        gl.glDeleteFramebuffers(1, &packedFramebuffer);
        gl.glDeleteTextures(1, &packed);
    }
}
void Readback::start(GLuint framebuffer, GLuint texture) {
    QSize area = size;
    if (pack) {
        area.setHeight(size.height() * 3 / 2);
        pack->draw(packedFramebuffer, area, [&](QOpenGLShaderProgram &program) {
            gl.glActiveTexture(GL_TEXTURE0);
            gl.glBindTexture(GL_TEXTURE_2D, texture);
            program.setUniformValue("picture", 0);
            gl.glUniform2i(program.uniformLocation("size"), size.width(), size.height());
        });
    }
    Slot &slot = ring[started++ % ring.size()];
    gl.glBindFramebuffer(GL_FRAMEBUFFER, pack ? packedFramebuffer : framebuffer);
    gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.buffer);
    gl.glPixelStorei(GL_PACK_ALIGNMENT, 1);
    gl.glReadPixels(0, 0, area.width(), area.height(), pack ? GL_RED : GL_RGBA, GL_UNSIGNED_BYTE,
                    nullptr);
    gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
    gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    slot.done = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    gl.glFlush();
    order.push_back(true);
}
bool Readback::arrived() {
    const GLenum state = gl.glClientWaitSync(ring[taken % ring.size()].done, 0, 0);
    return state == GL_ALREADY_SIGNALED || state == GL_CONDITION_SATISFIED;
}
void Readback::copyNext(QByteArray &frame) {
    Slot &slot = ring[taken++ % ring.size()];
    gl.glDeleteSync(std::exchange(slot.done, nullptr));
    gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.buffer);
    const void *pixels = gl.glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT);
    if (!pixels)
        throw std::runtime_error("Could not read the rendered frame");
    std::memcpy(frame.data(), pixels, size_t(bytes));
    gl.glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}
