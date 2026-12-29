#include "tcptransport.h"
#include <protocol/protocol.h>
#include <QTcpSocket>
#include <QTimer>
#include <QtEndian>
#include <utility>

namespace MauiKit::Share {
namespace {
class TcpTransport final : public ITransport
{
    static constexpr qint64 BufferLimit = 4 * (MaxCiphertext + 4);
    std::unique_ptr<QTcpSocket> socket;
    QByteArray incoming;
public:
    explicit TcpTransport(std::unique_ptr<QTcpSocket> connection) : socket(std::move(connection))
    {
        socket->setReadBufferSize(BufferLimit);
    }
    ~TcpTransport() override { close(); }

    bool writable() const override
    {
        return socket && socket->state() == QAbstractSocket::ConnectedState
            && socket->bytesToWrite() <= BufferLimit - (MaxCiphertext + 4);
    }

    bool writeFrame(QByteArray frame) override
    {
        return writable() && frame.size() >= 21 && frame.size() <= MaxCiphertext + 4
            && qFromBigEndian<quint32>(frame.constData()) == frame.size() - 4
            && socket->write(frame) == frame.size();
    }

    QByteArray readFrame() override
    {
        if (!socket)
            return {};

        // Drain partial frames so a full Qt read buffer cannot block the next TCP segment.
        if (incoming.size() < 4) {
            incoming += socket->read(4 - incoming.size());
            if (incoming.size() < 4)
                return {};
        }
        const auto size = qFromBigEndian<quint32>(incoming.constData());
        if (size < 17 || size > MaxCiphertext) {
            socket->abort();
            socket.reset();
            return {};
        }
        const qsizetype length = 4 + size;
        const auto available = qMin<qint64>(socket->bytesAvailable(), length - incoming.size());
        if (available > 0)
            incoming += socket->read(available);
        if (incoming.size() != length)
            return {};
        return std::exchange(incoming, QByteArray{});
    }

    bool disconnected() const override
    {
        return !socket || socket->state() == QAbstractSocket::UnconnectedState;
    }

    void close() override
    {
        if (!socket)
            return;
        if (!socket->bytesToWrite()) {
            socket->disconnectFromHost();
            socket.reset();
            return;
        }
        // DONE, rejection or ABORT may still be queued when the machine stops.
        auto *draining = socket.release();
        QObject::connect(draining, &QTcpSocket::disconnected, draining, &QObject::deleteLater);
        QTimer::singleShot(5000, draining, &QObject::deleteLater);
        draining->disconnectFromHost();
    }
};
}

Endpoint tcpTransport(std::unique_ptr<QTcpSocket> socket)
{
    if (!socket || socket->state() != QAbstractSocket::ConnectedState)
        return {};
    socket->setParent(nullptr);
    return std::make_unique<TcpTransport>(std::move(socket));
}
}
