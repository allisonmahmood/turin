/** @fileoverview macOS behind capture.hpp's clipboard: the general
 *  NSPasteboard, written as real PNG bytes. NSPasteboard is safe off the main
 *  thread, and these run on workers that editor teardown can wait on, so
 *  nothing here may wait for the main thread. $OMACAP_PASTEBOARD names a
 *  private pasteboard to use instead, so checks never touch the user's
 *  clipboard; naming the general one there is refused. Also
 *  platform-traits.hpp's loadImageFile(), which shares the ImageIO decoder. */
#include "capture.hpp"
#include "platform-traits.hpp"
#include "png.hpp"

#include <QBuffer>
#include <QFile>
#include <QImageReader>
#include <QtEnvironmentVariables>

#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <limits>

namespace {
/// The pasteboard Turin copies to and pastes from; nil with `error` set
/// when $OMACAP_PASTEBOARD names the general one, which only its absence
/// may mean.
NSPasteboard *pasteboard(QString &error) {
  const QString name = qEnvironmentVariable("OMACAP_PASTEBOARD");
  if (name.isEmpty())
    return NSPasteboard.generalPasteboard;
  if ([name.toNSString() isEqualToString:NSPasteboardNameGeneral]) {
    error = QStringLiteral("OMACAP_PASTEBOARD may not name the general pasteboard");
    return nil;
  }
  return [NSPasteboard pasteboardWithName:name.toNSString()];
}

/// Replaces what the pasteboard holds with `data` as `type`.
bool writeToPasteboard(NSData *data, NSPasteboardType type, QString &error) {
  NSPasteboard *board = pasteboard(error);
  if (!board)
    return false;
  [board clearContents];
  if (![board setData:data forType:type]) {
    error = QStringLiteral("Could not write to the clipboard");
    return false;
  }
  return true;
}

/// Decoded bytes a picture may take when Qt keeps no limit of its own:
/// Turin.app turns Qt's off for the tall images it opens from files, which
/// must not let a pasted header ask for gigabytes. Qt's own default.
constexpr qint64 kFallbackDecodeBudget = qint64(256) << 20;

/// Bytes a decoded pixel takes: what the decoder makes, and never less than
/// the 32-bit ARGB the editor converts every picture to.
qint64 decodedPixelBytes(qint64 bitsPerPixel) {
  return std::max<qint64>(4, (bitsPerPixel + 7) / 8);
}

/// Whether a `width` x `height` picture of `pixelBytes` a pixel may be
/// decoded: a size QImage holds, within the budget Qt keeps for its own
/// readers (allocationLimit()), or kFallbackDecodeBudget while that is off.
/// A 16-bit picture takes twice what an 8-bit one does.
bool withinDecodeBudget(qint64 width, qint64 height, qint64 pixelBytes) {
  if (width <= 0 || height <= 0 || width > std::numeric_limits<int>::max() / pixelBytes ||
      height > std::numeric_limits<int>::max())
    return false;
  const int limit = QImageReader::allocationLimit();
  const qint64 budget = limit > 0 ? qint64(limit) << 20 : kFallbackDecodeBudget;
  return width * height * pixelBytes <= budget;
}

/// Decodes what Qt cannot (TIFF, HEIC and the rest ImageIO reads), in sRGB,
/// once its header shows it fits the decode budget at the depth it declares.
QImage decodeWithImageIO(NSData *data) {
  CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)data, nullptr);
  if (!source)
    return {};
  NSDictionary *properties =
      CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, nullptr));
  NSNumber *declaredWidth = properties[(__bridge NSString *)kCGImagePropertyPixelWidth];
  NSNumber *declaredHeight = properties[(__bridge NSString *)kCGImagePropertyPixelHeight];
  // Bits per channel; ImageIO decodes four channels at that depth.
  NSNumber *declaredDepth = properties[(__bridge NSString *)kCGImagePropertyDepth];
  CGImageRef picture = nullptr;
  if (withinDecodeBudget(declaredWidth.longLongValue, declaredHeight.longLongValue,
                         decodedPixelBytes(4 * declaredDepth.longLongValue))) {
    NSDictionary *options = @{(__bridge NSString *)kCGImageSourceShouldCache : @NO};
    picture = CGImageSourceCreateImageAtIndex(source, 0, (__bridge CFDictionaryRef)options);
  }
  CFRelease(source);
  if (!picture)
    return {};
  const auto width = CGImageGetWidth(picture);
  const auto height = CGImageGetHeight(picture);
  QImage image;
  if (withinDecodeBudget(qint64(width), qint64(height), 4))
    image = QImage(int(width), int(height), QImage::Format_ARGB32_Premultiplied);
  if (image.isNull()) {
    CGImageRelease(picture);
    return {};
  }
  image.fill(Qt::transparent);
  CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  // Format_ARGB32_Premultiplied is premultiplied ARGB in host byte order.
  CGContextRef context = CGBitmapContextCreate(
      image.bits(), width, height, 8, size_t(image.bytesPerLine()), srgb,
      kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Host);
  CGColorSpaceRelease(srgb);
  if (context) {
    CGContextDrawImage(context, CGRectMake(0, 0, width, height), picture);
    CGContextRelease(context);
  } else {
    image = {};
  }
  CGImageRelease(picture);
  return image;
}

/// What Qt reads from `bytes`, unless its header asks for more than the
/// decode budget in the format Qt would decode it to (a 16-bit PNG is
/// RGBA64): Qt's readers keep only a limit that is on.
QImage decodeWithQt(const QByteArray &bytes) {
  QBuffer buffer;
  buffer.setData(bytes);
  if (!buffer.open(QIODevice::ReadOnly))
    return {};
  QImageReader reader(&buffer);
  const qint64 pixelBytes =
      decodedPixelBytes(QImage::toPixelFormat(reader.imageFormat()).bitsPerPixel());
  const QSize size = reader.size();
  // Without a size to go by, only Qt's own reader is safe to try.
  if (!size.isValid())
    return reader.read();
  return withinDecodeBudget(size.width(), size.height(), pixelBytes) ? readImage(bytes) : QImage();
}

/// Qt first, so a PNG keeps the logical size Turin wrote into it.
QImage decode(NSData *data) {
  if (data.length == 0)
    return {};
  const QImage image = decodeWithQt(QByteArray::fromNSData(data));
  return image.isNull() ? decodeWithImageIO(data) : image;
}
} // namespace

QImage loadImageFile(const QString &path, QString &error) {
  error.clear();
  // Qt as the app has it set up, so a tall image beyond the fallback budget
  // still opens; then ImageIO for what the bundle's Qt cannot read (HEIC,
  // TIFF, WebP).
  QImage image = readImage(path);
  if (image.isNull()) {
    @autoreleasepool {
      if (NSData *data = [NSData dataWithContentsOfFile:path.toNSString()]; data.length > 0)
        image = decodeWithImageIO(data);
    }
  }
  if (image.isNull())
    error = QStringLiteral("Could not load image: %1").arg(path);
  return image;
}

bool loadClipboardImage(QImage &image, QString &error) {
  image = {};
  error.clear();
  @autoreleasepool {
    NSPasteboard *board = pasteboard(error);
    if (!board)
      return false;
    // A file copied in Finder comes with its icon as an image: the file is
    // what the user means.
    NSArray<NSURL *> *files =
        [board readObjectsForClasses:@[ NSURL.class ]
                             options:@{
                               NSPasteboardURLReadingFileURLsOnlyKey : @YES,
                               NSPasteboardURLReadingContentsConformToTypesKey : @[ @"public.image" ],
                             }];
    for (NSURL *file in files) {
      image = decode([NSData dataWithContentsOfURL:file]);
      if (!image.isNull())
        return true;
    }
    // Then a PNG, from any item, so one that is damaged hides none after it.
    NSArray<NSPasteboardItem *> *items = board.pasteboardItems;
    for (NSPasteboardItem *item in items) {
      image = decode([item dataForType:NSPasteboardTypePNG]);
      if (!image.isNull())
        return true;
    }
    // Then any other picture, item by item, in the order the copying app
    // ranked each one's types.
    NSArray *readable = CFBridgingRelease(CGImageSourceCopyTypeIdentifiers());
    bool offered = files.count > 0;
    for (NSPasteboardItem *item in items) {
      for (NSPasteboardType type in item.types) {
        if (![readable containsObject:type])
          continue;
        offered = true;
        if ([type isEqualToString:NSPasteboardTypePNG])
          continue;
        image = decode([item dataForType:type]);
        if (!image.isNull())
          return true;
      }
    }
    error = offered ? QStringLiteral("Clipboard image could not be decoded")
                    : QStringLiteral("Clipboard does not contain an image");
    return false;
  }
}

bool copyPngFileToClipboard(const QString &path, QString &error) {
  QFile input(path);
  if (!input.open(QIODevice::ReadOnly)) {
    error = QStringLiteral("Could not read screenshot snapshot: %1").arg(path);
    return false;
  }
  const QByteArray png = input.readAll();
  if (png.isEmpty()) {
    error = QStringLiteral("Screenshot snapshot is empty: %1").arg(path);
    return false;
  }
  return copyPngToClipboard(png, error);
}

bool copyImageToClipboard(const QImage &image, QString &error) {
  const QByteArray png = encodePng(image);
  if (png.isEmpty()) {
    error = QStringLiteral("Could not encode screenshot as PNG");
    return false;
  }
  return copyPngToClipboard(png, error);
}

bool copyPngToClipboard(const QByteArray &png, QString &error) {
  @autoreleasepool {
    return writeToPasteboard(png.toNSData(), NSPasteboardTypePNG, error);
  }
}

bool copyTextToClipboard(const QString &text, QString &error) {
  if (text.isEmpty()) {
    error = QStringLiteral("No text found in selection");
    return false;
  }
  @autoreleasepool {
    NSPasteboard *board = pasteboard(error);
    if (!board)
      return false;
    [board clearContents];
    if (![board setString:text.toNSString() forType:NSPasteboardTypeString]) {
      error = QStringLiteral("Could not write to the clipboard");
      return false;
    }
    return true;
  }
}
