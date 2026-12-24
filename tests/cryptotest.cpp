#include <crypto/session.h>
#include <protocol/protocol.h>
#include <QtTest>
#include <sodium.h>

using namespace MauiKit::Share;
using namespace Qt::StringLiterals;

namespace {
const auto code = u"1234-copper-lantern"_s;

struct Pair {
    PakeSession a, b;
    std::unique_ptr<AeadChannel> tx, rx;

    explicit Pair(Mode mode = Mode::Online)
        : a(Role::Sender, mode, code), b(Role::Receiver, mode, code) {}

    bool connectPeers()
    {
        if (!a.acceptPeer(b.publicElement()) || !b.acceptPeer(a.publicElement())
            || !a.verify(b.confirmation()) || !b.verify(a.confirmation()))
            return false;
        unsigned char left[32]{}, right[32]{};
        const bool equal = a.copyRelayToken(left) && b.copyRelayToken(right)
            && sodium_memcmp(left, right, 32) == 0;
        sodium_memzero(left, sizeof left);
        sodium_memzero(right, sizeof right);
        tx = a.takeChannel();
        rx = b.takeChannel();
        return equal && tx && rx;
    }
};
}

class CryptoTest : public QObject
{
    Q_OBJECT
private slots:
    void relayTokenLifetime()
    {
        Pair pair;
        unsigned char buffer[32]{1};
        QVERIFY(!pair.a.copyRelayToken(buffer));
        QVERIFY(sodium_is_zero(buffer, sizeof buffer));
        QVERIFY(pair.connectPeers());
        buffer[0] = 1;
        QVERIFY(!pair.b.copyRelayToken(buffer));
        QVERIFY(sodium_is_zero(buffer, sizeof buffer));
    }

    void exchange()
    {
        for (auto mode : {Mode::Online, Mode::Lan}) {
            Pair pair(mode);
            QVERIFY(pair.connectPeers());
            QVERIFY(!pair.a.takeChannel());
            const QByteArray msg = QByteArray::fromHex("05a164636f64656178");
            const auto first = pair.tx->encrypt(msg);
            const auto second = pair.tx->encrypt(msg);
            const auto reverse = pair.rx->encrypt(msg);
            QCOMPARE(first.size(), msg.size() + 20);
            QVERIFY(first != second && reverse != first);
            QVERIFY(pair.rx->decrypt(first) == msg);
            QVERIFY(pair.rx->decrypt(second) == msg);
            QVERIFY(pair.tx->decrypt(reverse) == msg);
        }
    }

    void mismatch()
    {
        for (int i = 0; i < 3; ++i) {
            PakeSession a(Role::Sender, Mode::Online, code);
            PakeSession b(Role::Receiver, i == 1 ? Mode::Lan : Mode::Online,
                          i == 0 ? u"1234-copper-apple"_s : i == 2 ? u"1235-copper-lantern"_s : code);
            QVERIFY(a.acceptPeer(b.publicElement()));
            QVERIFY(b.acceptPeer(a.publicElement()));
            const auto mac = b.confirmation();
            QCOMPARE(mac.size(), 32);
            QVERIFY(!a.verify(mac));
            QVERIFY(a.failed());
            QVERIFY(a.confirmation().isEmpty());
            QVERIFY(!a.verify(mac));
            QVERIFY(!a.takeChannel());
        }
    }

    void confirmationOrder()
    {
        Pair pair;
        QVERIFY(pair.a.acceptPeer(pair.b.publicElement()));
        QVERIFY(pair.a.confirmation().isEmpty());
        QVERIFY(pair.a.failed());
        Pair other;
        QVERIFY(other.a.acceptPeer(other.b.publicElement()));
        QVERIFY(other.b.acceptPeer(other.a.publicElement()));
        QVERIFY(other.a.verify(other.b.confirmation()));
        auto mac = other.a.confirmation();
        QCOMPARE(mac.size(), 32);
        mac[0] = char(mac.at(0) ^ 1);
        QVERIFY(!other.b.verify(mac));
        QVERIFY(other.b.failed());
        QVERIFY(!other.b.takeChannel());
    }

    void invalidPoints()
    {
        for (const auto &point : {QByteArray(32, 0), QByteArray(32, char(0xff)), QByteArray(31, 1)}) {
            PakeSession a(Role::Sender, Mode::Online, code);
            QVERIFY(!a.acceptPeer(point));
            QVERIFY(a.failed());
            QVERIFY(a.confirmation().isEmpty());
        }
    }

    void attacks_data()
    {
        QTest::addColumn<int>("attack");
        QTest::newRow("length") << 0;
        QTest::newRow("ciphertext") << 1;
        QTest::newRow("tag") << 2;
        QTest::newRow("replay") << 3;
        QTest::newRow("out-of-order") << 4;
        QTest::newRow("wrong-direction") << 5;
        QTest::newRow("oversize") << 6;
        QTest::newRow("truncated") << 7;
    }

    void attacks()
    {
        QFETCH(int, attack);
        Pair pair;
        QVERIFY(pair.connectPeers());
        const auto first = pair.tx->encrypt(QByteArray(1, char(Type::Abort)));
        QCOMPARE(first.size(), 21);
        auto bad = first;
        switch (attack) {
        case 0: bad[3] = char(bad.at(3) ^ 1); break;
        case 1: bad[4] = char(bad.at(4) ^ 1); break;
        case 2: bad[20] = char(bad.at(20) ^ 1); break;
        case 3: QVERIFY(!pair.rx->decrypt(first).isEmpty()); break;
        case 4: bad = pair.tx->encrypt("second"); break;
        case 5: bad = pair.rx->encrypt("reverse"); break;
        case 6: bad = QByteArray::fromHex("00040401") + QByteArray(MaxCiphertext + 1, 0); break;
        case 7: bad.chop(1); break;
        }
        QVERIFY(pair.rx->decrypt(bad).isEmpty());
        QVERIFY(pair.rx->failed());
        QVERIFY(pair.rx->decrypt(first).isEmpty());
        QVERIFY(pair.rx->encrypt("later").isEmpty());
    }

    void sizeLimit()
    {
        Pair pair;
        QVERIFY(pair.connectPeers());
        const QByteArray max(MaxCiphertext - 16, 'x');
        QVERIFY(pair.rx->decrypt(pair.tx->encrypt(max)) == max);
        QVERIFY(pair.tx->encrypt(max + 'x').isEmpty());
        QVERIFY(pair.tx->failed());
    }
};

QTEST_APPLESS_MAIN(CryptoTest)
#include "cryptotest.moc"
