#include "linuxproviders_p.h"
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QSet>
#include <QProcess>
#include <QStandardPaths>
#include <algorithm>
#include <utility>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;

bool canAttach(const ShareRequest &request)
{
    return !request.files.isEmpty() && std::all_of(request.files.cbegin(), request.files.cend(), [](const QUrl &url) {
        if (!url.isLocalFile() || !url.host().isEmpty())
            return false;
        const QFileInfo file(url.toLocalFile());
        return file.isAbsolute() && file.isFile() && file.isReadable();
    });
}

QStringList telegramArguments(const ShareRequest &request)
{
    if (canAttach(request)) {
        QStringList args{u"-sendpath"_s};
        for (const auto &file : request.files)
            args.append(file.toLocalFile());
        return args;
    }
    if (request.files.size() > 1)
        return {};
    const QUrl link = request.files.isEmpty() ? QUrl(request.text) : request.files.first();
    if (!link.isValid() || link.host().isEmpty() || !link.userInfo().isEmpty()
        || (link.scheme() != u"https" && link.scheme() != u"http"))
        return {};
    return {u"--"_s, u"tg://msg_url?url="_s + QString::fromLatin1(QUrl::toPercentEncoding(link.toString(QUrl::FullyEncoded)))};
}

static QMap<QString, QString> desktopFields(QFile &file)
{
    QMap<QString, QString> fields;
    bool entry = false;
    while (!file.atEnd()) {
        const auto line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.startsWith(u'[')) {
            if (entry)
                break;
            entry = line == u"[Desktop Entry]";
        }
        const auto pos = line.indexOf(u'=');
        if (entry && pos > 0 && !line.startsWith(u'#'))
            fields.insert(line.left(pos), line.mid(pos + 1));
    }
    return fields;
}

QVariantMap mailApplication(const QString &desktopId)
{
    if (!desktopId.endsWith(u".desktop") || desktopId.contains(u'/'))
        return {};
    QFile file(QStandardPaths::locate(QStandardPaths::ApplicationsLocation, desktopId));
    if (file.fileName().isEmpty() || !file.open(QIODevice::ReadOnly))
        return {};
    const auto entry = desktopFields(file);
    // Browsers can register mailto links without accepting file attachments.
    const auto categories = entry.value(u"Categories"_s).split(u';');
    if (!categories.contains(u"Email"_s) || categories.contains(u"WebBrowser"_s))
        return {};
    const auto name = entry.value(u"Name"_s);
    const auto program = QProcess::splitCommand(entry.value(u"Exec"_s)).value(0);
    if (entry.value(u"Type"_s) != u"Application" || entry.value(u"Hidden"_s).toLower() == u"true"
        || name.isEmpty() || program.isEmpty() || QStandardPaths::findExecutable(program).isEmpty())
        return {};
    return {{u"id"_s, u"email"_s}, {u"title"_s, name},
            {u"iconName"_s, entry.value(u"Icon"_s, u"mail-send"_s)}};
}

QStringList emailArguments(const ShareRequest &request)
{
    QStringList result;
    for (const auto &file : request.files)
        result << u"--attach"_s << file.toLocalFile();
    if (!request.title.isEmpty())
        result << u"--subject"_s << request.title;
    if (!request.text.isEmpty())
        result << u"--body"_s << request.text;
    return result;
}

static QStringList tokenize(const QString &line)
{
    QStringList args;
    QString token;
    bool quoted = false, escaped = false, started = false;
    for (const auto c : line) {
        if (escaped) {
            token += c;
            escaped = false;
        } else if (c == u'\\') {
            escaped = true;
        } else if (c == u'"') {
            quoted = !quoted;
            started = true;
        } else if (!quoted && c.isSpace()) {
            if (started) {
                args.append(token);
                token.clear();
                started = false;
            }
        } else {
            token += c;
            started = true;
        }
    }
    if (quoted || escaped)
        return {};
    if (started)
        args.append(token);
    return args;
}

QList<QStringList> desktopCommands(const QString &exec, const ShareRequest &request,
                                   const QString &name, const QString &icon, const QString &desktopFile)
{
    const auto tokens = tokenize(exec);
    if (tokens.isEmpty() || tokens.first().isEmpty() || tokens.first().contains(u'%') || request.files.isEmpty())
        return {};
    const auto program = QFileInfo(tokens.first()).fileName();
    static const QSet<QString> shells{u"sh"_s, u"bash"_s, u"dash"_s, u"zsh"_s,
                                      u"fish"_s, u"ksh"_s, u"csh"_s, u"tcsh"_s};
    if (shells.contains(program))
        return {};
    QStringList args;
    qsizetype insertion = -1;
    bool urls = false, multiple = false;
    for (const auto &token : tokens) {
        if (token == u"%F" || token == u"%f" || token == u"%U" || token == u"%u") {
            if (insertion >= 0)
                return {};
            insertion = args.size();
            urls = token.endsWith(u'u', Qt::CaseInsensitive);
            multiple = token == u"%F" || token == u"%U";
        } else if (token == u"%i") {
            if (!icon.isEmpty())
                args << u"--icon"_s << icon;
        } else if (token == u"%c") {
            args << name;
        } else if (token == u"%k") {
            args << desktopFile;
        } else {
            QString literal = token;
            if (QString(token).remove(u"%%"_s).contains(u'%'))
                return {};
            args << literal.replace(u"%%"_s, u"%"_s);
        }
    }
    if (insertion < 0)
        return {};
    QList<QStringList> result;
    for (const auto &file : request.files) {
        if (!file.isLocalFile() || !QDir::isAbsolutePath(file.toLocalFile()))
            return {};
        const auto value = urls ? file.toString(QUrl::FullyEncoded) : file.toLocalFile();
        if (multiple) {
            args.insert(insertion++, value);
        } else {
            auto command = args;
            command.insert(insertion, value);
            result.append(command);
        }
    }
    if (multiple)
        result.append(args);
    return result;
}

QList<Application> matchingApps(const ShareRequest &request)
{
    QList<Application> apps;
    QSet<QString> seen;
    QMimeDatabase database;
    QList<QMimeType> types;
    for (const auto &url : request.files)
        types.append(database.mimeTypeForFile(url.toLocalFile()));
    const auto dirs = QStandardPaths::standardLocations(QStandardPaths::ApplicationsLocation);
    for (const auto &dir : dirs) {
        QDirIterator it(dir, {u"*.desktop"_s}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            QFile file(it.next());
            const auto id = QDir(dir).relativeFilePath(file.fileName()).replace(u'/', u'-');
            if (seen.contains(id) || !file.open(QIODevice::ReadOnly))
                continue;
            seen.insert(id);
            const auto fields = desktopFields(file);
            if (fields.value(u"Type"_s) != u"Application" || fields.value(u"Name"_s).isEmpty()
                || fields.value(u"NoDisplay"_s).toLower() == u"true"
                || fields.value(u"Terminal"_s).toLower() == u"true"
                || fields.value(u"Hidden"_s).toLower() == u"true")
                continue;
            const auto supported = fields.value(u"MimeType"_s).split(u';', Qt::SkipEmptyParts);
            bool accepts = !types.isEmpty();
            for (const auto &type : std::as_const(types)) {
                if (!std::any_of(supported.cbegin(), supported.cend(), [&](const QString &mime) {
                        return type.inherits(mime);
                    })) {
                    accepts = false;
                    break;
                }
            }
            if (!accepts)
                continue;
            Application app{fields.value(u"Name"_s), fields.value(u"Icon"_s), {}};
            app.commands = desktopCommands(fields.value(u"Exec"_s), request, app.name, app.icon, file.fileName());
            if (!app.commands.isEmpty())
                apps.append(app);
        }
    }
    std::sort(apps.begin(), apps.end(), [](const Application &a, const Application &b) {
        return a.name.localeAwareCompare(b.name) < 0;
    });
    return apps;
}
}
