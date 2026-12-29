#include "udp_p.h"
#include "../../ports_p.h"
#include <protocol/protocol.h>
#include <QBitArray>
#include <QElapsedTimer>
#include <QHostInfo>
#include <QNetworkDatagram>
#include <QQueue>
#include <QUdpSocket>
#include <QUrl>
#include <QtEndian>
#include <sodium.h>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
constexpr int FragmentSize = 1152;
constexpr int Header = 14;
constexpr quint32 Cookie = 0x2112a442;
constexpr int MaxFrame = MaxCiphertext + 4;

QString mappedAddress(const QByteArray &data, const QByteArray &request)
{
    const auto *p = data.constData();
    if (data.size() < 20 || qFromBigEndian<quint16>(p) != 0x0101
        || qFromBigEndian<quint16>(p + 2) != data.size() - 20 || data.mid(4, 16) != request.mid(4, 16))
        return {};
    for (int i = 20; i + 4 <= data.size();) {
        const auto type = qFromBigEndian<quint16>(p + i);
        const auto length = qFromBigEndian<quint16>(p + i + 2);
        i += 4;
        if (i + length > data.size())
            return {};
        if (type == 0x0020 && length == 8 && p[i + 1] == 1) {
            const auto port = qFromBigEndian<quint16>(p + i + 2) ^ (Cookie >> 16);
            const QHostAddress ip(qFromBigEndian<quint32>(p + i + 4) ^ Cookie);
            return port ? ip.toString() + u':' + QString::number(port) : QString{};
        }
        i += (length + 3) & ~3;
    }
    return {};
}
}

struct UdpPath::Link final {
    QUdpSocket socket;
    QElapsedTimer clock;
    QHostAddress server, peer;
    quint16 serverPort = 0, peerPort = 0;
    QByteArray binding, outgoing, incoming;
    QString mapped;
    bool dead = false, paired = false;
    qint64 deadline = 0, nextProbe = 0, lastSeen = 0, nextRetry = 0;
    int interval = 500;
    quint32 tx = 1, rx = 1;
    int window = 4, sent = 0, inFlight = 0, credit = 0;
    QBitArray received, acked;
    QQueue<QByteArray> ready;

    void transmit(int index)
    {
        QByteArray packet("FL1D", 4);
        packet.resize(Header);
        qToBigEndian(tx, packet.data() + 4);
        qToBigEndian<quint16>(index, packet.data() + 8);
        qToBigEndian<quint32>(outgoing.size(), packet.data() + 10);
        packet.append(outgoing.mid(index * FragmentSize, FragmentSize));
        socket.writeDatagram(packet, peer, peerPort);
    }

    void receive(const QByteArray &packet, qint64 now)
    {
        if (packet == "FL1P" || packet == "FL1R") {
            if (packet == "FL1P")
                socket.writeDatagram("FL1R", peer, peerPort);
            if (!paired)
                nextProbe = now + 8000;
            paired = true;
            lastSeen = now;
            return;
        }
        if (!paired || packet.size() < 10)
            return;
        const auto id = qFromBigEndian<quint32>(packet.constData() + 4);
        const int index = qFromBigEndian<quint16>(packet.constData() + 8);
        if (packet.startsWith("FL1A") && packet.size() == 10) {
            if (id != tx || index >= sent || acked.testBit(index))
                return;
            lastSeen = now;
            acked.setBit(index);
            --inFlight;
            if (++credit >= window) {
                window = qMin(32, window + 1);
                credit = 0;
            }
            if (!inFlight && sent == acked.size()) {
                ++tx;
                outgoing.clear();
                sent = 0;
            }
            return;
        }
        if (!packet.startsWith("FL1D") || packet.size() <= Header || (id != rx && id != rx - 1))
            return;
        const auto size = qFromBigEndian<quint32>(packet.constData() + 10);
        const int offset = index * FragmentSize;
        if (size < 21 || size > MaxFrame || offset >= int(size)
            || packet.size() - Header != qMin(FragmentSize, int(size) - offset))
            return;
        if (id == rx) {
            if (ready.size() >= 2)
                return;
            if (incoming.isEmpty()) {
                incoming.resize(size);
                received = QBitArray((size + FragmentSize - 1) / FragmentSize);
            }
            if (incoming.size() != size)
                return;
            if (!received.testBit(index)) {
                incoming.replace(offset, packet.size() - Header, packet.mid(Header));
                received.setBit(index);
                if (received.count(false) == 0) {
                    if (qFromBigEndian<quint32>(incoming.constData()) != size - 4) {
                        dead = true;
                        return;
                    }
                    ready.enqueue(std::exchange(incoming, QByteArray{}));
                    ++rx;
                }
            }
        }
        lastSeen = now;
        socket.writeDatagram("FL1A" + packet.mid(4, 6), peer, peerPort);
    }

    void tick()
    {
        if (dead || !clock.isValid())
            return;
        const auto now = clock.elapsed();
        for (int n = 0; n < 96 && socket.hasPendingDatagrams(); ++n) {
            if (socket.pendingDatagramSize() > 1500) {
                socket.receiveDatagram(0);
                continue;
            }
            const auto d = socket.receiveDatagram();
            if (peerPort) {
                if (d.senderAddress() == peer && d.senderPort() == peerPort)
                    receive(d.data(), now);
            } else if (d.senderAddress() == server && d.senderPort() == serverPort) {
                const auto endpoint = mappedAddress(d.data(), binding);
                if (endpoint.isEmpty())
                    continue;
                if (!mapped.isEmpty() && endpoint != mapped)
                    dead = true;
                mapped = endpoint;
                deadline = now + 30000;
                nextProbe = now + 10000;
            }
        }
        if (paired ? now - lastSeen > 30000 : now >= deadline) {
            dead = true;
            return;
        }
        if (now >= nextProbe) {
            if (peerPort) {
                socket.writeDatagram("FL1P", peer, peerPort);
                nextProbe = now + (paired ? 8000 : 350);
            } else if (!server.isNull()) {
                if (binding.isEmpty() || !mapped.isEmpty()) {
                    binding = QByteArray(20, 0);
                    binding[1] = 1;
                    qToBigEndian(Cookie, binding.data() + 4);
                    randombytes_buf(binding.data() + 8, 12);
                }
                socket.writeDatagram(binding, server, serverPort);
                nextProbe = now + (mapped.isEmpty() ? interval : 10000);
                interval = qMin(interval * 2, 2000);
            }
        }
        if (outgoing.isEmpty())
            return;
        // Selective repeat with a bounded window, additive increase and timeout backoff.
        if (inFlight && now >= nextRetry) {
            window = qMax(1, window / 2);
            credit = 0;
            for (int i = 0; i < sent; ++i)
                if (!acked.testBit(i)) {
                    transmit(i);
                    break;
                }
            nextRetry = now + 600;
        }
        if (!inFlight)
            nextRetry = now + 350;
        while (sent < acked.size() && inFlight < window) {
            transmit(sent++);
            ++inFlight;
        }
    }
};

UdpPath::UdpPath() : link(std::make_shared<Link>()) {}
UdpPath::~UdpPath() = default;

bool UdpPath::discover(const QString &server)
{
    const QUrl url(u"stun://"_s + server, QUrl::StrictMode);
    if (link->clock.isValid() || !url.isValid() || url.host().isEmpty() || url.port(3478) <= 0
        || !url.path().isEmpty() || url.hasFragment() || url.hasQuery() || !url.userInfo().isEmpty()
        || !Ports::bindFling(link->socket))
        return false;
    link->clock.start();
    link->deadline = 6500;
    link->serverPort = url.port(3478);
    QHostInfo::lookupHost(url.host(), &link->socket, [weak = std::weak_ptr(link)](const QHostInfo &info) {
        if (const auto l = weak.lock()) {
            for (const auto &ip : info.addresses())
                if (ip.protocol() == QAbstractSocket::IPv4Protocol && !ip.isMulticast()
                    && ip != QHostAddress::Broadcast && ip != QHostAddress::AnyIPv4) {
                    l->server = ip;
                    return;
                }
            l->dead = true;
        }
    });
    return true;
}

quint16 UdpPath::localPort() const { return link->socket.localPort(); }
QString UdpPath::address() const { return link->mapped; }
bool UdpPath::failed() const { return link->dead; }
bool UdpPath::connected() const { return link->paired && !link->dead; }
bool UdpPath::pending() const { return !link->outgoing.isEmpty(); }
void UdpPath::step() { link->tick(); }

bool UdpPath::punch(const QHostAddress &peer, quint16 port)
{
    if (!port || peer.protocol() != QAbstractSocket::IPv4Protocol || link->peerPort
        || link->mapped.isEmpty() || link->dead)
        return false;
    link->peer = peer;
    link->peerPort = port;
    link->deadline = link->clock.elapsed() + 60000;
    link->nextProbe = 0;
    return true;
}

Endpoint UdpPath::transport()
{
    class Frames final : public ITransport {
        std::shared_ptr<Link> l;
    public:
        explicit Frames(std::shared_ptr<Link> value) : l(std::move(value)) {}
        bool writable() const override { return !l->dead && l->outgoing.isEmpty(); }
        bool disconnected() const override { return l->dead; }
        void close() override {} // The worker drains the last frame before releasing the socket.
        bool writeFrame(QByteArray frame) override
        {
            if (!writable() || frame.size() < 21 || frame.size() > MaxFrame)
                return false;
            l->acked = QBitArray((frame.size() + FragmentSize - 1) / FragmentSize);
            l->outgoing = std::move(frame);
            l->tick();
            return true;
        }
        QByteArray readFrame() override
        {
            return l->ready.isEmpty() || !writable() ? QByteArray{} : l->ready.dequeue();
        }
    };
    return connected() ? std::make_unique<Frames>(link) : nullptr;
}
}
