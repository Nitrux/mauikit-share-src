#pragma once

#include <QByteArray>
#include <QCborMap>
#include <QStringList>
#include <optional>

namespace MauiKit::Share {
constexpr qsizetype MaxChunk = 256 * 1024;
constexpr qsizetype MaxCiphertext = MaxChunk + 1024;

enum class Stream { Handshake, Ciphertext };
enum class Status { Complete, Incomplete, Invalid };
struct Frame {
    Status status;
    QByteArray body;
};
QByteArray frame(Stream stream, const QByteArray &body);
Frame takeFrame(Stream stream, QByteArray &buffer);

enum class Type : quint8 { Offer = 1, Decision, Chunk, Done, Abort };
struct Chunk {
    quint32 fileId;
    quint64 offset;
    QByteArray data;
};
// Inner messages include the type byte. Only authenticated decryption may feed these decoders.
QByteArray encode(Type type, const QCborMap &fields);
std::optional<QCborMap> decode(Type expected, const QByteArray &message);
QByteArray encodeChunk(const Chunk &chunk);
std::optional<Chunk> decodeChunk(const QByteArray &message);

bool validPath(const QString &path);
bool containedPath(const QString &stagingRoot, const QString &path);
const QStringList &words();
std::optional<QString> normalizeCode(const QString &input, bool offline);
}
