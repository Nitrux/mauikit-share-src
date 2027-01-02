#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QTextStream>
#include <QTimer>
#include <QVariant>
#include <sodium.h>
#include <sys/stat.h>

namespace {
constexpr int MaxLine = 1024 * 1024;
constexpr int MaxBox = 768 * 1024;
constexpr int Lifetime = 7 * 86400;
const QRegularExpression hexId(R"(\A[a-f0-9]{64}\z)");
const QRegularExpression channel(R"(\A[a-z][a-z0-9_-]{0,47}\z)");

QJsonObject credentials(const QString &path)
{
    QFile file(path);
    struct stat info{};
    if (!file.open(QIODevice::ReadOnly) || fstat(file.handle(), &info) || !S_ISREG(info.st_mode)
        || (info.st_mode & 077))
        return {};
    const auto tokens = QJsonDocument::fromJson(file.readAll()).object();
    if (tokens.size() > 32)
        return {};
    QSet<QString> seen;
    for (auto it = tokens.begin(); it != tokens.end(); ++it) {
        const auto token = it.value().toString();
        if (!hexId.match(it.key()).hasMatch() || !hexId.match(token).hasMatch() || seen.contains(token))
            return {};
        seen.insert(token);
    }
    return tokens;
}

bool run(QSqlQuery &query, const QString &sql, const QVariantList &args = {})
{
    if (!query.prepare(sql))
        return false;
    for (const auto &arg : args)
        query.addBindValue(arg);
    return query.exec();
}

bool expire()
{
    QSqlQuery query;
    return run(query, "DELETE FROM pending WHERE expires<=?", {QDateTime::currentSecsSinceEpoch()});
}

struct Client : QSslSocket {
    QString id;
    QSet<QString> peers;
    QTimer deadline, drain;
    QList<QPair<QString, QString>> backlog;

    void send(const QJsonObject &message)
    {
        const auto line = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
        if (bytesToWrite() + encryptedBytesToWrite() > 4 * MaxLine || write(line) != line.size()) {
            QTimer::singleShot(0, this, [this] { abort(); });
            return;
        }
        if (!drain.isActive())
            drain.start(10000);
    }

    void snapshot(const QString &sender, const QString &key, const QByteArray &packet)
    {
        send({{"op", "snapshot"}, {"from", sender}, {"key", key}, {"box", QString::fromLatin1(packet.toBase64())}});
    }
};

class Relay : public QTcpServer
{
public:
    QJsonObject tokens;
    QSslConfiguration tls;

private:
    QMap<QString, Client *> clients;
    int sessions = 0;

    bool publish(Client *c, const QJsonObject &msg)
    {
        const auto to = msg.value("to").toString();
        const auto key = msg.value("key").toString();
        if (!c->peers.contains(to) || !channel.match(key).hasMatch() || !msg.value("store").isBool())
            return false;
        const auto packet = QByteArray::fromBase64(msg.value("box").toString().toLatin1(),
                                                   QByteArray::AbortOnBase64DecodingErrors);
        if (packet.size() <= 40 || packet.size() > MaxBox)
            return false;
        QSqlQuery q;
        if (msg.value("store").toBool()) {
            if (!run(q, "SELECT count(*),sum(length(packet)),sum(recipient=?) FROM pending "
                        "WHERE sender=? AND NOT (recipient=? AND channel=?)", {to, c->id, to, key})
                || !q.next() || q.value(0).toInt() >= 128 || q.value(1).toLongLong() + packet.size() > 32 * MaxLine
                || q.value(2).toInt() >= 8)
                return false;
            q.finish();
            if (!run(q, "INSERT OR REPLACE INTO pending VALUES(?,?,?,?,?)",
                     {c->id, to, key, packet, QDateTime::currentSecsSinceEpoch() + Lifetime}))
                return false;
        } else if (!run(q, "DELETE FROM pending WHERE sender=? AND recipient=? AND channel=?", {c->id, to, key})) {
            return false;
        }
        if (auto *peer = clients.value(to); peer && peer->peers.contains(c->id)) {
            peer->backlog.removeAll(qMakePair(c->id, key));
            peer->snapshot(c->id, key, packet);
        }
        return true;
    }

    // Read retained packets individually as the TLS socket drains.
    void replay(Client *c)
    {
        while (!c->backlog.isEmpty() && c->bytesToWrite() + c->encryptedBytesToWrite() < MaxLine) {
            const auto [sender, key] = c->backlog.takeFirst();
            QSqlQuery q;
            if (!run(q, "SELECT packet FROM pending WHERE sender=? AND recipient=? AND channel=? AND expires>?",
                     {sender, c->id, key, QDateTime::currentSecsSinceEpoch()})) {
                c->abort();
                return;
            }
            if (q.next())
                c->snapshot(sender, key, q.value(0).toByteArray());
        }
    }

    bool login(Client *c, const QJsonObject &msg)
    {
        const auto id = msg.value("id").toString();
        const auto token = msg.value("token").toString();
        const auto peers = msg.value("peers").toArray();
        if (msg.value("op").toString() != "hello" || !tokens.contains(id) || clients.contains(id)
            || !hexId.match(token).hasMatch() || sodium_memcmp(tokens.value(id).toString().toLatin1().constData(),
                                                              token.toLatin1().constData(), 64)
            || !msg.value("peers").isArray() || peers.size() > 32)
            return false;
        for (const auto &item : peers) {
            const auto peer = item.toString();
            if (peer == id || !tokens.contains(peer))
                return false;
            c->peers.insert(peer);
        }
        QSqlQuery q;
        for (const auto &other : tokens.keys()) {
            if (!c->peers.contains(other)
                && !run(q, "DELETE FROM pending WHERE (sender=? AND recipient=?) OR (sender=? AND recipient=?)",
                        {id, other, other, id}))
                return false;
        }
        if (!run(q, "SELECT sender,channel FROM pending WHERE recipient=?", {id}))
            return false;
        while (q.next()) {
            if (c->peers.contains(q.value(0).toString()))
                c->backlog.append(qMakePair(q.value(0).toString(), q.value(1).toString()));
        }
        c->id = id;
        clients.insert(id, c);
        QJsonArray online;
        for (auto *peer : clients) {
            if (c->peers.contains(peer->id) && peer->peers.contains(id)) {
                online.append(peer->id);
                peer->send({{"op", "online"}, {"id", id}});
            }
        }
        c->send({{"op", "ready"}, {"online", online}});
        replay(c);
        return true;
    }

    bool handle(Client *c, const QJsonObject &msg)
    {
        if (c->id.isEmpty())
            return login(c, msg);
        if (msg.value("op").toString() == "ping") {
            c->send({{"op", "pong"}});
            return true;
        }
        return msg.value("op").toString() == "put" && publish(c, msg);
    }

    void incomingConnection(qintptr fd) override
    {
        auto *c = new Client;
        c->setParent(this);
        if (!c->setSocketDescriptor(fd) || sessions >= 64) {
            delete c;
            return;
        }
        ++sessions;
        c->setReadBufferSize(MaxLine + 1);
        c->setSslConfiguration(tls);
        connect(c, &QSslSocket::disconnected, this, [this, c] {
            --sessions;
            clients.remove(c->id);
            for (auto *peer : clients) {
                if (c->peers.contains(peer->id) && peer->peers.contains(c->id))
                    peer->send({{"op", "offline"}, {"id", c->id}});
            }
            c->deleteLater();
        });
        connect(&c->deadline, &QTimer::timeout, c, &QSslSocket::abort);
        connect(&c->drain, &QTimer::timeout, c, &QSslSocket::abort);
        connect(c, &QSslSocket::encryptedBytesWritten, c, [this, c] {
            if (c->bytesToWrite() + c->encryptedBytesToWrite())
                c->drain.start(10000);
            else
                c->drain.stop();
            replay(c);
        }, Qt::QueuedConnection);
        connect(c, &QSslSocket::encrypted, c, [c] { c->deadline.start(10000); });
        connect(c, &QSslSocket::readyRead, c, [this, c] {
            if (!c->isEncrypted())
                return;
            while (c->canReadLine()) {
                const auto line = c->readLine(MaxLine + 1);
                if (!line.endsWith('\n') || line.size() > MaxLine || !handle(c, QJsonDocument::fromJson(line).object())) {
                    c->disconnectFromHost();
                    return;
                }
                c->deadline.start(90000);
            }
            if (c->bytesAvailable() >= MaxLine)
                c->abort();
        });
        c->deadline.start(10000);
        c->startServerEncryption();
    }
};
}

int main(int argc, char **argv)
{
    umask(0077);
    QCoreApplication app(argc, argv);
    QCommandLineParser parser;
    parser.setApplicationDescription("MauiKit Share snapshot relay");
    parser.addHelpOption();
    parser.addOptions({
        {"bind", "Listening address", "address", "127.0.0.1"},
        {"port", "Listening port (0 selects a free port)", "port", "8443"},
        {"cert", "TLS certificate chain in PEM format", "file"},
        {"key", "TLS private key in PEM format", "file"},
        {"tokens", "Private JSON file mapping device IDs to unique 64-character lowercase hex tokens", "file"},
        {"database", "SQLite snapshot database", "file", "snapshots.sqlite"}
    });
    parser.process(app);
    bool ok = false;
    const auto port = parser.value("port").toUShort(&ok);
    const QHostAddress address(parser.value("bind"));
    if (!ok || address.isNull() || sodium_init() < 0 || !QSslSocket::supportsSsl())
        parser.showHelp(1);
    Relay relay;
    relay.tokens = credentials(parser.value("tokens"));
    if (relay.tokens.isEmpty())
        qFatal("Invalid device credentials or token file permissions");
    QFile cert(parser.value("cert")), key(parser.value("key"));
    if (!cert.open(QIODevice::ReadOnly) || !key.open(QIODevice::ReadOnly))
        qFatal("Cannot open TLS certificate or key");
    const auto chain = QSslCertificate::fromDevice(&cert);
    if (chain.isEmpty())
        qFatal("Invalid TLS certificate");
    const QSslKey privateKey(key.readAll(), chain.first().publicKey().algorithm());
    if (privateKey.isNull())
        qFatal("Invalid TLS private key");
    relay.tls = QSslConfiguration::defaultConfiguration();
    relay.tls.setProtocol(QSsl::TlsV1_2OrLater);
    relay.tls.setPeerVerifyMode(QSslSocket::VerifyNone);
    relay.tls.setLocalCertificateChain(chain);
    relay.tls.setPrivateKey(privateKey);
    auto db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(parser.value("database"));
    if (!db.open() || !QSqlQuery().exec("CREATE TABLE IF NOT EXISTS pending("
            "sender TEXT, recipient TEXT, channel TEXT, packet BLOB, expires INTEGER,"
            "PRIMARY KEY(sender,recipient,channel))") || !expire())
        qFatal("Cannot initialize SQLite snapshot storage");
    QTimer cleanup;
    QObject::connect(&cleanup, &QTimer::timeout, [] {
        if (!expire())
            qWarning("Cannot expire stored snapshots");
    });
    cleanup.start(60000);
    if (!relay.listen(address, port))
        qFatal("Cannot listen on relay address");
    QTextStream(stdout) << relay.serverPort() << Qt::endl;
    return app.exec();
}
