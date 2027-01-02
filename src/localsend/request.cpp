// SPDX-License-Identifier: GPL-3.0-or-later
#include "request_p.h"
#include <QCryptographicHash>
#include <QJsonDocument>

namespace MauiKit::Share {
LocalRequest::LocalRequest(QSslSocket *connection) : QObject(connection), socket(connection)
{
    fingerprint = QString::fromLatin1(socket->peerCertificate().digest(QCryptographicHash::Sha256).toHex().toUpper());
    socket->setReadBufferSize(256 * 1024);
    timer.setSingleShot(true);
    timer.start(30000);
    connect(&timer, &QTimer::timeout, socket, &QSslSocket::abort);
    connect(socket, &QIODevice::readyRead, this, &LocalRequest::read);
    connect(socket, &QSslSocket::disconnected, this, [this] {
        socket->deleteLater();
        if (state != Closed && interrupted)
            interrupted();
    });
}

bool LocalRequest::headers(const QByteArray &data)
{
    auto lines = data.split('\n');
    const auto first = lines.takeFirst().trimmed().split(' ');
    if (first.size() != 3 || first[2] != "HTTP/1.1" || !first[1].startsWith("/api/localsend/v2/"))
        return false;
    url = QUrl::fromEncoded(first[1], QUrl::StrictMode);
    if (!url.isValid() || (first[0] != "POST" && !(first[0] == "GET" && url.path() == "/api/localsend/v2/info")))
        return false;
    bool length = false, chunked = false, expect = false;
    for (const auto &line : lines) {
        const auto colon = line.indexOf(':');
        if (colon <= 0)
            return false;
        const auto key = line.left(colon).trimmed().toLower();
        const auto value = line.mid(colon + 1).trimmed();
        if (key == "content-length") {
            if (length || chunked)
                return false;
            remaining = value.toLongLong(&length);
            if (!length || remaining < 0)
                return false;
        } else if (key == "transfer-encoding") {
            if (length || chunked || value.toLower() != "chunked")
                return false;
            chunked = true;
        } else if (key == "expect") {
            expect = value.toLower() == "100-continue";
        }
    }
    state = chunked ? ChunkLength : Fixed;
    if (!begin())
        return false;
    if (expect)
        socket->write("HTTP/1.1 100 Continue\r\n\r\n");
    return true;
}

void LocalRequest::read()
{
    while (state != Closed && state != Waiting) {
        if (state == Headers || state == ChunkLength || state == ChunkEnd || state == Trailer) {
            const QByteArray separator = state == Headers ? "\r\n\r\n" : "\r\n";
            const auto end = buffer.indexOf(separator);
            if (end < 0) {
                if (buffer.size() > 16384)
                    return respond(400);
                if (!socket->bytesAvailable())
                    return;
                buffer += socket->read(16384);
                continue;
            }
            const auto line = buffer.left(end);
            buffer.remove(0, end + separator.size());
            if (state == Headers) {
                if (!headers(line))
                    return respond(400);
            } else if (state == ChunkLength) {
                bool ok = false;
                remaining = line.split(';').first().toLongLong(&ok, 16);
                if (!ok || remaining < 0)
                    return respond(400);
                state = remaining ? Chunk : Trailer;
            } else if (!line.isEmpty()) {
                return respond(400);
            } else {
                state = state == Trailer ? Fixed : ChunkLength;
            }
            continue;
        }
        if (!remaining) {
            if (state == Chunk) {
                state = ChunkEnd;
                continue;
            }
            state = Waiting;
            timer.start(125000);
            complete();
            return;
        }
        if (buffer.isEmpty())
            buffer = socket->read(qMin<qint64>(remaining, 128 * 1024));
        if (buffer.isEmpty())
            return;
        const auto size = qMin<qint64>(remaining, buffer.size());
        if (write) {
            if (!write(QByteArrayView(buffer.constData(), size)))
                return respond(400);
        } else {
            if (body.size() + size > 4 * 1024 * 1024)
                return respond(413);
            body.append(buffer.constData(), size);
        }
        remaining -= size;
        buffer.remove(0, size);
        timer.start(30000);
    }
}

void LocalRequest::respond(int status, const QJsonObject &object)
{
    if (state == Closed)
        return;
    state = Closed;
    timer.stop();
    const auto bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
    socket->write("HTTP/1.1 " + QByteArray::number(status) + (status == 200 ? " OK" : " Error")
        + "\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: "
        + QByteArray::number(bytes.size()) + "\r\n\r\n" + bytes);
    socket->disconnectFromHost();
    if (status >= 400 && interrupted)
        interrupted();
}
}
