#include "syncsession.h"
#include "storagesession.h"

#include <QCborMap>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <utility>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
constexpr int MaxData = 512 * 1024;
constexpr int MaxFrame = 1024 * 1024;
constexpr int MaxChannels = 8;
constexpr int MaxCache = 10 * MaxFrame;
const auto tabsKey = u"tabs"_s;

bool validChannel(const QString &key)
{
    static const QRegularExpression channel(u"\\A[a-z][a-z0-9_-]{0,47}\\z"_s);
    return channel.match(key).hasMatch();
}

bool validTab(const QString &text)
{
    if (text.size() > 8192 || text.contains(QChar::Null))
        return false;
    const QUrl url(text, QUrl::StrictMode);
    return url.isValid() && !url.host().isEmpty() && url.userInfo().isEmpty()
        && (url.scheme() == u"https" || url.scheme() == u"http");
}

bool decodeTabs(const QByteArray &data, QStringList &tabs)
{
    const auto doc = QJsonDocument::fromJson(data);
    if (!doc.isArray() || doc.array().size() > 200)
        return false;
    for (const auto &value : doc.array()) {
        const auto url = value.toString();
        if (!validTab(url))
            return false;
        tabs.append(url);
    }
    return true;
}
}

struct SyncSession::Private {
    SyncSession *q;
    StorageSession *storage;
    DeviceIdentity *identity;
    QSslSocket socket;
    QTimer retry, deadline, heartbeat;
    QString host, token;
    int port = 0, delay = 1000;
    bool ready = false;
    QStringList peers, online;
    QList<QPair<QString, QString>> pending;

    Private(SyncSession *owner, StorageSession *session)
        : q(owner), storage(session), identity(session->deviceIdentity())
    {
        socket.setReadBufferSize(MaxFrame + 1);
        retry.setSingleShot(true);
        deadline.setSingleShot(true);
        QObject::connect(&retry, &QTimer::timeout, q, [this] { dial(); });
        QObject::connect(&deadline, &QTimer::timeout, q, [this] { failed(); });
        QObject::connect(&heartbeat, &QTimer::timeout, q, [this] { send({{u"op"_s, u"ping"_s}}); });
        QObject::connect(&socket, &QSslSocket::encrypted, q, [this] {
            send({{u"op"_s, u"hello"_s}, {u"id"_s, identity->deviceId()}, {u"token"_s, token},
                  {u"peers"_s, QJsonArray::fromStringList(peers)}});
        });
        QObject::connect(&socket, &QSslSocket::disconnected, q, [this] { failed(); });
        QObject::connect(&socket, &QSslSocket::errorOccurred, q, [this] { failed(); });
        QObject::connect(&socket, &QSslSocket::bytesWritten, q, [this] { pump(); }, Qt::QueuedConnection);
        QObject::connect(&socket, &QSslSocket::encryptedBytesWritten, q, [this] { pump(); }, Qt::QueuedConnection);
        QObject::connect(&socket, &QSslSocket::readyRead, q, [this] {
            while (socket.canReadLine()) {
                const auto line = socket.readLine(MaxFrame + 1);
                if (!line.endsWith('\n') || !handle(QJsonDocument::fromJson(line).object())) {
                    failed();
                    return;
                }
                if (!q->enabled() || retry.isActive())
                    return;
                deadline.start(75000);
            }
            if (socket.bytesAvailable() >= MaxFrame)
                failed();
        });
    }

    bool trusted(const QString &id) const
    {
        if (id.size() != 64 || QByteArray::fromHex(id.toLatin1()).toHex() != id.toLatin1())
            return false;
        for (const auto &device : storage->devices())
            if (device.toMap().value(u"id"_s).toString() == id)
                return true;
        return false;
    }

    QString path(const QString &id) const
    {
        return identity->directory() + u"/sync-"_s + id + u".box"_s;
    }

    bool load(const QString &id, QCborMap &state) const
    {
        if (!trusted(id))
            return false;
        QFile file(path(id));
        if (!file.exists())
            return true;
        if (!file.open(QIODevice::ReadOnly) || file.size() > MaxCache)
            return false;
        const auto bytes = identity->open(identity->deviceId(), file.read(MaxCache + 1));
        if (!bytes.startsWith("MSS-CACHE1"))
            return false;
        const auto value = QCborValue::fromCbor(bytes.mid(10));
        state = value.toMap();
        return state.value(u"peer"_s).toString() == id;
    }

    bool save(const QString &id, QCborMap state)
    {
        state.insert(u"peer"_s, id);
        const auto bytes = identity->seal(identity->deviceId(), "MSS-CACHE1" + QCborValue(state).toCbor());
        QSaveFile file(path(id));
        return !bytes.isEmpty() && bytes.size() <= MaxCache && file.open(QIODevice::WriteOnly)
            && file.setPermissions(QFile::ReadOwner | QFile::WriteOwner)
            && file.write(bytes) == bytes.size() && file.commit();
    }

    QCborMap incoming(const QString &id, const QString &key) const
    {
        QCborMap state;
        if (!load(id, state))
            return {};
        return state.value(u"in"_s).toMap().value(key).toMap();
    }

    void dial()
    {
        socket.setSslConfiguration(QSslConfiguration::defaultConfiguration());
        socket.setPeerVerifyMode(QSslSocket::VerifyPeer);
        socket.setProtocol(QSsl::TlsV1_2OrLater);
        deadline.start(15000);
        socket.connectToHostEncrypted(host, quint16(port));
    }

    void reset()
    {
        ready = false;
        pending.clear();
        online.clear();
        deadline.stop();
        heartbeat.stop();
        socket.abort();
    }

    void failed()
    {
        if (!q->enabled() || retry.isActive())
            return;
        retry.start(delay);
        delay = std::min(delay * 2, 60000);
        reset();
        Q_EMIT q->stateChanged();
        Q_EMIT q->syncError(u"connection"_s);
    }

    void send(const QJsonObject &message)
    {
        const auto frame = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
        if (!socket.isEncrypted() || frame.size() > MaxFrame || socket.write(frame) != frame.size())
            failed();
    }

    void enqueue(const QString &id, const QString &key)
    {
        const auto item = qMakePair(id, key);
        if (!pending.contains(item))
            pending.append(item);
    }

    void resend(const QString &id)
    {
        QCborMap state;
        if (!load(id, state)) {
            Q_EMIT q->syncError(u"cache"_s);
            return;
        }
        for (const auto &key : state.value(u"out"_s).toMap().keys())
            enqueue(id, key.toString());
    }

    void pump()
    {
        while (ready && !pending.isEmpty() && socket.bytesToWrite() + socket.encryptedBytesToWrite() < MaxFrame) {
            const auto [id, key] = pending.takeFirst();
            QCborMap state;
            if (!peers.contains(id) || !load(id, state))
                continue;
            const auto item = state.value(u"out"_s).toMap().value(key).toMap();
            const auto box = item.value(u"box"_s).toByteArray();
            if (!box.isEmpty())
                send({{u"op"_s, u"put"_s}, {u"to"_s, id}, {u"key"_s, key},
                      {u"store"_s, item.value(u"store"_s).toBool()}, {u"box"_s, QString::fromLatin1(box.toBase64())}});
        }
    }

    bool publish(const QString &id, const QString &key, const QByteArray &data, bool store)
    {
        QCborMap state;
        if (!peers.contains(id) || !validChannel(key) || data.size() > MaxData || !load(id, state))
            return false;
        auto outgoing = state.value(u"out"_s).toMap();
        if (!outgoing.contains(key) && outgoing.size() >= MaxChannels)
            return false;
        const auto previous = outgoing.value(key).toMap().value(u"revision"_s).toInteger();
        const auto revision = std::max(previous + 1, QDateTime::currentMSecsSinceEpoch());
        QCborMap payload{{u"from"_s, identity->deviceId()}, {u"to"_s, id}, {u"key"_s, key},
                         {u"revision"_s, revision}, {u"data"_s, data}};
        const auto box = identity->seal(id, "MSS-SYNC1" + QCborValue(payload).toCbor());
        if (box.isEmpty())
            return false;
        outgoing.insert(key, QCborMap{{u"revision"_s, revision}, {u"box"_s, box}, {u"store"_s, store}});
        state.insert(u"out"_s, outgoing);
        if (!save(id, state))
            return false;
        if (ready) {
            enqueue(id, key);
            pump();
        }
        return true;
    }

    void receive(const QJsonObject &message)
    {
        const auto id = message.value(u"from"_s).toString();
        const auto key = message.value(u"key"_s).toString();
        if (!peers.contains(id) || !validChannel(key) || !trusted(id))
            return;
        const auto bytes = identity->open(id, QByteArray::fromBase64(message.value(u"box"_s).toString().toLatin1()));
        if (!bytes.startsWith("MSS-SYNC1"))
            return;
        const auto payload = QCborValue::fromCbor(bytes.mid(9)).toMap();
        const auto data = payload.value(u"data"_s);
        const auto revision = payload.value(u"revision"_s).toInteger();
        if (payload.value(u"from"_s).toString() != id || payload.value(u"to"_s).toString() != identity->deviceId()
            || payload.value(u"key"_s).toString() != key || !data.isByteArray() || data.toByteArray().size() > MaxData)
            return;
        QStringList tabs;
        if (key == tabsKey && !decodeTabs(data.toByteArray(), tabs))
            return;
        QCborMap state;
        if (!load(id, state)) {
            Q_EMIT q->syncError(u"cache"_s);
            return;
        }
        auto records = state.value(u"in"_s).toMap();
        if ((!records.contains(key) && records.size() >= MaxChannels)
            || revision <= records.value(key).toMap().value(u"revision"_s).toInteger())
            return;
        records.insert(key, QCborMap{{u"revision"_s, revision}, {u"data"_s, data},
                                    {u"received"_s, QDateTime::currentMSecsSinceEpoch()}});
        state.insert(u"in"_s, records);
        if (save(id, state))
            Q_EMIT q->snapshotChanged(id, key);
        else
            Q_EMIT q->syncError(u"cache"_s);
    }

    bool handle(const QJsonObject &message)
    {
        const auto op = message.value(u"op"_s).toString();
        if (!ready) {
            if (op != u"ready" || !message.value(u"online"_s).isArray())
                return false;
            for (const auto &value : message.value(u"online"_s).toArray()) {
                const auto id = value.toString();
                if (peers.contains(id) && !online.contains(id))
                    online.append(id);
            }
            ready = true;
            delay = 1000;
            heartbeat.start(25000);
            for (const auto &peer : std::as_const(peers))
                resend(peer);
            pump();
            Q_EMIT q->stateChanged();
        } else if (op == u"snapshot") {
            receive(message);
        } else if (op == u"online" || op == u"offline") {
            const auto id = message.value(u"id"_s).toString();
            if (!peers.contains(id))
                return false;
            online.removeAll(id);
            if (op == u"online") {
                online.append(id);
                resend(id);
                pump();
            }
            Q_EMIT q->stateChanged();
        } else if (op != u"pong") {
            return false;
        }
        return true;
    }
};

SyncSession::SyncSession(StorageSession *storage) : QObject(storage), d(std::make_unique<Private>(this, storage)) {}
SyncSession::~SyncSession()
{
    d->socket.disconnect(this);
    d->socket.abort();
}

bool SyncSession::enabled() const { return !d->host.isEmpty(); }
bool SyncSession::connected() const { return d->ready; }
QStringList SyncSession::onlineDevices() const { return d->online; }

bool SyncSession::start(const QString &host, int port, const QString &token, const QStringList &peers)
{
    static const QRegularExpression format(u"\\A[0-9a-f]{64}\\z"_s);
    if (enabled() || host.trimmed().isEmpty() || port < 1 || port > 65535 || !format.match(token).hasMatch()
        || peers.isEmpty() || peers.size() > 32 || !QSslSocket::supportsSsl())
        return false;
    for (const auto &id : peers)
        if (!format.match(id).hasMatch() || !d->trusted(id))
            return false;
    d->host = host;
    d->port = port;
    d->token = token;
    d->peers = peers;
    d->peers.removeDuplicates();
    d->delay = 1000;
    d->dial();
    Q_EMIT stateChanged();
    return true;
}

void SyncSession::stop()
{
    d->host.clear();
    d->token.clear();
    d->peers.clear();
    d->retry.stop();
    d->reset();
    Q_EMIT stateChanged();
}

void SyncSession::forget(const QString &peer)
{
    if (peer.size() != 64 || QByteArray::fromHex(peer.toLatin1()).toHex() != peer.toLatin1())
        return;
    if (QFile::exists(d->path(peer)) && !QFile::remove(d->path(peer)))
        Q_EMIT syncError(u"cache"_s);
    if (!d->peers.removeAll(peer))
        return;
    if (d->peers.isEmpty()) {
        stop();
        return;
    }
    d->retry.start(1000);
    d->reset();
    Q_EMIT stateChanged();
}

bool SyncSession::publish(const QString &peer, const QString &channel, const QByteArray &data, bool store)
{
    return channel != tabsKey && d->publish(peer, channel, data, store);
}

QByteArray SyncSession::cached(const QString &peer, const QString &channel) const
{
    return d->incoming(peer, channel).value(u"data"_s).toByteArray();
}

QDateTime SyncSession::lastSynced(const QString &peer, const QString &channel) const
{
    const auto stamp = d->incoming(peer, channel).value(u"received"_s);
    return stamp.isInteger() ? QDateTime::fromMSecsSinceEpoch(stamp.toInteger()).toUTC() : QDateTime();
}

bool SyncSession::publishTabs(const QString &peer, const QStringList &regularTabs, bool store)
{
    if (regularTabs.size() > 200)
        return false;
    QJsonArray tabs;
    for (const auto &url : regularTabs) {
        if (!validTab(url))
            return false;
        tabs.append(url);
    }
    return d->publish(peer, tabsKey, QJsonDocument(tabs).toJson(QJsonDocument::Compact), store);
}

QStringList SyncSession::cachedTabs(const QString &peer) const
{
    QStringList result;
    decodeTabs(cached(peer, tabsKey), result);
    return result;
}
}
