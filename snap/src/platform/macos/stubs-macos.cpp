/** @fileoverview What shared code links against that macOS does not offer:
 *  scroll capture's live output and wheel injection (kPlatformScrollCapture).
 *  The trait keeps shared code from asking; these answer if it does. */
#include "capture.hpp"
#include "scroll-inject.hpp"

namespace {
const QString kNoScrollCapture =
    QStringLiteral("Scroll capture is not available on macOS");
} // namespace

struct OutputCapture::State {};

OutputCapture::OutputCapture() = default;
OutputCapture::~OutputCapture() = default;

bool OutputCapture::open(const QString &, QString &error) {
  error = kNoScrollCapture;
  return false;
}

bool OutputCapture::grab(QImage &, QString &error, int) {
  error = kNoScrollCapture;
  return false;
}

bool OutputCapture::isOpen() const { return false; }

bool OutputCapture::sessionStopped() const { return true; }

QSize OutputCapture::bufferSize() const { return {}; }

void OutputCapture::close() {}

bool spawnScrollInjector(std::shared_ptr<std::atomic<bool>>,
                         std::shared_ptr<stitch::CaptureHandshake>, int, int,
                         stitch::Axis, const QString &, QString &error) {
  error = kNoScrollCapture;
  return false;
}
