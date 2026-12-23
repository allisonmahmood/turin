#include "video-server.h"
#include "video-ipc.h"
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>

VideoOwnerServer::VideoOwnerServer(QObject *parent)
    : QObject(parent), server(new QLocalServer(this)) {
    connect(server, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket *client = server->nextPendingConnection()) {
            connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
            connect(client, &QLocalSocket::readyRead, this, [this, client] {
                while (client->canReadLine()) {
                    const auto json = QJsonDocument::fromJson(client->readLine().trimmed());
                    QPointer<QLocalSocket> target = client;
                    const Reply reply = [target](const QJsonObject &answer) {
                        if (!target)
                            return;
                        target->write(QJsonDocument(answer).toJson(QJsonDocument::Compact) + '\n');
                        // Now, so a reply sent just before quitting still arrives.
                        target->flush();
                    };
                    if (json.isObject())
                        emit command(json.object(), reply);
                    else
                        reply({{"ok", false}, {"error", "Not a JSON object."}});
                }
            });
        }
    });
}

bool VideoOwnerServer::listen() {
    QLocalServer::removeServer(videoOwnerSocketPath());
    return server->listen(videoOwnerSocketPath());
}

void VideoOwnerServer::close() {
    server->close();
}

QString VideoOwnerServer::errorString() const {
    return server->errorString();
}
