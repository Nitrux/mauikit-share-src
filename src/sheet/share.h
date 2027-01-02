#pragma once

#include <QObject>
#include <QUrl>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

namespace MauiKit::Share {
struct ShareRequest {
    QList<QUrl> files;
    QString text, title, targetApp, mimeType;
    QVariantMap toMap() const;
};

class NativeShareBackend
{
public:
    virtual ~NativeShareBackend() = default;
    virtual bool shareFiles(const ShareRequest &) { return false; }
    virtual bool shareText(const ShareRequest &) { return false; }
};

class ShareProvider : public QObject
{
    Q_OBJECT
    QML_ANONYMOUS
    Q_PROPERTY(QString id READ id CONSTANT)
    Q_PROPERTY(QString title READ title CONSTANT)
    Q_PROPERTY(QString iconName READ iconName CONSTANT)
    Q_PROPERTY(int priority READ priority CONSTANT)
public:
    ShareProvider(QString id, QString title, QString iconName, int priority, QObject *parent = nullptr);
    QString id() const { return identifier; }
    QString title() const { return label; }
    QString iconName() const { return icon; }
    int priority() const { return rank; }
    virtual bool supports(const ShareRequest &request) const = 0;
    virtual void execute(const ShareRequest &request) = 0;

Q_SIGNALS:
    void completed();
    void failed(QString reason);

private:
    const QString identifier, label, icon;
    const int rank;
};

class ShareRegistry : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QList<ShareProvider *> providers READ providers NOTIFY providersChanged)
    Q_PROPERTY(bool canSendLocalFiles READ canSendLocalFiles NOTIFY requestChanged)
    Q_PROPERTY(bool localSendAvailable READ localSendAvailable CONSTANT)
    Q_PROPERTY(bool queryingMail READ isQueryingMail NOTIFY queryingMailChanged)
    Q_PROPERTY(QVariantMap preview READ preview NOTIFY requestChanged)
    Q_PROPERTY(QVariantList destinations READ destinations NOTIFY destinationsChanged)
    Q_PROPERTY(QVariantList applications READ applications NOTIFY applicationsChanged)
public:
    explicit ShareRegistry(QObject *parent = nullptr);
    Q_INVOKABLE bool registerProvider(ShareProvider *provider);
    bool canSendLocalFiles() const;
    bool localSendAvailable() const;
    Q_INVOKABLE void startLocalSend(bool receive);
    Q_INVOKABLE void localSendCommand(const QVariantMap &command);
    Q_INVOKABLE void stopLocalSend();
    bool isQueryingMail() const { return queryingMail; }
    QVariantMap preview() const;
    QVariantList destinations() const;
    Q_INVOKABLE void refreshMailApplication();
    void setRequest(const ShareRequest &request);
    Q_INVOKABLE void shareFiles(const QList<QUrl> &urls, const QString &targetApp = {});
    Q_INVOKABLE void shareText(const QString &text, const QString &title = {});
    Q_INVOKABLE void execute(const QString &id);
    Q_INVOKABLE void openApplication(int index);
    Q_INVOKABLE QUrl localUrl(const QString &path) const;
    QList<ShareProvider *> providers() const;
    QVariantList applications() const { return choices; }

Q_SIGNALS:
    void queryingMailChanged();
    void requestChanged();
    void destinationsChanged();
    void providersChanged();
    void applicationsChanged();
    void localSendEvent(QVariantMap event);
    void directRequested(QVariantMap request);
    void completed();
    void failed(QString reason);

private:
    friend class OpenWithProvider;
    QList<ShareProvider *> registered;
    class LocalSend *localSession = nullptr;
    ShareRequest current;
    QVariantMap mail;
    bool queryingMail = false;
    QVariantList choices;
    QList<QList<QStringList>> commands;
};
}
