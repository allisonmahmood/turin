/** @fileoverview PNG for ordinary 8-bit captures, written and read back on
 *  every core. The image is cut into strips of rows, each its own IDAT chunk
 *  that refers to nothing before it. Any PNG reader sees one ordinary stream;
 *  kStripChunk tells readPng() that it can inflate the strips side by side. */
#include "png.hpp"

#include "parallel.hpp"
#include "strip-deflate.hpp"

#include <QBuffer>
#include <QByteArray>
#include <QChar>
#include <QColorSpace>
#include <QFile>
#include <QImage>
#include <QImageReader>
#include <QImageWriter>
#include <QIODevice>
#include <QLatin1StringView>
#include <QPixelFormat>
#include <QSize>
#include <QString>
#include <QStringList>
#include <Qt>
#include <QtEndian>
#include <QtTypes>

#include <libdeflate.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace {
constexpr QLatin1StringView kLogicalSizeKey("Turin logical size");
constexpr QByteArrayView kSignature("\x89PNG\r\n\x1a\n", 8);
/// Holds the rows per strip. Its case marks it as optional and private, and
/// tells programs that change the pixels not to keep it.
constexpr char kStripChunk[] = "tuRN";
/// Filtered bytes per strip: enough to compress well, few enough to stay in
/// a core's own cache.
constexpr qsizetype kStripBytes = 256 * 1024;

/// Rows per strip for rows of `stride` filtered bytes.
constexpr int rowsPerStrip(qsizetype stride) {
  return int(std::max<qsizetype>(kStripBytes / stride, 1));
}
/// The row filters writePng() uses: bytes as they are, which suits flat and
/// gradient areas, or less the byte above, which suits everything else.
constexpr uchar kNoFilter = 0;
constexpr uchar kUpFilter = 2;
/// zlib's header, led by the first strip: a 32 KiB window, fastest.
constexpr QByteArrayView kZlibHeader("\x78\x01", 2);
/// The most deflate can make of one byte.
constexpr qsizetype kMostExpansion = 1032;

QString logicalSizeText(const QSize &size) {
  return QStringLiteral("%1x%2").arg(size.width()).arg(size.height());
}

bool writeChunk(QIODevice &device, const char (&type)[5], const QByteArray &data) {
  std::array<char, 8> header{};
  qToBigEndian(static_cast<quint32>(data.size()), header.data());
  std::memcpy(header.data() + 4, type, 4);
  quint32 crc = libdeflate_crc32(0, type, 4);
  crc = libdeflate_crc32(crc, data.constData(), data.size());
  std::array<char, 4> checksum{};
  qToBigEndian(crc, checksum.data());
  return device.write(header.data(), header.size()) == qsizetype(header.size()) &&
         device.write(data) == data.size() &&
         device.write(checksum.data(), checksum.size()) == qsizetype(checksum.size());
}
} // namespace

void setPngLogicalSize(QImage &image, const QSize &size) {
  if (size.isEmpty() || size.width() > image.width() ||
      size.height() > image.height())
    return;
  const QString text = logicalSizeText(size);
  // Avoid detaching an already-tagged full-resolution render at output.
  if (image.text(kLogicalSizeKey) != text)
    image.setText(kLogicalSizeKey, text);
}

QSize pngLogicalSize(const QImage &image) {
  const QString text = image.text(kLogicalSizeKey);
  const auto dimensions = text.split(QLatin1Char('x'));
  if (dimensions.size() != 2)
    return {};
  const QSize size(dimensions[0].toInt(), dimensions[1].toInt());
  if (size.isEmpty() || size.width() > image.width() ||
      size.height() > image.height() || text != logicalSizeText(size))
    return {};
  return size;
}

namespace {
/// One strip as its IDAT chunk's data, with the checksums of both sides.
struct Strip {
  std::vector<std::uint8_t> data;
  quint32 adler = 1;
  qsizetype filteredBytes = 0;
};

/// zlib's checksum of two buffers end to end, from each one's own.
quint32 joinedAdler(quint32 first, quint32 second, qsizetype secondBytes) {
  constexpr quint64 base = 65521;
  const quint64 low = first & 0xFFFF;
  const quint64 a = (low + (second & 0xFFFF) + base - 1) % base;
  const quint64 b = ((first >> 16) + (second >> 16) +
                     (quint64(secondBytes) % base) * (low + base - 1)) % base;
  return quint32(b << 16 | a);
}

/// `rows` rows of `image` from `top`, without copying them.
QImage rowsOf(const QImage &image, int top, int rows) {
  return QImage(image.constScanLine(top), image.width(), rows, image.bytesPerLine(),
                image.format());
}

/// The rows of `pixels` as PNG scanlines, each led by its filter. The first
/// has none above it to refer to: it may be a strip's own first.
void filterRows(const QImage &pixels, uchar filter, std::vector<std::uint8_t> &filtered) {
  const qsizetype rowBytes = qsizetype(pixels.width()) * pixels.depth() / 8;
  filtered.resize(std::size_t((rowBytes + 1) * pixels.height()));
  std::uint8_t *out = filtered.data();
  const uchar *above = nullptr;
  for (int y = 0; y < pixels.height(); ++y, out += rowBytes) {
    const uchar *row = pixels.constScanLine(y);
    *out++ = above ? filter : kNoFilter;
    if (above && filter == kUpFilter)
      for (qsizetype x = 0; x < rowBytes; ++x)
        out[x] = uchar(row[x] - above[x]);
    else
      std::memcpy(out, row, std::size_t(rowBytes));
    above = row;
  }
}

/// The filter that makes `pixels` smaller, going by a patch in its middle.
uchar bestFilter(const QImage &pixels, std::vector<std::uint8_t> &filtered) {
  const QSize size = pixels.size().boundedTo(QSize(1024, 4));
  const QImage patch(pixels.constScanLine((pixels.height() - size.height()) / 2) +
                         qsizetype(pixels.width() - size.width()) / 2 * pixels.depth() / 8,
                     size.width(), size.height(), pixels.bytesPerLine(), pixels.format());
  thread_local std::vector<std::uint8_t> sample;
  const auto compressed = [&](uchar filter) {
    filterRows(patch, filter, filtered);
    sample.clear();
    deflateStrip(filtered, filtered.size() / std::size_t(size.height()), true, sample);
    return sample.size();
  };
  return compressed(kNoFilter) < compressed(kUpFilter) ? kNoFilter : kUpFilter;
}

/// Filters and compresses `rows` rows from `top`. `image` has no colour table.
Strip encodeStrip(const QImage &image, int top, int rows, bool alpha, bool last) {
  const QImage pixels = rowsOf(image, top, rows)
                            .convertToFormat(alpha ? QImage::Format_RGBA8888
                                                   : QImage::Format_RGB888);
  if (pixels.isNull())
    return {};
  thread_local std::vector<std::uint8_t> filtered;
  filterRows(pixels, bestFilter(pixels, filtered), filtered);
  Strip strip;
  strip.filteredBytes = qsizetype(filtered.size());
  strip.adler = libdeflate_adler32(1, filtered.data(), filtered.size());
  if (top == 0)
    strip.data.assign(kZlibHeader.begin(), kZlibHeader.end());
  deflateStrip(filtered, filtered.size() / std::size_t(rows), last, strip.data);
  return strip;
}
} // namespace

bool writePng(const QImage &image, QIODevice &device) {
  if (image.isNull() || !device.isWritable())
    return false;

  const bool alpha = image.hasAlphaChannel();
  const QPixelFormat format = image.pixelFormat();
  const auto textKeys = image.textKeys();
  const bool captureSizeOnly = textKeys.size() == 1 &&
                               textKeys.first() == kLogicalSizeKey &&
                               !pngLogicalSize(image).isEmpty();
  // Qt preserves uncommon formats and metadata without a second
  // general-purpose PNG codec here.
  if (image.depth() > 32 || format.redSize() > 8 || format.greenSize() > 8 ||
      format.blueSize() > 8 || format.alphaSize() > 8 ||
      image.colorSpace().isValid() || (!textKeys.isEmpty() && !captureSizeOnly) ||
      !image.offset().isNull()) {
    QImageWriter writer(&device, "PNG");
    writer.setCompression(11); // Qt's 0..100 scale maps this to zlib level 1.
    return writer.write(image);
  }

  const QImage direct =
      image.depth() >= 24 ? image
                          : image.convertToFormat(alpha ? QImage::Format_ARGB32
                                                        : QImage::Format_RGB32);
  if (direct.isNull())
    return false;
  const int height = direct.height();
  const qsizetype stride = qsizetype(direct.width()) * (alpha ? 4 : 3) + 1;
  const int stripRows = std::min(rowsPerStrip(stride), height);
  const int count = (height + stripRows - 1) / stripRows;
  std::vector<Strip> strips(static_cast<std::size_t>(count));
  inParallel(count, [&](int index) {
    const int top = index * stripRows;
    strips[std::size_t(index)] = encodeStrip(
        direct, top, std::min(stripRows, height - top), alpha, index == count - 1);
  });

  QByteArray header(13, '\0');
  qToBigEndian(static_cast<quint32>(direct.width()), header.data());
  qToBigEndian(static_cast<quint32>(height), header.data() + 4);
  header[8] = 8; // bits per channel
  header[9] = alpha ? 6 : 2; // RGBA or RGB; standard PNG, non-interlaced
  if (device.write(kSignature.data(), kSignature.size()) != kSignature.size() ||
      !writeChunk(device, "IHDR", header))
    return false;
  if (image.dotsPerMeterX() > 0 && image.dotsPerMeterY() > 0) {
    QByteArray resolution(9, '\0');
    qToBigEndian(static_cast<quint32>(image.dotsPerMeterX()), resolution.data());
    qToBigEndian(static_cast<quint32>(image.dotsPerMeterY()), resolution.data() + 4);
    resolution[8] = 1; // metres
    if (!writeChunk(device, "pHYs", resolution))
      return false;
  }
  // Our bounded ASCII size tag must not send every capture through Qt's
  // slower encoder. Other text/profile metadata still uses Qt above.
  if (captureSizeOnly &&
      !writeChunk(device, "tEXt", QByteArray(kLogicalSizeKey.data(), kLogicalSizeKey.size()) + '\0' +
                                     image.text(kLogicalSizeKey).toLatin1()))
    return false;
  QByteArray strides(4, '\0');
  qToBigEndian(static_cast<quint32>(stripRows), strides.data());
  if (!writeChunk(device, kStripChunk, strides))
    return false;
  quint32 adler = 1;
  for (const Strip &strip : strips) {
    if (strip.data.empty() ||
        !writeChunk(device, "IDAT", QByteArray::fromRawData(
                                        reinterpret_cast<const char *>(strip.data.data()),
                                        qsizetype(strip.data.size()))))
      return false;
    adler = joinedAdler(adler, strip.adler, strip.filteredBytes);
  }
  QByteArray checksum(4, '\0');
  qToBigEndian(adler, checksum.data());
  return writeChunk(device, "IDAT", checksum) && writeChunk(device, "IEND", {});
}

QByteArray encodePng(const QImage &image) {
  QByteArray png;
  QBuffer buffer(&png);
  return buffer.open(QIODevice::WriteOnly) && writePng(image, buffer) ? png : QByteArray();
}

namespace {
using Decompressor =
    std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)>;

/// The strips of a PNG writePng() wrote, and what its other chunks say.
struct StripedPng {
  QSize size;
  bool alpha = false;
  int stripRows = 0;
  QSize dotsPerMeter;
  QString logicalSize;
  /// Each strip's deflate data, without zlib's header.
  QList<QByteArrayView> strips;
  quint32 adler = 0;
};

/// Reads the chunks of `bytes`; none for anything writePng() did not write.
std::optional<StripedPng> parseStriped(QByteArrayView bytes) {
  if (!bytes.startsWith(kSignature))
    return std::nullopt;
  StripedPng png;
  bool ended = false;
  for (qsizetype at = kSignature.size(); !ended;) {
    if (bytes.size() - at < 12)
      return std::nullopt;
    const qsizetype size = qFromBigEndian<quint32>(bytes.data() + at);
    if (size > bytes.size() - at - 12)
      return std::nullopt;
    const QByteArrayView type = bytes.sliced(at + 4, 4);
    const QByteArrayView data = bytes.sliced(at + 8, size);
    if (libdeflate_crc32(0, type.data(), std::size_t(size) + 4) !=
        qFromBigEndian<quint32>(data.data() + size))
      return std::nullopt;
    at += size + 12;
    // One header, and first, as every other reader of the file has it.
    if ((type == "IHDR") != png.size.isEmpty())
      return std::nullopt;
    if (type == "IHDR") {
      if (size != 13)
        return std::nullopt;
      const auto width = qFromBigEndian<quint32>(data.data());
      const auto height = qFromBigEndian<quint32>(data.data() + 4);
      // 8-bit RGB or RGBA, not interlaced, at a size QImage can hold.
      if (width == 0 || height == 0 || width > 1 << 24 || height > 1 << 24 ||
          data[8] != 8 || (data[9] != 2 && data[9] != 6) || data[10] != 0 ||
          data[11] != 0 || data[12] != 0)
        return std::nullopt;
      png.size = QSize(int(width), int(height));
      png.alpha = data[9] == 6;
    } else if (type == "pHYs" && size == 9 && data[8] == 1) {
      png.dotsPerMeter = QSize(qFromBigEndian<qint32>(data.data()),
                               qFromBigEndian<qint32>(data.data() + 4));
    } else if (type == "tEXt" && data.startsWith(kLogicalSizeKey) &&
               size > kLogicalSizeKey.size() && data[kLogicalSizeKey.size()] == '\0') {
      png.logicalSize = QString::fromLatin1(data.sliced(kLogicalSizeKey.size() + 1));
    } else if (type == QByteArrayView(kStripChunk, 4) && size == 4 && png.stripRows == 0) {
      const auto rows = qFromBigEndian<quint32>(data.data());
      // Bounds what a strip can take in memory, whatever the file claims.
      if (rows == 0 || rows > quint32(png.size.height()) ||
          rows > quint32(rowsPerStrip(qsizetype(png.size.width()) * (png.alpha ? 4 : 3) + 1)))
        return std::nullopt;
      png.stripRows = int(rows);
    } else if (type == "IDAT" && png.stripRows > 0) {
      png.strips.push_back(data);
    } else if (type == "IEND" && size == 0) {
      ended = true;
    } else {
      return std::nullopt;
    }
  }
  if (png.stripRows == 0 ||
      png.strips.size() != (png.size.height() + png.stripRows - 1) / png.stripRows + 1 ||
      png.strips.constLast().size() != 4 || !png.strips.constFirst().startsWith(kZlibHeader))
    return std::nullopt;
  png.adler = qFromBigEndian<quint32>(png.strips.takeLast().data());
  png.strips.first() = png.strips.constFirst().sliced(kZlibHeader.size());
  // A few bytes cannot be the gigabytes a header may claim: known before any
  // are allocated.
  const qsizetype stride = qsizetype(png.size.width()) * (png.alpha ? 4 : 3) + 1;
  for (int top = 0; const QByteArrayView &strip : std::as_const(png.strips)) {
    if (stride * std::min(png.stripRows, png.size.height() - top) >
        strip.size() * kMostExpansion)
      return std::nullopt;
    top += png.stripRows;
  }
  return png;
}

/// Inflates and unfilters one strip into `rows`, the image's rows it holds.
/// Its checksum, or none when it is not what writePng() makes.
std::optional<quint32> decodeStrip(QByteArrayView data, bool alpha, bool last,
                                   QImage &rows) {
  const qsizetype rowBytes = qsizetype(rows.width()) * (alpha ? 4 : 3);
  const std::size_t filteredBytes = std::size_t((rowBytes + 1) * rows.height());
  // libdeflate reads up to a final block, which only the last strip has.
  thread_local std::vector<char> stream;
  constexpr std::array<char, 5> kFinalBlock{1, 0, 0, char(0xFF), char(0xFF)};
  stream.assign(data.begin(), data.end());
  stream.insert(stream.end(), kFinalBlock.begin(), kFinalBlock.end());
  thread_local std::vector<uchar> filtered;
  filtered.resize(filteredBytes);
  thread_local const Decompressor inflater(libdeflate_alloc_decompressor(),
                                           libdeflate_free_decompressor);
  std::size_t read = 0;
  if (!inflater ||
      libdeflate_deflate_decompress_ex(inflater.get(), stream.data(), stream.size(),
                                       filtered.data(), filtered.size(), &read,
                                       nullptr) != LIBDEFLATE_SUCCESS ||
      read != (last ? std::size_t(data.size()) : stream.size()))
    return std::nullopt;
  const quint32 adler = libdeflate_adler32(1, filtered.data(), filtered.size());
  QImage pixels(rows.size(), alpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888);
  if (pixels.isNull())
    return std::nullopt;
  const uchar *in = filtered.data();
  const uchar *above = nullptr;
  for (int y = 0; y < rows.height(); ++y, in += rowBytes) {
    const uchar filter = *in++;
    uchar *out = pixels.scanLine(y);
    if (filter == kNoFilter)
      std::memcpy(out, in, std::size_t(rowBytes));
    else if (filter == kUpFilter && above)
      for (qsizetype x = 0; x < rowBytes; ++x)
        out[x] = uchar(in[x] + above[x]);
    else
      return std::nullopt;
    above = out;
  }
  const QImage converted = pixels.convertToFormat(rows.format());
  if (converted.isNull())
    return std::nullopt;
  for (int y = 0; y < rows.height(); ++y)
    std::memcpy(rows.scanLine(y), converted.constScanLine(y), std::size_t(rows.width()) * 4);
  return adler;
}

QImage readStriped(QByteArrayView bytes) {
  const std::optional<StripedPng> png = parseStriped(bytes);
  if (!png)
    return {};
  // Too large for the limit Qt's readers keep: theirs to refuse.
  if (const int limit = QImageReader::allocationLimit();
      limit > 0 && qint64(png->size.width()) * png->size.height() * 4 > qint64(limit) << 20)
    return {};
  // What Qt decodes the same file to.
  QImage image(png->size, png->alpha ? QImage::Format_ARGB32 : QImage::Format_RGB32);
  if (image.isNull())
    return {};
  uchar *const pixels = image.bits();
  const qsizetype stride = image.bytesPerLine();
  std::vector<std::optional<quint32>> adlers(std::size_t(png->strips.size()));
  const auto rowsIn = [&](int index) {
    return std::min(png->stripRows, png->size.height() - index * png->stripRows);
  };
  inParallel(int(png->strips.size()), [&](int index) {
    QImage rows(pixels + stride * index * png->stripRows, png->size.width(), rowsIn(index),
                stride, image.format());
    adlers[std::size_t(index)] =
        decodeStrip(png->strips[index], png->alpha, index == png->strips.size() - 1, rows);
  });
  quint32 adler = 1;
  for (int index = 0; index < int(adlers.size()); ++index) {
    const std::optional<quint32> &strip = adlers[std::size_t(index)];
    if (!strip)
      return {};
    adler = joinedAdler(adler, *strip,
                        (qsizetype(png->size.width()) * (png->alpha ? 4 : 3) + 1) * rowsIn(index));
  }
  if (adler != png->adler)
    return {};
  if (!png->dotsPerMeter.isEmpty()) {
    image.setDotsPerMeterX(png->dotsPerMeter.width());
    image.setDotsPerMeterY(png->dotsPerMeter.height());
  }
  if (!png->logicalSize.isEmpty())
    image.setText(kLogicalSizeKey, png->logicalSize);
  return image;
}
} // namespace

QImage readImage(const QByteArray &bytes) {
  const QImage image = readStriped(bytes);
  return image.isNull() ? QImage::fromData(bytes) : image;
}

QImage readImage(const QString &path) {
  QFile file(path);
  if (file.open(QIODevice::ReadOnly) && file.peek(kSignature.size()) == kSignature)
    return readImage(file.readAll());
  // By name, so Qt can go by the suffix too.
  return QImage(path);
}
