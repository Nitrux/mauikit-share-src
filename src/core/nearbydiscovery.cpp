#include "nearbypresence_p.h"
#include <QDateTime>
#include <QElapsedTimer>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QTimer>
#include <protocol/protocol.h>
#include "../ports_p.h"
#include <QUdpSocket>
#include <QtEndian>
#include <sodium.h>
#include <sys/socket.h>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
constexpr quint16 Port = 40822;
constexpr int TokenSize = 16;
constexpr int BodySize = 4 + TokenSize + 8;
constexpr int Stale = 15;
constexpr int BoxSize = crypto_box_MACBYTES + crypto_box_NONCEBYTES;
}

// Both users select a temporary ID before any pairing packets are processed.
// Commit before revealing either ephemeral key so neither side can choose
// its identity after learning the other side's contribution to the number.
struct NearbyPresence::Pairing {
    QByteArray target, ownKey, commitment, remoteCommitment, remoteKey;
    QByteArray encryptedId, transcript, proof, confirmation, salt, idCommitment, remoteIdCommitment;
    unsigned char secret[crypto_box_SECRETKEYBYTES]{};
    QString peer, number, name;
    QHostAddress address;
    qint64 deadline = 0;
    bool remoteConfirmed = false, saved = false;

    ~Pairing() { sodium_memzero(secret, sizeof secret); }
};

NearbyPresence::~NearbyPresence() = default;

static_assert(36 + BoxSize + 64 <= NearbyPresence::MaxPacket);

static QByteArray pairingHash(const QByteArray &data)
{
    QByteArray digest(32, Qt::Uninitialized);
    crypto_generichash(reinterpret_cast<unsigned char *>(digest.data()), digest.size(),
                       reinterpret_cast<const unsigned char *>(data.constData()), data.size(), nullptr, 0);
    return digest;
}

bool NearbyPresence::beginPairing(const QString &target, qint64 now)
{
    const auto key = QByteArray::fromHex(target.toLatin1());
    const auto it = entries.constFind(key);
    if (mode != Mode::EveryoneNearby || !remaining(now) || pairing || it == entries.cend()
        || !it->peer.isEmpty() || it->stamp <= now - Stale || identity.publicKey().size() != 32)
        return false;
    auto p = std::make_unique<Pairing>();
    p->target = key;
    p->address = it->address;
    p->deadline = now + 90;
    p->ownKey.resize(crypto_box_PUBLICKEYBYTES);
    crypto_box_keypair(reinterpret_cast<unsigned char *>(p->ownKey.data()), p->secret);
    p->salt.resize(32);
    randombytes_buf(p->salt.data(), p->salt.size());
    p->idCommitment = pairingHash("MFD2" + identity.publicKey() + p->salt);
    p->commitment = pairingHash("MFC2" + token + key + p->ownKey + p->idCommitment);
    pairing = std::move(p);
    return true;
}

QList<QByteArray> NearbyPresence::pairingPackets() const
{
    if (!pairing)
        return {};
    const auto &p = *pairing;
    QList<QByteArray> packets;
    const auto header = "MFQ" + token + p.target;
    const auto append = [&](char type, const QByteArray &data) {
        if (!data.isEmpty())
            packets.append(header + type + data);
    };
    if (p.remoteConfirmed) {
        append('A', p.confirmation);
        return packets;
    }
    append('C', p.commitment);
    if (!p.remoteCommitment.isEmpty())
        append('K', p.ownKey + p.idCommitment);
    append('I', p.encryptedId);
    append('P', p.proof);
    append('A', p.confirmation);
    return packets;
}

void NearbyPresence::receivePairing(const QByteArray &packet, const QHostAddress &source)
{
    if (!pairing || pairing->saved || source != pairing->address || packet.size() <= 36
        || !packet.startsWith("MFQ" + pairing->target + token))
        return;
    auto &p = *pairing;
    const auto data = packet.sliced(36);
    const auto bytes = [](const QByteArray &v) { return reinterpret_cast<const unsigned char *>(v.constData()); };
    const auto output = [](QByteArray &v) { return reinterpret_cast<unsigned char *>(v.data()); };
    switch (packet.at(35)) {
    case 'C':
        if (data.size() == 32 && p.remoteCommitment.isEmpty())
            p.remoteCommitment = data;
        break;
    case 'K': {
        if (data.size() != 64 || p.remoteCommitment.isEmpty()
            || !p.remoteKey.isEmpty() || data.first(32) == p.ownKey
            || pairingHash("MFC2" + p.target + token + data) != p.remoteCommitment)
            return;
        const auto pub = identity.publicKey() + p.salt;
        QByteArray box(BoxSize + pub.size(), Qt::Uninitialized);
        randombytes_buf(box.data(), crypto_box_NONCEBYTES);
        if (crypto_box_easy(output(box) + crypto_box_NONCEBYTES, bytes(pub), pub.size(),
                            bytes(box), bytes(data), p.secret) != 0)
            return;
        p.remoteKey = data.first(32);
        p.remoteIdCommitment = data.last(32);
        p.encryptedId = box;
        break;
    }
    case 'I': {
        if (data.size() != BoxSize + 64 || p.remoteKey.isEmpty() || !p.peer.isEmpty())
            return;
        QByteArray pub(64, Qt::Uninitialized);
        if (crypto_box_open_easy(output(pub), bytes(data) + crypto_box_NONCEBYTES,
                                 data.size() - crypto_box_NONCEBYTES, bytes(data), bytes(p.remoteKey), p.secret) != 0
            || pairingHash("MFD2" + pub) != p.remoteIdCommitment)
            return;
        pub.truncate(32);
        const auto id = QString::fromLatin1(pub.toHex());
        if (!identity.validPeer(id, u"Fling"_s) || identity.isFlingPaired(id))
            return;
        p.peer = id;
        const auto local = token + p.ownKey + identity.publicKey();
        const auto remote = p.target + p.remoteKey + pub;
        p.transcript = pairingHash("MFS2" + (token < p.target ? local + remote : remote + local));
        p.proof = identity.seal(p.peer, "MFV2" + token + p.transcript);
        break;
    }
    case 'P': {
        if (p.proof.isEmpty() || !p.number.isEmpty() || data.size() != BoxSize + 52
            || identity.open(p.peer, data) != "MFV2" + p.target + p.transcript)
            return;
        const auto value = qFromBigEndian<quint64>(p.transcript.constData()) % 1000000;
        p.number = QString::number(value).rightJustified(6, u'0');
        break;
    }
    case 'A':
        if (!p.peer.isEmpty() && !p.remoteConfirmed && data.size() == BoxSize + 52)
            p.remoteConfirmed = identity.open(p.peer, data) == "MFA2" + p.target + p.transcript;
        break;
    }
}

bool NearbyPresence::confirmPairing(const QString &name)
{
    if (!pairing || pairing->number.isEmpty() || !pairing->confirmation.isEmpty()
        || !identity.validPeer(pairing->peer, name))
        return false;
    pairing->name = name.trimmed();
    pairing->confirmation = identity.seal(pairing->peer, "MFA2" + token + pairing->transcript);
    return !pairing->confirmation.isEmpty();
}

void NearbyPresence::cancelPairing()
{
    if (pairing && !pairing->saved)
        pairing.reset();
}

QVariantMap NearbyPresence::pairingState() const
{
    if (!pairing || pairing->saved)
        return {};
    return {{u"target"_s, QString::fromLatin1(pairing->target.toHex())},
            {u"number"_s, pairing->number}, {u"confirmed"_s, !pairing->confirmation.isEmpty()}};
}

QString NearbyPresence::tickPairing(qint64 now)
{
    if (!pairing)
        return {};
    auto &p = *pairing;
    const auto it = entries.constFind(p.target);
    if (now >= p.deadline || !remaining(now) || it == entries.cend() || it->address != p.address
        || it->stamp <= now - Stale) {
        const bool pending = !p.saved;
        pairing.reset();
        return pending ? u"failed"_s : QString{};
    }
    if (!p.saved && p.remoteConfirmed && !p.confirmation.isEmpty()) {
        p.saved = true;
        p.deadline = now + 5; // Repeat the final confirmation across multicast loss.
        if (!identity.pairFling(p.peer, p.name)) {
            pairing.reset();
            return u"failed"_s;
        }
        return u"paired"_s;
    }
    return {};
}

NearbyPresence::NearbyPresence(DeviceIdentity &device, Mode visibility, qint64 now)
    : mode(visibility), identity(device), token(TokenSize, Qt::Uninitialized), started(now)
{
    randombytes_buf(token.data(), token.size());
}

int NearbyPresence::remaining(qint64 now) const
{
    if (mode != Mode::EveryoneNearby || now < started || now >= started + Lifetime)
        return 0;
    return int(started + Lifetime - now);
}

QString NearbyPresence::temporaryId() const
{
    return QString::fromLatin1(token.toHex());
}

QList<QByteArray> NearbyPresence::announcements(qint64 now) const
{
    QList<QByteArray> packets;
    if (mode == Mode::Hidden || (mode == Mode::EveryoneNearby && !remaining(now)))
        return packets;

    // Public advertisements carry only a per-session random identifier and time.
    QByteArray body = "MFN1" + token;
    body.resize(BodySize);
    qToBigEndian(now, body.data() + BodySize - 8);
    if (mode == Mode::EveryoneNearby)
        packets.append(body);
    body.append(identity.publicKey());
    for (const auto &value : identity.flingDevices()) {
        const auto box = identity.seal(value.toMap().value(u"id"_s).toString(), body);
        if (!box.isEmpty())
            packets.append("MFP1" + box);
    }
    return packets;
}

bool NearbyPresence::receive(const QByteArray &packet, const QHostAddress &address, qint64 now)
{
    if (mode == Mode::Hidden || (mode == Mode::EveryoneNearby && !remaining(now)))
        return false;
    QByteArray body;
    QString peer, name;
    if (packet.size() == BodySize && mode == Mode::EveryoneNearby) {
        body = packet;
    } else if (packet.size() == 4 + BoxSize + BodySize + crypto_box_PUBLICKEYBYTES
               && packet.startsWith("MFP1")) {
        const auto box = packet.sliced(4);
        for (const auto &value : identity.flingDevices()) {
            const auto device = value.toMap();
            const auto id = device.value(u"id"_s).toString();
            const auto plain = identity.open(id, box);
            if (plain.size() != BodySize + crypto_box_PUBLICKEYBYTES
                || plain.sliced(BodySize).toHex() != id.toLatin1())
                continue;
            body = plain.first(BodySize);
            peer = id;
            name = device.value(u"name"_s).toString();
            break;
        }
    }
    if (!body.startsWith("MFN1"))
        return false;
    const auto stamp = qFromBigEndian<qint64>(body.constData() + BodySize - 8);
    const auto key = body.sliced(4, TokenSize);
    if (stamp <= now - Stale || stamp > now + Stale || key == token)
        return false;

    auto it = entries.find(key);
    if (it != entries.end()) {
        // A public announcement must never replace a recognized device.
        if (!it->peer.isEmpty() && (peer != it->peer || stamp <= it->stamp))
            return false;
        if (peer == it->peer && address == it->address) {
            it->stamp = qMax(it->stamp, stamp);
            return false;
        }
    }
    if (!peer.isEmpty()) {
        for (auto other = entries.begin(); other != entries.end(); ++other) {
            if (other->peer == peer) {
                if (other->stamp >= stamp)
                    return false;
                entries.erase(other);
                break;
            }
        }
    } else if (it == entries.end() && entries.size() >= 64) {
        return false;
    }
    entries.insert(key, {peer, name, address, stamp});
    return true;
}

// The multicast envelope routes to temporary IDs. Only mutually paired
// devices exchange a code here. Public requests require manual code entry.
namespace {
constexpr int Envelope = 4 + 2 * TokenSize;
constexpr int RequestSize = 4 + 8 + 2;
static_assert(2 * Envelope + BoxSize + RequestSize + 14 <= NearbyPresence::MaxPacket);
bool validCode(const QString &code)
{
    return code.size() == 14 && normalizeCode(code, true) == code;
}
}

QByteArray NearbyPresence::request(const QString &target, const QString &expectedPeer,
                                   const QString &code, quint16 port, qint64 now) const
{
    const auto key = QByteArray::fromHex(target.toLatin1());
    const auto it = entries.constFind(key);
    if (it == entries.cend() || it->peer != expectedPeer || it->stamp <= now - Stale
        || (mode == Mode::EveryoneNearby && !remaining(now)) || !validCode(code)
        || port < Ports::Fling || port >= Ports::Fling + Ports::Count)
        return {};
    const QByteArray header = "MFR1" + key + token;
    QByteArray body("MFO1");
    body.resize(RequestSize);
    qToBigEndian(now, body.data() + 4);
    qToBigEndian(port, body.data() + 12);
    if (expectedPeer.isEmpty())
        return mode == Mode::EveryoneNearby ? header + body : QByteArray{};
    if (!identity.isFlingPaired(expectedPeer))
        return {};
    const auto box = identity.seal(expectedPeer, header + body + code.toLatin1());
    return box.isEmpty() ? QByteArray{} : header + box;
}

QVariantMap NearbyPresence::incoming(const QByteArray &packet, const QHostAddress &source, qint64 now)
{
    if (mode == Mode::Hidden || (mode == Mode::EveryoneNearby && !remaining(now))
        || packet.size() < Envelope + RequestSize || !packet.startsWith("MFR1")
        || packet.sliced(4, TokenSize) != token)
        return {};
    const auto from = packet.sliced(4 + TokenSize, TokenSize);
    auto it = entries.find(from);
    if (it == entries.end() || it->address != source || it->stamp <= now - Stale)
        return {};
    QByteArray body = packet.sliced(Envelope);
    QString code;
    if (it->peer.isEmpty()) {
        if (mode != Mode::EveryoneNearby || body.size() != RequestSize)
            return {};
    } else {
        if (!identity.isFlingPaired(it->peer))
            return {};
        const auto plain = identity.open(it->peer, body);
        if (plain.size() != Envelope + RequestSize + 14 || !plain.startsWith(packet.first(Envelope)))
            return {};
        body = plain.sliced(Envelope, RequestSize);
        code = QString::fromLatin1(plain.last(14));
        if (!validCode(code))
            return {};
    }
    const auto stamp = qFromBigEndian<qint64>(body.constData() + 4);
    const auto port = qFromBigEndian<quint16>(body.constData() + 12);
    if (!body.startsWith("MFO1") || stamp <= now - Stale || stamp > now + Stale
        || stamp <= it->lastRequest || port < Ports::Fling || port >= Ports::Fling + Ports::Count)
        return {};
    it->lastRequest = stamp;
    const auto format = source.protocol() == QAbstractSocket::IPv6Protocol ? u"[%1]:%2"_s : u"%1:%2"_s;
    return {{u"temporaryId"_s, QString::fromLatin1(from.toHex())}, {u"deviceId"_s, it->peer},
            {u"name"_s, it->name}, {u"code"_s, code}, {u"endpoint"_s, format.arg(source.toString()).arg(port)}};
}

bool NearbyPresence::expire(qint64 now)
{
    return entries.removeIf([&](auto it) {
        return it.value().stamp <= now - Stale || it.value().stamp > now + Stale
            || (!it.value().peer.isEmpty() && !identity.isFlingPaired(it.value().peer));
    }) != 0;
}

QVariantList NearbyPresence::devices() const
{
    QVariantList result;
    for (auto it = entries.cbegin(); it != entries.cend(); ++it) {
        result.append(QVariantMap{{u"temporaryId"_s, QString::fromLatin1(it.key().toHex())},
                                  {u"deviceId"_s, it->peer}, {u"name"_s, it->name},
                                  {u"paired"_s, !it->peer.isEmpty()}, {u"address"_s, it->address.toString()}});
    }
    return result;
}

struct NearbyDiscovery::Private
{
    QUdpSocket socket;
    QNetworkInterface network;
    QHostAddress local, group;
    int prefix = 0;
    QTimer poll;
    QElapsedTimer elapsed;
    int seconds = 0;
    qint64 nextSend = 0, nextPairing = 0;
    std::unique_ptr<NearbyPresence> presence;
    QMetaObject::Connection destroyed, changed;

    bool current() const
    {
        const auto nic = QNetworkInterface::interfaceFromIndex(network.index());
        const auto flags = nic.flags();
        if (!nic.isValid() || nic.name() != network.name() || !flags.testFlag(QNetworkInterface::IsUp)
            || !flags.testFlag(QNetworkInterface::IsRunning) || flags.testFlag(QNetworkInterface::IsLoopBack)
            || !flags.testFlag(QNetworkInterface::CanMulticast))
            return false;
        for (const auto &entry : nic.addressEntries())
            if (entry.ip() == local && entry.prefixLength() == prefix)
                return true;
        return false;
    }

    bool send(const QByteArray &bytes)
    {
        QNetworkDatagram datagram(bytes, group, Port);
        datagram.setInterfaceIndex(network.index());
        datagram.setSender(local, Port);
        datagram.setHopLimit(1);
        return socket.writeDatagram(datagram) == bytes.size();
    }

    qint64 nextPublicRequest = 0;
    quint64 generation = 0;

    bool announce(qint64 now)
    {
        nextSend = elapsed.elapsed() + 4000;
        for (const auto &bytes : presence->announcements(now)) {
            if (!send(bytes))
                return false;
        }
        return true;
    }
};

NearbyDiscovery::NearbyDiscovery(QObject *parent) : QObject(parent), d(std::make_unique<Private>())
{
    // Bound work per tick even on busy multicast networks.
    connect(&d->poll, &QTimer::timeout, this, [this] {
        const auto now = QDateTime::currentSecsSinceEpoch();
        const int seconds = d->presence->remaining(now);
        if (visibility() == EveryoneNearby && (!seconds || d->elapsed.hasExpired(NearbyPresence::Lifetime * 1000))) {
            stop();
            return;
        }
        if (!d->current()) {
            stop();
            Q_EMIT failed(u"network"_s);
            return;
        }
        if (d->elapsed.elapsed() >= d->nextSend && !d->announce(now)) {
            stop();
            Q_EMIT failed(u"discovery"_s);
            return;
        }
        const auto previousPairing = pairing();
        QVariantMap request;
        bool updated = d->presence->expire(now);
        for (int i = 0; i < 32 && d->socket.hasPendingDatagrams(); ++i) {
            const auto datagram = d->socket.receiveDatagram(NearbyPresence::MaxPacket + 1);
            auto source = datagram.senderAddress();
            if (datagram.interfaceIndex() != uint(d->network.index()) || datagram.senderPort() != Port
                || source.isNull() || source.isMulticast() || source.isLoopback()
                || source.protocol() != d->local.protocol() || !source.isInSubnet(d->local, d->prefix))
                continue;
            if (source.protocol() == QAbstractSocket::IPv6Protocol && source.isLinkLocal())
                source.setScopeId(d->network.name());
            if (datagram.data().startsWith("MFQ")) {
                d->presence->receivePairing(datagram.data(), source);
            } else if (datagram.data().startsWith("MFR1")) {
                auto offer = d->presence->incoming(datagram.data(), source, now);
                if (offer.isEmpty() || !request.isEmpty())
                    continue;
                if (offer.value(u"deviceId"_s).toString().isEmpty()) {
                    if (now < d->nextPublicRequest)
                        continue;
                    d->nextPublicRequest = now + Stale;
                }
                request = offer;
            } else {
                updated |= d->presence->receive(datagram.data(), source, now);
            }
        }
        const auto result = d->presence->tickPairing(now);
        if (!d->presence)
            return;
        if (d->elapsed.elapsed() >= d->nextPairing) {
            for (const auto &packet : d->presence->pairingPackets())
                d->send(packet);
            d->nextPairing = d->elapsed.elapsed() + 750;
        }
        if (pairing() != previousPairing)
            Q_EMIT pairingChanged();
        if (!result.isEmpty())
            Q_EMIT pairingFinished(result == u"paired");
        if (!request.isEmpty())
            Q_EMIT transferRequested(request);
        if (seconds != d->seconds) {
            d->seconds = seconds;
            Q_EMIT remainingSecondsChanged();
        }
        if (updated)
            Q_EMIT devicesChanged();
    });
}

NearbyDiscovery::~NearbyDiscovery() = default;
NearbyDiscovery::Visibility NearbyDiscovery::visibility() const { return d->presence ? d->presence->mode : Hidden; }
QVariantList NearbyDiscovery::devices() const { return d->presence ? d->presence->devices() : QVariantList{}; }
QString NearbyDiscovery::temporaryId() const { return d->presence ? d->presence->temporaryId() : QString{}; }
int NearbyDiscovery::remainingSeconds() const { return d->seconds; }

bool NearbyDiscovery::start(DeviceIdentity *identity, const QString &interfaceName,
                            const QString &address, int prefix, Visibility mode)
{
    stop();
    if (mode == Hidden)
        return true;
    if (!identity || identity->deviceId().isEmpty() || identity->thread() != thread()) {
        Q_EMIT failed(u"identity"_s);
        return false;
    }
    d->network = QNetworkInterface::interfaceFromName(interfaceName);
    d->local = QHostAddress(address);
    d->prefix = prefix;
    const bool ipv6 = d->local.protocol() == QAbstractSocket::IPv6Protocol;
    if ((mode != MyDevices && mode != EveryoneNearby) || interfaceName.isEmpty()
        || d->local.isNull() || prefix < (ipv6 ? 64 : 8) || prefix > (ipv6 ? 128 : 32) || !d->current()) {
        Q_EMIT failed(u"network"_s);
        return false;
    }
    d->group = QHostAddress(ipv6 ? u"ff02::4d53:46"_s : u"239.255.77.85"_s);
    const auto name = interfaceName.toLocal8Bit();
    if (!d->socket.bind(d->group, Port, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)
        || setsockopt(int(d->socket.socketDescriptor()), SOL_SOCKET, SO_BINDTODEVICE,
                      name.constData(), name.size() + 1) != 0
        || !d->socket.joinMulticastGroup(d->group, d->network)) {
        d->socket.close();
        Q_EMIT failed(u"discovery"_s);
        return false;
    }
    d->socket.setMulticastInterface(d->network);
    d->elapsed.start();
    const auto now = QDateTime::currentSecsSinceEpoch();
    d->presence = std::make_unique<NearbyPresence>(*identity, mode, now);
    if (!d->announce(now)) {
        d->socket.close();
        d->presence.reset();
        Q_EMIT failed(u"discovery"_s);
        return false;
    }
    d->destroyed = connect(identity, &QObject::destroyed, this, &NearbyDiscovery::stop);
    d->changed = connect(identity, &DeviceIdentity::flingDevicesChanged, this, [this] {
        d->nextSend = 0;
        if (d->presence->expire(QDateTime::currentSecsSinceEpoch()))
            Q_EMIT devicesChanged();
    });
    d->seconds = d->presence->remaining(now);
    d->poll.start(250);
    Q_EMIT visibilityChanged();
    Q_EMIT remainingSecondsChanged();
    return true;
}

QVariantMap NearbyDiscovery::pairing() const
{
    return d->presence ? d->presence->pairingState() : QVariantMap{};
}

bool NearbyDiscovery::beginPairing(const QString &target)
{
    if (!d->presence || !d->current() || !d->presence->beginPairing(target, QDateTime::currentSecsSinceEpoch()))
        return false;
    d->nextPairing = 0;
    Q_EMIT pairingChanged();
    return true;
}

bool NearbyDiscovery::confirmPairing(const QString &name)
{
    if (!d->presence || !d->current() || !d->presence->confirmPairing(name))
        return false;
    for (const auto &packet : d->presence->pairingPackets())
        d->send(packet);
    d->nextPairing = 0;
    Q_EMIT pairingChanged();
    return true;
}

void NearbyDiscovery::cancelPairing()
{
    if (pairing().isEmpty())
        return;
    d->presence->cancelPairing();
    Q_EMIT pairingChanged();
}

bool NearbyDiscovery::requestTransfer(const QString &target, const QString &expectedPeer,
                                      const QString &code, const QStringList &endpoints)
{
    if (!d->presence || !d->current())
        return false;
    const auto now = QDateTime::currentSecsSinceEpoch();
    const auto port = endpoints.value(0).section(u':', -1).toUShort();
    const auto packet = d->presence->request(target, expectedPeer, code, port, now);
    // Refresh our presence before the request in case the peer just started.
    if (packet.isEmpty() || !d->announce(now) || !d->send(packet))
        return false;
    const auto generation = ++d->generation;
    for (int delay : {600, 1600}) {
        QTimer::singleShot(delay, this, [this, packet, target, expectedPeer, generation, now] {
            const auto time = QDateTime::currentSecsSinceEpoch();
            if (generation != d->generation || !d->presence || time < now || time >= now + Stale
                || !d->current() || (visibility() == EveryoneNearby && !d->presence->remaining(time)))
                return;
            for (const auto &entry : devices()) {
                const auto peer = entry.toMap();
                if (peer.value(u"temporaryId"_s).toString() == target
                    && peer.value(u"deviceId"_s).toString() == expectedPeer) {
                    d->send(packet);
                    break;
                }
            }
        });
    }
    return true;
}

void NearbyDiscovery::stop()
{
    if (!d->presence)
        return;
    cancelPairing();
    ++d->generation;
    disconnect(d->destroyed);
    disconnect(d->changed);
    d->poll.stop();
    d->socket.close();
    d->presence.reset();
    d->seconds = 0;
    Q_EMIT visibilityChanged();
    Q_EMIT remainingSecondsChanged();
    Q_EMIT devicesChanged();
}
}
