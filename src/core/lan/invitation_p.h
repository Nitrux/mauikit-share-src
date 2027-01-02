#pragma once

#include <QHostAddress>
#include <QStringList>
#include <optional>

namespace MauiKit::Share {
struct Invitation {
    QString code;
    QStringList endpoints;
    QString udpEndpoint = {};

    static bool publicAddress(const QHostAddress &address);
    static QString create(const QString &code, const QStringList &candidates);
    static QByteArray sealedPacket(const QString &prefix, const QString &input);
    static QString seal(const QString &prefix, const QString &code, const QStringList &candidates,
                        const QString &udpEndpoint = {});
    static std::optional<Invitation> open(const QString &prefix, const QString &code, const QString &input);
    static std::optional<Invitation> parse(const QString &text);
};
}
