#include "transferstatemachine.h"
#include <protocol/protocol.h>
#include <QCborArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QMap>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QUuid>
#include <atomic>
#include <limits>
#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
std::atomic_int uploads{0}, downloads{0};

bool publish(const QString &from, const QString &to)
{
#ifdef Q_OS_LINUX
    return syscall(SYS_renameat2, AT_FDCWD, QFile::encodeName(from).constData(),
                   AT_FDCWD, QFile::encodeName(to).constData(), RENAME_NOREPLACE) == 0;
#else
    return QDir().rename(from, to);
#endif
}

struct Entry {
    QString path;
    qint64 size;
    QByteArray digest;
    qint64 offset = 0;
};
}

struct TransferStateMachine::Private {
    State phase;
    Endpoint transport;
    std::unique_ptr<AeadChannel> channel;
    QCborMap offer;
    QMap<quint32, Entry> files;
    QMap<quint32, QString> sources;
    QStringList directories, roots, published;
    QString destination;
    std::unique_ptr<QTemporaryDir> staging;
    qint64 bytes = 0, total = 0;
    QMap<quint32, Entry>::iterator current;
    QFile source;
    int rate = 0, peerLimit = 0;
    std::atomic_int *active = nullptr;
    QElapsedTimer pacing;
    qint64 creditedAt = 0;
    qint64 credit = 0; // Thousandths of a byte, shared across all files.

    void startPacing(std::atomic_int &direction)
    {
        if (rate && total) {
            active = &direction;
            ++*active;
        }
        if (active || peerLimit)
            pacing.start();
    }

    int refill()
    {
        // Only local limits are shared. Each peer's requested ceiling is independent.
        int share = active ? qMax(1, rate / active->load()) : peerLimit;
        if (peerLimit)
            share = qMin(share, peerLimit);
        const auto now = pacing.elapsed();
        const auto elapsed = qMin<qint64>(now - creditedAt, 100);
        creditedAt = now;
        credit = qMin<qint64>(qint64(share) * 100, credit + elapsed * share);
        return share;
    }

    bool send(const QByteArray &message)
    {
        return !message.isEmpty() && transport->writable()
            && transport->writeFrame(channel->encrypt(message));
    }

    void stop(State result)
    {
        if (active) {
            --*active;
            active = nullptr;
        }
        source.close();
        staging.reset();
        channel.reset();
        if (transport)
            transport->close();
        phase = result;
    }

    bool fail()
    {
        if (channel && transport && transport->writable())
            send(encode(Type::Abort, {{u"code"_s, u"transfer_failed"_s}}));
        stop(State::Failed);
        return false;
    }

    void load(const QCborMap &map)
    {
        offer = map;
        total = map.value(u"total_bytes"_s).toInteger();
        for (const QCborValue value : map.value(u"items"_s).toArray()) {
            const auto item = value.toMap();
            const auto path = item.value(u"path"_s).toString();
            roots.append(path.section(u'/', 0, 0));
            if (item.value(u"is_dir"_s).toBool())
                directories.append(path);
            else
                files.insert(quint32(item.value(u"file_id"_s).toInteger()),
                             Entry{path, item.value(u"size"_s).toInteger(), item.value(u"sha256"_s).toByteArray()});
        }
        roots.removeDuplicates();
    }

    QString part(quint32 id) const
    {
        return staging->filePath(QString::number(id) + u".part"_s);
    }

    bool prepare(const QString &dest)
    {
        const QFileInfo info(dest);
        if (dest.isEmpty() || !info.isDir() || info.isSymLink())
            return false;
        destination = info.canonicalFilePath();
        const QStorageInfo volume(destination);
        if (destination.isEmpty() || !volume.isValid() || !volume.isReady()
            || volume.isReadOnly() || volume.bytesAvailable() < total)
            return false;
        for (const auto &root : std::as_const(roots)) {
            const QFileInfo target(QDir(destination).filePath(root));
            if (target.exists() || target.isSymLink())
                return false;
        }
        const auto id = offer.value(u"transfer_id"_s).toString();
        staging = std::make_unique<QTemporaryDir>(
            QDir(destination).filePath(u".mauishare-staging-"_s + id + u"-XXXXXX"_s));
        if (!staging->isValid() || !QDir(staging->path()).mkdir(u"tree"_s))
            return false;
        const auto tree = staging->filePath(u"tree"_s);
        for (const auto &path : std::as_const(directories))
            if (!containedPath(tree, path) || !QDir(tree).mkpath(path))
                return false;
        for (auto it = files.cbegin(); it != files.cend(); ++it) {
            if (!containedPath(tree, it->path) || !QDir(tree).mkpath(QFileInfo(it->path).path()))
                return false;
            QFile file(part(it.key()));
            if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
                return false;
        }
        return true;
    }

    bool receiveChunk(const QByteArray &message)
    {
        const auto chunk = decodeChunk(message);
        if (!chunk)
            return false;
        auto it = files.find(chunk->fileId);
        if (it == files.end() || chunk->offset != quint64(it->offset)
            || chunk->data.size() > it->size - it->offset)
            return false;
        QFile file(part(it.key()));
        if (!containedPath(staging->path(), QFileInfo(file).fileName())
            || !file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::ExistingOnly)
            || file.size() != it->offset || file.write(chunk->data) != chunk->data.size() || !file.flush())
            return false;
        it->offset += chunk->data.size();
        bytes += chunk->data.size();
        if (active)
            credit -= chunk->data.size() * 1000;
        return true;
    }

    bool finish()
    {
        QCborMap results;
        const auto tree = staging->filePath(u"tree"_s);
        for (auto it = files.cbegin(); it != files.cend(); ++it) {
            QFile file(part(it.key()));
            if (it->offset != it->size || !containedPath(staging->path(), QFileInfo(file).fileName())
                || !file.open(QIODevice::ReadOnly) || file.size() != it->size)
                return fail();
            if (!it->digest.isEmpty()) {
                QCryptographicHash hash(QCryptographicHash::Sha256);
                if (!hash.addData(&file) || hash.result() != it->digest)
                    return fail();
            }
            file.close();
            if (!containedPath(tree, it->path) || !publish(file.fileName(), QDir(tree).filePath(it->path)))
                return fail();
            results.insert(qint64(it.key()), QCborMap{{u"received"_s, it->size}, {u"verified"_s, !it->digest.isEmpty()}});
        }
        const auto done = encode(Type::Done, {{u"files"_s, results}});
        if (done.isEmpty())
            return fail();
        for (const auto &root : std::as_const(roots)) {
            const auto target = QDir(destination).filePath(root);
            if (!containedPath(tree, root) || !containedPath(destination, root)
                || !publish(QDir(tree).filePath(root), target)) {
                for (auto it = published.crbegin(); it != published.crend(); ++it)
                    publish(*it, QDir(tree).filePath(QFileInfo(*it).fileName()));
                published.clear();
                return fail();
            }
            published.append(target);
        }
        if (!send(done))
            return fail();
        stop(State::Finished);
        return true;
    }

    bool sendChunk()
    {
        while (current != files.end() && current->offset == current->size)
            ++current;
        if (current == files.end())
            return fail();
        if (!source.isOpen()) {
            source.setFileName(sources.value(current.key()));
            const QFileInfo info(source);
            if (info.isSymLink() || !info.isFile() || !source.open(QIODevice::ReadOnly)
                || source.size() != current->size)
                return fail();
        }
        auto length = qMin<qint64>(MaxChunk, current->size - current->offset);
        if (active || peerLimit) {
            const int share = refill();
            if (credit < qMin<qint64>(length * 1000, qMax<qint64>(1000, qint64(share) * 10)))
                return false;
            length = qMin(length, credit / 1000);
            credit -= length * 1000;
        }
        const auto data = source.read(length);
        if (data.size() != length || !send(encodeChunk({current.key(), quint64(current->offset), data})))
            return fail();
        bytes += length;
        current->offset += length;
        if (current->offset == current->size)
            source.close();
        if (bytes == total)
            phase = State::AwaitDone;
        return true;
    }

    bool incoming(const QByteArray &message)
    {
        if (const auto abort = decode(Type::Abort, message)) {
            stop(abort->value(u"code"_s).toString() == u"cancel" ? State::Cancelled : State::Failed);
            return true;
        }
        switch (phase) {
        case State::AwaitOffer: {
            const auto map = decode(Type::Offer, message);
            if (!map || map->value(u"items"_s).toArray().isEmpty())
                return fail();
            load(*map);
            phase = State::Offered;
            return true;
        }
        case State::AwaitDecision: {
            const auto map = decode(Type::Decision, message);
            if (!map)
                return fail();
            if (!map->value(u"accepted"_s).toBool()) {
                stop(State::Rejected);
                return true;
            }
            const auto offsets = map->value(u"offsets"_s).toMap();
            for (auto it = offsets.begin(); it != offsets.end(); ++it)
                if (!files.contains(quint32(it.key().toInteger())) || it.value().toInteger() != 0)
                    return fail();
            peerLimit = int(map->value(u"bytes_per_second"_s).toInteger());
            startPacing(uploads);
            current = files.begin();
            phase = total ? State::Sending : State::AwaitDone;
            return true;
        }
        case State::Receiving:
            return receiveChunk(message) || fail();
        case State::AwaitDone: {
            const auto map = decode(Type::Done, message);
            if (!map)
                return fail();
            const auto results = map->value(u"files"_s).toMap();
            if (results.size() != files.size())
                return fail();
            for (auto it = files.cbegin(); it != files.cend(); ++it) {
                const auto result = results.value(qint64(it.key())).toMap();
                if (result.value(u"received"_s).toInteger(-1) != it->size
                    || !result.value(u"verified"_s).toBool())
                    return fail();
            }
            stop(State::Finished);
            return true;
        }
        default:
            return fail();
        }
    }
};

TransferStateMachine::TransferStateMachine(Role role, Endpoint transport, std::unique_ptr<AeadChannel> channel)
    : d(std::make_unique<Private>())
{
    d->transport = std::move(transport);
    d->channel = std::move(channel);
    d->phase = role == Role::Sender ? State::Idle : State::AwaitOffer;
    if (!d->transport || !d->channel || d->channel->failed())
        d->stop(State::Failed);
}

TransferStateMachine::~TransferStateMachine() { cancel(); }
TransferStateMachine::State TransferStateMachine::state() const { return d->phase; }
QCborMap TransferStateMachine::manifest() const { return d->offer; }
qint64 TransferStateMachine::transferred() const { return d->bytes; }
QStringList TransferStateMachine::receivedPaths() const { return d->published; }

bool TransferStateMachine::offer(const QStringList &paths, const QString &targetApp)
{
    if (d->phase != State::Idle)
        return false;
    QCborArray items;
    qint64 total = 0;
    qsizetype budget = MaxCiphertext;
    const auto add = [&](const QFileInfo &info, const QString &path) {
        if (!validPath(path) || info.isSymLink() || !info.isReadable()
            || (!info.isDir() && !info.isFile()))
            return false;
        const auto id = qint64(items.size());
        const qint64 size = info.isDir() ? 0 : info.size();
        if (size < 0 || size > std::numeric_limits<qint64>::max() - total)
            return false;
        QCborMap item{{u"file_id"_s, id}, {u"path"_s, path}, {u"size"_s, size},
                      {u"mtime"_s, info.lastModified().toSecsSinceEpoch()}, {u"is_dir"_s, info.isDir()}};
        if (info.isFile()) {
            QFile file(info.absoluteFilePath());
            QCryptographicHash hash(QCryptographicHash::Sha256);
            if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file) || file.pos() != size)
                return false;
            item.insert(u"sha256"_s, hash.result());
            d->sources.insert(quint32(id), info.absoluteFilePath());
        }
        budget -= QCborValue(item).toCbor().size();
        if (budget < 0)
            return false;
        total += size;
        items.append(item);
        return true;
    };

    if (paths.isEmpty())
        return d->fail();
    for (const auto &path : paths) {
        const QFileInfo info(QDir::cleanPath(path));
        if (path.isEmpty() || !add(info, info.fileName()))
            return d->fail();
        if (info.isDir()) {
            const auto parent = info.absoluteDir();
            QDirIterator it(info.absoluteFilePath(), QDir::AllEntries | QDir::Hidden | QDir::System
                            | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                const auto child = it.nextFileInfo();
                if (!add(child, parent.relativeFilePath(child.absoluteFilePath())))
                    return d->fail();
            }
        }
    }
    QCborMap map{{u"transfer_id"_s, QUuid::createUuid().toString(QUuid::WithoutBraces)},
                 {u"total_bytes"_s, total}, {u"items"_s, items}};
    if (!targetApp.isEmpty())
        map.insert(u"target_app"_s, targetApp);
    if (!d->send(encode(Type::Offer, map)))
        return d->fail();
    d->load(map);
    d->phase = State::AwaitDecision;
    return true;
}

void TransferStateMachine::setBandwidthLimit(int bytesPerSecond)
{
    if (d->phase == State::Idle || d->phase == State::AwaitOffer || d->phase == State::Offered)
        d->rate = bytesPerSecond > 0 ? qMax(1024, bytesPerSecond) : 0;
}

bool TransferStateMachine::accept(const QString &destination)
{
    if (d->phase != State::Offered)
        return false;
    QCborMap decision{{u"accepted"_s, true}};
    if (d->rate)
        decision.insert(u"bytes_per_second"_s, d->rate);
    if (!d->transport->readFrame().isEmpty() || !d->prepare(destination)
        || !d->send(encode(Type::Decision, decision)))
        return d->fail();
    d->startPacing(downloads);
    d->phase = State::Receiving;
    return true;
}

bool TransferStateMachine::reject(const QString &reason)
{
    if (d->phase != State::Offered)
        return false;
    if (!d->send(encode(Type::Decision, {{u"accepted"_s, false}, {u"reason"_s, reason}})))
        return d->fail();
    d->stop(State::Rejected);
    return true;
}

bool TransferStateMachine::canSendCancellation() const
{
    return d->channel && d->transport->writable();
}

void TransferStateMachine::cancel()
{
    if (!d->channel)
        return;
    if (d->transport->writable())
        d->send(encode(Type::Abort, {{u"code"_s, u"cancel"_s}}));
    d->stop(State::Cancelled);
}

bool TransferStateMachine::step()
{
    if (!d->channel)
        return false;
    // Apply backpressure between frames as concurrent downloads join or leave.
    if (d->phase == State::Receiving && d->active && d->bytes < d->total) {
        d->refill();
        if (d->credit < 0)
            return false;
    }
    const auto wire = d->transport->readFrame();
    if (!wire.isEmpty())
        return d->incoming(d->channel->decrypt(wire));
    if (d->transport->disconnected())
        return d->fail();
    if (!d->transport->writable())
        return false;
    if (d->phase == State::Sending)
        return d->sendChunk();
    if (d->phase == State::Receiving && d->bytes == d->total)
        return d->finish();
    return false;
}
}
