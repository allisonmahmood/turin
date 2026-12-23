/** @fileoverview Independently decode PNG output and verify lossless pixels. */
#include "png-smoke.hpp"

#include "png.hpp"

#include <QDeadlineTimer>
#include <QFuture>
#include <QImageReader>
#include <QScopeGuard>
#include <QThread>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>
#include <QBuffer>
#include <QByteArray>
#include <QColor>
#include <QColorSpace>
#include <QImage>
#include <QIODevice>
#include <QPoint>
#include <QRandomGenerator>
#include <QSize>
#include <QString>
#include <Qt>
#include <QtTypes>
#include <QtEndian>
#include <QtMinMax>

#include <libdeflate.h>

#include <initializer_list>

namespace {
QByteArray imageData(const QByteArray &png) {
  QByteArray data;
  for (qsizetype offset = 8; offset + 12 <= png.size();) {
    const quint32 size = qFromBigEndian<quint32>(png.constData() + offset);
    if (size > png.size() - offset - 12)
      return {};
    if (png.mid(offset + 4, 4) == "IDAT")
      data.append(png.constData() + offset + 8, size);
    offset += size + 12;
  }
  return data;
}

/// readImage() must give what Qt gives, whichever of the two reads the file.
bool readsAsQt(const QByteArray &png, QString &error) {
  const QImage ours = readImage(png);
  const QImage qt = QImage::fromData(png);
  if (ours == qt && ours.format() == qt.format() && ours.text() == qt.text() &&
      ours.dotsPerMeterX() == qt.dotsPerMeterX() && ours.dotsPerMeterY() == qt.dotsPerMeterY())
    return true;
  error = QStringLiteral("Turin and Qt read the same PNG differently (%1x%2)")
              .arg(qt.width()).arg(qt.height());
  return false;
}

/// Something screenshot-like over many strips: flat areas, text-like edges,
/// gradients and a noisy corner, at widths that leave rows unaligned.
QImage busyPicture(const QSize &size, QImage::Format format, QRandomGenerator &random) {
  QImage picture(size, QImage::Format_ARGB32);
  for (int y = 0; y < size.height(); ++y) {
    auto *row = reinterpret_cast<QRgb *>(picture.scanLine(y));
    for (int x = 0; x < size.width(); ++x)
      row[x] = x < size.width() / 3 ? ((x / 3 + y / 7) % 5 ? 0xFFF4F1EAU : 0xFF22262AU)
               : y < size.height() / 2 ? qRgba(x & 255, y & 255, (x + y) & 255, 255 - (y & 63))
                                       : random.generate();
  }
  return picture.convertToFormat(format);
}

/// Damage anywhere must neither crash nor pass for the picture: a reader that
/// trusts the strips has to notice what libpng would.
bool survivesDamage(const QByteArray &png, QRandomGenerator &random, QString &error) {
  const QImage whole = QImage::fromData(png);
  for (int attempt = 0; attempt < 200; ++attempt) {
    QByteArray damaged = png;
    if (attempt % 4 == 0)
      damaged.truncate(random.bounded(damaged.size()));
    else
      damaged[random.bounded(damaged.size())] ^= char(1 << random.bounded(8));
    const QImage read = readImage(damaged);
    const QImage qt = QImage::fromData(damaged);
    if (read != qt && read != whole) {
      error = QStringLiteral("A damaged PNG read as another picture");
      return false;
    }
  }
  return true;
}

bool roundTrip(const QImage &source, QString &error) {
  QByteArray bytes;
  QBuffer buffer(&bytes);
  if (!buffer.open(QIODevice::WriteOnly) || !writePng(source, buffer)) {
    error = QStringLiteral("Could not encode PNG format %1").arg(source.format());
    return false;
  }
  // Qt/libpng is an independent reader. Compare with Qt's own PNG writer
  // too, including premultiplied-alpha rounding and high-bit-depth pixels.
  QByteArray reference;
  QBuffer referenceBuffer(&reference);
  if (!referenceBuffer.open(QIODevice::WriteOnly) || !source.save(&referenceBuffer, "PNG"))
    return false;
  const QImage decoded = QImage::fromData(bytes, "PNG");
  const QImage expected = QImage::fromData(reference, "PNG");
  if (decoded.isNull() || expected.isNull() ||
      decoded.convertToFormat(QImage::Format_RGBA64) !=
          expected.convertToFormat(QImage::Format_RGBA64) ||
      decoded.dotsPerMeterX() != expected.dotsPerMeterX() ||
      decoded.dotsPerMeterY() != expected.dotsPerMeterY() ||
      decoded.offset() != expected.offset() ||
      decoded.colorSpace() != expected.colorSpace() ||
      decoded.text() != expected.text()) {
    error = QStringLiteral("PNG pixels or metadata changed for format %1").arg(source.format());
    return false;
  }
  return readsAsQt(bytes, error);
}

class FailingDevice : public QIODevice {
public:
  explicit FailingDevice(qint64 budget) : remaining_(budget) { open(QIODevice::WriteOnly); }
protected:
  qint64 readData(char *, qint64) override { return -1; }
  qint64 writeData(const char *, qint64 size) override {
    if (size > remaining_)
      return -1;
    remaining_ -= size;
    return size;
  }
private:
  qint64 remaining_;
};
} // namespace

/// Pictures are encoded on the pool whose threads then help: none may wait for
/// one to come free. A failure here is a hang, which the deadline ends.
bool encodesOnBusyPool(QString &error) {
  QImage image(1200, 900, QImage::Format_RGB32);
  image.fill(Qt::darkGreen);
  for (const int threads : {1, 2}) {
    // The test's own pool would hide what the global one does.
    QThreadPool &pool = *QThreadPool::globalInstance();
    const int before = pool.maxThreadCount();
    pool.setMaxThreadCount(threads);
    const auto restore = qScopeGuard([&] { pool.setMaxThreadCount(before); });
    QList<QFuture<bool>> encoded;
    for (int copy = 0; copy < 6; ++copy)
      encoded << QtConcurrent::run([image] { return readImage(encodePng(image)) == image; });
    const QDeadlineTimer deadline(20000);
    for (const QFuture<bool> &one : encoded) {
      while (!one.isFinished() && !deadline.hasExpired())
        QThread::msleep(1);
      if (!one.isFinished())
        qFatal("PNGs encoded on a pool of %d wait for each other", threads);
      if (!one.result()) {
        error = QStringLiteral("A PNG encoded on a busy pool lost pixels");
        return false;
      }
    }
  }
  return true;
}

/// One PNG chunk around `data`, with the checksum that belongs to it.
QByteArray chunk(QByteArrayView type, const QByteArray &data) {
  QByteArray bytes(4, '\0');
  qToBigEndian(quint32(data.size()), bytes.data());
  bytes += type.toByteArray() + data;
  QByteArray checksum(4, '\0');
  qToBigEndian(quint32(libdeflate_crc32(0, bytes.constData() + 4, std::size_t(bytes.size()) - 4)),
               checksum.data());
  return bytes + checksum;
}

QByteArray bigEndian(std::initializer_list<quint32> values) {
  QByteArray bytes(qsizetype(values.size()) * 4, '\0');
  for (char *out = bytes.data(); const quint32 value : values) {
    qToBigEndian(value, out);
    out += 4;
  }
  return bytes;
}

/// Files that claim more than they hold, say it twice or in another order are
/// Qt's to judge, whatever their checksums say.
bool refusesWhatQtRefuses(QString &error) {
  const QByteArray signature = QByteArrayLiteral("\x89PNG\r\n\x1a\n");
  const auto header = [](quint32 width, quint32 height) {
    return chunk("IHDR", bigEndian({width, height}) + QByteArray("\x08\x02\0\0\0", 5));
  };
  const auto rows = [](quint32 count) { return chunk("tuRN", bigEndian({count})); };
  const QByteArray end = chunk("IEND", {});
  const QByteArray few("\x78\x01\x03\x00", 4);
  QImage small(24, 24, QImage::Format_RGB32);
  small.fill(Qt::darkCyan);
  const QByteArray png24 = encodePng(small);
  for (const QByteArray &crafted :
       {signature + rows(0x7F000001) + header(1, 1 << 24) + end,
        signature + rows(0x7FFFFFFF) + header(2000, 2000) + chunk("IDAT", bigEndian({1})) + end,
        signature + header(16384, 16384) + rows(5) + rows(16384) + chunk("IDAT", few) +
            chunk("IDAT", bigEndian({1})) + end,
        QByteArray(png24).insert(33, chunk("IHDR", bigEndian({32, 24}) +
                                                      QByteArray("\x08\x02\0\0\0\0", 6))),
        signature + header(1 << 24, 1) + rows(1) + chunk("IDAT", few) +
            chunk("IDAT", bigEndian({1})) + end}) {
    if (!readImage(crafted).isNull()) {
      error = QStringLiteral("A crafted PNG of %1 bytes was decoded").arg(crafted.size());
      return false;
    }
  }
  QImage image(1024, 1024, QImage::Format_RGB32);
  image.fill(Qt::darkCyan);
  const QByteArray png = encodePng(image);
  const QByteArray headerOfIt = png.sliced(8, 25);
  const int before = QImageReader::allocationLimit();
  const auto restore = qScopeGuard([&] { QImageReader::setAllocationLimit(before); });
  QImageReader::setAllocationLimit(1);
  if (!readImage(png).isNull()) {
    error = QStringLiteral("A PNG larger than the allocation limit was decoded");
    return false;
  }
  QImageReader::setAllocationLimit(0);
  if (!readImage(QByteArray(png).insert(33, headerOfIt)).isNull()) {
    error = QStringLiteral("A PNG with two headers was decoded");
    return false;
  }
  return readImage(png) == image;
}

bool runPngSmoke(QString &error) {
  if (!encodesOnBusyPool(error) || !refusesWhatQtRefuses(error))
    return false;
  QRandomGenerator random(71);
  for (const QSize size : {QSize(1, 1), QSize(3, 7), QSize(127, 65)}) {
    QImage source(size, QImage::Format_ARGB32);
    for (int y = 0; y < size.height(); ++y)
      for (int x = 0; x < size.width(); ++x)
        source.setPixel(x, y, random.generate());
    source.setDotsPerMeterX(3780);
    source.setDotsPerMeterY(7560);
    for (const auto format : {QImage::Format_RGB32, QImage::Format_RGB888,
                              QImage::Format_ARGB32, QImage::Format_ARGB32_Premultiplied,
                              QImage::Format_RGBA8888, QImage::Format_RGBA8888_Premultiplied,
                              QImage::Format_Grayscale8, QImage::Format_Indexed8,
                              QImage::Format_Mono, QImage::Format_Grayscale16,
                              QImage::Format_RGBA64}) {
      if (!roundTrip(source.convertToFormat(format), error))
        return false;
    }
    QByteArray ordinary;
    QBuffer ordinaryBuffer(&ordinary);
    ordinaryBuffer.open(QIODevice::WriteOnly);
    if (!writePng(source, ordinaryBuffer))
      return false;
    const QSize logical(qMax(1, size.width() / 2), qMax(1, size.height() / 2));
    setPngLogicalSize(source, logical);
    QByteArray tagged;
    QBuffer taggedBuffer(&tagged);
    taggedBuffer.open(QIODevice::WriteOnly);
    if (!writePng(source, taggedBuffer) || !roundTrip(source, error) ||
        pngLogicalSize(QImage::fromData(tagged, "PNG")) != logical ||
        imageData(ordinary).isEmpty() || imageData(ordinary) != imageData(tagged)) {
      error = QStringLiteral("Logical size metadata changed PNG pixels, scale, or fast compression");
      return false;
    }
    source.setColorSpace(QColorSpace(QColorSpace::DisplayP3));
    source.setOffset(QPoint(-12, 43));
    source.setText(QStringLiteral("Description"), QStringLiteral("Screenshot α with metadata"));
    if (!roundTrip(source, error))
      return false;
  }

  for (const QSize size : {QSize(701, 1203), QSize(2050, 777), QSize(5, 90000)}) {
    for (const auto format : {QImage::Format_RGB32, QImage::Format_ARGB32,
                              QImage::Format_ARGB32_Premultiplied}) {
      const QImage picture = busyPicture(size, format, random);
      QByteArray png;
      QBuffer output(&png);
      if (!roundTrip(picture, error))
        return false;
      if (!output.open(QIODevice::WriteOnly) || !writePng(picture, output) ||
          !png.contains("tuRN")) {
        error = QStringLiteral("An ordinary capture was not written in strips");
        return false;
      }
      if (size.width() == 701 && !survivesDamage(png, random, error))
        return false;
    }
  }

  QImage precise(7, 3, QImage::Format_RGBA64);
  precise.fill(QColor::fromRgba64(111, 2222, 33333, 44444));
  for (const auto format : {QImage::Format_RGBA64, QImage::Format_RGB30,
                            QImage::Format_A2RGB30_Premultiplied,
                            QImage::Format_Grayscale16}) {
    if (!roundTrip(precise.convertToFormat(format), error))
      return false;
  }

  QImage image(13, 9, QImage::Format_RGBA8888);
  image.fill(Qt::transparent);
  for (const QString &invalid : {QString(), QStringLiteral("0x4"),
                                 QStringLiteral("4x0"), QStringLiteral("-1x4"),
                                 QStringLiteral("14x4"), QStringLiteral("4x10"),
                                 QStringLiteral("4x4x4"), QStringLiteral("4.5x4"),
                                 QStringLiteral("999999999999999999x4"),
                                 QStringLiteral("4x4α")}) {
    image.setText(QStringLiteral("Turin logical size"), invalid);
    if (!pngLogicalSize(image).isEmpty() || !roundTrip(image, error)) {
      error = QStringLiteral("Malformed logical size was accepted or damaged PNG metadata");
      return false;
    }
  }
  setPngLogicalSize(image, QSize(6, 4));
  QBuffer closed;
  if (writePng(image, closed)) {
    error = QStringLiteral("PNG output accepted a closed device");
    return false;
  }
  for (const int budget : {0, 8, 33, 55, 70, 90}) {
    FailingDevice failed(budget);
    if (writePng(image, failed) || writePng({}, failed)) {
      error = QStringLiteral("PNG output ignored a write failure or empty image");
      return false;
    }
  }
  // A long scroll. Sparse contents keep this inexpensive.
  QImage scroll(1024, 33000, QImage::Format_ARGB32);
  scroll.fill(Qt::white);
  scroll.setPixelColor(23, 32999, Qt::red);
  setPngLogicalSize(scroll, QSize(512, 16500));
  QByteArray bytes;
  QBuffer buffer(&bytes);
  if (!buffer.open(QIODevice::WriteOnly) || !writePng(scroll, buffer) ||
      QImage::fromData(bytes, "PNG").convertToFormat(scroll.format()) != scroll ||
      pngLogicalSize(QImage::fromData(bytes, "PNG")) != QSize(512, 16500)) {
    error = QStringLiteral("A long scrolling capture lost pixels in PNG output");
    return false;
  }
  return readsAsQt(bytes, error);
}
