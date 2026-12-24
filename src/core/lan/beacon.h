#pragma once

#include <QByteArray>
#include <optional>

namespace MauiKit::Share {
enum class BeaconKind : quint8 { WhoHas = 1, Announce = 2 };
struct Beacon {
    BeaconKind kind;
    QByteArray tag;
    quint16 port;
};
QByteArray roomTag(quint16 room);
QByteArray encodeBeacon(const Beacon &beacon);
std::optional<Beacon> decodeBeacon(const QByteArray &packet);
}
