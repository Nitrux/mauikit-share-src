#include "udp_p.h"
#include "../../ports_p.h"
#include <protocol/protocol.h>
#include <QBitArray>
#include <QElapsedTimer>
#include <QHostInfo>
#include <QNetworkDatagram>
#include <QHash>
#include <deque>
#include <vector>
#include <QUdpSocket>
#include <QUrl>
#include <QtEndian>
#include <sodium.h>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
constexpr int FragmentSize = 1152;
constexpr int Header = 14;
constexpr int FrameWindow = 4;
constexpr int MaxFlight = 512;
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
    QByteArray binding;
    QString mapped;
    bool dead = false, paired = false, pipeline = false;
    qint64 deadline = 0, nextProbe = 0, lastSeen = 0;
    int interval = 500;
    quint32 tx = 1, rx = 1;
    int window = 4, inFlight = 0, credit = 0, threshold = MaxFlight;
    qint64 rtt = 0, variation = 0, nextReduction = 0;
    qint64 minRtt = 0, sampleStart = 0;
    int delivered = 0, flightLimit = MaxFlight;
    struct Fragment {
        qint64 sentAt = 0;
        int retries = 0;
        bool acknowledged = false;
    };
    struct Outgoing {
        quint32 id;
        QByteArray data;
        std::vector<Fragment> fragments;
        int sent = 0, acknowledged = 0;
    };
    struct Incoming {
        QByteArray data;
        QBitArray received;
        int missing = 0;
    };
    std::deque<Outgoing> outgoing;
    QHash<quint32, Incoming> incoming;

    void transmit(Outgoing &frame, int index, qint64 now)
    {
        QByteArray packet("FL1D", 4);
        packet.resize(Header);
        qToBigEndian(frame.id, packet.data() + 4);
        qToBigEndian<quint16>(index, packet.data() + 8);
        qToBigEndian<quint32>(frame.data.size(), packet.data() + 10);
        packet.append(frame.data.constData() + index * FragmentSize,
                      qMin<qsizetype>(FragmentSize, frame.data.size() - index * FragmentSize));
        socket.writeDatagram(packet, peer, peerPort);
        frame.fragments[index].sentAt = now;
    }

    void acknowledge(quint32 id, int index, qint64 now)
    {
        if (outgoing.empty())
            return;
        const quint32 offset = id - outgoing.front().id;
        if (offset >= outgoing.size())
            return;
        auto &frame = outgoing[offset];
        if (index >= frame.sent || frame.fragments[index].acknowledged)
            return;
        auto &fragment = frame.fragments[index];
        fragment.acknowledged = true;
        ++frame.acknowledged;
        --inFlight;
        lastSeen = now;
        // An ACK after retransmission cannot identify which send it timed.
        if (!fragment.retries) {
            const auto sample = qMax<qint64>(1, now - fragment.sentAt);
            variation = rtt ? (3 * variation + qAbs(rtt - sample)) / 4 : sample / 2;
            rtt = rtt ? (7 * rtt + sample) / 8 : sample;
            minRtt = minRtt ? qMin(minRtt, sample) : sample;
            // Estimate the bandwidth-delay product from sustained ACK delivery.
            // Allow headroom to probe for more capacity without filling long queues.
            if (frame.data.size() > FragmentSize) {
                if (!delivered)
                    sampleStart = now;
                ++delivered;
                const auto elapsed = now - sampleStart;
                if (elapsed >= qMax<qint64>(50, rtt)) {
                    flightLimit = int(qBound(qint64{32}, 2 * delivered * minRtt / elapsed, qint64{MaxFlight}));
                    window = qMin(window, flightLimit);
                    delivered = 0;
                }
            }
            // ACK-clocked slow start, then one extra fragment per window delivered.
            if (window < threshold || ++credit >= window) {
                window = qMin(flightLimit, window + 1);
                credit = 0;
            }
        }
        while (!outgoing.empty() && outgoing.front().acknowledged == int(outgoing.front().fragments.size()))
            outgoing.pop_front();
    }

    void receive(const QByteArray &packet, qint64 now)
    {
        if (packet == "FL1P" || packet == "FL1R") {
            if (packet == "FL1P")
                socket.writeDatagram("FL1R", peer, peerPort);
            // Old peers ignore this capability and keep single-frame delivery.
            if (!paired || packet == "FL1P")
                socket.writeDatagram("FL1W", peer, peerPort);
            if (!paired)
                nextProbe = now + 8000;
            paired = true;
            lastSeen = now;
            return;
        }
        if (packet == "FL1W") {
            pipeline = true;
            return;
        }
        if (!paired || packet.size() < 10)
            return;
        const auto id = qFromBigEndian<quint32>(packet.constData() + 4);
        const int index = qFromBigEndian<quint16>(packet.constData() + 8);
        if (packet.startsWith("FL1A") && packet.size() == 10) {
            acknowledge(id, index, now);
            return;
        }
        if (!packet.startsWith("FL1D") || packet.size() <= Header)
            return;
        // Re-ACK recently delivered frames if their final ACK was lost.
        if (id - rx >= FrameWindow && rx - id > FrameWindow)
            return;
        const auto size = qFromBigEndian<quint32>(packet.constData() + 10);
        const int offset = index * FragmentSize;
        if (size < 21 || size > MaxFrame || offset >= int(size)
            || packet.size() - Header != qMin(FragmentSize, int(size) - offset))
            return;
        if (id - rx < FrameWindow) {
            auto &frame = incoming[id];
            if (frame.data.isEmpty()) {
                frame.data.resize(size);
                frame.missing = (size + FragmentSize - 1) / FragmentSize;
                frame.received.resize(frame.missing);
            }
            if (frame.data.size() != size)
                return;
            if (!frame.received.testBit(index)) {
                frame.data.replace(offset, packet.size() - Header, packet.constData() + Header, packet.size() - Header);
                frame.received.setBit(index);
                if (--frame.missing == 0 && qFromBigEndian<quint32>(frame.data.constData()) != size - 4) {
                    dead = true;
                    return;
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
        if (outgoing.empty())
            return;
        const qint64 timeout = rtt ? qBound(qint64{80}, rtt + 4 * variation, qint64{2000}) : 350;
        int budget = 64;
        for (auto &frame : outgoing) {
            for (int i = 0; i < frame.sent; ++i) {
                auto &part = frame.fragments[i];
                if (part.acknowledged || now - part.sentAt < qMin<qint64>(4000, timeout << qMin(4, part.retries)))
                    continue;
                // Reduce once per loss episode, not once per missing fragment.
                if (now >= nextReduction) {
                    threshold = window = qMax(2, window / 2);
                    nextReduction = now + timeout;
                    credit = 0;
                }
                ++part.retries;
                transmit(frame, i, now);
                if (!--budget)
                    return;
            }
            while (frame.sent < int(frame.fragments.size()) && inFlight < window) {
                transmit(frame, frame.sent++, now);
                ++inFlight;
                if (!--budget)
                    return;
            }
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
    link->socket.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, FrameWindow * MaxFrame);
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
bool UdpPath::pending() const { return !link->outgoing.empty(); }
QUdpSocket *UdpPath::socket() const { return &link->socket; }
qint64 UdpPath::roundTripMs() const { return link->rtt; }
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
        bool writable() const override { return !l->dead && l->outgoing.size() < (l->pipeline ? FrameWindow : 1u); }
        bool disconnected() const override { return l->dead; }
        void close() override {} // The worker drains the last frame before releasing the socket.
        bool writeFrame(QByteArray frame) override
        {
            if (!writable() || frame.size() < 21 || frame.size() > MaxFrame)
                return false;
            const auto count = (frame.size() + FragmentSize - 1) / FragmentSize;
            l->outgoing.push_back({l->tx++, std::move(frame), std::vector<Link::Fragment>(count)});
            l->tick();
            return true;
        }
        QByteArray readFrame() override
        {
            const auto it = l->incoming.constFind(l->rx);
            // A peer abort must be readable even with a full outbound window.
            if (it == l->incoming.cend() || it->missing || l->dead)
                return {};
            return l->incoming.take(l->rx++).data;
        }
    };
    return connected() ? std::make_unique<Frames>(link) : nullptr;
}
}
