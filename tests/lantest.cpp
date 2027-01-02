#include <lan/beacon.h>
#include <qml/directsessions.h>
#include <QNetworkProxy>
#include <QNetworkProxyFactory>
#include <QScopeGuard>
#include <lan/invitation_p.h>
#include <lan/portmapping_p.h>
#include <QNetworkDatagram>
#include <QtEndian>
#include <lan/lansession.h>
#include <protocol/protocol.h>
#include <transport/tcptransport.h>
#include <transport/udp_p.h>
#include <QDir>
#include <QTemporaryDir>
#include <QTemporaryFile>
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
    void boundedListeners()
    {
        LanSession sender(freePort()), receiver(freePort());
        QVERIFY(sender.listen(code));
        QVERIFY(listening(sender));
        QVERIFY(receiver.listenReturn(code));
        for (auto port : {sender.port(), receiver.port()})
            QVERIFY(port >= 40824 && port <= 40833);
        QVERIFY(sender.port() != receiver.port());
        LanSession conflict(freePort());
        QVERIFY(!conflict.listenReturn(code, sender.port()));
        QCOMPARE(conflict.error(), u"listen_failed"_s);
    }

    void connectionRefused()
    {
        QTcpServer unused;
        QVERIFY(unused.listen(QHostAddress::LocalHost));
        const auto endpoint = u"127.0.0.1:%1"_s.arg(unused.serverPort());
        unused.close();
        LanSession receiver;
        QVERIFY(receiver.join(code, endpoint));
        QVERIFY(until([&] { receiver.step(); return receiver.state() == Phase::Failed; }));
        QCOMPARE(receiver.error(), u"connection_refused"_s);
    }

    void internetGuards()
    {
        const auto link = Invitation::seal(u"fling://"_s, code, {u"8.8.8.8:42310"_s});
        QVERIFY(!link.isEmpty());
        for (const bool local : {false, true}) {
            ReceiveSession receiver;
            QSignalSpy listeners(&receiver, &DirectSession::internetListener);
            QVERIFY(receiver.setProperty("localOnly", local));
            QVERIFY(receiver.setProperty("manualPeerAddress", link));
            QVERIFY(receiver.setProperty("code", local ? code : u"1235-copper-lantern"_s));
            receiver.startInternet();
            QTRY_COMPARE(receiver.error(), u"invalid_lan_request"_s);
            QCOMPARE(listeners.count(), 0);
        }
    }

    void internetFallback()
    {
        // Reject outgoing TCP inside a loopback proxy. Occupy the reverse
        // port so that reaching the fallback never requests router access.
        QTcpServer proxy, occupied;
        QVERIFY(proxy.listen(QHostAddress::LocalHost));
        QVERIFY(occupied.listen(QHostAddress::Any));
        LanSession sender(freePort());
        QVERIFY(sender.listen(code));
        QVERIFY(listening(sender));
        const auto port = sender.port();
        const auto original = QNetworkProxy::applicationProxy();
        const auto restore = qScopeGuard([&] { QNetworkProxy::setApplicationProxy(original); });
        class LoopbackProxy : public QNetworkProxyFactory
        {
        public:
            explicit LoopbackProxy(quint16 port) : port(port) {}
            QList<QNetworkProxy> queryProxy(const QNetworkProxyQuery &query) override
            {
                if (query.queryType() == QNetworkProxyQuery::TcpSocket)
                    return {QNetworkProxy(QNetworkProxy::Socks5Proxy, u"127.0.0.1"_s, port)};
                return {QNetworkProxy(QNetworkProxy::NoProxy)};
            }
            quint16 port;
        };
        QNetworkProxyFactory::setApplicationProxyFactory(new LoopbackProxy(proxy.serverPort()));
        int attempts = 0;
        connect(&proxy, &QTcpServer::newConnection, &proxy, [&] {
            while (auto *socket = proxy.nextPendingConnection()) {
                ++attempts;
                socket->abort();
                socket->deleteLater();
            }
        });
        const QStringList addresses{u"8.8.8.8:42310"_s};
        QVERIFY(sender.connectReturn(Invitation::seal(u"fling-return://"_s, code, addresses)));
        QVERIFY(listening(sender));
        QVERIFY(attempts > 0);
        QCOMPARE(sender.code(), code);
        QCOMPARE(sender.port(), port);

        ReceiveSession receiver;
        QVERIFY(receiver.setProperty("lanPort", int(occupied.serverPort())));
        QVERIFY(receiver.setProperty("code", code));
        QVERIFY(receiver.setProperty("manualPeerAddress", Invitation::seal(u"fling://"_s, code, addresses)));
        receiver.startInternet();
        QTRY_COMPARE(receiver.error(), u"listen_failed"_s);
        QVERIFY(attempts >= 2);

        // A combined invitation should start discovery only after reverse TCP fails.
        QUdpSocket stun;
        QVERIFY(stun.bind(QHostAddress(QHostAddress::LocalHost), 0));
        QTemporaryFile file;
        QVERIFY(file.open());
        SendSession session;
        QVERIFY(session.setProperty("files", QVariant::fromValue(QList<QUrl>{QUrl::fromLocalFile(file.fileName())})));
        QVERIFY(session.setProperty("stunServers", QStringList{u"127.0.0.1:%1"_s.arg(stun.localPort())}));
        QVERIFY(session.setProperty("pairingTimeout", 60));
        QSignalSpy unreachable(&session, &DirectSession::returnUnreachable);
        session.start();
        QTRY_VERIFY(!session.code().isEmpty());
        const auto previousAttempts = attempts;
        QVERIFY(!stun.hasPendingDatagrams());
        session.connectReturn(Invitation::seal(u"fling-return://"_s, session.code(), addresses, u"1.1.1.1:42311"_s));
        QTRY_VERIFY(stun.hasPendingDatagrams());
        QVERIFY(attempts > previousAttempts);
        QCOMPARE(unreachable.count(), 0);
        session.cancel();
    }

    void gatewayProbe_data()
    {
        QTest::addColumn<QByteArray>("reply");
        QTest::addColumn<bool>("available");
        QTest::newRow("PCP") << QByteArray() << true;
        QTest::newRow("NAT-PMP") << QByteArray::fromHex("008000000000000008080808") << true;
        QTest::newRow("Network failure") << QByteArray::fromHex("008000030000000000000000") << false;
        QTest::newRow("Private address") << QByteArray::fromHex("0080000000000000c0a80101") << false;
    }

    void gatewayProbe()
    {
        QFETCH(QByteArray, reply);
        QFETCH(bool, available);
        QUdpSocket router;
        QVERIFY(router.bind(QHostAddress(QHostAddress::LocalHost), 0));
        {
            PortMapping probe;
            probe.probe(router.localAddress(), router.localPort());
            QTRY_VERIFY(router.hasPendingDatagrams());
            auto packet = router.receiveDatagram();
            QCOMPARE(packet.data().size(), 24);
            QCOMPARE(packet.data().left(2), QByteArray::fromHex("0200"));
            if (reply.isEmpty()) {
                QByteArray success(24, 0);
                success[0] = 2;
                success[1] = char(128);
                router.writeDatagram(packet.makeReply(success));
            } else {
                router.writeDatagram(packet.makeReply(QByteArray::fromHex("0080000100000000")));
                QVERIFY(until([&] { probe.finished(); return router.hasPendingDatagrams(); }));
                packet = router.receiveDatagram();
                QCOMPARE(packet.data(), QByteArray(2, 0));
                router.writeDatagram(packet.makeReply(reply));
            }
            QVERIFY(until([&] { return probe.finished(); }));
            QCOMPARE(probe.available(), available);
            QVERIFY(probe.endpoint().isEmpty());
        }
        QVERIFY(!router.hasPendingDatagrams());
    }

    void portMapping_data()
    {
        QTest::addColumn<bool>("natPmp");
        QTest::newRow("PCP") << false;
        QTest::newRow("NAT-PMP") << true;
    }

    void portMapping()
    {
        QFETCH(bool, natPmp);
        QUdpSocket router;
        QVERIFY(router.bind(QHostAddress(QHostAddress::LocalHost), 0));
        {
            PortMapping mapping;
            mapping.start(42000, 300, router.localAddress(), router.localPort());
            QTRY_VERIFY(router.hasPendingDatagrams());
            auto packet = router.receiveDatagram();
            auto response = packet.data();
            QCOMPARE(response.size(), 60);
            QCOMPARE(qFromBigEndian<quint16>(response.constData() + 40), 42000);
            QCOMPARE(qFromBigEndian<quint32>(response.constData() + 4), 300u);
            if (natPmp) {
                router.writeDatagram(packet.makeReply(QByteArray::fromHex("0081000100000000")));
                QVERIFY(until([&] { mapping.finished(); return router.hasPendingDatagrams(); }));
                packet = router.receiveDatagram();
                QCOMPARE(packet.data(), QByteArray(2, 0));
                router.writeDatagram(packet.makeReply(QByteArray::fromHex("008000000000000008080808")));
                QVERIFY(until([&] { mapping.finished(); return router.hasPendingDatagrams(); }));
                packet = router.receiveDatagram();
                QCOMPARE(packet.data().size(), 12);
                response = QByteArray::fromHex("0082000000000000a410a4110000012c");
            } else {
                response[1] = char(129);
                qToBigEndian<quint16>(42001, response.data() + 42);
                response.replace(44, 16, QByteArray::fromHex("00000000000000000000ffff08080808"));
            }
            router.writeDatagram(packet.makeReply(response));
            QVERIFY(until([&] { return mapping.finished(); }));
            QCOMPARE(mapping.endpoint(), u"8.8.8.8:42001"_s);
        }
        QTRY_VERIFY(router.hasPendingDatagrams());
        const auto release = router.receiveDatagram().data();
        QCOMPARE(release.size(), natPmp ? 12 : 60);
        QCOMPARE(qFromBigEndian<quint32>(release.constData() + (natPmp ? 8 : 4)), 0u);
    }

    void igdFallback_data()
    {
        QTest::addColumn<QString>("scenario");
        for (const auto name : {"probe", "mapping", "private", "foreign", "occupied", "permanent", "reassigned"})
            QTest::newRow(name) << QString::fromLatin1(name);
    }

    void igdFallback()
    {
        QFETCH(QString, scenario);
        const QHostAddress host(QHostAddress::LocalHost);
        QUdpSocket router, discovery;
        QTcpServer http;
        QVERIFY(router.bind(host, 0));
        QVERIFY(discovery.bind(host, 0));
        QVERIFY(http.listen(host));
        const bool probe = scenario == u"probe";
        auto mapping = std::make_unique<PortMapping>();
        if (probe)
            mapping->probe(host, router.localPort(), discovery.localPort());
        else
            mapping->start(42000, 300, host, router.localPort(), discovery.localPort());

        QTRY_VERIFY(router.hasPendingDatagrams());
        auto packet = router.receiveDatagram();
        router.writeDatagram(packet.makeReply(QByteArray::fromHex(probe ? "0080000100000000" : "0081000100000000")));
        QVERIFY(until([&] { mapping->finished(); return router.hasPendingDatagrams(); }));
        packet = router.receiveDatagram();
        QCOMPARE(packet.data(), QByteArray(2, 0));
        router.writeDatagram(packet.makeReply(QByteArray::fromHex("008000030000000000000000")));
        QVERIFY(until([&] { mapping->finished(); return discovery.hasPendingDatagrams(); }));
        packet = discovery.receiveDatagram();
        QVERIFY(packet.data().startsWith("M-SEARCH * HTTP/1.1"));
        discovery.writeDatagram(packet.makeReply("HTTP/1.1 200 OK\r\nLOCATION: http://127.0.0.1:"
            + QByteArray::number(http.serverPort()) + "/device.xml\r\n\r\n"));

        auto exchange = [&](const QByteArray &body, bool fault = false) -> QByteArray {
            if (!until([&] {
                if (mapping)
                    mapping->finished();
                return http.hasPendingConnections();
            }))
                return {};
            auto *client = http.nextPendingConnection();
            QByteArray request;
            if (!until([&] {
                request += client->readAll();
                const auto split = request.indexOf("\r\n\r\n");
                if (split < 0)
                    return false;
                for (const auto &line : request.left(split).split('\n'))
                    if (line.toLower().startsWith("content-length:"))
                        return request.size() >= split + 4 + line.mid(15).trimmed().toInt();
                return request.startsWith("GET ");
            }))
                return {};
            const QByteArray status = fault ? "500 Internal Server Error" : "200 OK";
            client->write("HTTP/1.1 " + status + "\r\nContent-Type: text/xml\r\nConnection: close\r\nContent-Length: "
                + QByteArray::number(body.size()) + "\r\n\r\n" + body);
            client->disconnectFromHost();
            return request;
        };
        const QByteArray path = scenario == u"foreign" ? "http://127.0.0.2/control" : "/control";
        QVERIFY(exchange("<root><device><serviceList><service>"
            "<serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType><controlURL>"
            + path + "</controlURL></service></serviceList></device></root>").startsWith("GET /device.xml "));
        if (scenario != u"foreign") {
            const QByteArray ip = scenario == u"private" ? "100.64.0.1" : "8.8.8.8";
            const auto get = exchange("<GetExternalIPAddressResponse><NewExternalIPAddress>" + ip
                + "</NewExternalIPAddress></GetExternalIPAddressResponse>");
            QVERIFY(get.startsWith("POST /control "));
            QVERIFY(get.contains("#GetExternalIPAddress"));
        }
        const bool success = scenario == u"mapping" || scenario == u"reassigned";
        const bool attempt = success || scenario == u"permanent";
        if (scenario == u"occupied")
            QVERIFY(exchange("<GetSpecificPortMappingEntryResponse/>").contains("#GetSpecificPortMappingEntry"));
        QByteArray marker;
        if (attempt) {
            QVERIFY(exchange("<Fault><detail><errorCode>714</errorCode></detail></Fault>", true)
                        .contains("#GetSpecificPortMappingEntry"));
            const auto add = scenario == u"permanent"
                ? exchange("<Fault><errorCode>725</errorCode></Fault>", true)
                : exchange("<AddPortMappingResponse/>");
            QVERIFY(add.contains("#AddPortMapping"));
            QVERIFY(add.contains("<NewInternalClient>127.0.0.1</NewInternalClient>"));
            QVERIFY(add.contains("<NewInternalPort>42000</NewInternalPort>"));
            QVERIFY(add.contains("<NewExternalPort>42000</NewExternalPort>"));
            QVERIFY(add.contains("<NewProtocol>TCP</NewProtocol>"));
            const auto field = [&](const QByteArray &name) {
                const QByteArray start = "<" + name + ">";
                const auto pos = add.indexOf(start) + start.size();
                return add.mid(pos, add.indexOf("</" + name + ">") - pos);
            };
            marker = field("NewPortMappingDescription");
            QVERIFY(marker.startsWith("Fling-"));
            const int lease = field("NewLeaseDuration").toInt();
            QVERIFY(lease > 0 && lease <= 300);
        }
        QVERIFY(until([&] { return mapping->finished(); }));
        QCOMPARE(mapping->available(), probe || success);
        QCOMPARE(mapping->endpoint(), success ? u"8.8.8.8:42000"_s : QString());
        mapping.reset();
        if (attempt) {
            if (!success || scenario == u"reassigned")
                marker = "another application";
            QVERIFY(exchange("<GetSpecificPortMappingEntryResponse><NewInternalClient>127.0.0.1</NewInternalClient>"
                "<NewInternalPort>42000</NewInternalPort><NewPortMappingDescription>" + marker
                + "</NewPortMappingDescription></GetSpecificPortMappingEntryResponse>").contains("#GetSpecificPortMappingEntry"));
            if (scenario == u"mapping")
                QVERIFY(exchange("<DeletePortMappingResponse/>").contains("#DeletePortMapping"));
        }
        QTest::qWait(50);
        QVERIFY(!http.hasPendingConnections());
    }

    void encryptedInvitations()
    {
        const QStringList endpoints{u"8.8.8.8:42310"_s};
        const auto udp = u"fling-udp://"_s;
        const auto reply = u"fling-reply://"_s;
        for (const auto &prefix : {u"fling://"_s, u"fling-return://"_s, udp, reply}) {
            const auto link = Invitation::seal(prefix, code, endpoints);
            QVERIFY(link.startsWith(prefix + u"v2/"_s));
            const auto parsed = Invitation::open(prefix, code.toUpper(), link);
            QVERIFY(parsed);
            QCOMPARE(parsed->endpoints, endpoints);
            QCOMPARE(parsed->code, code);
        }

        const auto reverse = u"fling-return://"_s;
        const auto fallback = u"1.1.1.1:42311"_s;
        const auto combined = Invitation::seal(reverse, code, endpoints, fallback);
        QVERIFY(!combined.contains(fallback));
        const auto decoded = Invitation::open(reverse, code, combined);
        QVERIFY(decoded);
        QCOMPARE(decoded->endpoints, endpoints);
        QCOMPARE(decoded->udpEndpoint, fallback);
        QVERIFY(Invitation::seal(udp, code, endpoints, fallback).isEmpty());
        QVERIFY(Invitation::seal(reverse, code, endpoints, u"192.168.0.1:80"_s).isEmpty());
        QVERIFY(Invitation::seal(reverse, code, endpoints, u"8.8.8.8:0"_s).isEmpty());

        const auto direct = Invitation::seal(u"fling://"_s, code, endpoints);
        QVERIFY(!Invitation::parse(direct));
        LanSession wrongCode;
        QVERIFY(!wrongCode.join(u"1235-copper-lantern"_s, direct));

        auto link = Invitation::seal(udp, code, endpoints);
        QVERIFY(!link.isEmpty());
        QVERIFY(link != Invitation::seal(udp, code, endpoints));
        QVERIFY(!Invitation::open(udp, u"1235-copper-lantern"_s, link));
        QVERIFY(!Invitation::open(reply, code, reply + link.sliced(udp.size())));
        QVERIFY(!Invitation::open(udp, code, udp + u"v2/"_s + QString(800, u'A')));
        QVERIFY(!Invitation::open(udp, code, link + u'='));
        const auto index = link.size() - 3;
        link[index] = link.at(index) == u'A' ? u'B' : u'A';
        QVERIFY(!Invitation::open(udp, code, link));

        const auto legacy = udp + Invitation::create(code, endpoints).sliced(8);
        QVERIFY(Invitation::open(udp, code, legacy));
        QVERIFY(!Invitation::open(udp, u"1235-copper-lantern"_s, legacy));
    }

    void invitations()
    {
        const auto v4 = u"8.8.8.8:42310"_s;
        const auto v6 = u"[2606:4700:4700::1111]:42310"_s;
        const auto text = Invitation::create(code, {u"192.168.0.2:1234"_s, v4, v6, v4});
        QVERIFY(text.startsWith(u"fling://v1/"));
        QVERIFY(!text.contains(v6) && !text.contains(v4) && !text.contains(code));
        const auto legacy = Invitation::parse(u"fling://"_s + v6 + u'/' + code + u"?alt="_s + v4);
        QVERIFY(legacy);
        QCOMPARE(legacy->code, code);
        QCOMPARE(legacy->endpoints, QStringList({v6, v4}));
        QVERIFY(!Invitation::parse(text + u'='));
        QVERIFY(!Invitation::parse(u"fling://v1/!"_s));
        QVERIFY(!Invitation::parse(u"fling://v1/"_s + QString(673, u'A')));
        const auto parsed = Invitation::parse(text);
        QVERIFY(parsed);
        QCOMPARE(parsed->code, code);
        QCOMPARE(parsed->endpoints, QStringList({v6, v4}));
        QVERIFY(!Invitation::parse(text + u",127.0.0.1:1234"_s));
        QVERIFY(!Invitation::parse(u"fling://example.org:443/"_s + code));
        QVERIFY(!Invitation::parse(u"fling://8.8.8.8:0/"_s + code));
        QVERIFY(!Invitation::parse(u"fling://8.8.8.8:443/not-a-code"_s));
        for (const auto &endpoint : {u"127.0.0.1:22"_s, u"10.0.0.1:80"_s, u"100.64.1.2:80"_s,
                                     u"[::1]:80"_s, u"[fe80::1]:80"_s, u"[fd00::1]:80"_s}) {
            QVERIFY(Invitation::create(code, {endpoint}).isEmpty());
            LanSession invalid;
            QVERIFY(!invalid.join(u"fling://"_s + endpoint + u'/' + code));
        }
        LanSession ambiguous;
        QVERIFY(!ambiguous.join(text, u"127.0.0.1:1234"_s));
    }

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

    void udpRecovery()
    {
        QUdpSocket peer;
        QVERIFY(peer.bind(QHostAddress(QHostAddress::LocalHost), 0));
        UdpPath path;
        QVERIFY(path.discover(u"127.0.0.1:%1"_s.arg(peer.localPort())));
        const auto next = [&] {
            return until([&] { path.step(); return peer.hasPendingDatagrams(); });
        };
        QVERIFY(next());
        const auto request = peer.receiveDatagram();
        QVERIFY(request.senderPort() >= 40824 && request.senderPort() <= 40833);
        auto response = request.data();
        response.replace(0, 4, QByteArray::fromHex("0101000c"));
        response.append(QByteArray::fromHex("00200008000112345e12a443"));
        peer.writeDatagram(request.makeReply(response));
        QVERIFY(until([&] { path.step(); return !path.address().isEmpty(); }));
        QVERIFY(path.punch(QHostAddress::LocalHost, peer.localPort()));
        QVERIFY(next());
        const auto punch = peer.receiveDatagram();
        QCOMPARE(punch.data(), QByteArray("FL1P"));
        peer.writeDatagram(punch.makeReply("FL1R"));
        QVERIFY(until([&] { path.step(); return path.connected(); }));
        QVERIFY(next());
        QCOMPARE(peer.receiveDatagram().data(), QByteArray("FL1W"));
        auto stream = path.transport();
        QByteArray frame(3004, 'f');
        qToBigEndian<quint32>(3000, frame.data());
        QVERIFY(stream->writeFrame(frame));
        QList<QByteArray> fragments;
        for (int i = 0; i < 3; ++i) {
            QVERIFY(next());
            const auto data = peer.receiveDatagram().data();
            QVERIFY(data.startsWith("FL1D"));
            fragments.append(data);
            if (i != 1)
                peer.writeDatagram(punch.makeReply("FL1A" + data.mid(4, 6)));
        }
        QVERIFY(!stream->writable());
        QVERIFY(next());
        QCOMPARE(peer.receiveDatagram().data(), fragments[1]);
        peer.writeDatagram(punch.makeReply("FL1A" + fragments[1].mid(4, 6)));
        QVERIFY(until([&] { path.step(); return stream->writable(); }));
        for (int index : {2, 0, 2, 1, 0})
            peer.writeDatagram(punch.makeReply(fragments[index]));
        QByteArray result;
        QVERIFY(until([&] { path.step(); result = stream->readFrame(); return !result.isEmpty(); }));
        QCOMPARE(result, frame);
        QVERIFY(stream->readFrame().isEmpty());

        // Negotiate pipelining after exercising a legacy single-frame peer.
        QVERIFY(until([&] {
            path.step();
            while (peer.hasPendingDatagrams())
                peer.receiveDatagram();
            return !path.pending();
        }));
        peer.writeDatagram(punch.makeReply("FL1W"));
        const auto small = MauiKit::Share::frame(Stream::Ciphertext, QByteArray(32, 'a'));
        QVERIFY(stream->writeFrame(small));
        QVERIFY(until([&] { path.step(); return stream->writable(); }));
        for (int i = 0; i < 3; ++i)
            QVERIFY(stream->writeFrame(small));
        QVERIFY(!stream->writable());
        QList<QByteArray> burst;
        for (int i = 0; i < 4; ++i) {
            QVERIFY(next());
            const auto packet = peer.receiveDatagram().data();
            QCOMPARE(packet.first(4), QByteArray("FL1D"));
            QCOMPARE(qFromBigEndian<quint32>(packet.constData() + 4), quint32(i + 2));
            burst.append(packet);
            if (i)
                peer.writeDatagram(punch.makeReply("FL1A" + packet.mid(4, 6)));
        }
        QVERIFY(next());
        QCOMPARE(peer.receiveDatagram().data(), burst.first());
        peer.writeDatagram(punch.makeReply("FL1A" + burst.first().mid(4, 6)));
        QVERIFY(until([&] { path.step(); return !path.pending(); }));

        for (int i : {3, 2, 1, 1}) {
            burst[i].back() = char('a' + i);
            peer.writeDatagram(punch.makeReply(burst[i]));
        }
        QVERIFY(next());
        QVERIFY(stream->readFrame().isEmpty());
        peer.writeDatagram(punch.makeReply(burst.first()));
        for (int i = 0; i < 4; ++i) {
            QVERIFY(until([&] { path.step(); result = stream->readFrame(); return !result.isEmpty(); }));
            QCOMPARE(result, burst[i].mid(14));
        }
        QVERIFY(stream->readFrame().isEmpty());
    }

    void returnValidation()
    {
        LanSession sender(freePort());
        QVERIFY(sender.listen(code));
        QVERIFY(listening(sender));
        QVERIFY(!sender.connectReturn(u"fling-return://127.0.0.1:42800/"_s + code));
        QVERIFY(!sender.connectReturn(u"fling-return://8.8.8.8:42800/1234-apple-lantern"_s));
        QCOMPARE(sender.state(), Phase::Listening);
        LanSession receiver(freePort());
        QVERIFY(!receiver.listenReturn(u"not-a-code"_s));
    }

    void connection_data()
    {
        QTest::addColumn<int>("kind");
        QTest::newRow("manual-ipv4") << 0;
        QTest::newRow("discovery") << 1;
        QTest::newRow("wrong-code") << 2;
        QTest::newRow("manual-ipv6") << 3;
        QTest::newRow("udp-hole-punch") << 4;
        QTest::newRow("udp-cancel-sender") << 5;
        QTest::newRow("udp-cancel-receiver") << 6;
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
        UdpPath a, b;
        if (kind >= 4) {
            // Answer STUN locally. No external DNS, traffic or router configuration.
            QVERIFY(probe.bind(QHostAddress(QHostAddress::LocalHost), 0));
            for (auto *path : {&a, &b}) {
                QVERIFY(path->discover(u"127.0.0.1:%1"_s.arg(probe.localPort())));
                QVERIFY(until([&] { path->step(); return probe.hasPendingDatagrams(); }));
                const auto request = probe.receiveDatagram();
                auto reply = request.data();
                QCOMPARE(reply.size(), 20);
                QCOMPARE(reply.left(8), QByteArray::fromHex("000100002112a442"));
                reply.replace(0, 4, QByteArray::fromHex("0101000c"));
                reply.append(QByteArray::fromHex("00200008000100005e12a443"));
                qToBigEndian<quint16>(request.senderPort() ^ 0x2112, reply.data() + 26);
                auto wrong = reply;
                wrong[8] ^= 1;
                probe.writeDatagram(request.makeReply(wrong));
                QTest::qWait(10);
                path->step();
                QVERIFY(path->address().isEmpty());
                probe.writeDatagram(request.makeReply(reply));
                QVERIFY(until([&] { path->step(); return !path->address().isEmpty(); }));
                QCOMPARE(path->address(), u"127.0.0.1:%1"_s.arg(request.senderPort()));
            }
            QVERIFY(a.punch(QHostAddress::LocalHost, b.address().section(u':', 1).toUShort()));
            QVERIFY(b.punch(QHostAddress::LocalHost, a.address().section(u':', 1).toUShort()));
            QVERIFY(until([&] { a.step(); b.step(); return a.connected() && b.connected(); }));
            QVERIFY(receiver.listenReturn(code));
            QVERIFY(sender.useDatagrams(a.transport()));
            QVERIFY(receiver.useDatagrams(b.transport()));
        } else if (kind == 1) {
            QVERIFY(receiver.join(code));
            const auto packet = encodeBeacon({BeaconKind::Announce, roomTag(1234), sender.port()});
            QCOMPARE(probe.writeDatagram(packet, QHostAddress::LocalHost, discovery), 16);
        } else {
            const auto endpoint = (kind == 3 ? u"[::1]:%1"_s : u"127.0.0.1:%1"_s).arg(sender.port());
            QVERIFY(receiver.join(kind == 2 ? u"1234-apple-lantern"_s : code, endpoint));
        }
        QVERIFY(until([&] {
            a.step();
            b.step();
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
            a.step();
            b.step();
            tx->step();
            rx->step();
            if (rx->state() == State::Offered)
                rx->accept(dest.path());
            if (kind >= 5) {
                if (tx->state() == State::Sending && tx->transferred() && rx->state() == State::Receiving)
                    (kind == 5 ? tx : rx)->cancel();
                return tx->state() == State::Cancelled && rx->state() == State::Cancelled;
            }
            return rx->state() == State::Finished && tx->state() == State::Finished;
        }));
        if (kind >= 5) {
            QVERIFY(QDir(dest.path()).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot));
            return;
        }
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

        // Queue several full frames without waiting for a socket flush.
        for (int i = 0; i < 4; ++i)
            QVERIFY(transport->writeFrame(full));
        QVERIFY(!transport->writable());
        QByteArray burst;
        QVERIFY(until([&] {
            burst += client.readAll();
            return transport->writable() && burst.size() == 4 * full.size();
        }));
        QCOMPARE(burst, full.repeated(4));

        client.write(QByteArray::fromHex("ffffffff"));
        QVERIFY(until([&] {
            transport->readFrame();
            return transport->disconnected();
        }));
    }
};

QTEST_GUILESS_MAIN(LanTest)
#include "lantest.moc"
