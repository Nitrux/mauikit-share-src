#pragma once

#include <QByteArray>
#include <QString>
#include <memory>

namespace MauiKit::Share {
enum class Role { Sender, Receiver };
enum class Mode { Online, Lan };

class AeadChannel final
{
public:
    ~AeadChannel();
    // One complete inner message or wire frame per call. Empty means terminal failure.
    QByteArray encrypt(const QByteArray &message);
    QByteArray decrypt(const QByteArray &wire);
    bool failed() const;

private:
    friend class PakeSession;
    AeadChannel();
    struct Keys;
    std::unique_ptr<Keys> keys;
};

class PakeSession final
{
public:
    PakeSession(Role role, Mode mode, const QString &code);
    ~PakeSession();
    QByteArray publicElement() const;
    bool acceptPeer(const QByteArray &element);
    QByteArray confirmation();
    bool verify(const QByteArray &mac);
    bool failed() const;
    bool confirmed() const;
    bool copyRelayToken(unsigned char (&output)[32]) const;
    std::unique_ptr<AeadChannel> takeChannel();

private:
    struct State;
    std::unique_ptr<State> state;
};
}
