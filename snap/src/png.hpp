/** @fileoverview Lossless PNG tuned for screenshot latency. */
#pragma once

class QByteArray;
class QImage;
class QIODevice;
class QSize;
class QString;

/** Store/read the capture's logical dimensions without changing its pixels.
 *  PNG text survives file moves and clipboard transfers without a sidecar. */
void setPngLogicalSize(QImage &image, const QSize &size);
[[nodiscard]] QSize pngLogicalSize(const QImage &image);

/** Encode on a worker. Preserves pixels and image metadata; does not close
 *  or commit the device. Returns false on encoding or write failure. */
[[nodiscard]] bool writePng(const QImage &image, QIODevice &device);

/** writePng() into memory; empty on failure. */
[[nodiscard]] QByteArray encodePng(const QImage &image);

/** Decode an image file or its bytes, as QImage does: null when nothing can
 *  read it. What writePng() wrote decodes on every core. */
[[nodiscard]] QImage readImage(const QString &path);
[[nodiscard]] QImage readImage(const QByteArray &bytes);
