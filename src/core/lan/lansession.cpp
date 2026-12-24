#include "lansession.h"
#include "beacon.h"
#include <protocol/protocol.h>
#include <transport/tcptransport.h>
#include <QElapsedTimer>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QtEndian>
#include <sodium.h>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
const QHostAddress group4(u"239.255.77.83"_s);
const QHostAddress group6(u"ff02::4d53"_s);

bool active(const QNetworkInterface &nic)
{
    const auto flags = nic.flags();
    return flags.testFlag(QNetworkInterface::IsUp) && flags.testFlag(QNetworkInterface::IsRunning)
        && !flags.testFlag(QNetworkInterface::IsLoopBack);
}

bool usable(const QHostAddress &address)
{
    return !address.isNull() && !address.isMulticast() && address != QHostAddress::Broadcast
        && address != QHostAddress::AnyIPv4 && address != QHostAddress::AnyIPv6;
}

bool parseEndpoint(const QString &text, QHostAddress &address, quint16 &port)
{
    const auto split = text.lastIndexOf(u':');
    if (split < 1)
        return false;
    const auto host = text.left(split);
    const auto number = text.mid(split + 1);
    port = number.toUShort();
    if (!port || QString::number(port) != number)
        return false;
    if (host.startsWith(u'[') && host.endsWith(u']')) {
        if (!address.setAddress(host.mid(1, host.size() - 2)) || address.protocol() != QAbstractSocket::IPv6Protocol)
            return false;
    } else if (!address.setAddress(host) || address.protocol() != QAbstractSocket::IPv4Protocol) {
        return false;
    }
    return usable(address) && (!address.isLinkLocal() || address.protocol() != QAbstractSocket::IPv6Protocol
                               || !address.scopeId().isEmpty());
}

struct Multicast {
    QUdpSocket socket;
    QHostAddress group;
    QList<QNetworkInterface> interfaces;

    explicit Multicast(const QHostAddress &address) : group(address) {}

    void open(quint16 port)
    {
        const auto any = group.protocol() == QAbstractSocket::IPv4Protocol
            ? QHostAddress::AnyIPv4 : QHostAddress::AnyIPv6;
        if (!socket.bind(QHostAddress(any), port, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint))
            return;
        socket.setSocketOption(QAbstractSocket::MulticastTtlOption, 1);
        const auto nics = QNetworkInterface::allInterfaces();
        for (const auto &nic : nics) {
            if (!active(nic) || !nic.flags().testFlag(QNetworkInterface::CanMulticast))
                continue;
            for (const auto &entry : nic.addressEntries()) {
                if (entry.ip().protocol() == group.protocol()) {
                    if (socket.joinMulticastGroup(group, nic))
                        interfaces.append(nic);
                    break;
                }
            }
        }
    }

    void send(const QByteArray &packet, quint16 port)
    {
        for (const auto &nic : std::as_const(interfaces)) {
            socket.setMulticastInterface(nic);
            auto address = group;
            if (address.protocol() == QAbstractSocket::IPv6Protocol)
                address.setScopeId(nic.name());
            socket.writeDatagram(packet, address, port);
        }
    }
};
}

struct LanSession::Private {
    State phase = State::Idle;
    Role role = Role::Sender;
    quint16 discoveryPort, listenPort = 0;
    QString pairing;
    QByteArray tag;
    Multicast ipv4{group4}, ipv6{group6};
    class Server final : public QTcpServer
    {
        void incomingConnection(qintptr descriptor) override
        {
            auto *socket = new QTcpSocket(this);
            socket->setReadBufferSize(4096);
            if (socket->setSocketDescriptor(descriptor))
                addPendingConnection(socket);
            else
                delete socket;
        }
    };
    Server server;
    std::unique_ptr<QTcpSocket> peer;
    std::unique_ptr<PakeSession> pake;
    std::unique_ptr<TransferStateMachine> transfer;
    QElapsedTimer timer;
    qint64 next = 0;
    int sweep = 0;
    bool waitingMac = false;
    bool authenticated = false;

    explicit Private(quint16 port) : discoveryPort(port) {}

    void clearCode()
    {
        if (!pairing.isEmpty())
            sodium_memzero(pairing.data(), pairing.size() * sizeof(QChar));
        pairing.clear();
    }

    void stop(State result)
    {
        phase = result;
        ipv4.socket.close();
        ipv6.socket.close();
        server.close();
        while (server.hasPendingConnections())
            delete server.nextPendingConnection();
        peer.reset();
        pake.reset();
        transfer.reset();
        clearCode();
    }

    bool setup(const QString &code)
    {
        const auto normalized = normalizeCode(code, true);
        if (!normalized || !discoveryPort) {
            stop(State::Failed);
            return false;
        }
        pairing = *normalized;
        tag = roomTag(pairing.left(4).toUShort());
        timer.start();
        return true;
    }

    void multicast(BeaconKind kind)
    {
        const quint16 port = kind == BeaconKind::WhoHas ? 0 : server.serverPort();
        const auto packet = encodeBeacon({kind, tag, port});
        ipv4.send(packet, discoveryPort);
        ipv6.send(packet, discoveryPort);
    }

    void dial(const QHostAddress &address, quint16 port)
    {
        ipv4.socket.close();
        ipv6.socket.close();
        phase = State::Connecting;
        timer.restart();
        peer = std::make_unique<QTcpSocket>();
        peer->setReadBufferSize(4096);
        peer->connectToHost(address, port);
    }

    void poll(Multicast &group)
    {
        auto &udp = group.socket;
        if (udp.state() != QAbstractSocket::BoundState)
            return;
        for (int i = 0; i < 32 && udp.hasPendingDatagrams(); ++i) {
            const auto packet = udp.receiveDatagram(17);
            const auto beacon = decodeBeacon(packet.data());
            if (!beacon || beacon->tag != tag)
                continue;
            auto address = packet.senderAddress();
            if (!usable(address))
                continue;
            if (address.protocol() == QAbstractSocket::IPv6Protocol && address.isLinkLocal()
                && address.scopeId().isEmpty()) {
                if (!packet.interfaceIndex())
                    continue;
                address.setScopeId(QString::number(packet.interfaceIndex()));
            }
            if (beacon->kind == BeaconKind::Announce) {
                if (phase == State::CheckingRoom) {
                    stop(State::Collision);
                    return;
                }
                if (phase == State::Discovering) {
                    dial(address, beacon->port);
                    return;
                }
            } else if (phase == State::Listening) {
                const auto reply = encodeBeacon({BeaconKind::Announce, tag, server.serverPort()});
                if (packet.senderPort() <= 0 || udp.writeDatagram(reply, address, packet.senderPort()) < 0)
                    multicast(BeaconKind::Announce);
            }
        }
    }

    bool sendPhase(char phaseByte, const QByteArray &payload)
    {
        if (payload.size() != 32)
            return false;
        const auto bytes = frame(Stream::Handshake, QByteArray(1, phaseByte) + payload);
        return peer->write(bytes) == bytes.size();
    }

    void begin()
    {
        ipv4.socket.close();
        ipv6.socket.close();
        server.close();
        while (server.hasPendingConnections())
            delete server.nextPendingConnection();
        phase = State::Handshake;
        timer.restart();
        peer->setReadBufferSize(4096);
        pake = std::make_unique<PakeSession>(role, Mode::Lan, pairing);
        if (!sendPhase(0x10, pake->publicElement()))
            stop(State::Failed);
    }

    void handshake()
    {
        if (timer.elapsed() >= 5000 || peer->state() != QAbstractSocket::ConnectedState) {
            stop(State::Failed);
            return;
        }
        if (authenticated) {
            if (peer->bytesToWrite())
                return;
            transfer = std::make_unique<TransferStateMachine>(role, tcpTransport(std::move(peer)), pake->takeChannel());
            pake.reset();
            clearCode();
            phase = State::Ready;
            return;
        }
        if (peer->bytesAvailable() < 4)
            return;
        const auto header = peer->peek(4);
        if (header.size() != 4 || qFromBigEndian<quint32>(header.constData()) != 33) {
            stop(State::Failed);
            return;
        }
        if (peer->bytesAvailable() < 37)
            return;
        auto wire = peer->read(37);
        const auto packet = takeFrame(Stream::Handshake, wire);
        if (packet.status != Status::Complete || packet.body.front() != (waitingMac ? 0x11 : 0x10)) {
            stop(State::Failed);
            return;
        }
        const auto payload = packet.body.mid(1);
        if (!waitingMac) {
            waitingMac = true;
            if (!pake->acceptPeer(payload) || (role == Role::Receiver && !sendPhase(0x11, pake->confirmation())))
                stop(State::Failed);
            return;
        }
        if (!pake->verify(payload) || (role == Role::Sender && !sendPhase(0x11, pake->confirmation()))) {
            stop(State::Failed);
            return;
        }
        authenticated = true;
    }
};

LanSession::LanSession(quint16 port) : d(std::make_unique<Private>(port)) {}
LanSession::~LanSession() { cancel(); }
LanSession::State LanSession::state() const { return d->phase; }
QString LanSession::code() const { return d->pairing; }
quint16 LanSession::port() const { return d->server.serverPort(); }

QStringList LanSession::localEndpoints() const
{
    QStringList result;
    if (d->phase != State::Listening)
        return result;
    const auto nics = QNetworkInterface::allInterfaces();
    for (const auto &nic : nics) {
        if (!active(nic))
            continue;
        for (const auto &entry : nic.addressEntries()) {
            auto ip = entry.ip();
            if (!usable(ip))
                continue;
            if (ip.protocol() == QAbstractSocket::IPv6Protocol && ip.isLinkLocal() && ip.scopeId().isEmpty())
                ip.setScopeId(nic.name());
            const auto format = ip.protocol() == QAbstractSocket::IPv6Protocol ? u"[%1]:%2"_s : u"%1:%2"_s;
            result.append(format.arg(ip.toString()).arg(port()));
        }
    }
    return result;
}

bool LanSession::listen(const QString &code, quint16 lanPort)
{
    if (d->phase != State::Idle)
        return false;
    if (sodium_init() < 0) {
        d->stop(State::Failed);
        return false;
    }
    const auto word = [] { return words().at(randombytes_uniform(1024)); };
    if (!d->setup(code.isEmpty() ? QString::number(1000 + randombytes_uniform(9000)) + u'-' + word() + u'-' + word() : code))
        return false;
    d->listenPort = lanPort;
    d->ipv4.open(d->discoveryPort);
    d->ipv6.open(d->discoveryPort);
    d->phase = State::CheckingRoom;
    return true;
}

bool LanSession::join(const QString &code, const QString &manualEndpoint)
{
    if (d->phase != State::Idle || !d->setup(code))
        return false;
    d->role = Role::Receiver;
    if (!manualEndpoint.isEmpty()) {
        QHostAddress address;
        quint16 port = 0;
        if (!parseEndpoint(manualEndpoint, address, port)) {
            d->stop(State::Failed);
            return false;
        }
        d->dial(address, port);
    } else {
        d->ipv4.open(d->discoveryPort);
        d->ipv6.open(d->discoveryPort);
        d->phase = State::Discovering;
        step();
    }
    return true;
}

void LanSession::step()
{
    if (d->phase == State::Listening && d->server.hasPendingConnections()) {
        d->peer.reset(d->server.nextPendingConnection());
        d->peer->setParent(nullptr);
        d->begin();
        return;
    }
    if (d->phase == State::CheckingRoom || d->phase == State::Discovering || d->phase == State::Listening) {
        d->poll(d->ipv4);
        d->poll(d->ipv6);
    }
    switch (d->phase) {
    case State::CheckingRoom:
        if (d->timer.elapsed() < 250)
            return;
        d->server.setMaxPendingConnections(2);
        if (!d->server.listen(QHostAddress::Any, d->listenPort)) {
            d->stop(State::Failed);
            return;
        }
        d->phase = State::Listening;
        d->timer.restart();
        [[fallthrough]];
    case State::Listening:
        if (d->timer.elapsed() >= d->next) {
            d->multicast(BeaconKind::Announce);
            d->next = d->timer.elapsed() + 1500;
        }
        break;
    case State::Discovering: {
        constexpr int times[] = {0, 300, 800};
        if (d->timer.elapsed() >= 15000)
            d->stop(State::Failed);
        else if (d->sweep < 3 && d->timer.elapsed() >= times[d->sweep]) {
            d->multicast(BeaconKind::WhoHas);
            ++d->sweep;
        }
        break;
    }
    case State::Connecting:
        if (d->timer.elapsed() >= 5000 || d->peer->state() == QAbstractSocket::UnconnectedState)
            d->stop(State::Failed);
        else if (d->peer->state() == QAbstractSocket::ConnectedState)
            d->begin();
        break;
    case State::Handshake:
        d->handshake();
        break;
    default:
        break;
    }
}

void LanSession::cancel()
{
    if (d->phase != State::Taken && d->phase != State::Failed && d->phase != State::Collision)
        d->stop(State::Cancelled);
}

std::unique_ptr<TransferStateMachine> LanSession::takeTransfer()
{
    if (d->phase != State::Ready)
        return {};
    d->phase = State::Taken;
    return std::move(d->transfer);
}
}
