#pragma once

#include "nearbydiscovery.h"
#include <QHostAddress>
#include <QMap>

namespace MauiKit::Share {
class NearbyPresence
{
public:
    using Mode = NearbyDiscovery::Visibility;
    static constexpr int Lifetime = 300;
    static constexpr int MaxPacket = 140;

    NearbyPresence(DeviceIdentity &identity, Mode mode, qint64 started);
    ~NearbyPresence();
    bool beginPairing(const QString &target, qint64 now);
    QList<QByteArray> pairingPackets() const;
    void receivePairing(const QByteArray &packet, const QHostAddress &source);
    bool confirmPairing(const QString &name);
    void cancelPairing();
    QVariantMap pairingState() const;
    QString tickPairing(qint64 now);
    QList<QByteArray> announcements(qint64 now) const;
    bool receive(const QByteArray &packet, const QHostAddress &address, qint64 now);
    QByteArray request(const QString &target, const QString &expectedPeer,
                       const QString &code, quint16 port, qint64 now) const;
    QVariantMap incoming(const QByteArray &packet, const QHostAddress &source, qint64 now);
    bool expire(qint64 now);
    int remaining(qint64 now) const;
    QVariantList devices() const;
    QString temporaryId() const;
    const Mode mode;

private:
    struct Pairing;
    std::unique_ptr<Pairing> pairing;
    struct Entry {
        QString peer;
        QString name;
        QHostAddress address;
        qint64 stamp;
        qint64 lastRequest = 0;
    };
    DeviceIdentity &identity;
    QByteArray token;
    qint64 started;
    QMap<QByteArray, Entry> entries;
};
}
