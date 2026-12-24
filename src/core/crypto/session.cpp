#include "session.h"
#include <protocol/protocol.h>
#include <QtEndian>
#include <sodium.h>
#include <algorithm>
#include <limits>
#include <utility>

namespace MauiKit::Share {
namespace {
template<size_t N = 32>
struct Secret {
    unsigned char bytes[N]{};
    Secret() = default;
    Secret(const Secret &) = delete;
    Secret &operator=(const Secret &) = delete;
    Secret(Secret &&other) noexcept { *this = std::move(other); }
    Secret &operator=(Secret &&other) noexcept
    {
        if (this != &other) {
            clear();
            std::copy_n(other.bytes, N, bytes);
            other.clear();
        }
        return *this;
    }
    void clear() { sodium_memzero(bytes, N); }
    ~Secret() { clear(); }
};

const unsigned char *dataOf(const QByteArray &bytes)
{
    return reinterpret_cast<const unsigned char *>(bytes.constData());
}

unsigned char *outputOf(QByteArray &bytes)
{
    return reinterpret_cast<unsigned char *>(bytes.data());
}

struct GeneratorHash {
    crypto_hash_sha512_state hash{};
    ~GeneratorHash() { sodium_memzero(&hash, sizeof hash); }
    bool append(const QByteArray &field)
    {
        unsigned char length[4];
        qToBigEndian<quint32>(field.size(), length);
        return crypto_hash_sha512_update(&hash, length, sizeof length) == 0
            && crypto_hash_sha512_update(&hash, dataOf(field), field.size()) == 0;
    }
};

bool hmac(Secret<> &out, const Secret<> &key, const QByteArray &input)
{
    return crypto_auth_hmacsha256(out.bytes, dataOf(input), input.size(), key.bytes) == 0;
}

// HKDF-SHA256 with transcript hash as salt. Each output needs one expand block.
bool expand(Secret<> &out, const Secret<> &prk, QByteArray label)
{
    return hmac(out, prk, label.append(char(1)));
}

enum class Step { Peer, SendB, VerifyB, SendA, VerifyA, Confirmed, Consumed };
}

struct AeadChannel::Keys {
    Secret<> send, receive;
    quint64 tx = 0, rx = 0;
};

struct PakeSession::State {
    Role role;
    Step step = Step::Peer;
    QByteArray ad, room, element, transcript;
    Secret<> scalar, a2b, b2a, confA, confB, relay;

    bool derive(const QByteArray &peer)
    {
        if (peer.size() != 32 || peer == element || sodium_is_zero(dataOf(peer), 32)
            || crypto_core_ristretto255_is_valid_point(dataOf(peer)) != 1)
            return false;
        Secret<> shared, salt, prk;
        if (crypto_scalarmult_ristretto255(shared.bytes, scalar.bytes, dataOf(peer)) != 0
            || sodium_is_zero(shared.bytes, 32))
            return false;
        scalar.clear();
        const auto input = ad + room + (role == Role::Sender ? element + peer : peer + element);
        if (crypto_hash_sha256(salt.bytes, dataOf(input), input.size()) != 0
            || crypto_auth_hmacsha256(prk.bytes, shared.bytes, 32, salt.bytes) != 0)
            return false;
        transcript = QByteArray(reinterpret_cast<const char *>(salt.bytes), 32);
        return expand(a2b, prk, "k_a2b") && expand(b2a, prk, "k_b2a")
            && expand(confA, prk, "k_conf_a") && expand(confB, prk, "k_conf_b")
            && expand(relay, prk, "relay_token");
    }

    bool mac(Secret<> &result, bool sender)
    {
        auto &key = sender ? confA : confB;
        const bool ok = hmac(result, key, transcript + (sender ? "sender" : "receiver"));
        key.clear();
        return ok;
    }
};

PakeSession::PakeSession(Role role, Mode mode, const QString &code)
{
    if (sodium_init() < 0)
        return;
    auto normalized = normalizeCode(code, mode == Mode::Lan);
    if (!normalized)
        return;
    auto s = std::make_unique<State>();
    s->role = role;
    const auto split = normalized->indexOf(u'-');
    s->room = normalized->left(split).toLatin1();
    s->ad = (mode == Mode::Lan ? "mauishare-v1-pake:lan-direct:" : "mauishare-v1-pake:") + s->room;
    auto words = QStringView(*normalized).mid(split + 1).toLatin1();
    sodium_memzero(normalized->data(), normalized->size() * sizeof(QChar));
    GeneratorHash hash;
    Secret<64> digest;
    Secret<> generator;
    const bool ok = crypto_hash_sha512_init(&hash.hash) == 0
        && hash.append("mauishare-v1-cpace") && hash.append(s->ad) && hash.append(s->room)
        && hash.append(words) && crypto_hash_sha512_final(&hash.hash, digest.bytes) == 0;
    sodium_memzero(words.data(), words.size());
    if (!ok || crypto_core_ristretto255_from_hash(generator.bytes, digest.bytes) != 0
        || sodium_is_zero(generator.bytes, 32))
        return;
    crypto_core_ristretto255_scalar_random(s->scalar.bytes);
    s->element.resize(32);
    if (crypto_scalarmult_ristretto255(outputOf(s->element), s->scalar.bytes, generator.bytes) != 0
        || sodium_is_zero(dataOf(s->element), 32))
        return;
    state = std::move(s);
}

PakeSession::~PakeSession() = default;
bool PakeSession::failed() const { return !state; }
bool PakeSession::confirmed() const { return state && state->step == Step::Confirmed; }
QByteArray PakeSession::publicElement() const { return state ? state->element : QByteArray{}; }

bool PakeSession::acceptPeer(const QByteArray &element)
{
    if (!state || state->step != Step::Peer || !state->derive(element)) {
        state.reset();
        return false;
    }
    state->step = state->role == Role::Sender ? Step::VerifyB : Step::SendB;
    return true;
}

QByteArray PakeSession::confirmation()
{
    Secret<> result;
    if (!state || (state->step != Step::SendB && state->step != Step::SendA)
        || !state->mac(result, state->step == Step::SendA)) {
        state.reset();
        return {};
    }
    state->step = state->step == Step::SendB ? Step::VerifyA : Step::Confirmed;
    return QByteArray(reinterpret_cast<const char *>(result.bytes), 32);
}

bool PakeSession::verify(const QByteArray &mac)
{
    Secret<> expected;
    if (!state || (state->step != Step::VerifyB && state->step != Step::VerifyA)
        || mac.size() != 32 || !state->mac(expected, state->step == Step::VerifyA)
        || sodium_memcmp(expected.bytes, dataOf(mac), 32) != 0) {
        state.reset();
        return false;
    }
    state->step = state->step == Step::VerifyB ? Step::SendA : Step::Confirmed;
    return true;
}

bool PakeSession::copyRelayToken(unsigned char (&output)[32]) const
{
    if (!confirmed()) {
        sodium_memzero(output, sizeof output);
        return false;
    }
    std::copy_n(state->relay.bytes, 32, output);
    return true;
}

std::unique_ptr<AeadChannel> PakeSession::takeChannel()
{
    if (!confirmed())
        return {};
    std::unique_ptr<AeadChannel> channel(new AeadChannel);
    const bool sender = state->role == Role::Sender;
    channel->keys->send = std::move(sender ? state->a2b : state->b2a);
    channel->keys->receive = std::move(sender ? state->b2a : state->a2b);
    state->relay.clear();
    state->step = Step::Consumed;
    return channel;
}

AeadChannel::AeadChannel() : keys(std::make_unique<Keys>()) {}
AeadChannel::~AeadChannel() = default;
bool AeadChannel::failed() const { return !keys; }

QByteArray AeadChannel::encrypt(const QByteArray &message)
{
    constexpr qsizetype tag = crypto_aead_chacha20poly1305_ietf_ABYTES;
    if (!keys || keys->tx == std::numeric_limits<quint64>::max()
        || message.isEmpty() || message.size() > MaxCiphertext - tag) {
        keys.reset();
        return {};
    }
    unsigned char nonce[12]{};
    qToBigEndian(keys->tx++, nonce + 4);
    QByteArray wire(4 + message.size() + tag, Qt::Uninitialized);
    qToBigEndian<quint32>(wire.size() - 4, wire.data());
    if (crypto_aead_chacha20poly1305_ietf_encrypt(outputOf(wire) + 4, nullptr,
            dataOf(message), message.size(), dataOf(wire), 4, nullptr, nonce, keys->send.bytes) != 0) {
        keys.reset();
        return {};
    }
    return wire;
}

QByteArray AeadChannel::decrypt(const QByteArray &wire)
{
    constexpr qsizetype tag = crypto_aead_chacha20poly1305_ietf_ABYTES;
    if (!keys || keys->rx == std::numeric_limits<quint64>::max()
        || wire.size() < 4 + 1 + tag || wire.size() > 4 + MaxCiphertext
        || qFromBigEndian<quint32>(wire.constData()) != wire.size() - 4) {
        keys.reset();
        return {};
    }
    unsigned char nonce[12]{};
    qToBigEndian(keys->rx++, nonce + 4);
    QByteArray message(wire.size() - 4 - tag, Qt::Uninitialized);
    if (crypto_aead_chacha20poly1305_ietf_decrypt(outputOf(message), nullptr, nullptr,
            dataOf(wire) + 4, wire.size() - 4, dataOf(wire), 4, nonce, keys->receive.bytes) != 0) {
        keys.reset();
        return {};
    }
    return message;
}
}
