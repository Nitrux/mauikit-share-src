#include <session/transferstatemachine.h>
#include <protocol/protocol.h>
#include <QCborArray>
#include <QTemporaryDir>
#include <QtTest>

using namespace MauiKit::Share;
using namespace Qt::StringLiterals;
using Machine = TransferStateMachine;
using State = Machine::State;

namespace {
struct Pair {
    std::pair<Endpoint, Endpoint> endpoints = loopbackPair();
    std::unique_ptr<AeadChannel> a, b;

    Pair()
    {
        const auto code = u"1234-copper-lantern"_s;
        PakeSession sender(Role::Sender, Mode::Lan, code);
        PakeSession receiver(Role::Receiver, Mode::Lan, code);
        if (sender.acceptPeer(receiver.publicElement()) && receiver.acceptPeer(sender.publicElement())
            && sender.verify(receiver.confirmation()) && receiver.verify(sender.confirmation())) {
            a = sender.takeChannel();
            b = receiver.takeChannel();
        }
    }
};

bool save(const QString &path, const QByteArray &data)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.flush();
}

bool empty(const QTemporaryDir &dir)
{
    return QDir(dir.path()).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
}

QByteArray sampleOffer()
{
    const QCborMap item{{u"file_id"_s, 1}, {u"path"_s, u"test"_s}, {u"size"_s, 2},
                        {u"mtime"_s, 0}, {u"is_dir"_s, false}, {u"sha256"_s, QByteArray(32, 0)}};
    return encode(Type::Offer, {{u"transfer_id"_s, u"id"_s}, {u"total_bytes"_s, 2},
                                {u"items"_s, QCborArray{item}}});
}
}

class TransferTest : public QObject
{
    Q_OBJECT
private slots:
    void concurrentLimits_data()
    {
        QTest::addColumn<bool>("upload");
        QTest::newRow("upload") << true;
        QTest::newRow("download") << false;
    }

    void concurrentLimits()
    {
        QFETCH(bool, upload);
        QTemporaryDir src, first, second;
        QVERIFY(src.isValid() && first.isValid() && second.isValid());
        const auto path = src.filePath(u"payload"_s);
        constexpr int rate = 100000;
        QVERIFY(save(path, QByteArray(rate / 2, 'x')));
        Pair a, b;
        Machine s1(Role::Sender, std::move(a.endpoints.first), std::move(a.a));
        Machine r1(Role::Receiver, std::move(a.endpoints.second), std::move(a.b));
        Machine s2(Role::Sender, std::move(b.endpoints.first), std::move(b.a));
        Machine r2(Role::Receiver, std::move(b.endpoints.second), std::move(b.b));
        (upload ? s1 : r1).setBandwidthLimit(rate);
        (upload ? s2 : r2).setBandwidthLimit(rate);
        QVERIFY(s1.offer({path}, {}) && s2.offer({path}, {}));
        QVERIFY(r1.step() && r2.step());
        QElapsedTimer clock;
        clock.start();
        QVERIFY(r1.accept(first.path()) && r2.accept(second.path()));
        while (clock.elapsed() < 5000 && (s1.state() != State::Finished || s2.state() != State::Finished)) {
            s1.step();
            r1.step();
            s2.step();
            r2.step();
            QTest::qSleep(2);
        }
        QCOMPARE(s1.state(), State::Finished);
        QCOMPARE(s2.state(), State::Finished);
        // Allow one frame of receive-side read-ahead and timer rounding.
        QVERIFY(clock.elapsed() >= 850);
    }

    void transfer()
    {
        QTemporaryDir src, dest;
        QVERIFY(src.isValid() && dest.isValid());
        QVERIFY(QDir(src.path()).mkpath(u"folder/empty"_s));
        const QByteArray data(2 * MaxChunk + 17, 'a');
        QVERIFY(save(src.filePath(u"folder/data"_s), data));
        QVERIFY(save(src.filePath(u"zero"_s), {}));
        Pair p;
        Machine sender(Role::Sender, std::move(p.endpoints.first), std::move(p.a));
        Machine receiver(Role::Receiver, std::move(p.endpoints.second), std::move(p.b));
        QVERIFY(sender.offer({src.filePath(u"folder"_s), src.filePath(u"zero"_s)}, u"app"_s));
        QVERIFY(receiver.step());
        QCOMPARE(receiver.state(), State::Offered);
        QCOMPARE(receiver.manifest().value(u"target_app"_s).toString(), u"app"_s);
        QVERIFY(empty(dest));
        QVERIFY(receiver.accept(dest.path()));
        QVERIFY(sender.step());
        QVERIFY(sender.step());
        QCOMPARE(sender.transferred(), MaxChunk);
        QVERIFY(!sender.step());
        QCOMPARE(sender.transferred(), MaxChunk);
        QVERIFY(receiver.step());
        QVERIFY(!QFileInfo::exists(dest.filePath(u"folder"_s)));
        for (int i = 0; i < 10; ++i) {
            sender.step();
            receiver.step();
        }
        QCOMPARE(sender.state(), State::Finished);
        QCOMPARE(receiver.state(), State::Finished);
        QCOMPARE(receiver.transferred(), data.size());
        QCOMPARE(receiver.receivedPaths().size(), 2);
        QVERIFY(QFileInfo(dest.filePath(u"folder/empty"_s)).isDir());
        QVERIFY(QFileInfo(dest.filePath(u"zero"_s)).isFile());
        QFile output(dest.filePath(u"folder/data"_s));
        QVERIFY(output.open(QIODevice::ReadOnly));
        QVERIFY(output.readAll() == data);
    }

    void emptyDirectory()
    {
        QTemporaryDir src, dest;
        QVERIFY(QDir(src.path()).mkdir(u"empty"_s));
        Pair p;
        Machine sender(Role::Sender, std::move(p.endpoints.first), std::move(p.a));
        Machine receiver(Role::Receiver, std::move(p.endpoints.second), std::move(p.b));
        QVERIFY(sender.offer({src.filePath(u"empty"_s)}));
        QVERIFY(receiver.step());
        QVERIFY(receiver.accept(dest.path()));
        QVERIFY(!receiver.step());
        QVERIFY(sender.step());
        QVERIFY(receiver.step());
        QVERIFY(sender.step());
        QCOMPARE(sender.state(), State::Finished);
        QVERIFY(QFileInfo(dest.filePath(u"empty"_s)).isDir());
    }

    void interruption_data()
    {
        QTest::addColumn<int>("reason");
        QTest::newRow("reject") << 0;
        QTest::newRow("cancel-sender") << 1;
        QTest::newRow("cancel-receiver") << 2;
        QTest::newRow("collision") << 3;
    }

    void interruption()
    {
        QFETCH(int, reason);
        QTemporaryDir src, dest;
        const auto path = src.filePath(u"file"_s);
        QVERIFY(save(path, QByteArray(MaxChunk + 1, 'a')));
        Pair p;
        Machine sender(Role::Sender, std::move(p.endpoints.first), std::move(p.a));
        Machine receiver(Role::Receiver, std::move(p.endpoints.second), std::move(p.b));
        QVERIFY(sender.offer({path}));
        QVERIFY(receiver.step());
        if (reason == 0) {
            QVERIFY(receiver.reject());
            QVERIFY(sender.step());
            QCOMPARE(sender.state(), State::Rejected);
        } else if (reason == 3) {
            QFile existing(dest.filePath(u"file"_s));
            QVERIFY(save(existing.fileName(), "original"));
            QVERIFY(!receiver.accept(dest.path()));
            QVERIFY(existing.open(QIODevice::ReadOnly));
            QCOMPARE(existing.readAll(), QByteArray("original"));
            return;
        } else {
            QVERIFY(receiver.accept(dest.path()));
            QVERIFY(sender.step());
            QVERIFY(sender.step());
            QVERIFY(receiver.step());
            QVERIFY(!empty(dest));
            if (reason == 1)
                sender.cancel();
            else
                receiver.cancel();
            sender.step();
            receiver.step();
            QCOMPARE(sender.state(), State::Cancelled);
            QCOMPARE(receiver.state(), State::Cancelled);
        }
        QVERIFY(empty(dest));
    }

    void invalidCompletion()
    {
        QTemporaryDir src;
        const auto path = src.filePath(u"file"_s);
        QVERIFY(save(path, "x"));
        for (int fault = 0; fault < 3; ++fault) {
            Pair p;
            QVERIFY(p.a && p.b);
            Machine sender(Role::Sender, std::move(p.endpoints.first), std::move(p.a));
            QVERIFY(sender.offer({path}));
            auto &peer = p.endpoints.second;
            QVERIFY(!peer->readFrame().isEmpty());
            if (fault != 0) {
                QVERIFY(peer->writeFrame(p.b->encrypt(encode(Type::Decision, {{u"accepted"_s, true}}))));
                QVERIFY(sender.step());
                QVERIFY(sender.step());
                QVERIFY(!peer->readFrame().isEmpty());
            }
            const QCborMap result{{u"received"_s, fault == 1 ? 0 : 1}, {u"verified"_s, fault != 2}};
            const auto done = encode(Type::Done, {{u"files"_s, QCborMap{{0, result}}}});
            QVERIFY(peer->writeFrame(p.b->encrypt(done)));
            sender.step();
            QCOMPARE(sender.state(), State::Failed);
        }
    }

    void malformed_data()
    {
        QTest::addColumn<int>("fault");
        QTest::newRow("before-offer") << 0;
        QTest::newRow("before-decision") << 1;
        QTest::newRow("unknown-id") << 2;
        QTest::newRow("gap") << 3;
        QTest::newRow("overwrite") << 4;
        QTest::newRow("overshoot") << 5;
        QTest::newRow("wrong-direction") << 6;
        QTest::newRow("digest") << 7;
        QTest::newRow("disconnect") << 8;
    }

    void malformed()
    {
        QFETCH(int, fault);
        QTemporaryDir dest;
        Pair p;
        QVERIFY(p.a && p.b);
        Machine receiver(Role::Receiver, std::move(p.endpoints.second), std::move(p.b));
        const auto inject = [&](const QByteArray &message) {
            return p.endpoints.first->writeFrame(p.a->encrypt(message));
        };
        if (fault > 0) {
            QVERIFY(inject(sampleOffer()));
            QVERIFY(receiver.step());
        }
        if (fault > 1) {
            QVERIFY(receiver.accept(dest.path()));
            QVERIFY(!p.endpoints.first->readFrame().isEmpty());
        }
        const auto chunk = encodeChunk({1, 0, "x"});
        if (fault == 4 || fault == 8) {
            QVERIFY(inject(chunk));
            QVERIFY(receiver.step());
        }
        switch (fault) {
        case 2: QVERIFY(inject(encodeChunk({2, 0, "x"}))); break;
        case 3: QVERIFY(inject(encodeChunk({1, 1, "x"}))); break;
        case 5: QVERIFY(inject(encodeChunk({1, 0, "xyz"}))); break;
        case 6: QVERIFY(inject(encode(Type::Decision, {{u"accepted"_s, true}}))); break;
        case 7:
            QVERIFY(inject(encodeChunk({1, 0, "xx"})));
            QVERIFY(receiver.step());
            break;
        case 8: p.endpoints.first->close(); break;
        default: QVERIFY(inject(chunk)); break;
        }
        receiver.step();
        QCOMPARE(receiver.state(), State::Failed);
        QVERIFY(empty(dest));
    }
};

QTEST_APPLESS_MAIN(TransferTest)
#include "transfertest.moc"
