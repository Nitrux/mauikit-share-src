#pragma once

#include "deviceidentity.h"

namespace MauiKit::Share {
// Discovery only. A nearby entry is never permission to accept a transfer.
class NearbyDiscovery : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(Visibility visibility READ visibility NOTIFY visibilityChanged)
    Q_PROPERTY(QVariantList devices READ devices NOTIFY devicesChanged)
    Q_PROPERTY(QString temporaryId READ temporaryId NOTIFY visibilityChanged)
    Q_PROPERTY(QVariantMap pairing READ pairing NOTIFY pairingChanged)
    Q_PROPERTY(int remainingSeconds READ remainingSeconds NOTIFY remainingSecondsChanged)

public:
    enum Visibility { Hidden, MyDevices, EveryoneNearby };
    Q_ENUM(Visibility)

    explicit NearbyDiscovery(QObject *parent = nullptr);
    ~NearbyDiscovery() override;
    Visibility visibility() const;
    QVariantList devices() const;
    QString temporaryId() const;
    int remainingSeconds() const;
    QVariantMap pairing() const;
    Q_INVOKABLE bool beginPairing(const QString &target);
    Q_INVOKABLE bool confirmPairing(const QString &name);
    Q_INVOKABLE void cancelPairing();

    // Select one address on one interface. Starting again replaces the session.
    Q_INVOKABLE bool start(DeviceIdentity *identity, const QString &interfaceName,
                           const QString &address, int prefix, Visibility mode);
    Q_INVOKABLE void stop();
    Q_INVOKABLE bool requestTransfer(const QString &temporaryId, const QString &expectedPeer,
                                     const QString &code, const QStringList &endpoints);

Q_SIGNALS:
    void pairingChanged();
    void pairingFinished(bool success);
    void visibilityChanged();
    void devicesChanged();
    void remainingSecondsChanged();
    void failed(QString reason);
    void transferRequested(QVariantMap request);

private:
    struct Private;
    std::unique_ptr<Private> d;
};
}
