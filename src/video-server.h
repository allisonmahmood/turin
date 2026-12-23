#pragma once
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <functional>

class QLocalServer;

// Listens on videoOwnerSocketPath() and hands each framed command to a handler, which must
// call `reply` exactly once (now or later).
class VideoOwnerServer : public QObject {
    Q_OBJECT
  public:
    using Reply = std::function<void(const QJsonObject &)>;
    explicit VideoOwnerServer(QObject *parent = nullptr);
    // Call only while holding the video lock: it removes a stale socket first.
    bool listen();
    // Stops accepting connections and removes the socket.
    void close();
    QString errorString() const;
  signals:
    void command(const QJsonObject &command, const VideoOwnerServer::Reply &reply);

  private:
    QLocalServer *server;
};
