#include "online.h"
#include "relay_p.h"
#include "tcptransport.h"
#include <lan/lansession.h>
#include <protocol/protocol.h>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkInterface>
#include <QTcpServer>
#include <QTcpSocket>
#include <sodium.h>
#include <cstring>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
QByteArray compact(const QJsonObject &object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

bool localAddress(const QHostAddress &ip, bool allowLoopback)
{
    if (ip.isLoopback())
        return allowLoopback;
    if (ip.isNull() || ip.isMulticast() || ip == QHostAddress::Broadcast || ip == QHostAddress::AnyIPv4
        || ip == QHostAddress::AnyIPv6 || ip.isLinkLocal())
        return false;
    const auto interfaces = QNetworkInterface::allInterfaces();
    for (const auto &nic : interfaces) {
        if (!nic.flags().testFlag(QNetworkInterface::IsUp) || nic.flags().testFlag(QNetworkInterface::IsLoopBack))
            continue;
        for (const auto &entry : nic.addressEntries())
            if (entry.prefixLength() > 0 && ip.isInSubnet(entry.ip(), entry.prefixLength()))
                return true;
    }
    return false;
}
}

struct OnlineSession::Private {
    Options options;
    State phase = State::Idle;
    Route path = Route::None;
    Role role = Role::Sender;
    QString pairing, failure;
    QElapsedTimer clock;
    QWebSocket signal;
    QQueue<QJsonObject> inbox;
    bool opened = false, lost = false, invalid = false, gotPeer = false, shortSweep = false;
    std::unique_ptr<PakeSession> pake;
    std::unique_ptr<AeadChannel> channel;
    std::unique_ptr<LanSession> lan;
    std::unique_ptr<Relay> relay;
    std::unique_ptr<TransferStateMachine> transfer;
    QTcpServer listener;
    std::unique_ptr<QTcpSocket> socket;
    QList<QHostAddress> candidates;
    quint16 port = 0;
    QByteArray proof;
    bool sentProof = false;
    qint64 attemptDeadline = 0;
    unsigned char token[32]{};

    explicit Private(Options config) : options(std::move(config))
    {
        signal.setMaxAllowedIncomingFrameSize(4096);
        signal.setMaxAllowedIncomingMessageSize(4096);
        QObject::connect(&signal, &QWebSocket::connected, &signal, [this] { opened = true; });
        QObject::connect(&signal, &QWebSocket::disconnected, &signal, [this] { lost = true; });
        QObject::connect(&signal, &QWebSocket::binaryMessageReceived, &signal, [this] { invalid = true; });
        QObject::connect(&signal, &QWebSocket::textMessageReceived, &signal, [this](const QString &text) {
            const auto bytes = text.toUtf8();
            const auto object = QJsonDocument::fromJson(bytes).object();
            if (bytes.size() > 4096 || object.isEmpty() || inbox.size() >= 16) {
                invalid = true;
                return;
            }
            for (const auto &value : object)
                if (value.isObject() || value.isArray()) {
                    invalid = true;
                    return;
                }
            inbox.enqueue(object);
        });
    }

    ~Private()
    {
        QObject::disconnect(&signal, nullptr, &signal, nullptr);
        clear();
    }

    void clear()
    {
        sodium_memzero(token, sizeof token);
        if (!proof.isEmpty())
            sodium_memzero(proof.data(), proof.size());
        proof.clear();
        if (!pairing.isEmpty())
            sodium_memzero(pairing.data(), pairing.size() * sizeof(QChar));
        pairing.clear();
        pake.reset();
        channel.reset();
        socket.reset();
        listener.close();
        signal.close();
    }

    bool fail(const QString &reason = u"bad_frame"_s)
    {
        failure = reason;
        phase = State::Failed;
        clear();
        relay.reset();
        lan.reset();
        transfer.reset();
        return false;
    }

    QUrl url(const QString &path) const
    {
        auto result = options.server;
        result.setPath(path);
        return result;
    }

    bool start()
    {
        const auto &base = options.server;
        if (sodium_init() < 0 || !base.isValid() || base.host().isEmpty() || !base.userInfo().isEmpty()
            || base.hasQuery() || base.hasFragment()
            || (base.scheme() != u"wss" && !(base.scheme() == u"ws" && options.allowLoopbackWs
                                              && QHostAddress(base.host()).isLoopback())))
            return fail(u"invalid_server"_s);
        phase = State::Signaling;
        clock.start();
        signal.open(url(u"/v1/signal"_s));
        return true;
    }

    bool send(const QString &type, QJsonObject fields = {})
    {
        fields.insert(u"t"_s, type);
        const auto bytes = compact(fields);
        return bytes.size() <= 4096 && signal.isValid()
            && signal.sendTextMessage(QString::fromUtf8(bytes)) == bytes.size();
    }

    bool message(const QByteArray &bytes)
    {
        return !bytes.isEmpty() && send(u"msg"_s, {{u"d"_s, QString::fromLatin1(bytes.toBase64())}});
    }

    void offline(bool brief)
    {
        signal.abort();
        inbox.clear();
        if (role == Role::Sender)
            clear();
        shortSweep = brief;
        lan = std::make_unique<LanSession>(options.discoveryPort);
        if (!(role == Role::Sender ? lan->listen({}, options.lanPort) : lan->join(pairing))) {
            fail(brief ? u"room_unavailable"_s : u"signal_unavailable"_s);
            return;
        }
        phase = State::Offline;
        path = Route::Offline;
        clock.restart();
    }

    void beginHandshake()
    {
        pake = std::make_unique<PakeSession>(role, Mode::Online, pairing);
        if (pake->failed() || !message(QByteArray(1, 0x10) + pake->publicElement())) {
            fail();
            return;
        }
        phase = State::Handshake;
        clock.restart();
    }

    void authFailed()
    {
        send(u"fail"_s, {{u"code"_s, u"auth_failed"_s}});
        fail(u"auth_failed"_s);
    }

    QByteArray hints()
    {
        QJsonArray addresses;
        if (options.tryDirect) {
            listener.setMaxPendingConnections(2);
            if (listener.listen(QHostAddress::Any, options.lanPort)) {
                port = listener.serverPort();
                const auto all = QNetworkInterface::allAddresses();
                for (const auto &ip : all)
                    if (addresses.size() < 12 && localAddress(ip, options.allowLoopbackWs))
                        addresses.append(ip.toString());
            }
        }
        proof.resize(64);
        randombytes_buf(proof.data(), 64);
        return channel->encrypt(compact({{u"addresses"_s, addresses}, {u"port"_s, int(port)},
                                          {u"proof"_s, QString::fromLatin1(proof.toBase64())}}));
    }

    bool readHints(const QByteArray &bytes)
    {
        const auto object = QJsonDocument::fromJson(channel->decrypt(bytes)).object();
        const auto addresses = object.value(u"addresses"_s);
        const int number = object.value(u"port"_s).toInt(-1);
        proof = QByteArray::fromBase64(object.value(u"proof"_s).toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        if (proof.size() != 64 || !addresses.isArray() || addresses.toArray().size() > 12
            || number < 0 || number > 65535 || (!number && !addresses.toArray().isEmpty()))
            return false;
        port = quint16(number);
        for (const auto &value : addresses.toArray()) {
            const QHostAddress ip(value.toString());
            if (options.tryDirect && localAddress(ip, options.allowLoopbackWs))
                candidates.append(ip);
        }
        return true;
    }

    void handshake(const QByteArray &bytes)
    {
        if (!gotPeer) {
            if (bytes.size() != 33 || bytes.front() != 0x10 || !pake->acceptPeer(bytes.mid(1))) {
                authFailed();
                return;
            }
            gotPeer = true;
            if (role == Role::Receiver) {
                const auto mac = pake->confirmation();
                if (mac.size() != 32 || !message(QByteArray(1, 0x11) + mac))
                    authFailed();
            }
            return;
        }
        if (bytes.size() < 33 || bytes.front() != 0x11 || (role == Role::Sender && bytes.size() != 33)
            || !pake->verify(bytes.mid(1, 32))) {
            authFailed();
            return;
        }
        const auto mac = role == Role::Sender ? pake->confirmation() : QByteArray{};
        if (!pake->copyRelayToken(token) || !(channel = pake->takeChannel())) {
            authFailed();
            return;
        }
        pake.reset();
        if (role == Role::Sender) {
            const auto encrypted = hints();
            if (mac.size() != 32 || encrypted.isEmpty() || !message(QByteArray(1, 0x11) + mac + encrypted)) {
                fail();
                return;
            }
        } else if (!readHints(bytes.mid(33))) {
            fail();
            return;
        }
        phase = State::Probing;
        clock.restart();
    }

    void complete(Endpoint endpoint, Route selected)
    {
        if (!endpoint) {
            fail(u"peer_gone"_s);
            return;
        }
        transfer = std::make_unique<TransferStateMachine>(role, std::move(endpoint), std::move(channel));
        path = selected;
        phase = State::Ready;
        clear();
    }

    void openRelay()
    {
        socket.reset();
        listener.close();
        QByteArray intro(33, Qt::Uninitialized);
        intro[0] = role == Role::Sender ? 1 : 2;
        std::memcpy(intro.data() + 1, token, 32);
        sodium_memzero(token, sizeof token);
        relay = std::make_unique<Relay>();
        relay->open(url(u"/v1/relay"_s), std::move(intro));
        phase = State::RelayIntro;
        clock.restart();
    }

    void probe()
    {
        const bool sender = role == Role::Sender;
        if (sender && (clock.elapsed() >= 1000 || !listener.isListening())) {
            socket.reset();
            listener.close();
            const auto hash = QCryptographicHash::hash(QByteArray::fromRawData(reinterpret_cast<const char *>(token), 32),
                                                       QCryptographicHash::Sha256);
            if (!send(u"relay_auth"_s, {{u"h"_s, QString::fromLatin1(hash.toBase64(
                         QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals))}})) {
                fail();
                return;
            }
            phase = State::RelayAuth;
            clock.restart();
            return;
        }
        if (socket && (socket->state() == QAbstractSocket::UnconnectedState
                       || (clock.elapsed() >= attemptDeadline && !sentProof && socket->bytesAvailable() < 32)))
            socket.reset();
        if (!socket) {
            sentProof = false;
            attemptDeadline = clock.elapsed() + 250;
            if (sender && listener.hasPendingConnections()) {
                socket.reset(listener.nextPendingConnection());
                socket->setParent(nullptr);
                socket->setReadBufferSize(64);
            } else if (!sender && !candidates.isEmpty() && clock.elapsed() < 1000) {
                socket = std::make_unique<QTcpSocket>();
                socket->setReadBufferSize(64);
                socket->connectToHost(candidates.takeFirst(), port);
            }
        }
        if (!socket || socket->state() != QAbstractSocket::ConnectedState)
            return;
        // Independent one-time challenges bind TCP to the encrypted signaling exchange.
        if (!sender && !sentProof) {
            sentProof = socket->write(proof.constData(), 32) == 32;
            if (!sentProof)
                socket.reset();
            return;
        }
        if (socket->bytesAvailable() < 32)
            return;
        const auto received = socket->read(32);
        if (received.size() != 32 || sodium_memcmp(received.constData(), proof.constData() + (sender ? 0 : 32), 32)) {
            socket.reset();
            return;
        }
        if (sender) {
            if (socket->write(proof.constData() + 32, 32) != 32) {
                fail();
                return;
            }
            socket->flush();
            send(u"done"_s);
        }
        complete(tcpTransport(std::move(socket)), Route::Direct);
    }

    void process(const QJsonObject &object)
    {
        const auto type = object.value(u"t"_s).toString();
        if (type == u"err") {
            const auto error = object.value(u"code"_s).toString();
            if (error == u"room_unavailable" && role == Role::Receiver && phase == State::Signaling)
                offline(true);
            else if (error == u"room_unavailable" || error == u"rate_limited" || error == u"server_busy"
                     || error == u"expired" || error == u"bad_frame" || error == u"peer_gone"
                     || error == u"auth_failed")
                fail(error);
            else
                fail(u"bad_frame"_s);
            return;
        }
        if (phase == State::Signaling && role == Role::Sender && type == u"created") {
            const auto room = object.value(u"room"_s).toString();
            const auto word = [] { return words().at(randombytes_uniform(1024)); };
            pairing = room + u'-' + word() + u'-' + word();
            if (room != QString::number(room.toUInt()) || !normalizeCode(pairing, false)) {
                fail();
                return;
            }
            phase = State::Waiting;
            clock.restart();
            return;
        }
        if ((phase == State::Waiting && type == u"peer_joined")
            || (phase == State::Signaling && role == Role::Receiver && type == u"joined")) {
            beginHandshake();
            return;
        }
        if (phase == State::RelayAuth && type == u"relay_ok") {
            if (!message(channel->encrypt("use_relay"))) {
                fail();
                return;
            }
            openRelay();
            return;
        }
        if (type == u"msg") {
            const auto bytes = QByteArray::fromBase64(object.value(u"d"_s).toString().toLatin1(),
                                                      QByteArray::AbortOnBase64DecodingErrors);
            if (phase == State::Handshake) {
                handshake(bytes);
                return;
            }
            if (phase == State::Probing && role == Role::Receiver && channel->decrypt(bytes) == "use_relay") {
                openRelay();
                return;
            }
        }
        fail();
    }

    void advance()
    {
        if (phase == State::Offline) {
            lan->step();
            const auto status = lan->state();
            if (status == LanSession::State::Ready) {
                transfer = lan->takeTransfer();
                phase = State::Ready;
                clear();
            } else if (status == LanSession::State::Failed || status == LanSession::State::Collision
                       || (shortSweep && status == LanSession::State::Discovering && clock.elapsed() >= 1000))
                fail(shortSweep ? u"room_unavailable"_s : u"offline_failed"_s);
            return;
        }
        if (phase == State::RelayIntro) {
            if (!relay->error().isEmpty())
                fail(relay->error());
            else if (relay->ready())
                complete(std::move(relay), Route::Relay);
            else if (clock.elapsed() >= 30000)
                fail(u"peer_timeout"_s);
            return;
        }
        if (phase == State::Idle || phase == State::Ready || phase == State::Taken
            || phase == State::Failed || phase == State::Cancelled)
            return;
        if (invalid) {
            fail();
            return;
        }
        if (opened) {
            opened = false;
            const bool ok = role == Role::Sender ? send(u"create"_s, {{u"v"_s, 1}})
                : send(u"join"_s, {{u"v"_s, 1}, {u"room"_s, pairing.section(u'-', 0, 0)}});
            if (!ok)
                lost = true;
        }
        if (!inbox.isEmpty()) {
            process(inbox.dequeue());
            return;
        }
        if ((phase == State::Signaling && (lost || clock.elapsed() >= 2500))
            || (phase == State::Waiting && lost)) {
            offline(false);
            return;
        }
        if (phase == State::Probing) {
            probe();
            if (phase != State::Probing)
                return;
        }
        if ((lost && !(phase == State::Probing && role == Role::Receiver))
            || clock.elapsed() >= (phase == State::Waiting ? 180000 : 10000))
            fail(u"peer_gone"_s);
    }
};

OnlineSession::OnlineSession(Options options) : d(std::make_unique<Private>(std::move(options))) {}
OnlineSession::~OnlineSession() = default;
bool OnlineSession::create() { return d->phase == State::Idle && d->start(); }
bool OnlineSession::join(const QString &code)
{
    if (d->phase != State::Idle)
        return false;
    const auto normalized = normalizeCode(code, false);
    if (!normalized)
        return d->fail(u"invalid_code"_s);
    d->pairing = *normalized;
    d->role = Role::Receiver;
    return d->start();
}
void OnlineSession::step() { d->advance(); }
void OnlineSession::cancel()
{
    if (d->phase != State::Taken && d->phase != State::Failed) {
        d->clear();
        d->relay.reset();
        d->lan.reset();
        d->transfer.reset();
        d->phase = State::Cancelled;
    }
}
OnlineSession::State OnlineSession::state() const { return d->phase; }
OnlineSession::Route OnlineSession::route() const { return d->path; }
QString OnlineSession::error() const { return d->failure; }
QString OnlineSession::code() const { return d->lan ? d->lan->code() : d->pairing; }
QStringList OnlineSession::localEndpoints() const { return d->lan ? d->lan->localEndpoints() : QStringList{}; }
std::unique_ptr<TransferStateMachine> OnlineSession::takeTransfer()
{
    if (d->phase != State::Ready)
        return {};
    d->phase = State::Taken;
    return std::move(d->transfer);
}
}
