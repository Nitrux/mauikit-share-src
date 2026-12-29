#include "portmapping_p.h"
#include "invitation_p.h"
#include "igd_p.h"
#include <QFile>
#include <QNetworkDatagram>
#include <climits>
#include <cstring>
#include <QtEndian>
#include <sodium.h>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;

PortMapping::PortMapping() = default;

static QHostAddress gateway()
{
#ifdef Q_OS_LINUX
    QFile routes(u"/proc/net/route"_s);
    if (!routes.open(QIODevice::ReadOnly))
        return {};
    QHostAddress best;
    uint metric = UINT_MAX;
    for (;;) {
        const auto line = routes.readLine();
        if (line.isEmpty())
            break;
        const auto fields = line.simplified().split(' ');
        if (fields.size() < 8 || fields[1] != "00000000" || fields[7] != "00000000"
            || (fields[3].toUInt(nullptr, 16) & 3) != 3 || fields[6].toUInt() >= metric)
            continue;
        metric = fields[6].toUInt();
        best = QHostAddress(qFromBigEndian(fields[2].toUInt(nullptr, 16)));
    }
    return best;
#else
    return {};
#endif
}

void PortMapping::send(Stage next, QByteArray packet)
{
    stage = next;
    request = std::move(packet);
    clock.start();
    if (socket.write(request) != request.size())
        stage = Done;
}

void PortMapping::probe()
{
    probe(gateway(), 5351, 1900);
}

void PortMapping::probe(const QHostAddress &router, quint16 routerPort, quint16 discoveryPort)
{
    if (router.isNull())
        return;
    socket.connectToHost(router, routerPort);
    if (socket.state() != QAbstractSocket::ConnectedState)
        return;
    gatewayAddress = router;
    local = socket.localAddress();
    ssdpPort = discoveryPort;
    elapsed.start();
    // PCP ANNOUNCE only queries the gateway. No MAP or lease deletion.
    QByteArray packet(24, 0);
    packet[0] = 2;
    const auto ip = socket.localAddress().toIPv6Address();
    std::memcpy(packet.data() + 8, ip.c, 16);
    send(Pcp, packet);
}

void PortMapping::start(quint16 port, int seconds)
{
    start(port, seconds, gateway(), 5351, 1900);
}

void PortMapping::start(quint16 port, int seconds, const QHostAddress &router, quint16 routerPort, quint16 discoveryPort)
{
    stage = Done;
    if (router.isNull() || !port || seconds <= 0)
        return;
    socket.connectToHost(router, routerPort);
    if (socket.state() != QAbstractSocket::ConnectedState || Invitation::publicAddress(socket.localAddress()))
        return;
    gatewayAddress = router;
    local = socket.localAddress();
    ssdpPort = discoveryPort;
    elapsed.start();
    internal = port;
    lifetime = seconds;
    // RFC 6887 MAP: IPv4-mapped client, per-request nonce and TCP listener.
    QByteArray packet(60, 0);
    packet[0] = 2;
    packet[1] = 1;
    qToBigEndian<quint32>(seconds, packet.data() + 4);
    const auto ip = socket.localAddress().toIPv6Address();
    std::memcpy(packet.data() + 8, ip.c, 16);
    randombytes_buf(packet.data() + 24, 12);
    packet[36] = 6;
    qToBigEndian(port, packet.data() + 40);
    send(Pcp, packet);
}

bool PortMapping::finished()
{
    if (!finishGateway())
        return false;
    if (!ssdpPort || (internal ? !mapped.isEmpty() : supported))
        return true;
    if (!igd) {
        const int remaining = internal ? lifetime - int((elapsed.elapsed() + 999) / 1000) : 0;
        if (internal && remaining <= 0)
            return true;
        igd = std::make_unique<Igd>(gatewayAddress, local, ssdpPort, internal, remaining);
    }
    if (!igd->finished())
        return false;
    supported = igd->available();
    mapped = igd->endpoint();
    return true;
}

bool PortMapping::finishGateway()
{
    if (stage == Done || stage == Idle)
        return true;
    // NAT-PMP only follows a PCP unsupported-version reply or a silent router.
    bool fallback = stage == Pcp && clock.elapsed() >= 1500;
    for (int n = 0; n < 16 && socket.hasPendingDatagrams(); ++n) {
        const auto data = socket.receiveDatagram(1100).data();
        const auto *p = data.constData();
        quint16 port = 0;
        if (stage == Pcp) {
            const auto opcode = internal ? 129 : 128;
            if (data.size() >= 4 && !p[0] && quint8(p[1]) == opcode && qFromBigEndian<quint16>(p + 2) == 1) {
                fallback = true;
                break;
            }
            if (data.size() < 24 || p[0] != 2 || quint8(p[1]) != opcode)
                continue;
            if (p[3] != 0) {
                fallback = p[3] == 1;
                if (!fallback)
                    stage = Done;
                break;
            }
            if (!internal) {
                supported = true;
                stage = Done;
                return true;
            }
            if (data.size() < 60 || data.mid(24, 18) != request.mid(24, 18)
                || !qFromBigEndian<quint32>(p + 4) || data.mid(44, 12) != QByteArray::fromHex("00000000000000000000ffff"))
                continue;
            external = QHostAddress(qFromBigEndian<quint32>(p + 56));
            port = qFromBigEndian<quint16>(p + 42);
            request.replace(42, 18, data.mid(42, 18));
        } else if (stage == PublicIp) {
            if (data.size() < 8 || p[0] != 0 || quint8(p[1]) != 128)
                continue;
            if (qFromBigEndian<quint16>(p + 2) != 0 || data.size() != 12) {
                stage = Done;
                return true;
            }
            external = QHostAddress(qFromBigEndian<quint32>(p + 8));
            supported = Invitation::publicAddress(external);
            if (!internal || !supported) {
                stage = Done;
                return true;
            }
            QByteArray packet(12, 0);
            packet[1] = 2;
            qToBigEndian(internal, packet.data() + 4);
            qToBigEndian<quint32>(lifetime, packet.data() + 8);
            send(NatPmp, packet);
            return stage == Done;
        } else {
            if (data.size() != 16 || !data.startsWith(QByteArray::fromHex("00820000"))
                || qFromBigEndian<quint16>(p + 8) != internal || !qFromBigEndian<quint32>(p + 12))
                continue;
            port = qFromBigEndian<quint16>(p + 10);
            qToBigEndian(port, request.data() + 6);
        }
        if (port && Invitation::publicAddress(external))
            mapped = external.toString() + u':' + QString::number(port);
        stage = Done;
        return true;
    }
    if (fallback && stage == Pcp)
        send(PublicIp, QByteArray(2, 0));
    else if (clock.elapsed() >= 1500)
        stage = Done;
    return stage == Done;
}

PortMapping::~PortMapping()
{
    // Best-effort deletion. The lease also expires without renewal.
    if (request.size() == 60 || request.size() == 12) {
        qToBigEndian<quint32>(0, request.data() + (request.size() == 60 ? 4 : 8));
        socket.write(request);
    }
}
}
