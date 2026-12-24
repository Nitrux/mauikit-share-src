#include <lan/beacon.h>
#include <lan/lansession.h>
#include <protocol/protocol.h>
#include <transport/tcptransport.h>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QtTest>

using namespace MauiKit::Share;
using namespace Qt::StringLiterals;
using Phase = LanSession::State;

namespace {
const auto code = u"1234-copper-lantern"_s;

quint16 freePort()
{
    QUdpSocket socket;
    return socket.bind(QHostAddress(QHostAddress::LocalHost), 0) ? socket.localPort() : 0;
}

template<typename Predicate>
bool until(Predicate ready)
{
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 3000) {
        if (ready())
            return true;
        QTest::qWait(5);
    }
    return false;
}

bool listening(LanSession &session)
{
    return until([&] {
        session.step();
        return session.state() == Phase::Listening;
    });
}
}

class LanTest : public QObject
{
    Q_OBJECT
private slots:
    void codec()
    {
        const auto tag = roomTag(1234);
        QCOMPARE(tag, QByteArray::fromHex("094096b5ca29a15a"));
        QVERIFY(roomTag(999).isEmpty());
        const auto packet = encodeBeacon({BeaconKind::Announce, tag, 0x1234});
        QCOMPARE(packet, QByteArray::fromHex("4d5348310102094096b5ca29a15a1234"));
        const auto beacon = decodeBeacon(packet);
        QVERIFY(beacon.has_value());
        QCOMPARE(beacon->port, 0x1234);
        QCOMPARE(beacon->kind, BeaconKind::Announce);
        QVERIFY(!decodeBeacon(packet.chopped(1)));
        QVERIFY(!decodeBeacon(packet + 'x'));
        for (int i : {0, 4, 5}) {
            auto bad = packet;
            bad[i] = 0;
            QVERIFY(!decodeBeacon(bad));
        }
        QVERIFY(encodeBeacon({BeaconKind::WhoHas, tag, 42}).isEmpty());
        QVERIFY(encodeBeacon({BeaconKind::Announce, tag, 0}).isEmpty());
    }

    void collision()
    {
        const auto port = freePort();
        LanSession sender(port);
        QVERIFY(sender.listen(code));
        QCOMPARE(sender.state(), Phase::CheckingRoom);
        QUdpSocket probe;
        const auto packet = encodeBeacon({BeaconKind::Announce, roomTag(1234), 12345});
        QCOMPARE(probe.writeDatagram(packet, QHostAddress::LocalHost, port), 16);
        QVERIFY(until([&] {
            sender.step();
            return sender.state() == Phase::Collision;
        }));
        QVERIFY(sender.code().isEmpty());
        QVERIFY(!sender.takeTransfer());
    }

    void discoveryReply()
    {
        const auto port = freePort();
        LanSession sender(port);
        QVERIFY(sender.listen());
        QVERIFY(listening(sender));
        const auto tag = roomTag(sender.code().left(4).toUShort());
        QUdpSocket probe;
        QVERIFY(probe.bind(QHostAddress(QHostAddress::LocalHost), 0));
        QCOMPARE(probe.writeDatagram(encodeBeacon({BeaconKind::WhoHas, tag, 0}), QHostAddress::LocalHost, port), 16);
        QVERIFY(until([&] {
            sender.step();
            return probe.hasPendingDatagrams();
        }));
        QByteArray reply(17, 0);
        QCOMPARE(probe.readDatagram(reply.data(), reply.size()), 16);
        QCOMPARE(reply.first(16), encodeBeacon({BeaconKind::Announce, tag, sender.port()}));
        sender.cancel();
        QCOMPARE(sender.state(), Phase::Cancelled);
    }

    void invalidEndpoint()
    {
        for (const auto &endpoint : {u"localhost:1234"_s, u"127.0.0.1:0"_s, u"127.0.0.1:65536"_s,
                                    u"[::1]"_s, u"239.255.77.83:40822"_s}) {
            LanSession receiver;
            QVERIFY(!receiver.join(code, endpoint));
            QCOMPARE(receiver.state(), Phase::Failed);
        }
    }

    void connection_data()
    {
        QTest::addColumn<int>("kind");
        QTest::newRow("manual-ipv4") << 0;
        QTest::newRow("discovery") << 1;
        QTest::newRow("wrong-code") << 2;
        QTest::newRow("manual-ipv6") << 3;
    }

    void connection()
    {
        QFETCH(int, kind);
        if (kind == 3) {
            QTcpServer check;
            if (!check.listen(QHostAddress::LocalHostIPv6))
                QSKIP("IPv6 loopback unavailable");
        }
        LanSession sender(freePort());
        QVERIFY(sender.listen(code));
        QVERIFY(listening(sender));
        const auto discovery = freePort();
        LanSession receiver(discovery);
        QUdpSocket probe;
        if (kind == 1) {
            QVERIFY(receiver.join(code));
            const auto packet = encodeBeacon({BeaconKind::Announce, roomTag(1234), sender.port()});
            QCOMPARE(probe.writeDatagram(packet, QHostAddress::LocalHost, discovery), 16);
        } else {
            const auto endpoint = (kind == 3 ? u"[::1]:%1"_s : u"127.0.0.1:%1"_s).arg(sender.port());
            QVERIFY(receiver.join(kind == 2 ? u"1234-apple-lantern"_s : code, endpoint));
        }
        QVERIFY(until([&] {
            sender.step();
            receiver.step();
            const auto expected = kind == 2 ? Phase::Failed : Phase::Ready;
            return sender.state() == expected && receiver.state() == expected;
        }));
        if (kind == 2) {
            QVERIFY(!sender.takeTransfer());
            QVERIFY(sender.code().isEmpty());
            QVERIFY(!sender.listen(code));
            return;
        }
        auto tx = sender.takeTransfer();
        auto rx = receiver.takeTransfer();
        QVERIFY(tx && rx);
        QVERIFY(!sender.takeTransfer());
        QTemporaryDir src, dest;
        QVERIFY(src.isValid() && dest.isValid());
        QFile input(src.filePath(u"payload"_s));
        const QByteArray bytes(MaxChunk + 123, 'm');
        QVERIFY(input.open(QIODevice::WriteOnly));
        QCOMPARE(input.write(bytes), bytes.size());
        input.close();
        QVERIFY(tx->offer({input.fileName()}));
        using State = TransferStateMachine::State;
        QVERIFY(until([&] {
            tx->step();
            rx->step();
            if (rx->state() == State::Offered)
                rx->accept(dest.path());
            return rx->state() == State::Finished && tx->state() == State::Finished;
        }));
        QFile output(dest.filePath(u"payload"_s));
        QVERIFY(output.open(QIODevice::ReadOnly));
        QVERIFY(output.readAll() == bytes);
    }

    void handshakeLimits()
    {
        for (bool silent : {false, true}) {
            LanSession sender(freePort());
            QVERIFY(sender.listen(code));
            QVERIFY(listening(sender));
            QTcpSocket client;
            client.connectToHost(QHostAddress::LocalHost, sender.port());
            QVERIFY(until([&] {
                sender.step();
                return sender.state() == Phase::Handshake;
            }));
            if (silent) {
                QTest::qWait(5050);
            } else {
                QCOMPARE(client.write(QByteArray::fromHex("ffffffff")), 4);
            }
            QVERIFY(until([&] {
                sender.step();
                return sender.state() == Phase::Failed;
            }));
            QVERIFY(!sender.takeTransfer());
            QVERIFY(sender.code().isEmpty());
        }
    }

    void tcpFrames()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QTcpSocket client;
        client.connectToHost(QHostAddress::LocalHost, server.serverPort());
        QTRY_VERIFY(server.hasPendingConnections());
        auto transport = tcpTransport(std::unique_ptr<QTcpSocket>(server.nextPendingConnection()));
        QVERIFY(transport);
        const auto wire = frame(Stream::Ciphertext, QByteArray(20, 'a'));
        QCOMPARE(client.write(wire.first(6)), 6);
        QTest::qWait(10);
        QVERIFY(transport->readFrame().isEmpty());
        client.write(wire.mid(6) + wire);
        QByteArray received;
        QVERIFY(until([&] {
            received += transport->readFrame();
            return received.size() == 2 * wire.size();
        }));
        QCOMPARE(received, wire + wire);
        const auto full = frame(Stream::Ciphertext, QByteArray(MaxChunk + 13 + 16, 'b'));
        const auto tail = frame(Stream::Ciphertext, QByteArray(300000 - MaxChunk + 13 + 16, 'c'));
        QCOMPARE(client.write(full + tail), full.size() + tail.size());
        QByteArray first, second;
        QVERIFY(until([&] {
            if (first.isEmpty())
                first = transport->readFrame();
            else
                second = transport->readFrame();
            return !second.isEmpty();
        }));
        QVERIFY(first == full);
        QVERIFY(second == tail);

        client.write(QByteArray::fromHex("ffffffff"));
        QVERIFY(until([&] {
            transport->readFrame();
            return transport->disconnected();
        }));
    }
};

QTEST_GUILESS_MAIN(LanTest)
#include "lantest.moc"
