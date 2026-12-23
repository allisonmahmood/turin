#include "exporter.h"
#include "background-blur.h"
#include "export-gl.h"
#include "export-stages.h"
#include "frames.h"
#include "model.h"
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickGraphicsDevice>
#include <QQuickItem>
#include <QQuickRenderControl>
#include <QQuickRenderTarget>
#include <QQuickWindow>
#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>
namespace {
// An audio file's channel count. A guess would change how loud a mono track comes out.
int channels(const QString &path) {
    QProcess p;
    p.start("ffprobe", {"-v", "error", "-select_streams", "a:0", "-show_entries", "stream=channels",
                        "-of", "csv=p=0", path});
    const int count = p.waitForFinished(15000) ? p.readAllStandardOutput().trimmed().toInt() : 0;
    if (count < 1)
        throw std::runtime_error("Could not read an audio track");
    return count;
}
void event(const QJsonObject &o) {
    QByteArray b = QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
    fwrite(b.constData(), 1, b.size(), stdout);
    fflush(stdout);
}
// Starts mixing the edit's sound into `audio`. False when it has none.
bool startMix(QProcess &process, const QString &dir, const Edit &edit, const QVector<Span> &runs,
              const QString &audio) {
    QStringList inputs;
    for (auto name : QStringList{"mic", "desktop"})
        if ((name == "mic" ? edit.mic : edit.desktop) &&
            QFileInfo::exists(dir + "/" + name + ".wav"))
            inputs << dir + "/" + name + ".wav";
    if (inputs.isEmpty())
        return false;
    const double length = edit.length();
    QStringList args = {"-v", "error", "-y"};
    for (auto path : inputs)
        args << "-i" << path;
    QStringList filters, mixes;
    for (int i = 0; i < inputs.size(); i++) {
        QStringList segments;
        for (int j = 0; j < runs.size(); j++) {
            auto s = runs[j];
            QString label = QString("a%1_%2").arg(i).arg(j);
            filters << QString("[%1:a]atrim=start=%2:end=%3,asetpts=PTS-STARTPTS[%4]")
                           .arg(i)
                           .arg(s.start, 0, 'f', 6)
                           .arg(s.end, 0, 'f', 6)
                           .arg(label);
            segments << "[" + label + "]";
        }
        QString mix = QString("track%1").arg(i);
        // Every track becomes stereo. amix takes its first input's layout, so a mono
        // microphone made the whole mix mono, desktop audio included, and FFmpeg 9.1's
        // AAC encoder never finishes one channel at 192 kb/s that starts in silence.
        // pan puts a mono track on both sides at its own level; FFmpeg's own upmix
        // would lower it by 3 dB.
        filters << segments.join("") + QString("concat=n=%1:v=0:a=1,%2[%3]")
                                           .arg(segments.size())
                                           .arg(channels(inputs[i]) == 1
                                                    ? "pan=stereo|c0=c0|c1=c0"
                                                    : "aformat=channel_layouts=stereo",
                                                mix);
        mixes << "[" + mix + "]";
    }
    filters << mixes.join("") + QString("amix=inputs=%1:normalize=0,alimiter=limit=0.95:"
                                        "latency=1,apad,atrim=duration=%2[audio]")
                                    .arg(mixes.size())
                                    .arg(length, 0, 'f', 6);
    args << "-filter_complex" << filters.join(';') << "-map" << "[audio]"
         << "-c:a" << "aac" << "-b:a" << "192k" << audio;
    startFfmpeg(process, args);
    return true;
}
// How to take a recording's frames as the YUV it is stored in; nothing when they are not the
// 8-bit 4:2:0 of `size` that YuvPicture shows, and FFmpeg has to convert them.
std::optional<YuvMatrix> yuvMatrix(const QString &path, QSize size) {
    QProcess probe;
    probe.start("ffprobe",
                {"-v", "error", "-select_streams", "v:0", "-show_entries",
                 "stream=pix_fmt,width,height,color_space,color_range", "-of", "json", path});
    if (!probe.waitForFinished(15000))
        return std::nullopt;
    const auto stream =
        QJsonDocument::fromJson(probe.readAllStandardOutput())["streams"][0].toObject();
    if ((stream["pix_fmt"] != "yuv420p" && stream["pix_fmt"] != "nv12") ||
        stream["width"].toInt() != size.width() || stream["height"].toInt() != size.height() ||
        size.width() % 2 || size.height() % 2 || stream["color_range"] == "pc")
        return std::nullopt;
    const QString space = stream["color_space"].toString("unknown");
    if (space == "bt709")
        return YuvMatrix::Bt709;
    return space == "unknown" || space == "smpte170m" || space == "bt470bg"
               ? std::optional(YuvMatrix::Bt601)
               : std::nullopt;
}
} // namespace
int exportRecording(const QString &jobPath) {
    try {
        QFile file(jobPath);
        if (!file.open(QIODevice::ReadOnly))
            throw std::runtime_error("Cannot open export job");
        auto job = QJsonDocument::fromJson(file.readAll()).object();
        auto edit = Edit::fromJson(job["edit"].toObject());
        QString dir = job["session"].toString(), dest = job["output"].toString();
        int w = job["width"].toInt(1920), h = w * 9 / 16;
        w = w / 2 * 2;
        h = h / 2 * 2;
        int fps = job["fps"].toInt(30);
        bool gif = job["gif"].toBool();
        if (w < 320 || w > 3840 || fps < 1 || fps > 60 || edit.length() <= 0)
            throw std::runtime_error("Invalid export settings");
        double length = edit.length();
        int total = std::ceil(length * fps - 1e-9);
        // MP4 renders to a silent video, then gains audio. GIF renders to a lossless
        // video plus a palette built from every frame as it passes, so memory stays flat
        // for any length.
        const auto runs = edit.runs();
        QString video = dir + (gif ? "/export-frames.mkv" : "/export-silent.mp4"),
                palette = dir + "/export-palette.png", audio = dir + "/export-audio.m4a";
        // The sound and the picture have nothing to wait for in each other.
        QProcess mixing;
        const bool sound = !gif && startMix(mixing, dir, edit, runs, audio);
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
        QSurfaceFormat fmt;
        fmt.setDepthBufferSize(24);
        fmt.setStencilBufferSize(8);
        QOpenGLContext context;
        context.setFormat(fmt);
        if (!context.create())
            throw std::runtime_error("No OpenGL context");
        QOffscreenSurface surface;
        surface.setFormat(context.format());
        surface.create();
        if (!context.makeCurrent(&surface))
            throw std::runtime_error("Offscreen graphics failed");
        QOpenGLFramebufferObject fbo(QSize(w, h), QOpenGLFramebufferObject::CombinedDepthStencil);
        QQuickRenderControl control;
        QQuickWindow window(&control);
        window.setGraphicsDevice(QQuickGraphicsDevice::fromOpenGLContext(&context));
        window.setGeometry(0, 0, w, h);
        if (!control.initialize())
            throw std::runtime_error("Renderer initialization failed");
        QQmlEngine engine;
        auto frames = new Frames;
        engine.addImageProvider("frames", frames);
        auto pictures = new PictureProvider;
        engine.addImageProvider("picture", pictures);
        QQmlComponent component(&engine, QUrl("qrc:/qml/Composition.qml"));
        auto root = qobject_cast<QQuickItem *>(component.create());
        if (!root)
            throw std::runtime_error(component.errorString().toStdString());
        root->setParentItem(window.contentItem());
        root->setWidth(w);
        root->setHeight(h);
        root->setProperty("edit", edit.json().toVariantMap());
        double aspect = job["aspect"].toDouble(16. / 9);
        root->setProperty("sourceAspect", aspect);
        // Top row first, as the encoder takes them.
        auto target = QQuickRenderTarget::fromOpenGLTexture(fbo.texture(), QSize(w, h));
        target.setMirrorVertically(true);
        window.setRenderTarget(target);
        // Callers update the scene, process events and make the context current first.
        const auto render = [&] {
            control.beginFrame();
            control.polishItems();
            control.sync();
            control.render();
            control.endFrame();
        };
        // GLSL 1.30, integers and all, came with OpenGL 3.
        const bool modern = !context.isOpenGLES() && context.format().majorVersion() >= 3;
        Readback readback(QSize(w, h), modern && !gif);
        QStringList enc = {"-v",
                           "error",
                           "-y",
                           "-f",
                           "rawvideo",
                           "-pix_fmt",
                           modern && !gif ? "yuv420p" : "rgba",
                           "-video_size",
                           QString("%1x%2").arg(w).arg(h),
                           "-framerate",
                           QString::number(fps),
                           "-i",
                           "pipe:0",
                           "-an"};
        if (gif)
            enc << "-filter_complex" << "split[a][b];[a]palettegen=stats_mode=diff[p]"
                << "-map" << "[b]" << "-c:v" << "ffv1" << "-pix_fmt" << "bgr0" << video << "-map"
                << "[p]" << "-update" << "1" << "-frames:v" << "1" << palette;
        else
            enc << "-c:v" << "libx264" << "-preset" << "veryfast" << "-crf"
                << QString::number(job["crf"].toInt(20)) << "-pix_fmt" << "yuv420p"
                << "-movflags" << "+faststart" << video;
        FrameSink encoder(enc, readback.frameBytes());
        int sw = std::min(3840, job["sourceWidth"].toInt(1920));
        int sh = std::max(2, int(std::round(sw / aspect)));
        const QSize screenSize(sw, sh);
        const auto matrix = modern ? yuvMatrix(dir + "/screen.mkv", screenSize) : std::nullopt;
        std::optional<YuvPicture> picture;
        if (matrix)
            pictures->picture = &picture.emplace(screenSize, *matrix);
        bool hasCamera = edit.camera && QFileInfo::exists(dir + "/camera.mkv");
        BlurAhead cameraBlur(edit.cameraBlur);
        QElapsedTimer timer;
        timer.start();
        double renderMs = 0;
        int index = 0;
        // What the last rendered frame showed: a frame that shows the same is not rendered.
        QVariantList rendered;
        const auto collect = [&](bool wait) {
            while (auto frame = readback.take(wait, [&] { return encoder.buffer(); }))
                frame->isEmpty() ? encoder.repeat() : encoder.write(*std::move(frame));
        };
        // Each cut starts a fresh decoder at the exact source timestamp. Memory
        // stays bounded.
        for (auto span : runs) {
            if (index >= total)
                break;
            int count = std::min(
                total - index,
                int(std::ceil((edit.editedTime(span.start) + span.end - span.start) * fps - 1e-9)) -
                    index);
            if (count <= 0)
                continue;
            const double runStart = edit.editedTime(span.start);
            const auto sampleTime = [&](int frame) {
                return span.start + std::max(0., frame / double(fps) - runStart);
            };
            const auto decode = [&](const QString &path, QSize size, const QString &startKey,
                                    bool yuv, FrameSource::Prepare prepare) {
                return std::make_unique<FrameSource>(
                    QStringList{
                        "-v", "error", "-noaccurate_seek", "-ss",
                        QString::number(std::max(0., sampleTime(index) - job[startKey].toDouble()),
                                        'f', 6),
                        "-i", path, "-an", "-vf",
                        // Retain the frame covering a seek into a still section.
                        // The fps filter trims preroll and samples from the requested time.
                        QString("fps=%1:start_time=0,scale=%2:%3:force_original_aspect_ratio="
                                "increase,crop=%2:%3,"
                                "tpad=stop_mode=clone:stop_duration=2")
                            .arg(fps)
                            .arg(size.width())
                            .arg(size.height()),
                        "-f", "rawvideo", "-pix_fmt", yuv ? "yuv420p" : "rgba", "pipe:1"},
                    qsizetype(size.width()) * size.height() * (yuv ? 3 : 8) / 2,
                    std::move(prepare));
            };
            const auto screen = decode(
                dir + "/screen.mkv", screenSize, "screenStart", picture.has_value(),
                picture ? FrameSource::Prepare() : [screenSize](const QByteArray &pixels) {
                    return QtFuture::makeReadyValueFuture(rgbaImage(pixels, screenSize));
                });
            std::unique_ptr<FrameSource> camera;
            cameraBlur.reset(); // the camera's frames across a cut do not follow each other
            if (hasCamera)
                camera = decode(dir + "/camera.mkv", {640, 480}, "cameraStart", false,
                                [&cameraBlur](const QByteArray &pixels) {
                                    return cameraBlur.apply(rgbaImage(pixels, {640, 480}));
                                });
            for (int i = 0; i < count; i++, index++) {
                const DecodedFrame shown = screen->next();
                const DecodedFrame person = camera ? camera->next() : DecodedFrame{{}, {}, true};
                double x = .5, y = .5, z = edit.zoomAt(sampleTime(index), x, y);
                const QVariantList view{z, x, y};
                if (i > 0 && shown.repeated && person.repeated && view == rendered) {
                    readback.repeat();
                } else {
                    QElapsedTimer rt;
                    rt.start();
                    rendered = view;
                    if (i == 0 || !shown.repeated) {
                        if (picture)
                            picture->upload(shown.pixels);
                        else
                            frames->put(false, shown.image.result());
                        root->setProperty("screenSource", QString("image://%1/screen/%2")
                                                              .arg(picture ? "picture" : "frames")
                                                              .arg(index));
                    }
                    if (camera && (i == 0 || !person.repeated))
                        frames->put(true, person.image.result());
                    root->setProperty("zoom", z);
                    root->setProperty("focusX", x);
                    root->setProperty("focusY", y);
                    if (camera && (i == 0 || !person.repeated))
                        root->setProperty("cameraSource",
                                          QString("image://frames/camera/%1").arg(index));
                    QCoreApplication::processEvents();
                    context.makeCurrent(&surface);
                    render();
                    readback.start(fbo.handle(), fbo.texture());
                    renderMs += rt.nsecsElapsed() / 1e6;
                }
                collect(false);
                if (index % fps == 0)
                    event({{"event", "progress"}, {"value", .85 * index / total}});
            }
        }
        collect(true);
        encoder.finish();
        delete root;
        control.invalidate();
        if (sound)
            finishFfmpeg(mixing);
        event({{"event", "progress"}, {"value", .9}});
        QProcess final;
        QStringList args = {"-v", "error", "-y", "-i", video};
        if (gif) {
            // diff_mode redraws only the changed rectangle of each frame, which keeps
            // still parts of the screen from shimmering and makes this pass much faster.
            args << "-i" << palette << "-lavfi"
                 << "[0:v][1:v]paletteuse=dither=sierra2_4a:diff_mode=rectangle" << "-loop"
                 << "0" << "-f" << "gif" << dest;
        } else {
            if (sound)
                args << "-i" << audio << "-map" << "0:v:0" << "-map" << "1:a:0";
            args << "-c" << "copy" << "-movflags" << "+faststart" << "-f" << "mp4" << dest;
        }
        startFfmpeg(final, args);
        finishFfmpeg(final);
        event({{"event", "done"},
               {"frames", index},
               {"wallMs", timer.elapsed()},
               {"renderMsPerFrame", renderMs / std::max(1, index)}});
        QFile::remove(video);
        QFile::remove(palette);
        QFile::remove(audio);
        return 0;
    } catch (const std::exception &e) {
        event({{"event", "error"}, {"message", QString::fromUtf8(e.what())}});
        return 1;
    }
}
