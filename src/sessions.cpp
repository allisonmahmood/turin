#include "sessions.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QStandardPaths>

void nameVideoApp() {
    QCoreApplication::setApplicationName("omacap");
    QCoreApplication::setOrganizationName("OmaCap");
}
QJsonObject readJson(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}
QString capturedRecording(const QString &session) {
    return readJson(session + "/capture.json")["recording"].toString(session + "/recording.mkv");
}
bool screenshotSession(const QString &session) {
    return readJson(session + "/recovery.json")["kind"] == "image";
}
QString recoverableSession(const QString &root) {
    for (const auto &d : QDir(root).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time)) {
        const QString dir = d.filePath();
        if (!readJson(dir + "/recovery.json").isEmpty()
                ? !screenshotSession(dir)
                : !readJson(dir + "/capture.json").isEmpty() &&
                      QFileInfo(capturedRecording(dir)).size() > 1024)
            return dir;
    }
    return {};
}
#ifndef Q_OS_MACOS // beside Turin's other state there: snap/src/platform/macos/paths-macos.mm
QString scratchRoot() {
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/scratch";
}
#endif
