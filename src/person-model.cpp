// Finds the person in a camera frame with models/person.onnx and ONNX Runtime. See
// background-blur.h.
#include "background-blur.h"
#include <QFile>
#include <QLibrary>
#include <array>
#include <stdexcept>
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

struct BackgroundBlur::Model {
    static Ort::Session loadSession() {
        // Arch versions the entry point per release, even when the new runtime still
        // supports our API. Resolve it once on first blur so upgrades don't block startup.
        static Ort::Env env = [] {
            const auto getBase = reinterpret_cast<decltype(&OrtGetApiBase)>(
                QLibrary::resolve(QStringLiteral("libonnxruntime.so.1"), "OrtGetApiBase"));
            if (!getBase)
                throw std::runtime_error("Could not load ONNX Runtime for camera blur");
            const OrtApi *api = getBase()->GetApi(ORT_API_VERSION);
            if (!api)
                throw std::runtime_error("ONNX Runtime is too old for camera blur");
            Ort::InitApi(api);
            return Ort::Env(ORT_LOGGING_LEVEL_WARNING, "turin");
        }();
        QFile file(":/models/person.onnx");
        if (!file.open(QIODevice::ReadOnly))
            throw std::runtime_error("The person model is missing");
        const QByteArray bytes = file.readAll();
        Ort::SessionOptions options;
        // On the calling thread: about 3 ms a frame, and no idle pool beside the editor.
        options.SetIntraOpNumThreads(1);
        options.SetInterOpNumThreads(1);
        return Ort::Session(env, bytes.constData(), size_t(bytes.size()), options);
    }
    // Even an empty Session calls the API in its destructor. Initialize the API first.
    Ort::Session session = loadSession();
    std::string input, output;
    Model() {
        Ort::AllocatorWithDefaultOptions allocator;
        input = session.GetInputNameAllocated(0, allocator).get();
        output = session.GetOutputNameAllocated(0, allocator).get();
    }
    // How much of each pixel of a side×side RGB image (0 to 1) is a person, from 0 to 1.
    // Any number of threads at once.
    std::vector<float> run(std::vector<float> &pixels) {
        const std::array<int64_t, 4> shape{1, side, side, 3};
        const auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const auto tensor = Ort::Value::CreateTensor<float>(memory, pixels.data(), pixels.size(),
                                                            shape.data(), shape.size());
        const char *inputs[] = {input.c_str()}, *outputs[] = {output.c_str()};
        auto result = session.Run(Ort::RunOptions{nullptr}, inputs, &tensor, 1, outputs, 1);
        if (result[0].GetTensorTypeAndShapeInfo().GetElementCount() != size_t(side) * side)
            throw std::runtime_error("The person model gave an unexpected mask");
        const float *mask = result[0].GetTensorData<float>();
        return {mask, mask + side * side};
    }
};

std::shared_ptr<BackgroundBlur::Model> BackgroundBlur::loadModel() {
    try {
        return std::make_shared<Model>();
    } catch (const Ort::Exception &e) {
        throw std::runtime_error(std::string("Could not find the person in the camera: ") +
                                 e.what());
    }
}

BackgroundBlur::Person BackgroundBlur::find(Model &model, const QImage &frame) {
    const QImage scaled = frame.scaled(side, side, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                              .convertToFormat(QImage::Format_RGB888);
    std::vector<float> pixels(size_t(side) * side * 3);
    for (int y = 0; y < side; y++) {
        const uchar *line = scaled.constScanLine(y);
        for (int x = 0; x < side * 3; x++)
            pixels[size_t(y) * side * 3 + x] = line[x] / 255.f;
    }
    try {
        return model.run(pixels);
    } catch (const Ort::Exception &e) {
        throw std::runtime_error(std::string("Could not find the person in the camera: ") +
                                 e.what());
    }
}
