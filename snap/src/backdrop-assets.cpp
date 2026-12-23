/** @fileoverview Content-addressed store for backdrop pictures. */
#include "backdrop-assets.hpp"

#include "capture.hpp"
#include "platform-traits.hpp"
#include "png.hpp"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QLatin1StringView>
#include <QSaveFile>
#include <QtConcurrent/QtConcurrentRun>
#include <QtLogging>

namespace {
QString assetsDirectory() {
  const QString state = platformStateRoot();
  if (state.isEmpty())
    return {};
  const QString root = QDir(state).filePath(QStringLiteral("omacap/backdrops"));
  return ensurePrivateDirectory(root) ? root : QString();
}

/// A picture as Turin last decoded it, kept beside the asset it came from.
/// Every capture opens with its wallpaper, and decoding a large one took
/// longer than all the rest; readImage() takes a tenth of that for these.
constexpr QLatin1StringView kDecodedSuffix(".decoded.png");
/// Pictures smaller than this decode soon enough as they are.
constexpr qsizetype kDecodedCopyBytes = qsizetype(4) * 1024 * 1024;

} // namespace

QString importBackdropAsset(const QString &file, QString &error) {
  QFile input(file);
  if (!input.open(QIODevice::ReadOnly)) {
    error = QStringLiteral("Could not read %1").arg(file);
    return {};
  }
  const QByteArray bytes = input.readAll();
  const QString root = assetsDirectory();
  if (root.isEmpty()) {
    error = QStringLiteral("Could not create the backdrop store");
    return {};
  }
  const QString id = QString::fromLatin1(
      QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex().left(40));
  const QString path = QDir(root).filePath(id);
  if (QFile::exists(path)) {
    // Touch it, so pruning sees it is still in use.
    QFile stored(path);
    if (stored.open(QIODevice::ReadWrite))
      static_cast<void>(stored.setFileTime(QDateTime::currentDateTime(),
                                           QFileDevice::FileModificationTime));
    return id;
  }
  // Only pictures Qt can show become backdrops.
  QBuffer buffer;
  buffer.setData(bytes);
  buffer.open(QIODevice::ReadOnly);
  if (!QImageReader(&buffer).canRead()) {
    error = QStringLiteral("%1 is not an image Turin can read")
                .arg(QFileInfo(file).fileName());
    return {};
  }
  QSaveFile output(path);
  if (!output.open(QIODevice::WriteOnly) ||
      output.write(bytes) != bytes.size() || !output.commit()) {
    error = QStringLiteral("Could not store the backdrop picture");
    return {};
  }
  return id;
}

QImage loadBackdropAsset(const QString &id) {
  const QString root = assetsDirectory();
  if (id.isEmpty() || root.isEmpty())
    return {};
  const QString asset = QDir(root).filePath(id);
  const QString decoded = asset + kDecodedSuffix;
  if (const QImage kept = QFile::exists(decoded) ? readImage(decoded) : QImage();
      !kept.isNull())
    return kept.convertToFormat(QImage::Format_ARGB32_Premultiplied);
  QImageReader reader(asset);
  reader.setAutoTransform(true);
  const QSize size = reader.size();
  if (size.width() > 3840 || size.height() > 3840)
    reader.setScaledSize(size.scaled(3840, 3840, Qt::KeepAspectRatio));
  const QImage image = reader.read();
  // Kept for next time, without holding up this one.
  if (image.sizeInBytes() >= kDecodedCopyBytes)
    static_cast<void>(QtConcurrent::run([image, decoded] {
      // The pixels alone, as they are painted: with the profile or comments a
      // photo carries, writePng() leaves the file to Qt, which is slow to read.
      const QImage whole =
          image.depth() == 32 ? image
                              : image.convertToFormat(image.hasAlphaChannel()
                                                          ? QImage::Format_ARGB32
                                                          : QImage::Format_RGB32);
      const QImage pixels(whole.constBits(), whole.width(), whole.height(),
                          whole.bytesPerLine(), whole.format());
      QString error;
      if (!savePngFile(pixels, decoded, error,
                       QFileDevice::ReadOwner | QFileDevice::WriteOwner))
        qWarning().noquote() << error;
    }));
  return image.isNull() ? image
                        : image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
}

void pruneBackdropAssets(const QSet<QString> &keep) {
  const QString root = assetsDirectory();
  if (root.isEmpty())
    return;
  const QDateTime cutoff = QDateTime::currentDateTime().addDays(-1);
  const QDir dir(root);
  for (const QFileInfo &file : dir.entryInfoList(QDir::Files)) {
    QString id = file.fileName();
    if (id.endsWith(kDecodedSuffix))
      id.chop(kDecodedSuffix.size());
    if (!keep.contains(id) && file.lastModified() < cutoff)
      QFile::remove(file.filePath());
  }
}
