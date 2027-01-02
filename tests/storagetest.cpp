#include <storagesession.h>
#include <filesystem_p.h>
#include <QStandardPaths>
#include <QLockFile>
#include <QTcpServer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QSignalSpy>
#include <QFile>
#include <QProcess>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSslConfiguration>
#include <QSslCertificate>
#include <QSslSocket>
#include <QTemporaryDir>
#include <QtTest>
#include <QUdpSocket>
#include <QtEndian>
#include <sodium.h>

using namespace MauiKit::Share;
using namespace Qt::StringLiterals;

namespace {
bool connected(const StorageSession &session)
{
    const auto devices = session.devices();
    return devices.size() == 1 && devices.first().toMap().value(u"connected"_s).toBool();
}

QVariantMap reply(QSignalSpy &spy, int request)
{
    if (!request || (spy.isEmpty() && !spy.wait(3000)))
        return {};
    const auto args = spy.takeFirst();
    if (args.first().toInt() != request)
        return {};
    return args.last().toMap();
}
}

class StorageTest : public QObject
{
    Q_OBJECT
    QTemporaryDir config;

private slots:
    void initTestCase()
    {
        QVERIFY(config.isValid());
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(config.path()));
    }

    void qml()
    {
        QCoreApplication::setApplicationName(u"qml"_s);
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import org.mauikit.share.storage\nStorageSession { property string sharedId: deviceIdentity.deviceId }", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> session(component.create());
        QVERIFY(session);
        QVERIFY(!session->property("enabled").toBool());
        QCOMPARE(session->property("deviceId").toString().size(), 64);
        QCOMPARE(session->property("sharedId"), session->property("deviceId"));
    }

#ifdef RELAY_PATH
    void syncSnapshots()
    {
        if (QStandardPaths::findExecutable(u"openssl"_s).isEmpty() || !QSslSocket::supportsSsl())
            QSKIP("Local relay test requires OpenSSL and Qt TLS");

        QCoreApplication::setApplicationName(u"sync-a"_s);
        StorageSession a;
        QCoreApplication::setApplicationName(u"sync-b"_s);
        auto b = std::make_unique<StorageSession>();
        const auto aid = a.deviceId(), bid = b->deviceId();
        QVERIFY(!a.sync()->enabled());
        QVERIFY(!a.sync()->start(u"127.0.0.1"_s, 8443, QString(64, u'a'), {bid}));
        QVERIFY(a.authorize(bid, u"B"_s));
        QVERIFY(b->authorize(aid, u"A"_s));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto cert = dir.filePath("test.pem"), key = dir.filePath("key.pem");
        QCOMPARE(QProcess::execute("openssl", {"req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                                                "-nodes", "-days", "1", "-subj", "/CN=localhost", "-addext",
                                                "subjectAltName=IP:127.0.0.1", "-keyout", key, "-out", cert}), 0);
        const QString tokenA(64, u'a'), tokenB(64, u'b');
        QFile tokens(dir.filePath("tokens.json"));
        QVERIFY(tokens.open(QIODevice::WriteOnly));
        QVERIFY(tokens.setPermissions(QFile::ReadOwner | QFile::WriteOwner));
        QVERIFY(tokens.write(QJsonDocument(QJsonObject{{aid, tokenA}, {bid, tokenB}}).toJson()) > 0);
        tokens.close();
        QProcess relay;
        auto start = [&](int port) {
            relay.start(QString::fromUtf8(RELAY_PATH), {"--port", QString::number(port), "--cert", cert, "--key", key,
                        "--tokens", tokens.fileName(), "--database", dir.filePath("snapshots.sqlite")});
            return relay.waitForReadyRead(10000) ? relay.readLine().trimmed().toInt() : 0;
        };
        const auto previous = QSslConfiguration::defaultConfiguration();
        const auto cleanup = qScopeGuard([&] {
            QSslConfiguration::setDefaultConfiguration(previous);
            relay.kill();
            relay.waitForFinished();
        });
        const auto port = start(0);
        QVERIFY(port > 0);
        const auto host = u"127.0.0.1"_s;
        auto tls = previous;
        const auto certificates = QSslCertificate::fromPath(dir.filePath(u"test.pem"_s));
        QCOMPARE(certificates.size(), 1);
        tls.addCaCertificate(certificates.first());
        QSslConfiguration::setDefaultConfiguration(tls);
        QVERIFY(a.sync()->start(host, port, tokenA, {bid}));
        QTRY_VERIFY(a.sync()->connected());
        QVERIFY(!a.enabled());
        QVERIFY(!a.sync()->publishTabs(bid, {u"file:///tmp/private"_s}));
        QVERIFY(!a.sync()->publishTabs(bid, {u"https://user:secret@example.org/"_s}));
        QVERIFY(!a.sync()->publish(bid, u"tabs"_s, "[]"));
        QVERIFY(!a.sync()->publish(bid, u"bookmarks"_s, QByteArray(512 * 1024 + 1, 'x')));
        const QStringList tabs{u"https://example.org/"_s};
        QVERIFY(a.sync()->publishTabs(bid, tabs, true));
        QVERIFY(b->sync()->start(host, port, tokenB, {aid}));
        QTRY_COMPARE(b->sync()->cachedTabs(aid), tabs);
        QVERIFY(b->sync()->lastSynced(aid, u"tabs"_s).isValid());
        QTRY_VERIFY(a.sync()->onlineDevices().contains(bid));
        QVERIFY(b->sync()->publish(aid, u"bookmarks"_s, "sample"));
        QTRY_COMPARE(a.sync()->cached(bid, u"bookmarks"_s), QByteArray("sample"));
        QSignalSpy transitions(a.sync(), &SyncSession::stateChanged);
        relay.kill();
        QVERIFY(relay.waitForFinished());
        QCOMPARE(start(port), port);
        QTRY_VERIFY(transitions.size() >= 2 && a.sync()->onlineDevices().contains(bid));
        QTRY_VERIFY(b->sync()->onlineDevices().contains(aid));
        b.reset();
        QTRY_VERIFY(a.sync()->onlineDevices().isEmpty());
        StorageSession restored;
        QCOMPARE(restored.sync()->cachedTabs(aid), tabs);
        QVERIFY(restored.sync()->lastSynced(aid, u"tabs"_s).isValid());
        QVERIFY(restored.revoke(aid));
        QVERIFY(restored.sync()->cachedTabs(aid).isEmpty());
        QVERIFY(restored.authorize(aid, u"A"_s));
        QVERIFY(restored.sync()->cachedTabs(aid).isEmpty());
    }

#endif

    void persistence()
    {
        QCoreApplication::setApplicationName(u"persistent"_s);
        QString id;
        {
            StorageSession session;
            id = session.deviceId();
            QCOMPARE(id.size(), 64);
            QVERIFY(!session.authorize(id, u"self"_s));
            QVERIFY(!session.authorize(QString(64, u'0'), u"bad"_s));
            QVERIFY(session.authorize(u"09"_s + QString(62, u'0'), u"peer"_s));
        }
        StorageSession restored;
        QVERIFY(restored.deviceId() == id);
        QCOMPARE(restored.devices().size(), 1);
        QVERIFY(!restored.enabled());
        QVERIFY(restored.revoke(restored.devices().first().toMap().value(u"id"_s).toString()));
        QVERIFY(restored.devices().isEmpty());
    }

    void separatePermissions()
    {
        QCoreApplication::setApplicationName(u"paired-peer"_s);
        const auto peer = DeviceIdentity().deviceId();
        QCOMPARE(peer.size(), 64);
        QCoreApplication::setApplicationName(u"paired-host"_s);
        QTemporaryDir folder;
        QVERIFY(folder.isValid());
        const auto url = QUrl::fromLocalFile(folder.path());
        QString original;
        QVariantList grants;
        {
            StorageSession storage;
            original = storage.deviceId();
            QVERIFY(storage.authorize(peer, u"Storage peer"_s));
            QVERIFY(storage.shareFolder(peer, u"Documents"_s, url, true));
            grants = storage.devices();
        }
        {
            DeviceIdentity identity;
            QCOMPARE(identity.deviceId(), original);
            QVERIFY(identity.flingDevices().isEmpty());
            QSignalSpy changes(&identity, &DeviceIdentity::flingDevicesChanged);
            QVERIFY(!identity.pairFling(original, u"Self"_s));
            QVERIFY(!identity.pairFling(QString(64, u'0'), u"Invalid"_s));
            QVERIFY(!identity.pairFling(peer, u" "_s));
            QVERIFY(identity.pairFling(peer, u"Laptop"_s));
            QVERIFY(!identity.pairFling(peer, u"Duplicate"_s));
            QCOMPARE(changes.count(), 1);
        }
        {
            StorageSession storage;
            auto *identity = storage.deviceIdentity();
            QCOMPARE(storage.devices(), grants);
            QVERIFY(identity->isFlingPaired(peer));
            QCOMPARE(identity->flingDevices().first().toMap().value(u"name"_s).toString(), u"Laptop"_s);
            QVERIFY(identity->unpairFling(peer));
            QCOMPARE(storage.devices(), grants);
            QVERIFY(identity->pairFling(peer, u"Laptop"_s));
            QVERIFY(storage.revoke(peer));
            QVERIFY(identity->isFlingPaired(peer));
            QVERIFY(!storage.shareFolder(peer, u"Documents"_s, url));
            QVERIFY(!storage.enabled());
        }
        {
            StorageSession storage;
            QVERIFY(storage.devices().isEmpty());
            QVERIFY(storage.deviceIdentity()->unpairFling(peer));
        }
        QVERIFY(DeviceIdentity().flingDevices().isEmpty());
    }

    void pairingFileProtection_data()
    {
        QTest::addColumn<QString>("mode");
        for (auto mode : {"permissions", "symlink", "oversized"})
            QTest::newRow(mode) << QString::fromLatin1(mode);
    }

    void pairingFileProtection()
    {
        QFETCH(QString, mode);
        QCoreApplication::setApplicationName(u"pairing-file-"_s + mode);
        const auto peer = u"09"_s + QString(62, u'0');
        QVERIFY(DeviceIdentity().pairFling(peer, u"Laptop"_s));
        const auto path = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
            + u"/mauikit-share-storage/fling.cbor"_s;
        QFile file(path);
        if (mode == u"permissions"_s) {
            QVERIFY(file.setPermissions(file.permissions() | QFile::ReadGroup));
        } else if (mode == u"symlink"_s) {
            QVERIFY(file.rename(path + u".original"_s));
            QVERIFY(file.link(path));
        } else {
            QVERIFY(file.resize(16 * 1024 + 1));
        }
        QFile stored(path);
        QVERIFY(stored.open(QIODevice::ReadOnly));
        const auto before = stored.readAll();
        stored.close();
        DeviceIdentity identity;
        QVERIFY(!identity.deviceId().isEmpty());
        QVERIFY(identity.flingDevices().isEmpty());
        QVERIFY(!identity.pairFling(peer, u"Replacement"_s));
        QVERIFY(stored.open(QIODevice::ReadOnly));
        QCOMPARE(stored.readAll(), before);
    }

    void invalidPairingFile()
    {
        QCoreApplication::setApplicationName(u"invalid-pairings"_s);
        const auto peer = u"09"_s + QString(62, u'0');
        {
            StorageSession storage;
            QVERIFY(storage.authorize(peer, u"Storage peer"_s));
            QVERIFY(storage.deviceIdentity()->pairFling(peer, u"Laptop"_s));
        }
        QFile file(QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
                   + u"/mauikit-share-storage/fling.cbor"_s);
        QVERIFY(!(file.permissions() & (QFile::ReadGroup | QFile::ReadOther)));
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(file.write("invalid"), 7);
        file.close();
        StorageSession storage;
        QCOMPARE(storage.devices().size(), 1);
        QVERIFY(storage.deviceIdentity()->flingDevices().isEmpty());
        QVERIFY(!storage.deviceIdentity()->pairFling(peer, u"Laptop"_s));
        QCOMPARE(file.size(), 7);
    }

    void privateFiles()
    {
        QCoreApplication::setApplicationName(u"private-files"_s);
        const auto dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
            + u"/mauikit-share-storage/"_s;
        const auto identity = dir + u"identity"_s;
        QString original;
        {
            StorageSession session;
            original = session.deviceId();
            QVERIFY(!original.isEmpty());
            QVERIFY(session.authorize(u"09"_s + QString(62, u'0'), u"peer"_s));
        }
        for (const auto &path : {identity, dir + u"devices.cbor"_s}) {
            const auto permissions = QFile::permissions(path);
            QVERIFY(permissions.testFlag(QFile::ReadOwner));
            QVERIFY(!(permissions & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther)));
        }
        QVERIFY(QFile::setPermissions(identity, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup));
        {
            StorageSession blocked;
            QCOMPARE(blocked.startupError(), u"identity"_s);
            QVERIFY(blocked.deviceId().isEmpty());
            QVERIFY(!blocked.start(0, 0));
        }
        QVERIFY(QFile::setPermissions(identity, QFile::ReadOwner | QFile::WriteOwner));
        StorageSession restored;
        QVERIFY(restored.deviceId() == original);
    }

    void existingQtLock()
    {
        QCoreApplication::setApplicationName(u"storage-qt-lock"_s);
        const auto dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
            + u"/mauikit-share-storage"_s;
        QVERIFY(QDir().mkpath(dir));
        QLockFile legacy(dir + u"/session.lock"_s);
        QVERIFY(legacy.tryLock());
        StorageSession blocked;
        QVERIFY(blocked.deviceId().isEmpty());
        QCOMPARE(blocked.startupError(), u"busy"_s);
        legacy.unlock();
        QVERIFY(blocked.retryIdentity());
        QCOMPARE(blocked.deviceId().size(), 64);
    }

    void lockRecovery()
    {
        QCoreApplication::setApplicationName(u"storage-lock"_s);
        QString id;
        {
            StorageSession original;
            id = original.deviceId();
            QCOMPARE(id.size(), 64);
        }
        const auto path = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
            + u"/mauikit-share-storage/session.lock"_s;
        QFile stale(path);
        QVERIFY(stale.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QVERIFY(stale.write("28003\nindex\nb650m\n") > 0);
        stale.close();
        auto first = std::make_unique<StorageSession>();
        QCOMPARE(first->deviceId(), id);
        StorageSession second;
        QCOMPARE(second.startupError(), u"busy"_s);
        QVERIFY(!second.retryIdentity());
        QVERIFY(second.deviceId().isEmpty());
        QVERIFY(!second.deviceIdentity()->pairFling(u"09"_s + QString(62, u'0'), u"Peer"_s));
        QSignalSpy changed(&second, &StorageSession::deviceIdChanged);
        first.reset();
        QTRY_COMPARE_WITH_TIMEOUT(second.deviceId(), id, 5000);
        QCOMPARE(changed.count(), 1);
        QVERIFY(second.startupError().isEmpty());
        QVERIFY(second.start(0, 0));
        QVERIFY(second.port() >= 40834 && second.port() <= 40843);
        second.stop();
        QTcpServer occupied;
        QVERIFY(occupied.listen(QHostAddress::Any));
        QVERIFY(!second.start(occupied.serverPort(), 0));
        QCOMPARE(second.startupError(), u"listen"_s);
        const auto requested = occupied.serverPort();
        occupied.close();
        QVERIFY(second.start(requested, 0));
        QCOMPARE(second.port(), int(requested));
        QVERIFY(second.startupError().isEmpty());
    }

    void requestTypes()
    {
        Storage::Filesystem files;
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QVariantMap folders{{u"docs"_s, Storage::grant(root.path(), true)}};
        QVariantMap request{{u"op"_s, u"write"_s}, {u"alias"_s, u"docs"_s}, {u"path"_s, u"item"_s},
                            {u"data"_s, QByteArray("example")}, {u"offset"_s, 0}, {u"final"_s, true}};
        for (const auto &field : {u"offset"_s, u"final"_s, u"path"_s}) {
            auto invalid = request;
            invalid.insert(field, QByteArray("0"));
            QCOMPARE(files.execute(folders, invalid).value(u"error"_s).toString(), u"invalid_request"_s);
        }
        QVERIFY(!QFileInfo::exists(root.filePath(u"item"_s)));
    }

    void networkScope()
    {
        QCoreApplication::setApplicationName(u"network-scope"_s);
        StorageSession local;
        QVERIFY(!local.startOnNetwork(u"missing-test-interface"_s, u"192.0.2.1"_s, 24));
        QVERIFY(!local.startOnNetwork({}, u"0.0.0.0"_s, 0));
        QVERIFY(!local.startOnNetwork({}, u"::"_s, 0));
        QVERIFY(!local.startOnNetwork({}, u"127.0.0.1"_s, 8));
        QVERIFY(!local.enabled());
        QCOMPARE(local.startupError(), u"network"_s);
        QVERIFY(local.start(0, 0));
        QVERIFY(!local.startOnNetwork({}, u"::1"_s, 128, 0, 0));
        local.stop();
        QVERIFY(!local.enabled());
        QTcpServer check;
        if (check.listen(QHostAddress::LocalHostIPv6)) {
            QVERIFY(local.startOnNetwork({}, u"::1"_s, 128, 0, 0));
            local.stop();
        }
    }

    void discovery()
    {
        QCoreApplication::setApplicationName(u"discovery"_s);
        StorageSession local;
        unsigned char pub[crypto_box_PUBLICKEYBYTES], secret[crypto_box_SECRETKEYBYTES];
        QVERIFY(sodium_init() >= 0);
        QCOMPARE(crypto_box_keypair(pub, secret), 0);
        const QByteArray sender(reinterpret_cast<const char *>(pub), sizeof pub);
        const auto key = QByteArray::fromHex(local.deviceId().toLatin1());
        QCOMPARE(key.size(), crypto_box_PUBLICKEYBYTES);
        QVERIFY(local.authorize(QString::fromLatin1(sender.toHex()), u"peer"_s));
        QUdpSocket socket;
        QVERIFY(socket.bind(QHostAddress(QHostAddress::LocalHost), 0));
        const auto port = socket.localPort();
        socket.close();
        QVERIFY(local.start(0, port));
        const auto announce = [&](const QByteArray &identity, bool corrupt) {
            QByteArray body("MSS1D", 5);
            body.resize(15);
            qToBigEndian<qint64>(QDateTime::currentSecsSinceEpoch(), body.data() + 5);
            qToBigEndian<quint16>(12345, body.data() + 13);
            body.append(identity);
            QByteArray packet(crypto_box_NONCEBYTES + crypto_box_MACBYTES + body.size(), Qt::Uninitialized);
            auto *bytes = reinterpret_cast<unsigned char *>(packet.data());
            randombytes_buf(bytes, crypto_box_NONCEBYTES);
            QCOMPARE(crypto_box_easy(bytes + crypto_box_NONCEBYTES,
                         reinterpret_cast<const unsigned char *>(body.constData()), body.size(), bytes,
                         reinterpret_cast<const unsigned char *>(key.constData()), secret), 0);
            if (corrupt)
                bytes[crypto_box_NONCEBYTES] ^= 1;
            QCOMPARE(socket.writeDatagram(packet, QHostAddress::LocalHost, port), packet.size());
        };
        announce(key, false);
        announce(sender, true);
        QTest::qWait(50);
        QVERIFY(!local.devices().first().toMap().value(u"discovered"_s).toBool());
        announce(sender, false);
        sodium_memzero(secret, sizeof secret);
        QTRY_VERIFY(local.devices().first().toMap().value(u"discovered"_s).toBool());
        QVERIFY(!connected(local));
    }

    void access()
    {
        QTemporaryDir root, outside;
        QVERIFY(root.isValid() && outside.isValid());
        QCoreApplication::setApplicationName(u"alice"_s);
        StorageSession a;
        QCoreApplication::setApplicationName(u"bob"_s);
        StorageSession b;
        const auto aid = a.deviceId(), bid = b.deviceId();
        const auto alias = u"Documents"_s;
        const auto folder = QUrl::fromLocalFile(root.path());
        QVERIFY(a.authorize(bid, u"Bob"_s));
        QVERIFY(b.authorize(aid, u"Alice"_s));
        QVERIFY(a.shareFolder(bid, alias, folder));
        QVERIFY(!a.shareFolder(bid, u"../x"_s, folder));
        QVERIFY(!a.shareFolder(bid, u"config"_s, QUrl::fromLocalFile(config.path())));
        QVERIFY(b.shareFolder(aid, alias, folder, true));
        QVERIFY(QFile::link(outside.path(), root.filePath(u"escape"_s)));
        QVERIFY(a.start(0, 0));
        QVERIFY(b.start(0, 0));
        QVERIFY(!a.connectDevice(bid, u"192.0.2.1"_s, b.port()));
        QVERIFY(!a.connectDevice(bid, u"::1"_s, b.port()));
        QVERIFY(a.connectDevice(bid, u"127.0.0.1"_s, b.port()));
        QTRY_VERIFY(connected(a) && connected(b));
        a.stop();
        QTRY_VERIFY(!connected(a) && !connected(b));
        QVERIFY(a.start(0, 0));
        QVERIFY(a.connectDevice(bid, u"127.0.0.1"_s, b.port()));
        QVERIFY(a.devices().first().toMap().value(u"connecting"_s).toBool());
        QTRY_VERIFY(connected(a) && connected(b));
        QVERIFY(!a.devices().first().toMap().value(u"connecting"_s).toBool());
        QSignalSpy fromB(&a, &StorageSession::requestFinished);
        QSignalSpy fromA(&b, &StorageSession::requestFinished);
        QCOMPARE(reply(fromA, b.list(aid)).value(u"items"_s).toList().size(), 1);
        QCOMPARE(reply(fromA, b.makeDirectory(aid, alias, u"dir"_s)).value(u"error"_s).toString(), u"read_only"_s);
        QVERIFY(reply(fromB, a.makeDirectory(bid, alias, u"dir"_s)).value(u"ok"_s).toBool());
        QVERIFY(reply(fromB, a.makeDirectory(bid, alias, u"escape/sub"_s)).contains(u"error"_s));
        QVERIFY(reply(fromB, a.makeDirectory(bid, alias, u"../sub"_s)).contains(u"error"_s));
        QVERIFY(!QFileInfo::exists(outside.filePath(u"sub"_s)));
        const auto path = u"dir/item"_s;
        const QByteArray data(256 * 1024, 'x');
        QVERIFY(reply(fromB, a.write(bid, alias, path, data, 0, false)).value(u"ok"_s).toBool());
        QVERIFY(!QFileInfo::exists(root.filePath(path)));
        QVERIFY(reply(fromB, a.write(bid, alias, path, "z", 1)).contains(u"error"_s));
        QVERIFY(reply(fromB, a.write(bid, alias, path, "z", data.size())).value(u"ok"_s).toBool());
        QVERIFY(reply(fromB, a.write(bid, alias, path, "overwrite")).contains(u"error"_s));
        const auto first = reply(fromA, b.read(aid, alias, path));
        QVERIFY(first.value(u"data"_s).toByteArray() == data);
        QVERIFY(!first.value(u"eof"_s).toBool());
        const auto last = reply(fromA, b.read(aid, alias, path, data.size()));
        QCOMPARE(last.value(u"data"_s).toByteArray(), QByteArray("z"));
        QVERIFY(last.value(u"eof"_s).toBool());
        QCOMPARE(reply(fromA, b.list(aid, alias, u"dir"_s)).value(u"items"_s).toList().size(), 1);
        QVERIFY(reply(fromB, a.rename(bid, alias, path, u"new"_s)).value(u"ok"_s).toBool());
        QVERIFY(reply(fromB, a.remove(bid, alias, u"new"_s)).value(u"ok"_s).toBool());
        QVERIFY(reply(fromB, a.write(bid, alias, path, data, 0, false)).value(u"ok"_s).toBool());
        QVERIFY(b.unshareFolder(aid, alias));
        QTRY_VERIFY(!connected(a));
        QVERIFY(!QFileInfo::exists(root.filePath(path)));
        QVERIFY(a.connectDevice(bid, u"127.0.0.1"_s, b.port()));
        QTRY_VERIFY(connected(a) && connected(b));
        QVERIFY(reply(fromB, a.list(bid, alias)).contains(u"error"_s));
        QVERIFY(a.revoke(bid));
        QTRY_VERIFY(!connected(b));
        QVERIFY(!a.connectDevice(bid, u"127.0.0.1"_s, b.port()));
        QSignalSpy failed(&b, &StorageSession::connectionFailed);
        QVERIFY(b.connectDevice(aid, u"127.0.0.1"_s, a.port()));
        QTRY_VERIFY(!failed.isEmpty());
        QVERIFY(!connected(b));
        b.stop();
        QVERIFY(!b.enabled());
    }
};

QTEST_GUILESS_MAIN(StorageTest)
#include "storagetest.moc"
