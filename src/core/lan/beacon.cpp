#include "beacon.h"
#include <QCryptographicHash>
#include <QtEndian>

namespace MauiKit::Share {
QByteArray roomTag(quint16 room)
{
    if (room < 1000 || room > 9999)
        return {};
    return QCryptographicHash::hash("mauishare-v1-lan-tag:" + QByteArray::number(room),
                                    QCryptographicHash::Sha256).first(8);
}

QByteArray encodeBeacon(const Beacon &beacon)
{
    if (beacon.tag.size() != 8 || (beacon.kind != BeaconKind::WhoHas && beacon.kind != BeaconKind::Announce)
        || (beacon.kind == BeaconKind::WhoHas) != (beacon.port == 0))
        return {};
    QByteArray packet("MSH1\x01", 5);
    packet.append(char(beacon.kind)).append(beacon.tag).resize(16);
    qToBigEndian(beacon.port, packet.data() + 14);
    return packet;
}

std::optional<Beacon> decodeBeacon(const QByteArray &packet)
{
    if (packet.size() != 16 || !packet.startsWith("MSH1\x01"))
        return {};
    Beacon beacon{BeaconKind(packet.at(5)), packet.mid(6, 8), qFromBigEndian<quint16>(packet.constData() + 14)};
    if (encodeBeacon(beacon) != packet)
        return {};
    return beacon;
}
}
