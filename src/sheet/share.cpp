#include "share.h"
#include "linuxproviders_p.h"
#include <QClipboard>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QGuiApplication>
#include <QMimeDatabase>
#include <QFileInfo>
#ifdef MAUIKIT_LOCALSEND
#include "../localsend/localsend_p.h"
#endif
#include <QTimer>
#include <QProcess>
#include <QStandardPaths>
#include <QUrlQuery>
#include <algorithm>
#include <limits>
#include <utility>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;

QVariantMap ShareRequest::toMap() const
{
    return {{u"files"_s, QVariant::fromValue(files)}, {u"text"_s, text}, {u"title"_s, title},
            {u"targetApp"_s, targetApp}, {u"mimeType"_s, mimeType}};
}

ShareProvider::ShareProvider(QString id, QString title, QString iconName, int priority, QObject *parent)
    : QObject(parent), identifier(std::move(id)), label(std::move(title)), icon(std::move(iconName)), rank(priority)
{
}

namespace {
bool localFiles(const ShareRequest &request)
{
    return !request.files.isEmpty() && std::all_of(request.files.cbegin(), request.files.cend(),
        [](const QUrl &url) { return url.isLocalFile() && QDir::isAbsolutePath(url.toLocalFile()); });
}

class DirectSendProvider final : public ShareProvider
{
public:
    explicit DirectSendProvider(ShareRegistry *registry)
        : ShareProvider(u"direct-send"_s, QCoreApplication::translate("MauiKit::Share::ShareProvider", "Share with Fling"), u"network-connect"_s, 100, registry) {}
    bool supports(const ShareRequest &request) const override { return localFiles(request); }
    void execute(const ShareRequest &request) override
    {
        Q_EMIT static_cast<ShareRegistry *>(parent())->directRequested(request.toMap());
    }
};

class CopyPathProvider final : public ShareProvider
{
public:
    explicit CopyPathProvider(QObject *parent)
        : ShareProvider(u"copy-path"_s, QCoreApplication::translate("MauiKit::Share::ShareProvider", "Copy Path or URI"), u"edit-copy"_s, 80, parent) {}
    bool supports(const ShareRequest &request) const override { return !request.files.isEmpty(); }
    void execute(const ShareRequest &request) override
    {
        QStringList paths;
        for (const auto &url : request.files)
            paths.append(url.isLocalFile() ? url.toLocalFile() : url.toString(QUrl::FullyEncoded));
        QGuiApplication::clipboard()->setText(paths.join(u'\n'));
        Q_EMIT completed();
    }
};

class CopyTextProvider final : public ShareProvider
{
public:
    explicit CopyTextProvider(QObject *parent)
        : ShareProvider(u"copy-text"_s, QCoreApplication::translate("MauiKit::Share::ShareProvider", "Copy Text"), u"edit-copy"_s, 80, parent) {}
    bool supports(const ShareRequest &request) const override { return !request.text.isEmpty(); }
    void execute(const ShareRequest &request) override
    {
        QGuiApplication::clipboard()->setText(request.text);
        Q_EMIT completed();
    }
};

class TelegramProvider final : public ShareProvider
{
public:
    TelegramProvider(const QString &program, QObject *parent)
        : ShareProvider(u"telegram-desktop"_s, u"Telegram Desktop"_s, u"telegram"_s, 70, parent)
        , executable(program) {}

    bool supports(const ShareRequest &request) const override { return !telegramArguments(request).isEmpty(); }

    void execute(const ShareRequest &request) override
    {
        const auto args = telegramArguments(request);
        if (!args.isEmpty() && QProcess::startDetached(executable, args))
            Q_EMIT completed();
        else
            Q_EMIT failed(QCoreApplication::translate("MauiKit::Share::ShareRegistry", "Could not start the selected application."));
    }

private:
    const QString executable;
};

class EmailProvider final : public ShareProvider
{
public:
    explicit EmailProvider(QObject *parent)
        : ShareProvider(u"email"_s, QCoreApplication::translate("MauiKit::Share::ShareProvider", "Email"), u"mail-send"_s, 60, parent) {}
    bool supports(const ShareRequest &request) const override
    {
        return !request.files.isEmpty() || !request.text.isEmpty();
    }
    void execute(const ShareRequest &request) override
    {
        const auto executable = QStandardPaths::findExecutable(u"xdg-email"_s);
        if (!executable.isEmpty() && localFiles(request)) {
            auto *process = new QProcess(this);
            connect(process, &QProcess::errorOccurred, process, [this, process](QProcess::ProcessError error) {
                if (error == QProcess::FailedToStart) {
                    process->deleteLater();
                    Q_EMIT failed(QCoreApplication::translate("MauiKit::Share::ShareProvider", "Could not start the email application."));
                }
            });
            connect(process, &QProcess::finished, process, [this, process](int code, QProcess::ExitStatus status) {
                process->deleteLater();
                if (status == QProcess::NormalExit && code == 0)
                    Q_EMIT completed();
                else
                    Q_EMIT failed(QCoreApplication::translate("MauiKit::Share::ShareProvider", "The email application could not open the request."));
            });
            process->start(executable, emailArguments(request));
            return;
        }
        QUrl url(u"mailto:"_s);
        QUrlQuery query;
        QStringList body;
        if (!request.text.isEmpty())
            body.append(request.text);
        // mailto has no portable attachment parameter. Include URIs in the body.
        for (const auto &file : request.files)
            body.append(file.toString(QUrl::FullyEncoded));
        query.addQueryItem(u"subject"_s, request.title);
        query.addQueryItem(u"body"_s, body.join(u'\n'));
        url.setQuery(query);
        if (QDesktopServices::openUrl(url))
            Q_EMIT completed();
        else
            Q_EMIT failed(QCoreApplication::translate("MauiKit::Share::ShareProvider", "No email application is available."));
    }
};
}

class OpenWithProvider final : public ShareProvider
{
public:
    explicit OpenWithProvider(ShareRegistry *registry)
        : ShareProvider(u"open-with"_s, QCoreApplication::translate("MauiKit::Share::ShareProvider", "Open With"), u"document-open"_s, 40, registry) {}
    bool supports(const ShareRequest &request) const override { return localFiles(request); }
    void execute(const ShareRequest &request) override
    {
        auto *registry = static_cast<ShareRegistry *>(parent());
        const auto apps = matchingApps(request);
        registry->choices.clear();
        registry->commands.clear();
        for (const auto &app : apps) {
            registry->choices.append(QVariantMap{{u"title"_s, app.name}, {u"iconName"_s, app.icon}});
            registry->commands.append(app.commands);
        }
        Q_EMIT registry->applicationsChanged();
        if (apps.isEmpty())
            Q_EMIT failed(QCoreApplication::translate("MauiKit::Share::ShareProvider", "No matching application was found."));
    }
};

ShareRegistry::ShareRegistry(QObject *parent) : QObject(parent)
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    registerProvider(new DirectSendProvider(this));
    registerProvider(new CopyPathProvider(this));
    registerProvider(new CopyTextProvider(this));
    const auto telegram = QStandardPaths::findExecutable(u"telegram-desktop"_s);
    if (!telegram.isEmpty())
        registerProvider(new TelegramProvider(telegram, this));
    registerProvider(new EmailProvider(this));
    registerProvider(new OpenWithProvider(this));
#endif
    connect(this, &ShareRegistry::providersChanged, this, &ShareRegistry::destinationsChanged);
}

bool ShareRegistry::registerProvider(ShareProvider *provider)
{
    if (!provider || provider->id().isEmpty())
        return false;
    for (auto *other : std::as_const(registered))
        if (other->id() == provider->id())
            return false;
    registered.append(provider);
    std::stable_sort(registered.begin(), registered.end(), [](auto *a, auto *b) {
        return a->priority() > b->priority();
    });
    connect(provider, &ShareProvider::completed, this, &ShareRegistry::completed);
    connect(provider, &ShareProvider::failed, this, &ShareRegistry::failed);
    connect(provider, &QObject::destroyed, this, [this, provider] {
        registered.removeAll(provider);
        Q_EMIT providersChanged();
    });
    Q_EMIT providersChanged();
    return true;
}

QList<ShareProvider *> ShareRegistry::providers() const
{
    QList<ShareProvider *> result;
    for (auto *provider : registered)
        if (provider->supports(current))
            result.append(provider);
    return result;
}

QVariantMap ShareRegistry::preview() const
{
    QVariantMap result{{u"count"_s, current.files.size()}, {u"icon"_s, u"text-plain"_s}};
    if (current.files.isEmpty()) {
        result.insert(u"name"_s, current.title.isEmpty() ? current.text : current.title);
        if (!current.title.isEmpty())
            result.insert(u"type"_s, current.text);
        return result;
    }
    const auto first = current.files.first();
    result.insert(u"name"_s, first.fileName().isEmpty() ? first.toDisplayString(QUrl::RemoveUserInfo) : first.fileName());
    if (!localFiles(current)) {
        result.insert(u"icon"_s, u"internet-web-browser"_s);
        return result;
    }
    const QFileInfo file(first.toLocalFile());
    const auto mime = QMimeDatabase().mimeTypeForFile(file, QMimeDatabase::MatchExtension);
    result.insert(u"icon"_s, file.isDir() ? u"folder"_s : mime.iconName());
    if (current.files.size() == 1 && file.isFile() && file.isReadable() && !file.isSymLink())
        result.insert(u"uploadUrl"_s, first);
    if (file.isFile() && mime.name().startsWith(u"image/"))
        result.insert(u"thumbnail"_s, first.toString(QUrl::FullyEncoded));
    if (current.files.size() == 1)
        result.insert(u"type"_s, mime.comment());
    qint64 size = 0;
    for (const auto &url : current.files) {
        const QFileInfo info(url.toLocalFile());
        if (!info.isFile() || info.size() > std::numeric_limits<qint64>::max() - size)
            return result;
        size += info.size();
    }
    result.insert(u"size"_s, size);
    return result;
}

void ShareRegistry::refreshMailApplication()
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    if (queryingMail)
        return;
    if (!mail.isEmpty()) {
        mail.clear();
        Q_EMIT destinationsChanged();
    }
    const auto query = QStandardPaths::findExecutable(u"xdg-mime"_s);
    if (query.isEmpty())
        return;
    queryingMail = true;
    Q_EMIT queryingMailChanged();
    auto *process = new QProcess(this);
    connect(process, &QProcess::errorOccurred, process, [this, process](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            queryingMail = false;
            Q_EMIT queryingMailChanged();
            process->deleteLater();
        }
    });
    connect(process, &QProcess::finished, process, [this, process](int code, QProcess::ExitStatus status) {
        queryingMail = false;
        process->deleteLater();
        const auto id = QString::fromUtf8(process->readAllStandardOutput()).trimmed();
        mail = code == 0 && status == QProcess::NormalExit ? mailApplication(id) : QVariantMap{};
        Q_EMIT destinationsChanged();
        Q_EMIT queryingMailChanged();
    });
    process->start(query, {u"query"_s, u"default"_s, u"x-scheme-handler/mailto"_s});
    QTimer::singleShot(3000, process, &QProcess::kill);
#endif
}

QVariantList ShareRegistry::destinations() const
{
    QVariantList result;
    for (const auto *provider : providers()) {
        const auto id = provider->id();
        if (id == u"open-with" || id == u"copy-path" || id == u"copy-text" || id == u"direct-send")
            continue;
        if (id == u"email") {
            const bool links = std::all_of(current.files.cbegin(), current.files.cend(), [](const QUrl &url) {
                return url.scheme() == u"https" || url.scheme() == u"http";
            });
            if (!mail.isEmpty() && (links || (canAttach(current) && !QStandardPaths::findExecutable(u"xdg-email"_s).isEmpty())))
                result.append(mail);
            continue;
        }
        result.append(QVariantMap{{u"id"_s, id}, {u"title"_s, provider->title()}, {u"iconName"_s, provider->iconName()}});
    }
    return result;
}

void ShareRegistry::setRequest(const ShareRequest &request)
{
    current = request;
    Q_EMIT requestChanged();
    choices.clear();
    commands.clear();
    Q_EMIT applicationsChanged();
    Q_EMIT providersChanged();
}

bool ShareRegistry::canSendLocalFiles() const
{
    return localFiles(current);
}

bool ShareRegistry::localSendAvailable() const
{
#ifdef MAUIKIT_LOCALSEND
    return true;
#else
    return false;
#endif
}

void ShareRegistry::startLocalSend(bool receive)
{
    stopLocalSend();
    if (!localSendAvailable() || (!receive && !canSendLocalFiles())) {
        Q_EMIT localSendEvent({{u"state"_s, u"failed"_s}});
        return;
    }
#ifdef MAUIKIT_LOCALSEND
    QStringList paths;
    if (!receive) {
        for (const auto &url : std::as_const(current.files))
            paths.append(url.toLocalFile());
    }
    auto *session = new LocalSend(this);
    localSession = session;
    connect(session, &LocalSend::updated, this, [this, session](const QVariantMap &event) {
        if (localSession == session)
            Q_EMIT localSendEvent(event);
    });
    connect(session, &LocalSend::finished, this, [this, session] {
        if (localSession == session)
            localSession = nullptr;
        session->deleteLater();
    });
    session->start(paths);
#endif
}

void ShareRegistry::localSendCommand(const QVariantMap &command)
{
#ifdef MAUIKIT_LOCALSEND
    if (localSession)
        localSession->command(command);
#else
    Q_UNUSED(command)
#endif
}

void ShareRegistry::stopLocalSend()
{
#ifdef MAUIKIT_LOCALSEND
    if (auto *session = std::exchange(localSession, nullptr))
        session->cancel();
#endif
}

void ShareRegistry::shareFiles(const QList<QUrl> &urls, const QString &targetApp)
{
    setRequest({urls, {}, {}, targetApp, {}});
}

void ShareRegistry::shareText(const QString &text, const QString &title)
{
    setRequest({{}, text, title, {}, {}});
}

void ShareRegistry::execute(const QString &id)
{
    for (auto *provider : std::as_const(registered)) {
        if (provider->id() == id && provider->supports(current)) {
            provider->execute(current);
            return;
        }
    }
    Q_EMIT failed(tr("This sharing option is unavailable."));
}

void ShareRegistry::openApplication(int index)
{
    if (index < 0 || index >= commands.size())
        return;
    const auto launches = commands.at(index);
    for (const auto &command : launches) {
        if (!QProcess::startDetached(command.first(), command.mid(1))) {
            Q_EMIT failed(tr("Could not start the selected application."));
            return;
        }
    }
    Q_EMIT completed();
}

QUrl ShareRegistry::localUrl(const QString &path) const
{
    return QDir::isAbsolutePath(path) ? QUrl::fromLocalFile(path) : QUrl{};
}
}
