#include "relay_p.h"
#include <protocol/protocol.h>
#include <QTimer>
#include <QtEndian>
#include <sodium.h>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
bool validFrame(const QByteArray &bytes)
{
    return bytes.size() >= 21 && bytes.size() <= MaxCiphertext + 4
        && qFromBigEndian<quint32>(bytes.constData()) == bytes.size() - 4;
}
}

Relay::Relay() : socket(std::make_unique<QWebSocket>())
{
    auto *ws = socket.get();
    ws->setMaxAllowedIncomingFrameSize(MaxCiphertext + 4);
    ws->setMaxAllowedIncomingMessageSize(MaxCiphertext + 4);
    QObject::connect(ws, &QWebSocket::connected, ws, [this] {
        introduced = intro.size() == 33 && socket->sendBinaryMessage(intro) == 33;
        sodium_memzero(intro.data(), intro.size());
        intro.clear();
        if (!introduced)
            fail(u"relay_intro"_s);
    });
    QObject::connect(ws, &QWebSocket::textMessageReceived, ws, [this] { fail(u"bad_frame"_s); });
    QObject::connect(ws, &QWebSocket::binaryMessageReceived, ws, [this](const QByteArray &bytes) {
        if (!paired) {
            if (!introduced || bytes != QByteArray(1, 0))
                fail(u"bad_frame"_s);
            else
                paired = true;
        } else if (!validFrame(bytes) || queue.size() >= 16) {
            fail(u"bad_frame"_s);
        } else {
            queue.enqueue(bytes);
        }
    });
    QObject::connect(ws, &QWebSocket::disconnected, ws, [this] {
        if (!failure.isEmpty())
            return;
        switch (int(socket->closeCode())) {
        case 4000: failure = u"protocol_error"_s; break;
        case 4001: failure = u"unknown_token"_s; break;
        case 4002: failure = u"duplicate_role"_s; break;
        case 4003: failure = u"peer_timeout"_s; break;
        case 4004: failure = u"quota_reached"_s; break;
        default: failure = u"relay_closed"_s; break;
        }
    });
}

Relay::~Relay() { close(); }

void Relay::open(const QUrl &url, QByteArray introduction)
{
    intro = std::move(introduction);
    socket->open(url);
}

void Relay::fail(const QString &reason)
{
    failure = reason;
    queue.clear();
    socket->abort();
}

bool Relay::ready() const { return paired && failure.isEmpty(); }
QString Relay::error() const { return failure; }
bool Relay::writable() const { return ready() && socket && socket->isValid() && !socket->bytesToWrite(); }
bool Relay::writeFrame(QByteArray frame)
{
    return writable() && validFrame(frame) && socket->sendBinaryMessage(frame) == frame.size();
}
QByteArray Relay::readFrame() { return queue.isEmpty() ? QByteArray{} : queue.dequeue(); }
bool Relay::disconnected() const { return !socket || (!failure.isEmpty() && queue.isEmpty()); }

void Relay::close()
{
    if (!intro.isEmpty()) {
        sodium_memzero(intro.data(), intro.size());
        intro.clear();
    }
    if (!socket)
        return;
    auto *ws = socket.release();
    QObject::disconnect(ws, nullptr, ws, nullptr);
    if (ws->state() == QAbstractSocket::ConnectedState) {
        QObject::connect(ws, &QWebSocket::disconnected, ws, &QObject::deleteLater);
        QTimer::singleShot(5000, ws, &QObject::deleteLater);
        ws->close();
    } else {
        ws->deleteLater();
    }
}
}
