#pragma once

#include <QDateTime>
#include <QObject>
#include <QStringList>
#include <QtQml/qqmlregistration.h>
#include <memory>

namespace MauiKit::Share {
class StorageSession;

// A separate, outbound-only snapshot transport. No folder grants travel over it.
class SyncSession : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Use StorageSession.sync")
    Q_PROPERTY(bool enabled READ enabled NOTIFY stateChanged)
    Q_PROPERTY(bool connected READ connected NOTIFY stateChanged)
    Q_PROPERTY(QStringList onlineDevices READ onlineDevices NOTIFY stateChanged)
public:
    ~SyncSession() override;
    bool enabled() const;
    bool connected() const;
    QStringList onlineDevices() const;
    Q_INVOKABLE bool start(const QString &host, int port, const QString &token, const QStringList &peers);
    Q_INVOKABLE void stop();
    Q_INVOKABLE bool publish(const QString &peer, const QString &channel, const QByteArray &data, bool store = false);
    Q_INVOKABLE QByteArray cached(const QString &peer, const QString &channel) const;
    Q_INVOKABLE QDateTime lastSynced(const QString &peer, const QString &channel) const;
    Q_INVOKABLE bool publishTabs(const QString &peer, const QStringList &regularTabs, bool store = false);
    Q_INVOKABLE QStringList cachedTabs(const QString &peer) const;

Q_SIGNALS:
    void stateChanged();
    void snapshotChanged(QString peer, QString channel);
    void syncError(QString reason);

private:
    friend class StorageSession;
    explicit SyncSession(StorageSession *storage);
    void forget(const QString &peer);
    struct Private;
    std::unique_ptr<Private> d;
};
}
