#pragma once

#include <QObject>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>
#include <memory>

namespace MauiKit::Share {
// One identity per application profile. Storage users reuse StorageSession.deviceIdentity.
class DeviceIdentity : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString deviceId READ deviceId NOTIFY deviceIdChanged)
    Q_PROPERTY(QString startupError READ startupError NOTIFY startupErrorChanged)
    Q_PROPERTY(QVariantList flingDevices READ flingDevices NOTIFY flingDevicesChanged)

public:
    explicit DeviceIdentity(QObject *parent = nullptr);
    ~DeviceIdentity() override;
    QString deviceId() const;
    QString startupError() const;
    Q_INVOKABLE bool retryIdentity();

    // Local trust only. Verify the public ID out of band on both devices.
    // Pairing grants neither folder access nor automatic transfer acceptance.
    QVariantList flingDevices() const;
    Q_INVOKABLE bool isFlingPaired(const QString &id) const;
    Q_INVOKABLE bool pairFling(const QString &id, const QString &name);
    Q_INVOKABLE bool unpairFling(const QString &id);

Q_SIGNALS:
    void deviceIdChanged();
    void startupErrorChanged();
    void flingDevicesChanged();

private:
    friend class StorageSession;
    friend class SyncSession;
    friend class NearbyPresence;
    QString directory() const;
    QByteArray publicKey() const;
    QByteArray seal(const QString &id, const QByteArray &plain) const;
    QByteArray open(const QString &id, const QByteArray &packet) const;
    bool validPeer(const QString &id, const QString &name) const;
    bool saveFling(const QVariantMap &updated);
    struct Private;
    std::unique_ptr<Private> d;
};
}
