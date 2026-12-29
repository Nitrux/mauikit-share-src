#include "invitation_p.h"
#include <protocol/protocol.h>
#include <QUrl>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;

bool Invitation::publicAddress(const QHostAddress &address)
{
    if (address.protocol() == QAbstractSocket::IPv6Protocol)
        return address.scopeId().isEmpty() && address.isInSubnet(QHostAddress(u"2000::"_s), 3)
            && !address.isInSubnet(QHostAddress(u"2001:db8::"_s), 32)
            && !address.isInSubnet(QHostAddress(u"3fff::"_s), 20)
            && !address.isInSubnet(QHostAddress(u"2002::"_s), 16);
    if (address.protocol() != QAbstractSocket::IPv4Protocol)
        return false;
    for (const auto &network : {u"0.0.0.0/8"_s, u"10.0.0.0/8"_s, u"100.64.0.0/10"_s,
                                u"127.0.0.0/8"_s, u"169.254.0.0/16"_s, u"172.16.0.0/12"_s,
                                u"192.0.0.0/24"_s, u"192.0.2.0/24"_s, u"192.168.0.0/16"_s,
                                u"198.18.0.0/15"_s, u"198.51.100.0/24"_s, u"203.0.113.0/24"_s,
                                u"224.0.0.0/3"_s}) {
        if (address.isInSubnet(QHostAddress::parseSubnet(network)))
            return false;
    }
    return true;
}

static QHostAddress candidate(const QString &endpoint)
{
    const QUrl url(u"fling://"_s + endpoint, QUrl::StrictMode);
    const QHostAddress address(url.host());
    if (!url.isValid() || url.port() <= 0 || !Invitation::publicAddress(address))
        return {};
    const auto format = address.protocol() == QAbstractSocket::IPv6Protocol ? u"[%1]:%2"_s : u"%1:%2"_s;
    return format.arg(address.toString()).arg(url.port()) == endpoint ? address : QHostAddress{};
}

static QString canonicalInvitation(const QString &code, const QStringList &candidates)
{
    const auto normalized = normalizeCode(code, true);
    if (!normalized)
        return {};
    QStringList v6, v4;
    for (const auto &endpoint : candidates) {
        const auto ip = candidate(endpoint);
        if (ip.isNull())
            continue;
        auto &list = ip.protocol() == QAbstractSocket::IPv6Protocol ? v6 : v4;
        if (!list.contains(endpoint) && list.size() < 3)
            list.append(endpoint);
    }
    auto all = v6 + v4;
    if (all.isEmpty())
        return {};
    const auto first = all.takeFirst();
    return u"fling://"_s + first + u'/' + *normalized + (all.isEmpty() ? QString{} : u"?alt="_s + all.join(u','));
}

static const auto encodedPrefix = u"fling://v1/"_s;

QString Invitation::create(const QString &code, const QStringList &candidates)
{
    const auto plain = canonicalInvitation(code, candidates);
    if (plain.isEmpty())
        return {};
    // Conceal the endpoint and code at a glance. This is reversible, not encryption.
    return encodedPrefix + QString::fromLatin1(plain.sliced(8).toLatin1().toBase64(
        QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

std::optional<Invitation> Invitation::parse(const QString &input)
{
    const bool encoded = input.startsWith(encodedPrefix);
    QString text = input;
    if (encoded) {
        // At most 512 bytes including the original eight-byte scheme.
        if (input.size() > encodedPrefix.size() + (512 - 8) * 4 / 3)
            return {};
        const auto payload = input.sliced(encodedPrefix.size()).toLatin1();
        text = u"fling://"_s + QString::fromLatin1(QByteArray::fromBase64(
            payload, QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors));
    }
    if (text.size() > 512 || !text.startsWith(u"fling://"))
        return {};
    const auto slash = text.indexOf(u'/', 8);
    if (slash < 0)
        return {};
    const auto parts = text.mid(slash + 1).split(u"?alt="_s);
    Invitation result{parts.first(), {text.mid(8, slash - 8)}};
    if (parts.size() == 2)
        result.endpoints.append(parts.last().split(u','));
    // Accept only the literal public IP endpoints and code our encoder would emit.
    if ((encoded ? create : canonicalInvitation)(result.code, result.endpoints) != input)
        return {};
    return result;
}
}
