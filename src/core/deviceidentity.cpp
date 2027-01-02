#include "deviceidentity.h"
#include <QCborMap>
#include <QDir>
#include <QFileInfo>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <sodium.h>
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
constexpr int Box = crypto_box_NONCEBYTES + crypto_box_MACBYTES;
unsigned char *out(QByteArray &b) { return reinterpret_cast<unsigned char *>(b.data()); }
const unsigned char *in(const QByteArray &b) { return reinterpret_cast<const unsigned char *>(b.constData()); }
}

struct DeviceIdentity::Private {
    QString directory;
    QFile lock;
    QTimer retry;
    QString error;
    QVariantMap paired;
    bool readable = false;

    unsigned char secret[crypto_box_SECRETKEYBYTES]{};
    QByteArray pub;
    ~Private() { sodium_memzero(secret, sizeof secret); }

    bool load(const QString &path)
    {
        const auto name = QFile::encodeName(path);
        const int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        int fd = ::open(name.constData(), O_RDONLY | flags);
        const bool creating = fd < 0 && errno == ENOENT;
        if (creating)
            fd = ::open(name.constData(), O_WRONLY | O_CREAT | O_EXCL | flags, 0600);
        if (fd < 0)
            return false;

        struct stat info{};
        bool ok = fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == geteuid()
            && info.st_nlink == 1 && !(info.st_mode & (S_IRWXG | S_IRWXO));
        if (ok && creating) {
            randombytes_buf(secret, sizeof secret);
            ok = ::write(fd, secret, sizeof secret) == ssize_t(sizeof secret) && fsync(fd) == 0;
        } else if (ok) {
            ok = info.st_size == off_t(sizeof secret) && ::read(fd, secret, sizeof secret) == ssize_t(sizeof secret);
        }
        if (::close(fd) != 0 || !ok) {
            sodium_memzero(secret, sizeof secret);
            return false;
        }
        pub.resize(crypto_box_PUBLICKEYBYTES);
        if (crypto_scalarmult_base(out(pub), secret) != 0) {
            pub.clear();
            return false;
        }
        return true;
    }

    QByteArray seal(const QString &id, const QByteArray &plain) const
    {
        const auto key = QByteArray::fromHex(id.toLatin1());
        if (key.size() != crypto_box_PUBLICKEYBYTES)
            return {};
        QByteArray packet(Box + plain.size(), Qt::Uninitialized);
        randombytes_buf(out(packet), crypto_box_NONCEBYTES);
        if (crypto_box_easy(out(packet) + crypto_box_NONCEBYTES, in(plain), plain.size(),
                            in(packet), in(key), secret) != 0)
            return {};
        return packet;
    }

    QByteArray open(const QString &id, const QByteArray &packet) const
    {
        const auto key = QByteArray::fromHex(id.toLatin1());
        if (key.size() != crypto_box_PUBLICKEYBYTES || packet.size() <= Box)
            return {};
        QByteArray plain(packet.size() - Box, Qt::Uninitialized);
        if (crypto_box_open_easy(out(plain), in(packet) + crypto_box_NONCEBYTES,
                                 packet.size() - crypto_box_NONCEBYTES, in(packet), in(key), secret) != 0)
            return {};
        return plain;
    }

    bool openPairings(QFile &file)
    {
        const auto path = QFile::encodeName(directory + u"/fling.cbor"_s);
        const int fd = ::open(path.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            readable = errno == ENOENT;
            return false;
        }
        struct stat info{};
        if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid()
            || info.st_nlink != 1 || (info.st_mode & (S_IRWXG | S_IRWXO))
            || !file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
            ::close(fd);
            return false;
        }
        return true;
    }

    QString initialize()
    {
        if (!pub.isEmpty())
            return {};
        retry.stop();
        if (sodium_init() < 0)
            return u"crypto"_s;
        const auto config = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
        if (config.isEmpty())
            return u"directory"_s;
        directory = config + u"/mauikit-share-storage"_s;
        if (!QDir().mkpath(directory) || QFileInfo(directory).isSymLink()
            || !QFile::setPermissions(directory, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner))
            return u"directory"_s;
        directory = QFileInfo(directory).canonicalFilePath();
        if (directory.isEmpty())
            return u"directory"_s;

        // Linux releases the advisory lock on process exit. Never unlink a live lock
        // or rely on a PID, hostname or timestamp left behind by a previous run.
        const auto path = QFile::encodeName(directory + u"/session.lock"_s);
        const int fd = ::open(path.constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        if (fd < 0)
            return u"lock"_s;
        if (!lock.open(fd, QIODevice::ReadWrite, QFileDevice::AutoCloseHandle)) {
            ::close(fd);
            return u"lock"_s;
        }
        struct stat info{};
        if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid() || info.st_nlink != 1) {
            lock.close();
            return u"lock"_s;
        }
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            const bool busy = errno == EWOULDBLOCK;
            lock.close();
            if (busy)
                retry.start();
            return busy ? u"busy"_s : u"lock"_s;
        }
        if (!load(directory + u"/identity"_s)) {
            lock.close();
            return u"identity"_s;
        }
        // Keep the original profile and lock. Storage grants stay in devices.cbor.
        QFile file;
        if (openPairings(file)) {
            // 32 entries with 64 ASCII id bytes and up to 128 UTF-16 units per name, plus CBOR framing.
            constexpr qint64 maxBytes = 16 * 1024;
            const auto bytes = file.read(maxBytes + 1);
            if (bytes.size() > maxBytes || file.error() != QFileDevice::NoError) {
                qWarning() << "MauiKit Share: could not load Fling pairings";
                return {};
            }
            QCborParserError parseError{};
            const auto data = QCborValue::fromCbor(bytes, &parseError);
            if (parseError.error == QCborError::NoError && data.isMap() && data.toMap().size() <= 32) {
                const auto map = data.toMap();
                readable = true;
                for (auto it = map.begin(); it != map.end(); ++it) {
                    const auto id = it.key().toString();
                    const auto name = it.value().toString();
                    if (!validPeer(id, name) || paired.contains(id)) {
                        paired.clear();
                        readable = false;
                        break;
                    }
                    paired.insert(id, name);
                }
            }
        }
        if (!readable)
            qWarning() << "MauiKit Share: could not load Fling pairings";
        return {};
    }

    bool validPeer(const QString &id, const QString &name) const
    {
        return !pub.isEmpty() && id.size() == 64 && id != QString::fromLatin1(pub.toHex())
            && !name.trimmed().isEmpty() && name.size() <= 128
            && QString::fromLatin1(QByteArray::fromHex(id.toLatin1()).toHex()) == id
            && !seal(id, "MSS1").isEmpty();
    }
};

DeviceIdentity::DeviceIdentity(QObject *parent) : QObject(parent), d(std::make_unique<Private>())
{
    d->retry.setInterval(2000);
    connect(&d->retry, &QTimer::timeout, this, &DeviceIdentity::retryIdentity);
    retryIdentity();
}

DeviceIdentity::~DeviceIdentity() = default;
QString DeviceIdentity::deviceId() const { return QString::fromLatin1(d->pub.toHex()); }
QString DeviceIdentity::startupError() const { return d->error; }
QString DeviceIdentity::directory() const { return d->directory; }
QByteArray DeviceIdentity::publicKey() const { return d->pub; }
QByteArray DeviceIdentity::seal(const QString &id, const QByteArray &plain) const { return d->seal(id, plain); }
QByteArray DeviceIdentity::open(const QString &id, const QByteArray &packet) const { return d->open(id, packet); }
bool DeviceIdentity::validPeer(const QString &id, const QString &name) const { return d->validPeer(id, name); }

bool DeviceIdentity::retryIdentity()
{
    if (!d->pub.isEmpty())
        return true;
    const auto error = d->initialize();
    if (error != d->error) {
        d->error = error;
        Q_EMIT startupErrorChanged();
    }
    if (!error.isEmpty())
        return false;
    Q_EMIT deviceIdChanged();
    Q_EMIT flingDevicesChanged();
    return true;
}

QVariantList DeviceIdentity::flingDevices() const
{
    QVariantList result;
    for (auto it = d->paired.cbegin(); it != d->paired.cend(); ++it)
        result.append(QVariantMap{{u"id"_s, it.key()}, {u"name"_s, it.value()}});
    return result;
}

bool DeviceIdentity::isFlingPaired(const QString &id) const { return d->paired.contains(id); }

bool DeviceIdentity::pairFling(const QString &id, const QString &name)
{
    if (!d->readable || d->paired.size() >= 32 || isFlingPaired(id) || !validPeer(id, name))
        return false;
    auto updated = d->paired;
    updated.insert(id, name.trimmed());
    return saveFling(updated);
}

bool DeviceIdentity::unpairFling(const QString &id)
{
    auto updated = d->paired;
    return updated.remove(id) && saveFling(updated);
}

bool DeviceIdentity::saveFling(const QVariantMap &updated)
{
    QSaveFile file(d->directory + u"/fling.cbor"_s);
    const auto bytes = QCborValue::fromVariant(updated).toCbor();
    if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFile::ReadOwner | QFile::WriteOwner)
        || file.write(bytes) != bytes.size() || !file.commit())
        return false;
    d->paired = updated;
    Q_EMIT flingDevicesChanged();
    return true;
}
}
