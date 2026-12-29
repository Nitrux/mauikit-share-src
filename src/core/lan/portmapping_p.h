#pragma once

#include <QElapsedTimer>
#include <QUdpSocket>
#include <memory>

namespace MauiKit::Share {
class Igd;
// Capability checks never request a port mapping.
class PortMapping {
public:
    PortMapping();
    ~PortMapping();
    void probe();
    void probe(const QHostAddress &router, quint16 routerPort, quint16 discoveryPort = 0);
    bool available() const { return supported; }
    void start(quint16 port, int seconds);
    void start(quint16 port, int seconds, const QHostAddress &router, quint16 routerPort, quint16 discoveryPort = 0);
    bool finished();
    QString endpoint() const { return mapped; }

private:
    enum Stage { Idle, Pcp, PublicIp, NatPmp, Done } stage = Idle;
    bool finishGateway();
    std::unique_ptr<Igd> igd;
    QHostAddress gatewayAddress, local;
    quint16 ssdpPort = 0;
    QElapsedTimer elapsed;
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
