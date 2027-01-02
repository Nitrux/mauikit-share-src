// SPDX-License-Identifier: GPL-3.0-or-later
#include "localsend_p.h"
#include "identity_p.h"
#include "request_p.h"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QHostInfo>
#include <QJsonDocument>
#include <QMimeDatabase>
#include <QNetworkAccessManager>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QPointer>
#include <QSslServer>
#include <QTemporaryDir>
#include <QUdpSocket>
#include <QUrlQuery>
#include <QUuid>
#include <memory>

namespace MauiKit::Share {
namespace {
constexpr quint16 discoveryPort = 53317;
constexpr int maxFiles = 10000;
const QHostAddress group(QStringLiteral("224.0.0.167"));
const QString api = QStringLiteral("/api/localsend/v2/");

QString token()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QString digest(const QSslCertificate &cert)
{
    return QString::fromLatin1(cert.digest(QCryptographicHash::Sha256).toHex().toUpper());
}

bool lan(const QHostAddress &ip)
{
    return ip.protocol() == QAbstractSocket::IPv4Protocol && (ip.isPrivateUse() || ip.isLinkLocal());
}

bool sameNetwork(const QHostAddress &host)
{
    if (!lan(host))
        return false;
    for (const auto &nic : QNetworkInterface::allInterfaces()) {
        if (!nic.flags().testFlag(QNetworkInterface::IsRunning))
            continue;
        for (const auto &entry : nic.addressEntries())
            if (entry.prefixLength() > 0 && lan(entry.ip()) && host != entry.ip()
                && host.isInSubnet(entry.ip(), entry.prefixLength()))
                return true;
    }
    return false;
}

bool safeName(const QString &name)
{
    if (name.isEmpty() || name.size() > 4096 || name.contains('\\'))
        return false;
    for (auto ch : name)
        if (ch.category() == QChar::Other_Control)
            return false;
    for (const auto &part : name.split('/'))
        if (part.isEmpty() || part == "." || part == "..")
            return false;
    return true;
}

struct Peer {
    QHostAddress host;
    quint16 port = 0;
    QString fingerprint;
};

struct File {
    QString name;
    qint64 size;
    QString hash;
};
}

class LocalSend::Session : public QObject
{
public:
    explicit Session(LocalSend *owner) : owner(owner) {}
    void start(QStringList paths, quint16 port);
    void command(const QVariantMap &input);
    void cancel();

private:
    enum Phase { Search, Prepare, Pin, Offer, Transfer, End } phase = Search;
    LocalSend *owner;
    QSslConfiguration tls;
    QJsonObject info;
    QStringList sources;
    QSslServer *server = nullptr;
    QUdpSocket *udp = nullptr;
    QNetworkAccessManager *network = nullptr;
    QTimer *timeout = nullptr;
    QHash<QString, Peer> devices;
    QSet<QString> probing;
    Peer peer;
    QPointer<LocalRequest> offer;
    QPointer<QNetworkReply> outgoing;
    QHash<QString, File> files;
    QJsonObject metadata, tokens;
    std::unique_ptr<QTemporaryDir> destination;
    QString sessionId;
    qint64 total = 0, transferred = 0;
    QElapsedTimer progressTimer;
    bool partial = false;
    int active = 0;
    bool testing = false;

    void notify(QString state, QVariantMap event = {});
    void finish(QString state = "failed");
    void progress(qint64 bytes);
    void announce();
    void announceBurst();
    void discover();
    void registerPeer(const Peer &candidate);
    void remember(Peer candidate, const QJsonObject &data);
    void acceptSocket();
    bool beginUpload(LocalRequest *request);
    void handle(LocalRequest *request);
    bool manifest(const QJsonObject &entries);
    void acceptFolder(const QUrl &folder);
    QNetworkReply *post(const Peer &target, QString route, const QUrlQuery &query,
                        const QJsonObject &data, QFile *file = nullptr);
    bool collect();
    void prepare(QString pin = {});
    void upload();
};

void LocalSend::Session::notify(QString state, QVariantMap event)
{
    event.insert("state", state);
    QMetaObject::invokeMethod(owner, [receiver = owner, event] { Q_EMIT receiver->updated(event); }, Qt::QueuedConnection);
}

void LocalSend::Session::finish(QString state)
{
    if (phase == End)
        return;
    phase = End;
    if (server)
        server->close();
    if (udp)
        udp->close();
    if (timeout)
        timeout->stop();
    if (outgoing && outgoing->isRunning())
        outgoing->abort();
    QVariantMap event;
    if (state == "done" && destination) {
        destination->setAutoRemove(false);
        event.insert("folder", QUrl::fromLocalFile(destination->path()));
    }
    destination.reset();
    notify(state, event);
    QTimer::singleShot(400, this, [this] { QMetaObject::invokeMethod(owner, &LocalSend::finished); });
}

void LocalSend::Session::progress(qint64 bytes)
{
    timeout->start(120000);
    if (progressTimer.isValid() && progressTimer.elapsed() < 150 && bytes != total)
        return;
    progressTimer.start();
    notify("transfer", {{"bytes", bytes}, {"total", total}});
}

void LocalSend::Session::start(QStringList paths, quint16 port)
{
    sources = std::move(paths);
    tls = localSendIdentity();
    if (tls.localCertificate().isNull())
        return finish("unavailable");
    tls.setPeerVerifyMode(QSslSocket::QueryPeer);
    server = new QSslServer(this);
    server->setSslConfiguration(tls);
    server->setHandshakeTimeout(10000);
    server->setProxy(QNetworkProxy::NoProxy);
    connect(server, &QTcpServer::pendingConnectionAvailable, this, &Session::acceptSocket);
#ifdef LOCALSEND_TEST
    testing = port == 0;
#endif
    if (!server->listen(testing ? QHostAddress::LocalHost : QHostAddress::AnyIPv4, port))
        return finish("unavailable");
    info = {{"alias", QHostInfo::localHostName()}, {"version", "2.2"}, {"deviceModel", "Nitrux"},
            {"deviceType", "desktop"}, {"fingerprint", digest(tls.localCertificate())},
            {"port", server->serverPort()}, {"protocol", "https"}, {"download", false}};
    network = new QNetworkAccessManager(this);
    network->setProxy(QNetworkProxy::NoProxy);
    timeout = new QTimer(this);
    connect(timeout, &QTimer::timeout, this, [this] { finish(); });
    timeout->start(300000);
    notify(sources.isEmpty() ? "waiting" : "searching", {{"port", server->serverPort()}, {"id", info["fingerprint"].toString()}});
    if (testing)
        return;
    udp = new QUdpSocket(this);
    udp->setProxy(QNetworkProxy::NoProxy);
    if (!udp->bind(QHostAddress::AnyIPv4, discoveryPort, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint))
        return finish("unavailable");
    udp->setSocketOption(QAbstractSocket::MulticastTtlOption, 1);
    bool joined = false;
    for (const auto &nic : QNetworkInterface::allInterfaces()) {
        if (!nic.flags().testFlag(QNetworkInterface::IsRunning))
            continue;
        for (const auto &entry : nic.addressEntries()) {
            if (lan(entry.ip())) {
                if (udp->joinMulticastGroup(group, nic))
                    joined = true;
                break;
            }
        }
    }
    if (!joined)
        return finish("unavailable");
    connect(udp, &QUdpSocket::readyRead, this, &Session::discover);
    auto *timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &Session::announce);
    timer->start(10000);
    announceBurst();
}

void LocalSend::Session::announceBurst()
{
    // Match LocalSend's cumulative delays so a lost first packet doesn't stall discovery.
    for (int delay : {100, 600, 2600})
        QTimer::singleShot(delay, this, &Session::announce);
}

void LocalSend::Session::announce()
{
    if (phase != Search || !udp)
        return;
    auto message = info;
    message.insert("announce", true);
    const auto bytes = QJsonDocument(message).toJson(QJsonDocument::Compact);
    for (const auto &nic : QNetworkInterface::allInterfaces()) {
        if (!nic.flags().testFlag(QNetworkInterface::IsRunning))
            continue;
        for (const auto &entry : nic.addressEntries()) {
            if (lan(entry.ip())) {
                udp->setMulticastInterface(nic);
                udp->writeDatagram(bytes, group, discoveryPort);
                break;
            }
        }
    }
}

void LocalSend::Session::remember(Peer candidate, const QJsonObject &data)
{
    if (phase != Search || sources.isEmpty() || devices.size() >= 128
        || data["alias"].toString().isEmpty()
        || (!data["fingerprint"].toString().isEmpty()
            && candidate.fingerprint != data["fingerprint"].toString().toUpper())
        || candidate.fingerprint == info["fingerprint"].toString() || !candidate.port)
        return;
    devices.insert(candidate.fingerprint, candidate);
    notify("peer", {{"id", candidate.fingerprint}, {"host", candidate.host.toString()},
                    {"alias", data["alias"].toString().left(128)}});
}

void LocalSend::Session::discover()
{
    while (udp->hasPendingDatagrams()) {
        const auto packet = udp->receiveDatagram(8192);
        const auto data = QJsonDocument::fromJson(packet.data()).object();
        const auto id = data["fingerprint"].toString().toUpper();
        const auto port = data["port"].toInt();
        if (phase != Search || id.size() != 64 || port <= 0 || port > 65535 || data["protocol"] != "https"
            || id == info["fingerprint"].toString() || probing.contains(id) || probing.size() >= 16
            || !sameNetwork(packet.senderAddress()))
            continue;
        registerPeer({packet.senderAddress(), quint16(port), id});
    }
}

void LocalSend::Session::registerPeer(const Peer &candidate)
{
    probing.insert(candidate.fingerprint);
    auto *reply = post(candidate, "register", {}, info);
    connect(reply, &QNetworkReply::finished, this, [this, reply, candidate] {
        probing.remove(candidate.fingerprint);
        // The HTTPS registration response can omit its fingerprint. The
        // certificate must still match the fingerprint in the announcement.
        if (!reply->error() && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200
            && digest(reply->sslConfiguration().peerCertificate()) == candidate.fingerprint)
            remember(candidate, QJsonDocument::fromJson(reply->readAll()).object());
    });
}

QNetworkReply *LocalSend::Session::post(const Peer &target, QString route, const QUrlQuery &query,
                                        const QJsonObject &data, QFile *file)
{
    QUrl url;
    url.setScheme("https");
    url.setHost(target.host.toString());
    url.setPort(target.port);
    url.setPath(api + route);
    url.setQuery(query);
    QNetworkRequest request(url);
    auto config = tls;
    config.setPeerVerifyMode(QSslSocket::VerifyPeer);
    request.setSslConfiguration(config);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    request.setTransferTimeout(route == "register" ? 5000 : 125000);
    request.setRawHeader("Connection", "close");
    request.setHeader(QNetworkRequest::ContentTypeHeader, file ? "application/octet-stream" : "application/json");
    if (file)
        request.setHeader(QNetworkRequest::ContentLengthHeader, file->size());
    auto *reply = file ? network->post(request, file)
                       : network->post(request, QJsonDocument(data).toJson(QJsonDocument::Compact));
    if (file)
        file->setParent(reply);
    const auto pin = target.fingerprint;
    connect(reply, &QNetworkReply::sslErrors, this, [reply, pin](const QList<QSslError> &errors) {
        if (digest(reply->sslConfiguration().peerCertificate()) != pin)
            return;
        for (const auto &error : errors)
            if (error.error() != QSslError::SelfSignedCertificate && error.error() != QSslError::HostNameMismatch)
                return;
        reply->ignoreSslErrors(errors);
    });
    connect(reply, &QNetworkReply::encrypted, this, [reply, pin] {
        if (digest(reply->sslConfiguration().peerCertificate()) != pin)
            reply->abort();
    });
    connect(reply, &QNetworkReply::readyRead, this, [reply] {
        if (reply->bytesAvailable() > 4 * 1024 * 1024)
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
    return reply;
}

void LocalSend::Session::acceptSocket()
{
    auto *socket = qobject_cast<QSslSocket *>(server->nextPendingConnection());
    if (!socket)
        return;
    if (phase == End || socket->peerCertificate().isNull() || (!testing && !sameNetwork(socket->peerAddress()))
        || server->findChildren<QSslSocket *>().size() > 48) {
        socket->abort();
        socket->deleteLater();
        return;
    }
    auto *request = new LocalRequest(socket);
    request->begin = [this, request] {
        if (request->url.path() == api + "upload")
            return beginUpload(request);
        request->complete = [this, request] { handle(request); };
        return true;
    };
    request->read();
}

bool LocalSend::Session::manifest(const QJsonObject &entries)
{
    if (entries.isEmpty() || entries.size() > maxFiles)
        return false;
    QSet<QString> names;
    QHash<QString, File> checked;
    qint64 sum = 0;
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        const auto file = it.value().toObject();
        const auto name = file["fileName"].toString().normalized(QString::NormalizationForm_C);
        const auto size = file["size"].toInteger(-1);
        if (it.key().isEmpty() || it.key().size() > 256 || it.key() != file["id"].toString()
            || !safeName(name) || names.contains(name) || size < 0 || size > std::numeric_limits<qint64>::max() - sum)
            return false;
        names.insert(name);
        checked.insert(it.key(), {name, size, file["sha256"].toString().toLower()});
        sum += size;
    }
    for (const auto &name : std::as_const(names))
        for (auto pos = name.indexOf('/'); pos >= 0; pos = name.indexOf('/', pos + 1))
            if (names.contains(name.left(pos)))
                return false;
    total = sum;
    files = std::move(checked);
    return true;
}

void LocalSend::Session::handle(LocalRequest *request)
{
    const auto path = request->url.path();
    const auto host = request->socket->peerAddress();
    if (path == api + "info")
        return request->respond(200, info);
    if (path == api + "cancel") {
        if (sessionId.isEmpty() || QUrlQuery(request->url).queryItemValue("sessionId", QUrl::FullyDecoded) != sessionId
            || request->fingerprint != peer.fingerprint || host != peer.host)
            return request->respond(403);
        request->respond(200);
        return finish("declined");
    }
    const auto payload = QJsonDocument::fromJson(request->body).object();
    const bool registration = path == api + "register";
    if (!registration && path != api + "prepare-upload")
        return request->respond(404);
    const auto remote = registration ? payload : payload["info"].toObject();
    const int port = remote["port"].toInt();
    if (remote["protocol"] != "https" || remote["fingerprint"].toString().toUpper() != request->fingerprint
        || port < 1 || port > 65535)
        return request->respond(403);
    const Peer candidate{host, quint16(port), request->fingerprint};
    if (registration) {
        remember(candidate, remote);
        return request->respond(200, info);
    }
    if (!sources.isEmpty() || phase != Search)
        return request->respond(409);
    if (!manifest(payload["files"].toObject()))
        return request->respond(400);
    phase = Offer;
    peer = candidate;
    offer = request;
    request->interrupted = [this] { finish(); };
    timeout->start(120000);
    notify("offer", {{"alias", remote["alias"].toString().left(128)}, {"host", host.toString()},
                     {"count", files.size()}, {"total", total}, {"name", files.cbegin()->name}});
}

void LocalSend::Session::acceptFolder(const QUrl &folder)
{
    if (!offer || !folder.isLocalFile() || !folder.host().isEmpty() || !QFileInfo(folder.toLocalFile()).isDir())
        return finish();
    destination = std::make_unique<QTemporaryDir>(QDir(folder.toLocalFile()).filePath("LocalSend-XXXXXX"));
    if (!destination->isValid())
        return finish();
    for (auto it = files.cbegin(); it != files.cend(); ++it)
        tokens.insert(it.key(), token());
    phase = Transfer;
    sessionId = token();
    offer->respond(200, {{"sessionId", sessionId}, {"files", tokens}});
    offer.clear();
    progress(0);
}

bool LocalSend::Session::beginUpload(LocalRequest *request)
{
    const QUrlQuery query(request->url);
    const auto id = query.queryItemValue("fileId", QUrl::FullyDecoded);
    if (phase != Transfer || !destination || request->fingerprint != peer.fingerprint
        || request->socket->peerAddress() != peer.host || query.queryItemValue("sessionId") != sessionId
        || !tokens.contains(id) || query.queryItemValue("token") != tokens.value(id).toString())
        return false;
    tokens.remove(id);
    ++active;
    request->interrupted = [this] { finish(); };
    const auto entry = files.value(id);
    const auto path = destination->filePath(entry.name);
    auto *file = new QFile(path, request);
    if (!QDir().mkpath(QFileInfo(path).absolutePath()) || !file->open(QIODevice::NewOnly | QIODevice::WriteOnly))
        return false;
    auto hash = entry.hash.isEmpty() ? nullptr : std::make_shared<QCryptographicHash>(QCryptographicHash::Sha256);
    request->write = [this, file, hash, entry](QByteArrayView data) {
        if (phase != Transfer || data.size() > entry.size - file->pos()
            || file->write(data.data(), data.size()) != data.size())
            return false;
        if (hash)
            hash->addData(data);
        transferred += data.size();
        progress(transferred);
        return true;
    };
    request->complete = [this, request, file, hash, entry] {
        if (phase != Transfer || file->pos() != entry.size || !file->flush()
            || (hash && QString::fromLatin1(hash->result().toHex()) != entry.hash))
            return request->respond(400);
        file->close();
        request->respond(200);
        if (--active == 0 && tokens.isEmpty())
            finish("done");
    };
    return true;
}

bool LocalSend::Session::collect()
{
    QMimeDatabase mime;
    QHash<QString, QString> paths;
    auto add = [&](const QFileInfo &file, const QDir &parent) {
        if (file.isSymLink() || !file.isFile() || !file.isReadable() || metadata.size() >= maxFiles)
            return false;
        const auto id = token();
        metadata.insert(id, QJsonObject{{"id", id}, {"fileName", parent.relativeFilePath(file.absoluteFilePath())},
            {"size", file.size()}, {"fileType", mime.mimeTypeForFile(file, QMimeDatabase::MatchExtension).name()}});
        paths.insert(id, file.absoluteFilePath());
        return true;
    };
    for (const auto &source : std::as_const(sources)) {
        const QFileInfo root(source);
        if (!root.isAbsolute() || root.isSymLink() || root.isRoot())
            return false;
        if (!root.isDir()) {
            if (!add(root, root.dir()))
                return false;
            continue;
        }
        QDirIterator it(source, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const auto file = it.nextFileInfo();
            if (QThread::currentThread()->isInterruptionRequested() || file.isSymLink()
                || (!file.isDir() && !add(file, root.dir())))
                return false;
        }
    }
    if (!manifest(metadata) || QJsonDocument(metadata).toJson(QJsonDocument::Compact).size() > 4 * 1024 * 1024)
        return false;
    for (auto it = files.begin(); it != files.end(); ++it)
        it->name = paths.value(it.key());
    return true;
}

void LocalSend::Session::prepare(QString pin)
{
    phase = Prepare;
    timeout->start(125000);
    QUrlQuery query;
    if (!pin.isEmpty())
        query.addQueryItem("pin", pin);
    outgoing = post(peer, "prepare-upload", query, {{"info", info}, {"files", metadata}});
    connect(outgoing, &QNetworkReply::finished, this, [this] {
        if (phase != Prepare)
            return;
        const int status = outgoing->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 401) {
            phase = Pin;
            return notify("pin");
        }
        if (status == 403 || status == 204)
            return finish("declined");
        if (status != 200 || outgoing->error())
            return finish();
        const auto response = QJsonDocument::fromJson(outgoing->readAll()).object();
        sessionId = response["sessionId"].toString();
        tokens = response["files"].toObject();
        if (sessionId.isEmpty() || tokens.isEmpty())
            return finish();
        partial = tokens.size() != files.size();
        total = 0;
        for (auto it = tokens.begin(); it != tokens.end(); ++it) {
            if (!files.contains(it.key()) || it.value().toString().isEmpty())
                return finish();
            total += files.value(it.key()).size;
        }
        phase = Transfer;
        progress(0);
        upload();
    });
}

void LocalSend::Session::upload()
{
    if (tokens.isEmpty())
        return finish(partial ? "partial" : "done");
    const auto id = tokens.begin().key();
    const auto entry = files.value(id);
    auto file = std::make_unique<QFile>(entry.name);
    if (QFileInfo(entry.name).isSymLink() || !file->open(QIODevice::ReadOnly) || file->size() != entry.size)
        return cancel();
    const QUrlQuery query{{"sessionId", sessionId}, {"fileId", id}, {"token", tokens.take(id).toString()}};
    outgoing = post(peer, "upload", query, {}, file.release());
    connect(outgoing, &QNetworkReply::uploadProgress, this, [this](qint64 bytes, qint64) {
        if (phase == Transfer)
            progress(transferred + bytes);
    });
    connect(outgoing, &QNetworkReply::finished, this, [this, entry] {
        if (phase != Transfer)
            return;
        if (outgoing->error() || outgoing->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200)
            return cancel();
        transferred += entry.size;
        upload();
    });
}

void LocalSend::Session::command(const QVariantMap &input)
{
    if (input.value("rediscover").toBool()) {
        if (phase == Search && udp)
            announceBurst();
        return;
    }
    if (phase == Offer)
        return acceptFolder(input.value("folder").toUrl());
    if (phase == Pin)
        return prepare(input.value("pin").toString());
    if (phase != Search || sources.isEmpty())
        return;
    const auto id = input.value("id").toString();
#ifdef LOCALSEND_TEST
    if (testing && input.contains("registerPort"))
        return registerPeer({QHostAddress::LocalHost, quint16(input.value("registerPort").toUInt()), id});
    if (testing && input.contains("port"))
        devices.insert(id, {QHostAddress::LocalHost, quint16(input.value("port").toUInt()), id});
#endif
    peer = devices.value(id);
    if (!peer.port || (!testing && !sameNetwork(peer.host)) || !collect())
        return finish();
    prepare();
}

void LocalSend::Session::cancel()
{
    if (phase == End)
        return;
    if (offer)
        offer->respond(403);
    if (phase == Transfer)
        post(peer, "cancel", {{"sessionId", sessionId}}, {});
    finish();
}

LocalSend::LocalSend(QObject *parent) : QObject(parent), session(new Session(this))
{
    session->moveToThread(&thread);
    connect(&thread, &QThread::finished, session, &QObject::deleteLater);
    thread.start();
}

LocalSend::~LocalSend()
{
    thread.requestInterruption();
    thread.quit();
    thread.wait();
}

void LocalSend::start(const QStringList &paths, quint16 port)
{
    QMetaObject::invokeMethod(session, [s = session, paths, port] { s->start(paths, port); });
}

void LocalSend::command(const QVariantMap &input)
{
    QMetaObject::invokeMethod(session, [s = session, input] { s->command(input); });
}

void LocalSend::cancel()
{
    thread.requestInterruption();
    QMetaObject::invokeMethod(session, [s = session] { s->cancel(); });
}
}
