// SPDX-License-Identifier: GPL-3.0-or-later
#include "localsend_p.h"
#include <QTemporaryDir>
#include <QtTest>

using namespace MauiKit::Share;

class LocalSendTest : public QObject
{
    Q_OBJECT
private slots:
    void transfer_data()
    {
        QTest::addColumn<QString>("mode");
        for (auto mode : {"accept", "decline", "wrong-fingerprint", "cancel"})
            QTest::newRow(mode) << QString::fromLatin1(mode);
    }

    void transfer()
    {
        QFETCH(QString, mode);
        QTemporaryDir source, destination;
        QVERIFY(source.isValid() && destination.isValid());
        QVERIFY(QDir(source.path()).mkpath("test/group"));
        QFile file(source.filePath("test/group/one #.txt"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        const QByteArray bytes(300000, 'x');
        QCOMPARE(file.write(bytes), bytes.size());
        file.close();
        QFile empty(source.filePath("test/empty"));
        QVERIFY(empty.open(QIODevice::WriteOnly));
        empty.close();

        LocalSend receiver, sender;
        QVariantMap remote;
        QString inbound, outbound;
        QUrl saved;
        bool offered = false;
        connect(&receiver, &LocalSend::updated, this, [&](QVariantMap event) {
            inbound = event["state"].toString();
            if (inbound == "waiting")
                remote = event;
            if (inbound == "offer") {
                offered = true;
                QCOMPARE(event["count"].toInt(), 2);
                QCOMPARE(event["total"].toLongLong(), bytes.size());
                if (mode == "decline")
                    receiver.cancel();
                else if (mode == "cancel")
                    sender.cancel();
                else
                    receiver.command({{"folder", QUrl::fromLocalFile(destination.path())}});
            }
            if (inbound == "done")
                saved = event["folder"].toUrl();
        });
        connect(&sender, &LocalSend::updated, this, [&](QVariantMap event) {
            outbound = event["state"].toString();
        });
        receiver.start({}, 0);
        sender.start({source.filePath("test")}, 0);
        QTRY_COMPARE(inbound, QString("waiting"));
        QTRY_COMPARE(outbound, QString("searching"));
        if (mode == "wrong-fingerprint")
            remote["id"] = QString(64, '0');
        if (mode == "accept") {
            sender.command({{"registerPort", remote["port"]}, {"id", remote["id"]}});
            QTRY_COMPARE(outbound, QString("peer"));
            sender.command({{"id", remote["id"]}});
        } else {
            sender.command(remote);
        }
        if (mode == "accept") {
            QTRY_COMPARE(outbound, QString("done"));
            QTRY_COMPARE(inbound, QString("done"));
            QFile copy(QDir(saved.toLocalFile()).filePath("test/group/one #.txt"));
            QVERIFY(copy.open(QIODevice::ReadOnly));
            QCOMPARE(copy.readAll(), bytes);
            QVERIFY(QFileInfo::exists(QDir(saved.toLocalFile()).filePath("test/empty")));
        } else {
            QTRY_COMPARE(outbound, mode == "decline" ? QString("declined") : QString("failed"));
            QCOMPARE(offered, mode != "wrong-fingerprint");
            QVERIFY(QDir(destination.path()).isEmpty());
        }
    }
};
QTEST_GUILESS_MAIN(LocalSendTest)
#include "localsendtest.moc"
