// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QJsonObject>
#include <QSslSocket>
#include <QTimer>
#include <QUrl>
#include <functional>

namespace MauiKit::Share {
// Single request per TLS connection. File bodies never accumulate in memory.
class LocalRequest : public QObject
{
public:
    explicit LocalRequest(QSslSocket *connection);
    void read();
    void respond(int status, const QJsonObject &object = {});
    QSslSocket *socket;
    QUrl url;
    QByteArray body;
    QString fingerprint;
    std::function<bool()> begin;
    std::function<bool(QByteArrayView)> write;
    std::function<void()> complete;
    std::function<void()> interrupted;
private:
    bool headers(const QByteArray &data);
    QTimer timer;
    QByteArray buffer;
    qint64 remaining = 0;
    enum State { Headers, Fixed, ChunkLength, Chunk, ChunkEnd, Trailer, Waiting, Closed } state = Headers;
};
}
