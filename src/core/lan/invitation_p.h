#pragma once

#include <QHostAddress>
#include <QStringList>
#include <optional>

namespace MauiKit::Share {
struct Invitation {
    QString code;
    QStringList endpoints;

    static bool publicAddress(const QHostAddress &address);
    static QString create(const QString &code, const QStringList &candidates);
    static QString seal(const QString &prefix, const QString &code, const QStringList &candidates);
    static std::optional<Invitation> open(const QString &prefix, const QString &code, const QString &input);
    static std::optional<Invitation> parse(const QString &text);
};
}
