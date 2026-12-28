#include "app-channel.h"
#include "capture.hpp"
#include <QJsonDocument>
#include <cstdio>

void tellApp(const QJsonObject &event) {
    const QByteArray line = QJsonDocument(event).toJson(QJsonDocument::Compact) + '\n';
    std::fwrite(line.constData(), 1, size_t(line.size()), stdout);
    std::fflush(stdout);
}

// capture.hpp's notifications, for the shared code in this process: the app shows them, as it
// outlives this process and one here would go with it.
void sendCaptureNotification(const QString &message, const QString &) {
    tellApp({{"event", "notify"}, {"message", message}});
}

QStringList captureNotificationArguments(const QString &message, const QString &imagePath) {
    return imagePath.isEmpty() ? QStringList{message} : QStringList{message, imagePath};
}
