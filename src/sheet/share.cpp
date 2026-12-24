#include "share.h"
#include "linuxproviders_p.h"
#include <QClipboard>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QGuiApplication>
#include <QProcess>
#include <QStandardPaths>
#include <QUrlQuery>
#include <algorithm>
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
        : ShareProvider(u"direct-send"_s, QCoreApplication::translate("MauiKit::Share::ShareProvider", "Direct Send"), u"network-connect"_s, 100, registry) {}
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
    registerProvider(new EmailProvider(this));
    registerProvider(new OpenWithProvider(this));
#endif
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

void ShareRegistry::setRequest(const ShareRequest &request)
{
    current = request;
    choices.clear();
    commands.clear();
    Q_EMIT applicationsChanged();
    Q_EMIT providersChanged();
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
