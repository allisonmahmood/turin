// Finds the person in a camera frame with Apple's Vision framework, which comes with macOS and runs
// on the Neural Engine. See background-blur.h.
#include "background-blur.h"
#include <mutex>
#include <stdexcept>
#import <CoreVideo/CoreVideo.h>
#import <Vision/Vision.h>

struct BackgroundBlur::Model {}; // macOS keeps it

std::shared_ptr<BackgroundBlur::Model> BackgroundBlur::loadModel() { return std::make_shared<Model>(); }

BackgroundBlur::Person BackgroundBlur::find(Model &, const QImage &frame) {
    @autoreleasepool {
        const QImage whole = frame.convertToFormat(QImage::Format_RGB32);
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGDataProviderRef pixels =
            CGDataProviderCreateWithData(nullptr, whole.constBits(), size_t(whole.sizeInBytes()), nullptr);
        CGImageRef image = CGImageCreate(
            size_t(whole.width()), size_t(whole.height()), 8, 32, size_t(whole.bytesPerLine()), space,
            CGBitmapInfo(kCGImageAlphaNoneSkipFirst) | kCGBitmapByteOrder32Little, pixels, nullptr,
            false, kCGRenderingIntentDefault);
        VNGeneratePersonSegmentationRequest *request =
            [[VNGeneratePersonSegmentationRequest alloc] init];
        // What Apple means for video: a mask of 512 by 384 or so, in a few milliseconds.
        request.qualityLevel = VNGeneratePersonSegmentationRequestQualityLevelBalanced;
        request.outputPixelFormat = kCVPixelFormatType_OneComponent8;
        NSError *error = nil;
        VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:image options:@{}];
        const bool found = [&] {
            // Vision sets its model up on first use, and requests from several threads at once
            // crash in there (macOS 27.2). One at a time in this process, then: the Neural Engine
            // runs them in turn all the same.
            static std::mutex asking;
            const std::scoped_lock lock(asking);
            return [handler performRequests:@[ request ] error:&error];
        }();
        CGImageRelease(image);
        CGDataProviderRelease(pixels);
        CGColorSpaceRelease(space);
        CVPixelBufferRef mask = found ? request.results.firstObject.pixelBuffer : nullptr;
        if (!mask)
            throw std::runtime_error(
                std::string("Could not find the person in the camera: ") +
                (error ? error.localizedDescription.UTF8String : "macOS gave no answer"));
        CVPixelBufferLockBaseAddress(mask, kCVPixelBufferLock_ReadOnly);
        const QImage square =
            QImage(static_cast<const uchar *>(CVPixelBufferGetBaseAddress(mask)),
                   int(CVPixelBufferGetWidth(mask)), int(CVPixelBufferGetHeight(mask)),
                   qsizetype(CVPixelBufferGetBytesPerRow(mask)), QImage::Format_Grayscale8)
                .scaled(side, side, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                .convertToFormat(QImage::Format_Grayscale8);
        CVPixelBufferUnlockBaseAddress(mask, kCVPixelBufferLock_ReadOnly);
        Person person;
        person.reserve(size_t(side) * side);
        for (int y = 0; y < side; y++)
            for (int x = 0; x < side; x++)
                person.push_back(square.constScanLine(y)[x] / 255.f);
        return person;
    }
}
