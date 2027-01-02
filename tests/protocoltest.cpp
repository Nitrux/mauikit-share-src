#include <protocol/protocol.h>
#include <QCborArray>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

using namespace MauiKit::Share;
using namespace Qt::StringLiterals;

class ProtocolTest : public QObject
{
    Q_OBJECT

    static QCborMap item(int id, QString path, bool dir = false)
    {
        return {{u"file_id"_s, id}, {u"path"_s, path}, {u"size"_s, 0},
                {u"mtime"_s, -1}, {u"is_dir"_s, dir}};
    }

    static QCborMap offer(QCborArray items)
    {
        return {{u"transfer_id"_s, u"session"_s}, {u"total_bytes"_s, 0}, {u"items"_s, items}};
    }

private slots:
    void frames()
    {
        const auto hello = QByteArray::fromHex("0000000210ab");
        QCOMPARE(frame(Stream::Handshake, QByteArray::fromHex("10ab")), hello);
        auto buffer = hello.first(5);
        QCOMPARE(takeFrame(Stream::Handshake, buffer).status, Status::Incomplete);
        buffer += hello.last(1) + hello;
        QCOMPARE(takeFrame(Stream::Handshake, buffer).body, hello.mid(4));
        QCOMPARE(buffer, hello);
        buffer[4] = 0x12;
        QCOMPARE(takeFrame(Stream::Handshake, buffer).status, Status::Invalid);
        buffer = QByteArray::fromHex("00000ffd");
        QCOMPARE(takeFrame(Stream::Handshake, buffer).status, Status::Invalid);
        for (auto header : {"00040401", "ffffffff", "00000010", "00000000"}) {
            buffer = QByteArray::fromHex(header);
            QCOMPARE(takeFrame(Stream::Ciphertext, buffer).status, Status::Invalid);
        }
        const QByteArray body(MaxCiphertext, 'x');
        buffer = frame(Stream::Ciphertext, body);
        QCOMPARE(takeFrame(Stream::Ciphertext, buffer).body, body);
        QVERIFY(frame(Stream::Ciphertext, body + 'x').isEmpty());
    }

    void chunks()
    {
        const auto bytes = encodeChunk({42, 0x100000002ULL, "a"});
        QCOMPARE(bytes, QByteArray::fromHex("030000002a000000010000000261"));
        const auto chunk = decodeChunk(bytes);
        QVERIFY(chunk.has_value());
        QCOMPARE(chunk->fileId, 42u);
        QCOMPARE(chunk->offset, 0x100000002ULL);
        QCOMPARE(chunk->data, QByteArray("a"));
        QVERIFY(!decodeChunk(bytes.first(13)));
        QVERIFY(!decodeChunk(bytes + QByteArray(MaxChunk, 'x')));
    }

    void paths()
    {
        for (auto path : {"", "/", "/tmp/file", "../a", "a/../b", "a/.", "./x", "a//b",
                          "a/", "a\\b", "C:x", "d:/x", "x/C:y", "a\nb", "a\x7f"})
            QVERIFY(!validPath(QString::fromLatin1(path)));
        QVERIFY(!validPath(QString::fromLatin1("a\0b", 3)));
        QTemporaryDir root;
        QTemporaryDir outside;
        QVERIFY(root.isValid() && outside.isValid());
        QVERIFY(containedPath(root.path(), u"dir/file"_s));
        QVERIFY(QFile::link(outside.path(), root.filePath(u"link"_s)));
        QVERIFY(!containedPath(root.path(), u"link/file"_s));
        QVERIFY(!containedPath(root.path(), u"../file"_s));
    }

    void manifests()
    {
        const auto file = item(1, u"a"_s);
        const auto nested = item(2, u"a/b/c"_s);
        for (const auto &items : {QCborArray{file, nested}, QCborArray{nested, file},
                                  QCborArray{file, item(2, u"a"_s, true)},
                                  QCborArray{file, item(1, u"b"_s)},
                                  QCborArray{item(1, u"../escape"_s)}}) {
            const auto map = offer(items);
            QVERIFY(encode(Type::Offer, map).isEmpty());
            QVERIFY(!decode(Type::Offer, QByteArray(1, char(Type::Offer)) + QCborValue(map).toCbor()));
        }
    }

    void messages()
    {
        const auto roundTrip = [](Type type, const QCborMap &map) {
            const auto bytes = encode(type, map);
            const auto result = decode(type, bytes);
            QVERIFY(result.has_value());
            QCOMPARE(*result, map);
            QVERIFY(!decode(type, bytes + 'x'));
            QVERIFY(!decode(type, bytes.chopped(1)));
        };
        roundTrip(Type::Offer, offer({item(1, u"a"_s, true), item(2, u"a/b"_s)}));
        roundTrip(Type::Decision, {{u"accepted"_s, true}, {u"bytes_per_second"_s, 1024}});
        QVERIFY(encode(Type::Decision, {{u"accepted"_s, true}, {u"bytes_per_second"_s, -1}}).isEmpty());
        QVERIFY(encode(Type::Decision, {{u"accepted"_s, true}, {u"bytes_per_second"_s, u"fast"_s}}).isEmpty());
        roundTrip(Type::Decision, {{u"accepted"_s, true}, {u"offsets"_s, QCborMap{{1, 0}}}});
        const QCborMap result{{u"received"_s, 0}, {u"verified"_s, true}};
        roundTrip(Type::Done, {{u"files"_s, QCborMap{{1, result}}}});
        roundTrip(Type::Abort, {{u"code"_s, u"cancel"_s}});
        QVERIFY(!decode(Type::Decision, QByteArray::fromHex("02a168616363657074656401")));
        QVERIFY(!decode(Type::Offer, encode(Type::Decision, {{u"accepted"_s, true}})));
    }

    void pairing()
    {
        auto list = words();
        QCOMPARE(list.size(), 1024);
        QCOMPARE(list.removeDuplicates(), 0);
        for (const auto &word : list)
            QCOMPARE(word.size(), 4);
        QVERIFY(normalizeCode(u"1305-moon-star"_s, true));
        const auto code = normalizeCode(u" 482 - COPPER - Lantern "_s, false);
        QVERIFY(code.has_value());
        QCOMPARE(*code, u"482-copper-lantern"_s);
        QVERIFY(!normalizeCode(*code, true));
        QVERIFY(normalizeCode(u"1000-copper-lantern"_s, true).has_value());
        QVERIFY(!normalizeCode(u"10000-copper-lantern"_s, false));
        QVERIFY(!normalizeCode(u"482-copper-zzzz"_s, false));
    }
};

QTEST_APPLESS_MAIN(ProtocolTest)
#include "protocoltest.moc"
