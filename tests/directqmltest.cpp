#include <QQmlComponent>
#include <QQmlEngine>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QtTest>
#include <memory>

class DirectQmlTest : public QObject
{
    Q_OBJECT

private slots:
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

    void importAndTransfer()
    {
        QQmlEngine engine;
        QQmlComponent senderComponent(&engine), receiverComponent(&engine);
        senderComponent.setData(R"(
            import QtQml
            import org.mauikit.share.direct
            SendSession {
                localOnly: true
                requireConfirmation: true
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
                onOfferReceived: function(manifest) { accept(destination) }
            }
        )", QUrl());
        QVERIFY2(senderComponent.isReady(), qPrintable(senderComponent.errorString()));
        QVERIFY2(receiverComponent.isReady(), qPrintable(receiverComponent.errorString()));
        std::unique_ptr<QObject> sender(senderComponent.create()), receiver(receiverComponent.create());
        QVERIFY(sender && receiver);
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
        QVERIFY(sender->setProperty("files", QVariant::fromValue(QList<QUrl>{QUrl::fromLocalFile(file.fileName())})));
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
        QVERIFY(QMetaObject::invokeMethod(sender.get(), "confirmSend"));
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
