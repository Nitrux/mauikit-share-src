#include <QDir>
#include <QElapsedTimer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QSignalSpy>
#include <QNetworkDatagram>
#include <QUdpSocket>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QtTest>
#include <memory>

class DirectQmlTest : public QObject
{
    Q_OBJECT

private slots:
    void stunFallback()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import QtQml\n"
                          "import org.mauikit.share.direct\n"
                          "SendSession { pairingTimeout: 60 }", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> sender(component.create());
        QVERIFY(sender);
        QTemporaryFile file;
        QVERIFY(file.open());
        QVERIFY(sender->setProperty("files", QVariant::fromValue(QList<QUrl>{QUrl::fromLocalFile(file.fileName())})));
        QUdpSocket first, second;
        QStringList servers;
        for (auto *server : {&first, &second}) {
            QVERIFY(server->bind(QHostAddress(QHostAddress::LocalHost), 0));
            servers.append(QStringLiteral("127.0.0.1:%1").arg(server->localPort()));
        }
        QVERIFY(sender->setProperty("stunServers", servers));
        QVERIFY(QMetaObject::invokeMethod(sender.get(), "start"));
        QTRY_VERIFY(!sender->property("code").toString().isEmpty());
        QVERIFY(!first.hasPendingDatagrams() && !second.hasPendingDatagrams());
        const auto invitation = QStringLiteral("fling-udp://8.8.8.8:40824/") + sender->property("code").toString();
        QVERIFY(QMetaObject::invokeMethod(sender.get(), "connectReturn", Q_ARG(QString, invitation), Q_ARG(QString, QString())));
        for (auto *server : {&first, &second}) {
            QTRY_VERIFY(server->hasPendingDatagrams());
            if (server == &first)
                QVERIFY(!second.hasPendingDatagrams());
            const auto request = server->receiveDatagram();
            auto reply = request.data();
            QCOMPARE(reply.size(), 20);
            QCOMPARE(reply.left(8), QByteArray::fromHex("000100002112a442"));
            // Each server returns a loopback mapping, so no peer traffic can start.
            reply.replace(0, 4, QByteArray::fromHex("0101000c"));
            reply.append(QByteArray::fromHex("00200008000181125e12a443"));
            QCOMPARE(server->writeDatagram(request.makeReply(reply)), reply.size());
        }
        QTRY_COMPARE(sender->property("error").toString(), QStringLiteral("return_stun_failed"));
    }

    void pairingExpires()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import QtQml\n"
                          "import org.mauikit.share.direct\n"
                          "SendSession { localOnly: true; pairingTimeout: 2 }", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> sender(component.create());
        QVERIFY(sender);
        QTemporaryFile file;
        QVERIFY(file.open());
        const QList<QUrl> files{QUrl::fromLocalFile(file.fileName())};
        QVERIFY(sender->setProperty("files", QVariant::fromValue(files)));
        QVERIFY(QMetaObject::invokeMethod(sender.get(), "start"));
        QTRY_COMPARE(sender->property("state").toString(), QStringLiteral("waiting"));
        QVERIFY(!sender->property("code").toString().isEmpty());
        QTRY_COMPARE(sender->property("secondsRemaining").toInt(), 1);
        QTRY_COMPARE(sender->property("state").toString(), QStringLiteral("expired"));
        QCOMPARE(sender->property("secondsRemaining").toInt(), 0);
        QVERIFY(sender->property("code").toString().isEmpty());
        QVERIFY(sender->property("localEndpoints").toStringList().isEmpty());
    }

    void importAndTransfer_data()
    {
        QTest::addColumn<int>("cancelSide");
        QTest::addColumn<int>("upload");
        QTest::addColumn<int>("download");
        QTest::newRow("complete") << 0 << 0 << 0;
        QTest::newRow("upload-limited") << 0 << 200000 << 0;
        QTest::newRow("download-limited") << 0 << 0 << 200000;
        QTest::newRow("lower-upload") << 0 << 200000 << 500000;
        QTest::newRow("lower-download") << 0 << 500000 << 200000;
        QTest::newRow("cancel-sender") << 1 << 0 << 0;
        QTest::newRow("cancel-recipient") << 2 << 0 << 0;
        QTest::newRow("cancel-paced") << 2 << 1024 << 0;
    }

    void importAndTransfer()
    {
        QFETCH(int, cancelSide);
        QFETCH(int, upload);
        QFETCH(int, download);
        QQmlEngine engine;
        QQmlComponent senderComponent(&engine), receiverComponent(&engine);
        senderComponent.setData(R"(
            import QtQml
            import org.mauikit.share.direct
            SendSession {
                localOnly: true
                requireConfirmation: true
                property bool cancelAtStart: false
                property double initialTotal: -1
                property bool sawRate: false
                onCountersChanged: if (bytesPerSecond > 0) sawRate = true
                onStateChanged: {
                    if (state === "sending") {
                        initialTotal = totalBytes
                        if (cancelAtStart)
                            cancel()
                    }
                }
                targetApp: "test-app"
                function begin() { start() }
            }
        )", QUrl());
        receiverComponent.setData(R"(
            import QtQml
            import org.mauikit.share.direct
            ReceiveSession {
                localOnly: true
                property url destination
                property bool cancelAtStart: false
                property double initialTotal: -1
                property bool sawRate: false
                onCountersChanged: if (bytesPerSecond > 0) sawRate = true
                onStateChanged: {
                    if (state === "receiving") {
                        initialTotal = totalBytes
                        if (cancelAtStart)
                            cancel()
                    }
                }
                onOfferReceived: function(manifest) { accept(destination) }
            }
        )", QUrl());
        QVERIFY2(senderComponent.isReady(), qPrintable(senderComponent.errorString()));
        QVERIFY2(receiverComponent.isReady(), qPrintable(receiverComponent.errorString()));
        std::unique_ptr<QObject> sender(senderComponent.create()), receiver(receiverComponent.create());
        QVERIFY(sender && receiver);
        QVERIFY(sender->setProperty("bandwidthLimit", upload));
        QVERIFY(receiver->setProperty("bandwidthLimit", download));
        QTemporaryDir src, dest;
        QVERIFY(src.isValid() && dest.isValid());
        QFile file(src.filePath(QStringLiteral("payload")));
        const QByteArray bytes(300000, 'q');
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(bytes), bytes.size());
        file.close();

        QTcpServer reservation;
        QVERIFY(reservation.listen(QHostAddress::LocalHost));
        const auto port = reservation.serverPort();
        reservation.close();
        QVERIFY(sender->setProperty("lanPort", int(port)));
        QList<QUrl> files{QUrl::fromLocalFile(file.fileName())};
        const qint64 extraSize = 16 * 1024 * 1024;
        if (cancelSide) {
            QFile extra(src.filePath(QStringLiteral("extra")));
            QVERIFY(extra.open(QIODevice::WriteOnly));
            QVERIFY(extra.resize(extraSize));
            extra.close();
            files.append(QUrl::fromLocalFile(extra.fileName()));
            QVERIFY((cancelSide == 1 ? sender : receiver)->setProperty("cancelAtStart", true));
        }
        QVERIFY(sender->setProperty("files", QVariant::fromValue(files)));
        QVERIFY(receiver->setProperty("manualPeerAddress", QStringLiteral("127.0.0.1:%1").arg(port)));
        QVERIFY(receiver->setProperty("destination", QUrl::fromLocalFile(dest.path())));

        QSignalSpy sent(sender.get(), SIGNAL(finished()));
        QSignalSpy received(receiver.get(), SIGNAL(finished(QStringList,QString)));
        QVERIFY(sent.isValid() && received.isValid());
        QVERIFY(QMetaObject::invokeMethod(sender.get(), "begin"));
        QTRY_VERIFY(!sender->property("code").toString().isEmpty());
        QVERIFY(sender->property("isLocalMode").toBool());
        QVERIFY(receiver->setProperty("code", sender->property("code")));
        QVERIFY(QMetaObject::invokeMethod(receiver.get(), "start"));
        QTRY_COMPARE(sender->property("state").toString(), QStringLiteral("confirm_send"));
        QTRY_COMPARE(receiver->property("state").toString(), QStringLiteral("awaiting_offer"));
        QCOMPARE(sender->property("bytesSent").toLongLong(), 0);
        QElapsedTimer elapsed;
        elapsed.start();
        QVERIFY(QMetaObject::invokeMethod(sender.get(), "confirmSend"));
        if (cancelSide) {
            QTRY_COMPARE_WITH_TIMEOUT(sender->property("state").toString(), QStringLiteral("cancelled"), 10000);
            QTRY_COMPARE_WITH_TIMEOUT(receiver->property("state").toString(), QStringLiteral("cancelled"), 10000);
            QCOMPARE(sender->property("initialTotal").toLongLong(), bytes.size() + extraSize);
            QCOMPARE(receiver->property("initialTotal").toLongLong(), bytes.size() + extraSize);
            QCOMPARE(sent.count(), 0);
            QCOMPARE(received.count(), 0);
            QVERIFY(QDir(dest.path()).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot));
            return;
        }
        const auto stopped = [](const QObject *session) {
            const auto state = session->property("state").toString();
            return state == u"failed" || state == u"cancelled" || state == u"rejected";
        };
        const bool settled = QTest::qWaitFor([&] {
            return (received.count() && sent.count()) || stopped(sender.get()) || stopped(receiver.get());
        }, 15000);
        const auto summary = [](const QObject *session, const char *counter) {
            return QStringLiteral("state=%1 error=%2 bytes=%3/%4")
                .arg(session->property("state").toString(), session->property("error").toString())
                .arg(session->property(counter).toLongLong())
                .arg(session->property("totalBytes").toLongLong());
        };
        const auto details = QStringLiteral("Sender [%1] Receiver [%2]")
            .arg(summary(sender.get(), "bytesSent"), summary(receiver.get(), "bytesReceived"));
        QVERIFY2(settled && received.count() == 1 && sent.count() == 1, qPrintable(details));
        QCOMPARE(sender->property("state").toString(), QStringLiteral("finished"));
        QCOMPARE(receiver->property("state").toString(), QStringLiteral("finished"));
        if (upload || download) {
            const auto limit = upload && download ? qMin(upload, download) : qMax(upload, download);
            QVERIFY(elapsed.elapsed() >= bytes.size() * 1000 / limit);
            QVERIFY(sender->property("sawRate").toBool());
            QVERIFY(receiver->property("sawRate").toBool());
            QCOMPARE(sender->property("bytesPerSecond").toLongLong(), 0);
            QCOMPARE(receiver->property("bytesPerSecond").toLongLong(), 0);
        }
        QCOMPARE(receiver->property("targetApp").toString(), QStringLiteral("test-app"));
        QCOMPARE(sender->property("bytesSent").toLongLong(), bytes.size());
        QCOMPARE(receiver->property("bytesReceived").toLongLong(), bytes.size());
        QCOMPARE(receiver->property("totalBytes").toLongLong(), bytes.size());
        const auto output = dest.filePath(QStringLiteral("payload"));
        QCOMPARE(receiver->property("receivedPaths").toStringList(), QStringList{output});
        QFile result(output);
        QVERIFY(result.open(QIODevice::ReadOnly));
        QVERIFY(result.readAll() == bytes);
    }

    void invalidRequest()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import org.mauikit.share.direct\nSendSession {}", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> sender(component.create());
        QVERIFY(sender);
        QSignalSpy failed(sender.get(), SIGNAL(failed(QString)));
        QVERIFY(QMetaObject::invokeMethod(sender.get(), "start"));
        QCOMPARE(failed.count(), 1);
        QCOMPARE(sender->property("error").toString(), QStringLiteral("no_files"));
    }
};

QTEST_GUILESS_MAIN(DirectQmlTest)
#include "directqmltest.moc"
