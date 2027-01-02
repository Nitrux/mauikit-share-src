#include "protocol.h"

#include <QCborArray>
#include <QCborStreamReader>
#include <QDir>
#include <QFileInfo>
#include <QMap>
#include <QSet>
#include <QtEndian>
#include <limits>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;

static bool validLength(Stream stream, quint32 size)
{
    return stream == Stream::Handshake ? size >= 1 && size <= 4096 - 4
                                       : size >= 17 && size <= MaxCiphertext;
}

static bool validPhase(char byte)
{
    return byte == 0x10 || byte == 0x11;
}

QByteArray frame(Stream stream, const QByteArray &body)
{
    if (body.size() > MaxCiphertext || !validLength(stream, body.size())
        || (stream == Stream::Handshake && !validPhase(body.front())))
        return {};
    QByteArray result(4, Qt::Uninitialized);
    qToBigEndian<quint32>(body.size(), result.data());
    return result + body;
}

Frame takeFrame(Stream stream, QByteArray &buffer)
{
    if (buffer.size() < 4)
        return {Status::Incomplete, {}};
    const auto length = qFromBigEndian<quint32>(buffer.constData());
    if (!validLength(stream, length)
        || (stream == Stream::Handshake && buffer.size() > 4 && !validPhase(buffer.at(4))))
        return {Status::Invalid, {}};
    if (buffer.size() < 4 + length)
        return {Status::Incomplete, {}};
    auto body = buffer.mid(4, length);
    buffer.remove(0, 4 + length);
    return {Status::Complete, body};
}

bool validPath(const QString &path)
{
    if (!path.isValidUtf16() || path.contains(u'\\'))
        return false;
    for (const auto c : path)
        if (c.category() == QChar::Other_Control)
            return false;
    for (const auto &part : path.split(u'/')) {
        if (part.isEmpty() || part == u"." || part == u".."
            || (part.size() >= 2 && part.at(0).isLetter() && part.at(1) == u':'))
            return false;
    }
    return true;
}

bool containedPath(const QString &stagingRoot, const QString &path)
{
    const QFileInfo root(stagingRoot);
    if (!validPath(path) || !root.isDir() || root.isSymLink())
        return false;
    const auto base = root.canonicalFilePath();
    if (base.isEmpty())
        return false;
    QString current = base;
    for (const auto &part : path.split(u'/')) {
        current = QDir(current).filePath(part);
        const QFileInfo entry(current);
        if (entry.isSymLink() || (entry.exists() && entry.canonicalFilePath() != current))
            return false;
    }
    return true;
}

const QStringList &words()
{
    static const auto list = QString::fromLatin1(
#include "fourletterwords.inc"
    ).split(u' ');
    return list;
}

// Accept codes from senders using the original variable-length vocabulary.
static bool validWord(const QString &word)
{
    static const auto legacy = QString::fromLatin1(
#include "words.inc"
    ).split(u' ');
    return words().contains(word) || legacy.contains(word);
}

std::optional<QString> normalizeCode(const QString &input, bool offline)
{
    auto parts = input.toLower().split(u'-');
    if (parts.size() != 3)
        return {};
    for (auto &part : parts)
        part = part.trimmed();
    const int room = parts[0].toInt();
    if (room < (offline ? 1000 : 100) || room > 9999 || QString::number(room) != parts[0]
        || !validWord(parts[1]) || !validWord(parts[2]))
        return {};
    return parts.join(u'-');
}

QByteArray encodeChunk(const Chunk &chunk)
{
    if (chunk.data.isEmpty() || chunk.data.size() > MaxChunk)
        return {};
    QByteArray message(13, Qt::Uninitialized);
    message[0] = char(Type::Chunk);
    qToBigEndian(chunk.fileId, message.data() + 1);
    qToBigEndian(chunk.offset, message.data() + 5);
    return message + chunk.data;
}

std::optional<Chunk> decodeChunk(const QByteArray &message)
{
    if (message.size() <= 13 || message.size() > 13 + MaxChunk || message.front() != char(Type::Chunk))
        return {};
    return Chunk{qFromBigEndian<quint32>(message.constData() + 1),
                 qFromBigEndian<quint64>(message.constData() + 5), message.mid(13)};
}

static bool validId(const QCborValue &id)
{
    return id.isInteger() && id.toInteger() >= 0 && id.toInteger() <= std::numeric_limits<quint32>::max();
}

static bool count(const QCborValue &value)
{
    return value.isInteger() && value.toInteger() >= 0;
}

static bool validOffer(const QCborMap &map)
{
    const auto transfer = map.value(u"transfer_id"_s);
    const auto target = map.value(u"target_app"_s);
    const auto items = map.value(u"items"_s);
    if (!transfer.isString() || !validPath(transfer.toString()) || transfer.toString().contains(u'/')
        || (!target.isUndefined() && !target.isString()) || !items.isArray()
        || !count(map.value(u"total_bytes"_s)))
        return false;

    auto remaining = map.value(u"total_bytes"_s).toInteger();
    QSet<qint64> ids;
    QMap<QString, bool> paths;
    for (const QCborValue item : items.toArray()) {
        const auto fields = item.toMap();
        const auto id = fields.value(u"file_id"_s);
        const auto path = fields.value(u"path"_s).toString();
        const auto size = fields.value(u"size"_s);
        const auto dir = fields.value(u"is_dir"_s);
        const auto digest = fields.value(u"sha256"_s);
        if (!validId(id) || ids.contains(id.toInteger()) || !validPath(path) || paths.contains(path)
            || !count(size) || size.toInteger() > remaining || !fields.value(u"mtime"_s).isInteger()
            || !dir.isBool() || (dir.toBool() && size.toInteger() != 0)
            || (!digest.isUndefined() && (!digest.isByteArray() || digest.toByteArray().size() != 32)))
            return false;
        ids.insert(id.toInteger());
        paths.insert(path, dir.toBool());
        remaining -= size.toInteger();
    }
    for (auto it = paths.cbegin(); it != paths.cend(); ++it) {
        if (it.value())
            continue;
        const auto prefix = it.key() + u'/';
        const auto child = paths.lowerBound(prefix);
        if (child != paths.end() && child.key().startsWith(prefix))
            return false;
    }
    return remaining == 0;
}

static bool valid(Type type, const QCborMap &map)
{
    switch (type) {
    case Type::Offer:
        return validOffer(map);
    case Type::Decision: {
        const auto reason = map.value(u"reason"_s);
        const auto rate = map.value(u"bytes_per_second"_s);
        if (!rate.isUndefined() && (!rate.isInteger() || rate.toInteger() < 1024
            || rate.toInteger() > std::numeric_limits<int>::max()))
            return false;
        const auto offsets = map.value(u"offsets"_s);
        if (!map.value(u"accepted"_s).isBool() || (!reason.isUndefined() && !reason.isString())
            || (!offsets.isUndefined() && !offsets.isMap()))
            return false;
        const auto entries = offsets.toMap();
        for (auto it = entries.begin(); it != entries.end(); ++it)
            if (!validId(it.key()) || !count(it.value()))
                return false;
        return true;
    }
    case Type::Done: {
        const auto results = map.value(u"files"_s);
        if (!results.isMap())
            return false;
        const auto entries = results.toMap();
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            const auto result = it.value().toMap();
            if (!validId(it.key()) || !count(result.value(u"received"_s))
                || !result.value(u"verified"_s).isBool())
                return false;
        }
        return true;
    }
    case Type::Abort:
        return !map.value(u"code"_s).toString().isEmpty();
    default:
        return false;
    }
}

QByteArray encode(Type type, const QCborMap &fields)
{
    if (!valid(type, fields))
        return {};
    const auto bytes = QCborValue(fields).toCbor();
    if (bytes.size() > MaxCiphertext - 17)
        return {};
    return QByteArray(1, char(type)) + bytes;
}

std::optional<QCborMap> decode(Type expected, const QByteArray &message)
{
    if (message.size() < 2 || message.size() > MaxCiphertext - 16 || message.front() != char(expected))
        return {};
    QCborStreamReader reader(message.constData() + 1, message.size() - 1);
    const auto value = QCborValue::fromCbor(reader);
    if (reader.lastError() != QCborError::NoError || reader.currentOffset() != message.size() - 1
        || !value.isMap() || !valid(expected, value.toMap()))
        return {};
    return value.toMap();
}
}
