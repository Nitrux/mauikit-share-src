#pragma once

#include "transport.h"
#include <QQueue>
#include <QWebSocket>

namespace MauiKit::Share {
class Relay final : public ITransport
{
public:
    Relay();
    ~Relay() override;
    void open(const QUrl &url, QByteArray introduction);
    bool ready() const;
    QString error() const;
    bool writable() const override;
    bool writeFrame(QByteArray frame) override;
    QByteArray readFrame() override;
    bool disconnected() const override;
    void close() override;

private:
    std::unique_ptr<QWebSocket> socket;
    QByteArray intro;
    QQueue<QByteArray> queue;
    QString failure;
    bool introduced = false, paired = false;
    void fail(const QString &reason);
};
}
