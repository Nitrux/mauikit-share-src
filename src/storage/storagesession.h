#pragma once

#include <deviceidentity.h>
#include "syncsession.h"
#include <QObject>
#include <QUrl>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>
#include <memory>

namespace MauiKit::Share {
class StorageSession : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(SyncSession *sync READ sync CONSTANT)
    Q_PROPERTY(DeviceIdentity *deviceIdentity READ deviceIdentity CONSTANT)
    Q_PROPERTY(bool enabled READ enabled NOTIFY enabledChanged)
    Q_PROPERTY(QString deviceId READ deviceId NOTIFY deviceIdChanged)
    Q_PROPERTY(QString startupError READ startupError NOTIFY startupErrorChanged)
    Q_PROPERTY(int port READ port NOTIFY enabledChanged)
    Q_PROPERTY(QVariantList devices READ devices NOTIFY devicesChanged)

public:
    explicit StorageSession(QObject *parent = nullptr);
    ~StorageSession() override;
    bool enabled() const;
    DeviceIdentity *deviceIdentity() const;
    SyncSession *sync() const;
    QString deviceId() const;
    QString startupError() const;
    Q_INVOKABLE bool retryIdentity();
    int port() const;
    QVariantList devices() const;

    // Pair by comparing public IDs out of band and authorizing on both devices.
    Q_INVOKABLE bool authorize(const QString &id, const QString &name);
    Q_INVOKABLE bool revoke(const QString &id);
    Q_INVOKABLE bool shareFolder(const QString &id, const QString &alias, const QUrl &folder, bool writable = false);
    Q_INVOKABLE bool unshareFolder(const QString &id, const QString &alias);
    // Unscoped sessions are loopback-only. The host authorizes a specific network.
    Q_INVOKABLE bool startOnNetwork(const QString &interfaceName, const QString &address, int prefix,
                                    int tcpPort = 0, int discoveryPort = 40823);
    Q_INVOKABLE bool start(int tcpPort = 0, int discoveryPort = 40823);
    Q_INVOKABLE void stop();
    Q_INVOKABLE bool connectDevice(const QString &id, const QString &address = {}, int port = 0);
    Q_INVOKABLE void disconnectDevice(const QString &id);

    // One outstanding request per connection. Empty alias lists the peer's grants.
    // Request IDs are positive, zero means the request was not queued.
    Q_INVOKABLE int list(const QString &id, const QString &alias = {}, const QString &path = {}, int page = 0);
    Q_INVOKABLE int read(const QString &id, const QString &alias, const QString &path, qint64 offset = 0);
    Q_INVOKABLE int write(const QString &id, const QString &alias, const QString &path,
                          const QByteArray &data, qint64 offset = 0, bool finalChunk = true);
    Q_INVOKABLE int makeDirectory(const QString &id, const QString &alias, const QString &path);
    Q_INVOKABLE int rename(const QString &id, const QString &alias, const QString &path, const QString &newPath);
    Q_INVOKABLE int remove(const QString &id, const QString &alias, const QString &path);

Q_SIGNALS:
    void deviceIdChanged();
    void startupErrorChanged();
    void enabledChanged();
    void devicesChanged();
    void requestFinished(int requestId, QVariantMap result);
    void connectionFailed(QString id);

private:
    struct Private;
    std::unique_ptr<Private> d;
};
}
