#pragma once

#include "transport.h"
#include <QHostAddress>

class QUdpSocket;

namespace MauiKit::Share {
// One IPv4 socket for STUN, simultaneous opening and ordered frame delivery.
// The session worker drives step() even while waiting for user confirmation.
class UdpPath {
public:
    UdpPath();
    ~UdpPath();
    bool discover(const QString &server);
    QString address() const;
    quint16 localPort() const;
    bool punch(const QHostAddress &peer, quint16 port);
    bool connected() const;
    bool failed() const;
    bool pending() const;
    QUdpSocket *socket() const;
    qint64 roundTripMs() const;
    void step();
    Endpoint transport();

private:
    struct Link;
    std::shared_ptr<Link> link;
};
}
