#include <nearbypresence_p.h>
#include <lan/beacon.h>
#include <QTemporaryDir>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QtTest>

using namespace MauiKit::Share;
using namespace Qt::StringLiterals;

class NearbyTest : public QObject
{
    Q_OBJECT
    QTemporaryDir config;
    const QHostAddress source{u"192.168.1.10"_s};

private slots:
    void initTestCase()
    {
        QVERIFY(config.isValid());
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(config.path()));
    }

    void defaults()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import org.mauikit.share.direct\nNearbyDiscovery {}", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        auto *discovery = qobject_cast<NearbyDiscovery *>(object.get());
        QVERIFY(discovery);
        QCOMPARE(discovery->visibility(), NearbyDiscovery::Hidden);
        QVERIFY(discovery->temporaryId().isEmpty());
        DeviceIdentity identity;
        QVERIFY(!identity.deviceId().isEmpty());
        QVERIFY(!discovery->start(&identity, {}, u"127.0.0.1"_s, 8, NearbyDiscovery::EveryoneNearby));
        QCOMPARE(discovery->visibility(), NearbyDiscovery::Hidden);
        QVERIFY(discovery->devices().isEmpty());
    }

    void publicWindow()
    {
        DeviceIdentity identity;
        QVERIFY(!identity.deviceId().isEmpty());
        NearbyPresence hidden(identity, NearbyDiscovery::Hidden, 100);
        NearbyPresence sender(identity, NearbyDiscovery::EveryoneNearby, 100);
        NearbyPresence viewer(identity, NearbyDiscovery::EveryoneNearby, 100);
        NearbyPresence privateViewer(identity, NearbyDiscovery::MyDevices, 100);
        QVERIFY(hidden.announcements(100).isEmpty());
        QCOMPARE(sender.remaining(100), 300);
        QCOMPARE(sender.remaining(399), 1);
        QCOMPARE(sender.remaining(400), 0);
        QVERIFY(sender.announcements(400).isEmpty());
        QVERIFY(sender.announcements(99).isEmpty());
        QVERIFY(sender.temporaryId() != viewer.temporaryId());
        const auto packets = sender.announcements(100);
        QCOMPARE(packets.size(), 1);
        const auto packet = packets.first();
        QVERIFY(!decodeBeacon(packet));
        QVERIFY(!packet.contains(QByteArray::fromHex(identity.deviceId().toLatin1())));
        QVERIFY(!hidden.receive(packet, source, 100));
        QVERIFY(!privateViewer.receive(packet, source, 100));
        QVERIFY(!sender.receive(packet, source, 100));
        QVERIFY(!viewer.receive(packet + 'x', source, 100));
        QVERIFY(viewer.receive(packet, source, 100));
        QVERIFY(!viewer.receive(packet, source, 101));
        QCOMPARE(viewer.devices().size(), 1);
        const auto entry = viewer.devices().first().toMap();
        QCOMPARE(entry.value(u"temporaryId"_s).toString(), sender.temporaryId());
        QVERIFY(entry.value(u"deviceId"_s).toString().isEmpty());
        QVERIFY(!entry.value(u"paired"_s).toBool());
        QVERIFY(viewer.expire(115));
        QVERIFY(!viewer.receive(packet, source, 115));
        QVERIFY(viewer.devices().isEmpty());
    }

    void requests()
    {
        QCoreApplication::setApplicationName(u"sender"_s);
        DeviceIdentity first;
        QCoreApplication::setApplicationName(u"recipient"_s);
        DeviceIdentity second;
        NearbyPresence sender(first, NearbyDiscovery::EveryoneNearby, 100);
        NearbyPresence receiver(second, NearbyDiscovery::EveryoneNearby, 100);
        QVERIFY(sender.receive(receiver.announcements(100).first(), source, 100));
        QVERIFY(receiver.receive(sender.announcements(100).first(), source, 100));
        const auto code = u"1234-able-acid"_s;
        const auto target = receiver.temporaryId();
        const auto prompt = sender.request(target, {}, code, 40824, 100);
        QVERIFY(!prompt.isEmpty());
        QVERIFY(!prompt.contains(code.toLatin1()));
        QVERIFY(sender.request(target, second.deviceId(), code, 40824, 100).isEmpty());
        const auto publicRequest = receiver.incoming(prompt, source, 100);
        QCOMPARE(publicRequest.value(u"endpoint"_s).toString(), u"192.168.1.10:40824"_s);
        QVERIFY(publicRequest.value(u"code"_s).toString().isEmpty());
        QVERIFY(receiver.incoming(prompt, source, 100).isEmpty());

        QVERIFY(first.pairFling(second.deviceId(), u"Recipient"_s));
        QVERIFY(second.pairFling(first.deviceId(), u"Sender"_s));
        QVERIFY(sender.receive(receiver.announcements(101).last(), source, 101));
        QVERIFY(receiver.receive(sender.announcements(101).last(), source, 101));
        QVERIFY(sender.request(target, {}, code, 40824, 101).isEmpty());
        QVERIFY(sender.request(target, second.deviceId(), code, 80, 101).isEmpty());
        const auto packet = sender.request(target, second.deviceId(), code, 40824, 101);
        QVERIFY(!packet.isEmpty());
        QVERIFY(packet.size() <= NearbyPresence::MaxPacket);
        QVERIFY(!packet.contains(code.toLatin1()));
        QVERIFY(receiver.incoming(packet, source, 116).isEmpty());
        QVERIFY(receiver.incoming(packet, QHostAddress(u"192.168.1.11"_s), 101).isEmpty());
        QVERIFY(sender.incoming(packet, source, 101).isEmpty());
        auto damaged = packet;
        damaged.back() ^= 1;
        QVERIFY(receiver.incoming(damaged, source, 101).isEmpty());
        const auto offer = receiver.incoming(packet, source, 101);
        QCOMPARE(offer.value(u"code"_s).toString(), code);
        QCOMPARE(offer.value(u"deviceId"_s).toString(), first.deviceId());
        QCOMPARE(offer.value(u"name"_s).toString(), u"Sender"_s);
        QVERIFY(receiver.incoming(packet, source, 102).isEmpty());
        QVERIFY(second.unpairFling(first.deviceId()));
        QVERIFY(receiver.incoming(sender.request(target, second.deviceId(), code, 40824, 103), source, 103).isEmpty());
    }

    void mutualPairing()
    {
        QCoreApplication::setApplicationName(u"pair-left"_s);
        DeviceIdentity left;
        QCoreApplication::setApplicationName(u"pair-right"_s);
        DeviceIdentity right;
        NearbyPresence a(left, NearbyDiscovery::EveryoneNearby, 100);
        NearbyPresence b(right, NearbyDiscovery::EveryoneNearby, 100);
        const QHostAddress other(u"192.168.1.11"_s);
        QVERIFY(a.receive(b.announcements(101).first(), other, 101));
        QVERIFY(b.receive(a.announcements(101).first(), source, 101));
        QVERIFY(a.beginPairing(b.temporaryId(), 101));
        for (const auto &packet : a.pairingPackets())
            b.receivePairing(packet, source);
        QVERIFY(b.pairingState().isEmpty());
        QVERIFY(!a.confirmPairing(u"Laptop"_s));
        QVERIFY(b.beginPairing(a.temporaryId(), 101));
        auto exchange = [&] {
            for (int i = 0; i < 5; ++i) {
                for (const auto &packet : a.pairingPackets()) {
                    QVERIFY(packet.size() <= NearbyPresence::MaxPacket);
                    QVERIFY(!packet.contains(QByteArray::fromHex(left.deviceId().toLatin1())));
                    b.receivePairing(packet, source);
                }
                for (const auto &packet : b.pairingPackets())
                    a.receivePairing(packet, other);
            }
        };
        exchange();
        const auto number = a.pairingState().value(u"number"_s).toString();
        QCOMPARE(number.size(), 6);
        QCOMPARE(b.pairingState().value(u"number"_s).toString(), number);
        QVERIFY(a.confirmPairing(u"Laptop"_s));
        exchange();
        QVERIFY(a.tickPairing(102).isEmpty());
        QVERIFY(b.tickPairing(102).isEmpty());
        QVERIFY(left.flingDevices().isEmpty());
        QVERIFY(right.flingDevices().isEmpty());
        const auto old = a.pairingPackets();
        a.cancelPairing();
        b.cancelPairing();
        QVERIFY(a.beginPairing(b.temporaryId(), 103));
        QVERIFY(b.beginPairing(a.temporaryId(), 103));
        exchange();
        for (const auto &packet : old)
            b.receivePairing(packet, source);
        QVERIFY(b.confirmPairing(u"Desktop"_s));
        QVERIFY(b.tickPairing(104).isEmpty());
        QVERIFY(a.confirmPairing(u"Laptop"_s));
        exchange();
        QCOMPARE(a.tickPairing(105), u"paired"_s);
        QCOMPARE(b.tickPairing(105), u"paired"_s);
        QVERIFY(left.isFlingPaired(right.deviceId()));
        QVERIFY(right.isFlingPaired(left.deviceId()));
        QVERIFY(a.pairingState().isEmpty());
        QVERIFY(b.pairingState().isEmpty());
    }

    void pairingTimeout()
    {
        QCoreApplication::setApplicationName(u"timeout"_s);
        DeviceIdentity identity;
        NearbyPresence a(identity, NearbyDiscovery::EveryoneNearby, 100);
        NearbyPresence b(identity, NearbyDiscovery::EveryoneNearby, 100);
        QVERIFY(a.receive(b.announcements(101).first(), source, 101));
        QVERIFY(a.beginPairing(b.temporaryId(), 101));
        QVERIFY(!a.receive(b.announcements(192).first(), source, 192));
        QCOMPARE(a.tickPairing(192), u"failed"_s);
        QVERIFY(a.pairingState().isEmpty());
        QVERIFY(a.pairingPackets().isEmpty());
        QVERIFY(identity.flingDevices().isEmpty());
    }

    void pairedOnly()
    {
        QCoreApplication::setApplicationName(u"first"_s);
        DeviceIdentity first;
        QCoreApplication::setApplicationName(u"second"_s);
        DeviceIdentity second;
        QVERIFY(first.pairFling(second.deviceId(), u"Desktop"_s));
        NearbyPresence sender(first, NearbyDiscovery::EveryoneNearby, 100);
        NearbyPresence viewer(second, NearbyDiscovery::MyDevices, 100);
        NearbyPresence both(second, NearbyDiscovery::EveryoneNearby, 100);
        const auto packets = sender.announcements(101);
        QCOMPARE(packets.size(), 2);
        QVERIFY(!viewer.receive(packets.last(), source, 101));
        QVERIFY(second.pairFling(first.deviceId(), u"Laptop"_s));
        QCOMPARE(viewer.announcements(101).size(), 1);
        QVERIFY(!viewer.receive(packets.first(), source, 101));
        auto damaged = packets.last();
        damaged[10] ^= 1;
        QVERIFY(!viewer.receive(damaged, source, 101));
        QVERIFY(viewer.receive(packets.last(), source, 101));
        QVERIFY(both.receive(packets.first(), source, 101));
        QVERIFY(both.receive(packets.last(), source, 101));
        QVERIFY(!both.receive(packets.first(), source, 101));
        QCOMPARE(both.devices(), viewer.devices());
        QCOMPARE(viewer.devices().size(), 1);
        const auto entry = viewer.devices().first().toMap();
        QCOMPARE(entry.value(u"name"_s).toString(), u"Laptop"_s);
        QCOMPARE(entry.value(u"deviceId"_s).toString(), first.deviceId());
        QVERIFY(entry.value(u"paired"_s).toBool());
        QVERIFY(second.unpairFling(first.deviceId()));
        QVERIFY(viewer.expire(102));
        QVERIFY(viewer.devices().isEmpty());
        QVERIFY(viewer.announcements(102).isEmpty());
        QVERIFY(!viewer.receive(packets.last(), source, 102));
    }
};

QTEST_GUILESS_MAIN(NearbyTest)
#include "nearbytest.moc"
