#pragma once

#include <QElapsedTimer>
#include <QUdpSocket>

namespace MauiKit::Share {
// Capability checks never request a port mapping.
class PortMapping {
public:
    ~PortMapping();
    void probe();
    void probe(const QHostAddress &router, quint16 routerPort);
    bool available() const { return supported; }
    void start(quint16 port, int seconds);
    void start(quint16 port, int seconds, const QHostAddress &router, quint16 routerPort);
    bool finished();
    QString endpoint() const { return mapped; }

private:
    enum Stage { Idle, Pcp, PublicIp, NatPmp, Done } stage = Idle;
    QUdpSocket socket;
    QElapsedTimer clock;
    QByteArray request;
    bool supported = false;
    quint16 internal = 0;
    int lifetime = 0;
    QHostAddress external;
    QString mapped;
    void send(Stage next, QByteArray packet);
};
}
