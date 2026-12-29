#include "storagesession.h"
#include "filesystem_p.h"
#include <QCborMap>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include "../ports_p.h"
#include <sys/file.h>
#ifdef Q_OS_LINUX
#include <sys/socket.h>
#endif
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QSaveFile>
#include <QSet>
#include <utility>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUdpSocket>
#include <QtEndian>
#include <sodium.h>
#include <limits>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
constexpr int Limit = Storage::ChunkSize + 4096;
constexpr int Header = crypto_secretstream_xchacha20poly1305_HEADERBYTES;
constexpr int Tag = crypto_secretstream_xchacha20poly1305_ABYTES;
constexpr int Box = crypto_box_NONCEBYTES + crypto_box_MACBYTES;
constexpr int BeaconSize = Box + 15 + crypto_box_PUBLICKEYBYTES;

unsigned char *out(QByteArray &b) { return reinterpret_cast<unsigned char *>(b.data()); }
const unsigned char *in(const QByteArray &b) { return reinterpret_cast<const unsigned char *>(b.constData()); }

bool bindDevice(qintptr socket, const QNetworkInterface &nic)
{
    if (!nic.isValid())
        return true; // Loopback only.
#ifdef Q_OS_LINUX
    const auto name = nic.name().toLocal8Bit();
    return setsockopt(int(socket), SOL_SOCKET, SO_BINDTODEVICE, name.constData(), name.size() + 1) == 0;
#else
    Q_UNUSED(socket)
    return false;
#endif
}

struct Identity {
    unsigned char secret[crypto_box_SECRETKEYBYTES]{};
    QByteArray pub;
    ~Identity() { sodium_memzero(secret, sizeof secret); }

    bool load(const QString &path)
    {
        const auto name = QFile::encodeName(path);
        const int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        int fd = ::open(name.constData(), O_RDONLY | flags);
        const bool creating = fd < 0 && errno == ENOENT;
        if (creating)
            fd = ::open(name.constData(), O_WRONLY | O_CREAT | O_EXCL | flags, 0600);
        if (fd < 0)
            return false;

        struct stat info{};
        bool ok = fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == geteuid()
            && info.st_nlink == 1 && !(info.st_mode & (S_IRWXG | S_IRWXO));
        if (ok && creating) {
            randombytes_buf(secret, sizeof secret);
            ok = ::write(fd, secret, sizeof secret) == ssize_t(sizeof secret) && fsync(fd) == 0;
        } else if (ok) {
            ok = info.st_size == off_t(sizeof secret) && ::read(fd, secret, sizeof secret) == ssize_t(sizeof secret);
        }
        if (::close(fd) != 0 || !ok) {
            sodium_memzero(secret, sizeof secret);
            return false;
        }
        pub.resize(crypto_box_PUBLICKEYBYTES);
        if (crypto_scalarmult_base(out(pub), secret) != 0) {
            pub.clear();
            return false;
        }
        return true;
    }

    QByteArray seal(const QString &id, const QByteArray &plain) const
    {
        const auto key = QByteArray::fromHex(id.toLatin1());
        if (key.size() != crypto_box_PUBLICKEYBYTES)
            return {};
        QByteArray packet(Box + plain.size(), Qt::Uninitialized);
        randombytes_buf(out(packet), crypto_box_NONCEBYTES);
        if (crypto_box_easy(out(packet) + crypto_box_NONCEBYTES, in(plain), plain.size(),
                            in(packet), in(key), secret) != 0)
            return {};
        return packet;
    }

    QByteArray open(const QString &id, const QByteArray &packet) const
    {
        const auto key = QByteArray::fromHex(id.toLatin1());
        if (key.size() != crypto_box_PUBLICKEYBYTES || packet.size() <= Box)
            return {};
        QByteArray plain(packet.size() - Box, Qt::Uninitialized);
        if (crypto_box_open_easy(out(plain), in(packet) + crypto_box_NONCEBYTES,
                                 packet.size() - crypto_box_NONCEBYTES, in(packet), in(key), secret) != 0)
            return {};
        return plain;
    }
};

struct Connection : QObject {
    QTcpSocket *socket;
    QString id;
    bool client, ready = false;
    enum Stage { Hello, StreamHeader, Confirm, Active } stage = Hello;
    int pending = 0;
    QByteArray pub;
    unsigned char secret[crypto_kx_SECRETKEYBYTES]{}, rx[crypto_kx_SESSIONKEYBYTES]{};
    crypto_secretstream_xchacha20poly1305_state sendState{}, receiveState{};
    Storage::Filesystem files;

    Connection(QTcpSocket *tcp, const QString &peer) : socket(tcp), id(peer), client(!peer.isEmpty())
    {
        socket->setParent(this);
        socket->setReadBufferSize(Limit + 4);
        pub.resize(crypto_kx_PUBLICKEYBYTES);
        crypto_kx_keypair(out(pub), secret);
    }

    ~Connection() override
    {
        sodium_memzero(secret, sizeof secret);
        sodium_memzero(rx, sizeof rx);
        sodium_memzero(&sendState, sizeof sendState);
        sodium_memzero(&receiveState, sizeof receiveState);
    }

    bool frame(const QByteArray &body)
    {
        if (body.isEmpty() || body.size() > Limit || socket->bytesToWrite() > 2 * Limit)
            return false;
        QByteArray wire(4, Qt::Uninitialized);
        qToBigEndian<quint32>(body.size(), wire.data());
        wire.append(body);
        return socket->write(wire) == wire.size();
    }

    bool hello(const Identity &identity)
    {
        return frame(identity.seal(id, (client ? "MSS1C" : "MSS1S") + identity.pub + pub));
    }

    bool derive(const QByteArray &peer)
    {
        unsigned char tx[crypto_kx_SESSIONKEYBYTES]{};
        const int rc = client ? crypto_kx_client_session_keys(rx, tx, in(pub), secret, in(peer))
                              : crypto_kx_server_session_keys(rx, tx, in(pub), secret, in(peer));
        sodium_memzero(secret, sizeof secret);
        QByteArray header(Header, Qt::Uninitialized);
        const bool ok = rc == 0 && crypto_secretstream_xchacha20poly1305_init_push(&sendState, out(header), tx) == 0;
        sodium_memzero(tx, sizeof tx);
        stage = StreamHeader;
        return ok && frame(header);
    }

    bool send(const QVariantMap &message)
    {
        const auto plain = QCborValue::fromVariant(message).toCbor();
        if (plain.size() > Limit - Tag)
            return false;
        QByteArray encrypted(plain.size() + Tag, Qt::Uninitialized);
        return crypto_secretstream_xchacha20poly1305_push(&sendState, out(encrypted), nullptr,
                    in(plain), plain.size(), nullptr, 0, 0) == 0 && frame(encrypted);
    }

    QVariantMap decrypt(const QByteArray &bytes)
    {
        if (bytes.size() <= Tag)
            return {};
        QByteArray plain(bytes.size() - Tag, Qt::Uninitialized);
        unsigned char tag = 0;
        if (crypto_secretstream_xchacha20poly1305_pull(&receiveState, out(plain), nullptr, &tag,
                in(bytes), bytes.size(), nullptr, 0) != 0 || tag != 0)
            return {};
        QCborParserError error;
        const auto value = QCborValue::fromCbor(plain, &error);
        return error.error == QCborError::NoError && value.isMap() ? value.toMap().toVariantMap() : QVariantMap{};
    }
};
}

struct StorageSession::Private : QObject {
    StorageSession *owner;
    QString directory;
    QFile lock;
    QString error;
    QTimer retry;
    Identity identity;
    QVariantMap peers;
    QMap<QString, QVariantMap> discovered;
    QSet<Connection *> connections;
    QNetworkInterface network;
    QHostAddress local, group;
    int prefix = 0;
    QTimer monitor;

    bool current() const
    {
        if (local.isLoopback())
            return true;
        const auto nic = QNetworkInterface::interfaceFromIndex(network.index());
        if (!network.isValid() || nic.name() != network.name() || !nic.flags().testFlag(QNetworkInterface::IsUp)
            || !nic.flags().testFlag(QNetworkInterface::IsRunning) || nic.flags().testFlag(QNetworkInterface::IsLoopBack))
            return false;
        for (const auto &entry : nic.addressEntries())
            if (entry.ip() == local && entry.prefixLength() == prefix)
                return true;
        return false;
    }

    bool onLan(const QHostAddress &ip) const
    {
        return ip.protocol() == local.protocol() && !ip.isNull() && !ip.isMulticast()
            && ip != QHostAddress::Broadcast && ip != QHostAddress::AnyIPv4 && ip != QHostAddress::AnyIPv6
            && ip.isInSubnet(local, prefix) && current();
    }

    QTcpServer server;
    QUdpSocket udp;
    QTimer timer;
    quint16 discoveryPort = 0;
    int sequence = 0;

    explicit Private(StorageSession *session) : owner(session)
    {
        connect(&monitor, &QTimer::timeout, this, [this] {
            if (!current())
                owner->stop();
        });
        retry.setInterval(2000);
        connect(&retry, &QTimer::timeout, session, &StorageSession::retryIdentity);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (auto *socket = server.nextPendingConnection()) {
                if (socket->localAddress() != local || peers.isEmpty() || connections.size() >= 16 || !onLan(socket->peerAddress()))
                    socket->deleteLater();
                else
                    attach(socket, {});
            }
        });
        connect(&timer, &QTimer::timeout, this, [this] { announce(); });
        connect(&udp, &QUdpSocket::readyRead, this, [this] { discover(); });
        initialize();
    }

    bool report(const QString &reason)
    {
        if (error != reason) {
            error = reason;
            if (!error.isEmpty())
                qWarning() << "MauiKit Share storage:" << error;
            Q_EMIT owner->startupErrorChanged();
        }
        return reason.isEmpty();
    }

    bool initialize()
    {
        if (!identity.pub.isEmpty())
            return true;
        retry.stop();
        if (sodium_init() < 0)
            return report(u"crypto"_s);
        const auto config = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
        if (config.isEmpty())
            return report(u"directory"_s);
        directory = config + u"/mauikit-share-storage"_s;
        if (!QDir().mkpath(directory) || QFileInfo(directory).isSymLink()
            || !QFile::setPermissions(directory, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner))
            return report(u"directory"_s);
        directory = QFileInfo(directory).canonicalFilePath();
        if (directory.isEmpty())
            return report(u"directory"_s);

        // Linux releases the advisory lock on process exit. Never unlink a live lock
        // or rely on a PID, hostname or timestamp left behind by a previous run.
        const auto path = QFile::encodeName(directory + u"/session.lock"_s);
        const int fd = ::open(path.constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        if (fd < 0)
            return report(u"lock"_s);
        if (!lock.open(fd, QIODevice::ReadWrite, QFileDevice::AutoCloseHandle)) {
            ::close(fd);
            return report(u"lock"_s);
        }
        struct stat info{};
        if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid() || info.st_nlink != 1) {
            lock.close();
            return report(u"lock"_s);
        }
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            const bool busy = errno == EWOULDBLOCK;
            lock.close();
            if (busy)
                retry.start();
            return report(busy ? u"busy"_s : u"lock"_s);
        }
        if (!identity.load(directory + u"/identity"_s)) {
            lock.close();
            return report(u"identity"_s);
        }
        QFile file(directory + u"/devices.cbor"_s);
        if (file.open(QIODevice::ReadOnly))
            peers = QCborValue::fromCbor(file.readAll()).toMap().toVariantMap();
        return report({});
    }

    ~Private() override { shutdown(); }

    Connection *find(const QString &id, bool ready = true) const
    {
        for (auto *c : connections)
            if (c->id == id && c->ready == ready)
                return c;
        return nullptr;
    }

    void drop(Connection *c, bool failed = false)
    {
        if (!connections.remove(c))
            return;
        c->socket->disconnect(c);
        c->socket->abort();
        c->deleteLater();
        if (c->pending)
            Q_EMIT owner->requestFinished(c->pending, {{u"error"_s, u"disconnected"_s}});
        if (failed && !c->id.isEmpty())
            Q_EMIT owner->connectionFailed(c->id);
        Q_EMIT owner->devicesChanged();
    }

    void shutdown()
    {
        monitor.stop();
        timer.stop();
        server.close();
        while (server.hasPendingConnections())
            delete server.nextPendingConnection();
        udp.close();
        discovered.clear();
        const auto copy = connections;
        for (auto *c : copy)
            drop(c);
    }

    bool save(const QString &id, const QVariantMap &peer)
    {
        if (identity.pub.isEmpty())
            return false;
        auto updated = peers;
        if (peer.isEmpty())
            updated.remove(id);
        else
            updated.insert(id, peer);
        const auto bytes = QCborValue::fromVariant(updated).toCbor();
        QSaveFile file(directory + u"/devices.cbor"_s);
        if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFile::ReadOwner | QFile::WriteOwner)
            || file.write(bytes) != bytes.size() || !file.commit())
            return false;
        peers = updated;
        if (peer.isEmpty())
            discovered.remove(id);
        owner->disconnectDevice(id);
        Q_EMIT owner->devicesChanged();
        return true;
    }

    void attach(QTcpSocket *socket, const QString &id)
    {
        auto *c = new Connection(socket, id);
        c->setParent(this);
        connections.insert(c);
        connect(socket, &QTcpSocket::disconnected, c, [this, c] { drop(c, !c->ready); });
        connect(socket, &QTcpSocket::errorOccurred, c, [this, c] { drop(c, true); });
        connect(socket, &QTcpSocket::connected, c, [this, c] {
            if (!c->hello(identity))
                drop(c, true);
        });
        connect(socket, &QTcpSocket::readyRead, c, [this, c] { consume(c); });
        QTimer::singleShot(5000, c, [this, c] {
            if (!c->ready)
                drop(c, true);
        });
        if (socket->bytesAvailable())
            consume(c);
    }

    void consume(Connection *c)
    {
        auto *socket = c->socket;
        while (connections.contains(c) && socket->bytesAvailable() >= 4) {
            const auto prefix = socket->peek(4);
            if (prefix.size() != 4)
                return drop(c, true);
            const auto size = qFromBigEndian<quint32>(prefix.constData());
            if (!size || size > Limit || (c->stage == Connection::Hello && size != Box + 5 + crypto_box_PUBLICKEYBYTES + crypto_kx_PUBLICKEYBYTES))
                return drop(c, true);
            if (socket->bytesAvailable() < size + 4)
                return;
            socket->read(4);
            if (!process(c, socket->read(size)))
                return drop(c, true);
        }
    }

    bool process(Connection *c, const QByteArray &packet)
    {
        if (c->stage == Connection::Hello) {
            for (auto it = peers.cbegin(); it != peers.cend(); ++it) {
                if (c->client && it.key() != c->id)
                    continue;
                const auto hello = identity.open(it.key(), packet);
                if (!hello.startsWith(c->client ? "MSS1S" : "MSS1C")
                    || hello.mid(5, crypto_box_PUBLICKEYBYTES).toHex() != it.key().toLatin1())
                    continue;
                c->id = it.key();
                return (c->client || c->hello(identity)) && c->derive(hello.last(crypto_kx_PUBLICKEYBYTES));
            }
            return false;
        }
        if (c->stage == Connection::StreamHeader) {
            if (packet.size() != Header || crypto_secretstream_xchacha20poly1305_init_pull(
                    &c->receiveState, in(packet), c->rx) != 0)
                return false;
            sodium_memzero(c->rx, sizeof c->rx);
            c->stage = Connection::Confirm;
            return c->send({{u"type"_s, u"ready"_s}});
        }
        const auto message = c->decrypt(packet);
        if (message.value(u"type"_s).metaType().id() != QMetaType::QString)
            return false;
        const auto type = message.value(u"type"_s).toString();
        if (c->stage == Connection::Confirm) {
            if (type != u"ready" || !peers.contains(c->id) || find(c->id))
                return false;
            c->ready = true;
            c->stage = Connection::Active;
            Q_EMIT owner->devicesChanged();
            return true;
        }
        const auto requestId = message.value(u"id"_s);
        if ((requestId.metaType().id() != QMetaType::LongLong && requestId.metaType().id() != QMetaType::Int)
            || requestId.toLongLong() <= 0 || requestId.toLongLong() > std::numeric_limits<int>::max())
            return false;
        const int serial = requestId.toInt();
        if (type == u"response" && serial == c->pending
            && message.value(u"result"_s).metaType().id() == QMetaType::QVariantMap) {
            c->pending = 0;
            Q_EMIT owner->requestFinished(serial, message.value(u"result"_s).toMap());
            return true;
        }
        if (type != u"request")
            return false;
        const auto folders = peers.value(c->id).toMap().value(u"folders"_s).toMap();
        const auto result = c->files.execute(folders, message);
        return c->send({{u"type"_s, u"response"_s}, {u"id"_s, serial}, {u"result"_s, result}});
    }

    int request(const QString &id, const QString &op, const QString &alias, const QString &path,
                QVariantMap message = {})
    {
        auto *c = find(id);
        if (!c || c->pending || alias.size() > 255 || path.size() > 4096)
            return 0;
        if (sequence == std::numeric_limits<int>::max())
            sequence = 0;
        c->pending = ++sequence;
        message.insert(u"id"_s, sequence);
        message.insert(u"type"_s, u"request"_s);
        message.insert(u"op"_s, op);
        message.insert(u"alias"_s, alias);
        message.insert(u"path"_s, path);
        if (!c->send(message)) {
            c->pending = 0;
            drop(c, true);
            return 0;
        }
        return sequence;
    }

    void announce()
    {
        const auto now = QDateTime::currentSecsSinceEpoch();
        bool expired = false;
        for (auto it = discovered.begin(); it != discovered.end();) {
            if (it.value().value(u"seen"_s).toLongLong() < now - 15) {
                it = discovered.erase(it);
                expired = true;
            } else {
                ++it;
            }
        }
        if (expired)
            Q_EMIT owner->devicesChanged();
        if (udp.state() != QAbstractSocket::BoundState)
            return;
        QByteArray body("MSS1D", 5);
        body.resize(15);
        qToBigEndian<qint64>(now, body.data() + 5);
        qToBigEndian<quint16>(server.serverPort(), body.data() + 13);
        body.append(identity.pub);
        if (!network.isValid() || !current())
            return;
        for (auto it = peers.cbegin(); it != peers.cend(); ++it) {
            const auto packet = identity.seal(it.key(), body);
            if (!packet.isEmpty()) {
                QNetworkDatagram beacon(packet, group, discoveryPort);
                beacon.setInterfaceIndex(network.index());
                beacon.setSender(local, discoveryPort);
                beacon.setHopLimit(1);
                udp.writeDatagram(beacon);
            }
        }
    }

    void discover()
    {
        while (udp.hasPendingDatagrams()) {
            const auto packet = udp.receiveDatagram(BeaconSize + 1);
            if (packet.data().size() != BeaconSize
                || (network.isValid() && packet.interfaceIndex() != uint(network.index()))
                || !onLan(packet.senderAddress()))
                continue;
            const auto now = QDateTime::currentSecsSinceEpoch();
            for (auto it = peers.cbegin(); it != peers.cend(); ++it) {
                const auto body = identity.open(it.key(), packet.data());
                if (!body.startsWith("MSS1D") || body.mid(15).toHex() != it.key().toLatin1())
                    continue;
                const auto timestamp = qFromBigEndian<qint64>(body.constData() + 5);
                const int port = qFromBigEndian<quint16>(body.constData() + 13);
                if (timestamp < now - 15 || timestamp > now + 15 || !port)
                    break;
                const auto previous = discovered.value(it.key());
                const auto address = packet.senderAddress().toString();
                discovered.insert(it.key(), {{u"address"_s, address}, {u"port"_s, port}, {u"seen"_s, now}});
                if (previous.value(u"address"_s).toString() != address || previous.value(u"port"_s).toInt() != port)
                    Q_EMIT owner->devicesChanged();
                break;
            }
        }
    }
};

StorageSession::StorageSession(QObject *parent) : QObject(parent), d(std::make_unique<Private>(this)) {}
StorageSession::~StorageSession()
{
    disconnect();
    d->shutdown();
}
QString StorageSession::startupError() const { return d->error; }

bool StorageSession::retryIdentity()
{
    if (!d->identity.pub.isEmpty())
        return true;
    if (!d->initialize())
        return false;
    Q_EMIT deviceIdChanged();
    Q_EMIT devicesChanged();
    return true;
}

bool StorageSession::enabled() const { return d->server.isListening(); }
int StorageSession::port() const { return d->server.serverPort(); }
QString StorageSession::deviceId() const { return QString::fromLatin1(d->identity.pub.toHex()); }

QVariantList StorageSession::devices() const
{
    QVariantList result;
    for (auto it = d->peers.cbegin(); it != d->peers.cend(); ++it) {
        auto item = it.value().toMap();
        item.insert(u"id"_s, it.key());
        item.insert(u"connected"_s, d->find(it.key()) != nullptr);
        item.insert(u"connecting"_s, d->find(it.key(), false) != nullptr);
        item.insert(u"discovered"_s, d->discovered.contains(it.key()));
        result.append(item);
    }
    return result;
}

bool StorageSession::authorize(const QString &id, const QString &name)
{
    if (deviceId().isEmpty() || id.size() != 64 || id == deviceId() || name.trimmed().isEmpty() || name.size() > 128
        || d->peers.contains(id) || d->peers.size() >= 32
        || QString::fromLatin1(QByteArray::fromHex(id.toLatin1()).toHex()) != id
        || d->identity.seal(id, "MSS1").isEmpty())
        return false;
    return d->save(id, {{u"name"_s, name}, {u"folders"_s, QVariantMap{}}});
}

bool StorageSession::revoke(const QString &id)
{
    return d->peers.contains(id) && d->save(id, {});
}

bool StorageSession::shareFolder(const QString &id, const QString &alias, const QUrl &folder, bool writable)
{
    auto peer = d->peers.value(id).toMap();
    const QFileInfo info(folder.toLocalFile());
    const auto path = info.canonicalFilePath();
    if (peer.isEmpty() || !Storage::validName(alias) || !folder.isLocalFile() || !info.isAbsolute()
        || !info.isDir() || info.isSymLink() || path.isEmpty() || path == u"/"
        || path == d->directory || d->directory.startsWith(path + u'/') || path.startsWith(d->directory + u'/'))
        return false;
    auto folders = peer.value(u"folders"_s).toMap();
    const auto grant = Storage::grant(path, writable);
    if (grant.isEmpty() || (folders.size() >= 128 && !folders.contains(alias)))
        return false;
    folders.insert(alias, grant);
    peer.insert(u"folders"_s, folders);
    return d->save(id, peer);
}

bool StorageSession::unshareFolder(const QString &id, const QString &alias)
{
    auto peer = d->peers.value(id).toMap();
    auto folders = peer.value(u"folders"_s).toMap();
    if (!folders.remove(alias))
        return false;
    peer.insert(u"folders"_s, folders);
    return d->save(id, peer);
}

bool StorageSession::start(int tcpPort, int discoveryPort)
{
    return startOnNetwork({}, u"127.0.0.1"_s, 32, tcpPort, discoveryPort);
}

bool StorageSession::startOnNetwork(const QString &interfaceName, const QString &address, int prefix,
                                    int tcpPort, int discoveryPort)
{
    if (enabled() || !retryIdentity() || tcpPort < 0 || tcpPort > 65535
        || discoveryPort < 0 || discoveryPort > 65535)
        return false;
    d->network = interfaceName.isEmpty() ? QNetworkInterface{} : QNetworkInterface::interfaceFromName(interfaceName);
    d->local = QHostAddress(address);
    d->prefix = prefix;
    const bool loopback = d->local.isLoopback();
    const bool ipv6 = d->local.protocol() == QAbstractSocket::IPv6Protocol;
    if (loopback ? (!interfaceName.isEmpty() || prefix != (ipv6 ? 128 : 32))
                 : (interfaceName.isEmpty() || prefix < (ipv6 ? 64 : 8) || prefix > (ipv6 ? 128 : 32)
                    || !d->current()))
        return d->report(u"network"_s);

    const auto bind = [&](quint16 port) { return d->server.listen(d->local, port); };
    if (!(tcpPort ? bind(quint16(tcpPort)) : Ports::allocate(Ports::Storage, bind))
        || !bindDevice(d->server.socketDescriptor(), d->network)) {
        d->server.close();
        return d->report(u"listen"_s);
    }
    d->report({});
    if (!loopback)
        d->monitor.start(1000);
    d->discoveryPort = quint16(discoveryPort);
    d->group = QHostAddress(ipv6 ? u"ff02::4d53:53"_s : u"239.255.77.84"_s);
    bool joined = false;
    if (discoveryPort && d->udp.bind(loopback ? d->local : d->group, quint16(discoveryPort),
                                     QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        joined = loopback || (bindDevice(d->udp.socketDescriptor(), d->network)
            && d->udp.joinMulticastGroup(d->group, d->network));
        if (joined) {
            if (!loopback) {
                d->udp.setSocketOption(QAbstractSocket::MulticastTtlOption, 1);
                d->udp.setMulticastInterface(d->network);
            }
            d->timer.start(4000);
            d->announce();
        } else {
            d->udp.close();
        }
    }
    if (discoveryPort && !joined)
        d->report(u"discovery"_s);
    Q_EMIT enabledChanged();
    return true;
}

void StorageSession::stop()
{
    if (enabled()) {
        d->shutdown();
        d->report({});
        Q_EMIT enabledChanged();
        Q_EMIT devicesChanged();
    }
}

bool StorageSession::connectDevice(const QString &id, const QString &address, int port)
{
    if (!enabled() || !d->peers.contains(id) || d->connections.size() >= 16)
        return false;
    for (auto *c : std::as_const(d->connections))
        if (c->id == id)
            return false;
    const auto endpoint = d->discovered.value(id);
    QHostAddress ip(address.isEmpty() ? endpoint.value(u"address"_s).toString() : address);
    if (address.isEmpty())
        port = endpoint.value(u"port"_s).toInt();
    if (!d->onLan(ip) || port <= 0 || port > 65535)
        return false;
    if (ip.protocol() == QAbstractSocket::IPv6Protocol && ip.isLinkLocal())
        ip.setScopeId(d->network.name());
    auto *socket = new QTcpSocket;
    if (!socket->bind(d->local, 0) || !bindDevice(socket->socketDescriptor(), d->network)) {
        delete socket;
        return false;
    }
    d->attach(socket, id);
    socket->connectToHost(ip, quint16(port));
    Q_EMIT devicesChanged();
    return true;
}

void StorageSession::disconnectDevice(const QString &id)
{
    const auto copy = d->connections;
    for (auto *c : copy)
        if (c->id == id)
            d->drop(c);
}

int StorageSession::list(const QString &id, const QString &alias, const QString &path, int page)
{
    return d->request(id, u"list"_s, alias, path, {{u"page"_s, page}});
}

int StorageSession::read(const QString &id, const QString &alias, const QString &path, qint64 offset)
{
    return d->request(id, u"read"_s, alias, path, {{u"offset"_s, offset}});
}

int StorageSession::write(const QString &id, const QString &alias, const QString &path,
                          const QByteArray &data, qint64 offset, bool finalChunk)
{
    if (data.size() > Storage::ChunkSize)
        return 0;
    return d->request(id, u"write"_s, alias, path,
                      {{u"data"_s, data}, {u"offset"_s, offset}, {u"final"_s, finalChunk}});
}

int StorageSession::makeDirectory(const QString &id, const QString &alias, const QString &path)
{
    return d->request(id, u"mkdir"_s, alias, path);
}

int StorageSession::rename(const QString &id, const QString &alias, const QString &path, const QString &newPath)
{
    return d->request(id, u"rename"_s, alias, path, {{u"target"_s, newPath}});
}

int StorageSession::remove(const QString &id, const QString &alias, const QString &path)
{
    return d->request(id, u"remove"_s, alias, path);
}
}
