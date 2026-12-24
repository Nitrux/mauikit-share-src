#include "filesystem_p.h"
#include <QFile>
#include <linux/fs.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace MauiKit::Share::Storage {
using namespace Qt::StringLiterals;
namespace {
struct Fd {
    int value;
    explicit Fd(int fd) : value(fd) {}
    Fd(const Fd &) = delete;
    ~Fd() { if (value >= 0) ::close(value); }
};

QVariantMap error(const QString &code = u"unavailable"_s)
{
    return {{u"error"_s, code}};
}

bool validPath(const QString &path)
{
    if (path.size() > 4096)
        return false;
    for (const auto &part : path.split(u'/'))
        if (!validName(part))
            return false;
    return true;
}

int openBelow(int root, const QString &path, int flags)
{
    open_how how{};
    how.flags = flags | O_CLOEXEC | O_NOFOLLOW;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV;
    return int(syscall(SYS_openat2, root, QFile::encodeName(path).constData(), &how, sizeof how));
}

int openParent(int root, const QString &path)
{
    const auto split = path.lastIndexOf(u'/');
    return openBelow(root, split < 0 ? u"."_s : path.left(split), O_DIRECTORY | O_RDONLY);
}

QByteArray leaf(const QString &path)
{
    return QFile::encodeName(path.section(u'/', -1));
}

bool allowed(const struct stat &info)
{
    return S_ISDIR(info.st_mode) || (S_ISREG(info.st_mode) && info.st_nlink == 1);
}

QVariantMap listing(int root, const QString &path, int page)
{
    if (page < 0 || page > 1000000)
        return error();
    const int fd = openBelow(root, path.isEmpty() ? u"."_s : path, O_DIRECTORY | O_RDONLY);
    if (fd < 0)
        return error();
    DIR *dir = fdopendir(fd);
    if (!dir) {
        ::close(fd);
        return error();
    }
    QVariantList rows;
    int skip = page * 128;
    bool more = false;
    while (auto *entry = readdir(dir)) {
        const auto name = QFile::decodeName(entry->d_name);
        struct stat info{};
        if (!validName(name) || QFile::encodeName(name) != entry->d_name
            || fstatat(fd, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) || !allowed(info))
            continue;
        if (skip > 0) {
            --skip;
            continue;
        }
        if (rows.size() == 128) {
            more = true;
            break;
        }
        rows.append(QVariantMap{{u"name"_s, name}, {u"directory"_s, bool(S_ISDIR(info.st_mode))},
                                {u"size"_s, qint64(info.st_size)}, {u"mtime"_s, qint64(info.st_mtime)}});
    }
    closedir(dir);
    return {{u"items"_s, rows}, {u"more"_s, more}};
}
}

bool validName(const QString &name)
{
    return !name.isEmpty() && name != u"." && name != u".." && name.isValidUtf16()
        && !name.contains(QChar::Null) && !name.contains(u'/') && !name.contains(u'\\')
        && QFile::encodeName(name).size() <= 255;
}

QVariantMap grant(const QString &path, bool writable)
{
    Fd fd(::open(QFile::encodeName(path).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    struct stat info{};
    if (fd.value < 0 || fstat(fd.value, &info))
        return {};
    return {{u"path"_s, path}, {u"device"_s, QString::number(info.st_dev)},
            {u"inode"_s, QString::number(info.st_ino)}, {u"writable"_s, writable}};
}

// Anonymous staging in the target directory. Closing the descriptor discards an
// incomplete upload. Linking the finished inode never replaces another file.
struct Upload {
    Fd file;
    QString alias, path;
    qint64 offset = 0;
    Upload(int fd, const QString &folder, const QString &name)
        : file(fd), alias(folder), path(name) {}
};

Filesystem::Filesystem() = default;
Filesystem::~Filesystem() = default;

QVariantMap Filesystem::execute(const QVariantMap &folders, const QVariantMap &request)
{
    const auto isInteger = [](const QVariant &value) {
        return value.metaType().id() == QMetaType::LongLong || value.metaType().id() == QMetaType::Int;
    };
    const auto op = request.value(u"op"_s).toString();
    if (request.value(u"op"_s).metaType().id() != QMetaType::QString
        || request.value(u"alias"_s).metaType().id() != QMetaType::QString
        || request.value(u"path"_s).metaType().id() != QMetaType::QString
        || (op == u"rename" && request.value(u"target"_s).metaType().id() != QMetaType::QString)
        || (op == u"write" && request.value(u"final"_s).metaType().id() != QMetaType::Bool)
        || ((op == u"read" || op == u"write") && !isInteger(request.value(u"offset"_s))))
        return error(u"invalid_request"_s);
    if (op == u"list") {
        const auto page = request.value(u"page"_s);
        if (!isInteger(page) || page.toLongLong() < 0 || page.toLongLong() > 1000000)
            return error(u"invalid_request"_s);
    }
    const auto alias = request.value(u"alias"_s).toString();
    const auto path = request.value(u"path"_s).toString();
    const auto offset = request.value(u"offset"_s).toLongLong();
    if (op == u"list" && alias.isEmpty() && path.isEmpty()) {
        QVariantList roots;
        for (auto it = folders.cbegin(); it != folders.cend(); ++it)
            roots.append(QVariantMap{{u"name"_s, it.key()}, {u"directory"_s, true},
                                     {u"writable"_s, it.value().toMap().value(u"writable"_s)}});
        return {{u"items"_s, roots}, {u"more"_s, false}};
    }
    const auto folder = folders.value(alias).toMap();
    if (folder.isEmpty() || (!(op == u"list" && path.isEmpty()) && !validPath(path)) || offset < 0)
        return error(u"denied"_s);
    Fd root(::open(QFile::encodeName(folder.value(u"path"_s).toString()).constData(),
                   O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    if (root.value < 0 || fstat(root.value, &info)
        || QString::number(info.st_dev) != folder.value(u"device"_s).toString()
        || QString::number(info.st_ino) != folder.value(u"inode"_s).toString())
        return error();
    if (op == u"list")
        return listing(root.value, path, request.value(u"page"_s).toInt());
    if (op == u"read") {
        Fd file(openBelow(root.value, path, O_RDONLY | O_NONBLOCK));
        if (file.value < 0 || fstat(file.value, &info) || !S_ISREG(info.st_mode)
            || !allowed(info) || offset > info.st_size)
            return error();
        QByteArray data(ChunkSize, Qt::Uninitialized);
        const auto n = pread(file.value, data.data(), data.size(), offset);
        if (n < 0)
            return error();
        data.resize(n);
        return {{u"data"_s, data}, {u"eof"_s, offset + n >= info.st_size}};
    }
    if (folder.value(u"writable"_s).metaType().id() != QMetaType::Bool || !folder.value(u"writable"_s).toBool())
        return error(u"read_only"_s);
    Fd parent(openParent(root.value, path));
    const auto name = leaf(path);
    if (parent.value < 0)
        return error();
    const QVariantMap ok{{u"ok"_s, true}};
    if (op == u"mkdir")
        return mkdirat(parent.value, name.constData(), 0700) == 0 ? ok : error();
    if (op == u"write") {
        const auto data = request.value(u"data"_s);
        if (data.metaType().id() != QMetaType::QByteArray || data.toByteArray().size() > ChunkSize)
            return error();
        if (offset == 0) {
            const int fd = openat(parent.value, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600);
            upload = std::make_unique<Upload>(fd, alias, path);
        }
        if (!upload || upload->file.value < 0 || upload->alias != alias || upload->path != path
            || upload->offset != offset)
            return error(u"invalid_upload"_s);
        const auto bytes = data.toByteArray();
        const int fd = upload->file.value;
        if (::write(fd, bytes.constData(), bytes.size()) != bytes.size()) {
            upload.reset();
            return error();
        }
        upload->offset += bytes.size();
        if (request.value(u"final"_s).toBool()) {
            auto finished = std::move(upload);
            if (fsync(fd) || linkat(fd, "", parent.value, name.constData(), AT_EMPTY_PATH))
                return error();
        }
        return ok;
    }
    if (fstatat(parent.value, name.constData(), &info, AT_SYMLINK_NOFOLLOW) || !allowed(info))
        return error();
    if (op == u"remove")
        return unlinkat(parent.value, name.constData(), S_ISDIR(info.st_mode) ? AT_REMOVEDIR : 0) == 0 ? ok : error();
    const auto target = request.value(u"target"_s).toString();
    if (op != u"rename" || !validPath(target))
        return error();
    Fd other(openParent(root.value, target));
    return other.value >= 0 && syscall(SYS_renameat2, parent.value, name.constData(), other.value,
                                        leaf(target).constData(), RENAME_NOREPLACE) == 0 ? ok : error();
}
}
