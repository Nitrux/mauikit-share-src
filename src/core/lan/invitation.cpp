#include "invitation_p.h"
#include <protocol/protocol.h>
#include <QUrl>
#include <sodium.h>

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

namespace {
constexpr qsizetype headerSize = crypto_pwhash_SALTBYTES + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
constexpr qsizetype overhead = headerSize + crypto_aead_xchacha20poly1305_ietf_ABYTES;

struct InvitationKey {
    unsigned char bytes[crypto_aead_xchacha20poly1305_ietf_KEYBYTES]{};
    ~InvitationKey() { sodium_memzero(bytes, sizeof bytes); }

    bool derive(const QString &code, const unsigned char *salt)
    {
        auto password = code.toLatin1();
        // Fixed v2 parameters so both peers derive the same key across libsodium versions.
        const auto status = crypto_pwhash(bytes, sizeof bytes, password.constData(), password.size(),
                                          salt, 2, 64 * 1024 * 1024, crypto_pwhash_ALG_ARGON2ID13);
        sodium_memzero(password.data(), password.size());
        return status == 0;
    }
};
}

// Both peers enter the pairing code separately before opening a v2 link.
// v2 carries salt || nonce || ciphertext with the scheme and version authenticated.
QString Invitation::seal(const QString &prefix, const QString &code, const QStringList &candidates,
                         const QString &udpEndpoint)
{
    const auto normalized = normalizeCode(code, true);
    if (!normalized)
        return {};
    auto plain = canonicalInvitation(*normalized, candidates).toLatin1();
    if (plain.isEmpty() || sodium_init() < 0)
        return {};
    // Keep the fallback inside the authenticated return invitation, separate from TCP candidates.
    if (!udpEndpoint.isEmpty()) {
        if (prefix != u"fling-return://" || candidate(udpEndpoint).protocol() != QAbstractSocket::IPv4Protocol)
            return {};
        plain.append('\n').append(udpEndpoint.toLatin1());
        if (plain.size() > 512)
            return {};
    }
    const auto context = (prefix + u"v2/"_s).toLatin1();
    QByteArray packet(plain.size() + overhead, Qt::Uninitialized);
    auto *data = reinterpret_cast<unsigned char *>(packet.data());
    randombytes_buf(data, headerSize);
    InvitationKey key;
    if (!key.derive(*normalized, data)
        || crypto_aead_xchacha20poly1305_ietf_encrypt(data + headerSize, nullptr,
            reinterpret_cast<const unsigned char *>(plain.constData()), plain.size(),
            reinterpret_cast<const unsigned char *>(context.constData()), context.size(),
            nullptr, data + crypto_pwhash_SALTBYTES, key.bytes) != 0)
        return {};
    return QString::fromLatin1(context + packet.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

QByteArray Invitation::sealedPacket(const QString &prefix, const QString &input)
{
    const auto context = prefix + u"v2/"_s;
    if (!input.startsWith(context) || input.size() > context.size() + ((512 + overhead) * 4 + 2) / 3)
        return {};
    const auto payload = input.sliced(context.size()).toLatin1();
    const auto packet = QByteArray::fromBase64(payload, QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
    if (packet.size() <= overhead || packet.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals) != payload)
        return {};
    return packet;
}

std::optional<Invitation> Invitation::open(const QString &prefix, const QString &code, const QString &input)
{
    const auto normalized = normalizeCode(code, true);
    if (!normalized || !input.startsWith(prefix))
        return {};
    const auto context = prefix + u"v2/"_s;
    if (!input.startsWith(context)) {
        // Older peers sent plain or Base64-encoded invitations.
        const auto legacy = parse(u"fling://"_s + input.sliced(prefix.size()));
        if (!legacy || legacy->code != *normalized)
            return {};
        return legacy;
    }
    const auto packet = sealedPacket(prefix, input);
    if (packet.isEmpty() || sodium_init() < 0)
        return {};
    const auto *data = reinterpret_cast<const unsigned char *>(packet.constData());
    const auto aad = context.toLatin1();
    QByteArray plain(packet.size() - overhead, Qt::Uninitialized);
    InvitationKey key;
    if (!key.derive(*normalized, data)
        || crypto_aead_xchacha20poly1305_ietf_decrypt(reinterpret_cast<unsigned char *>(plain.data()), nullptr,
            nullptr, data + headerSize, packet.size() - headerSize,
            reinterpret_cast<const unsigned char *>(aad.constData()), aad.size(),
            data + crypto_pwhash_SALTBYTES, key.bytes) != 0)
        return {};
    const auto separator = plain.indexOf('\n');
    auto result = parse(QString::fromLatin1(plain.left(separator)));
    if (!result || result->code != *normalized)
        return {};
    if (separator >= 0) {
        result->udpEndpoint = QString::fromLatin1(plain.sliced(separator + 1));
        if (prefix != u"fling-return://" || candidate(result->udpEndpoint).protocol() != QAbstractSocket::IPv4Protocol)
            return {};
    }
    return result;
}
}
