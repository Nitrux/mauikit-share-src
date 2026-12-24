#pragma once

#include <session/transferstatemachine.h>
#include <QUrl>

namespace MauiKit::Share {
class OnlineSession final
{
public:
    enum class State { Idle, Signaling, Waiting, Handshake, Probing, RelayAuth,
                       RelayIntro, Offline, Ready, Taken, Failed, Cancelled };
    enum class Route { None, Direct, Relay, Offline };
    struct Options {
        QUrl server;
        bool allowLoopbackWs = false;
        bool tryDirect = true;
        quint16 discoveryPort = 40822;
        quint16 lanPort = 0;
    };

    explicit OnlineSession(Options options);
    ~OnlineSession();
    bool create();
    bool join(const QString &code);
    void step();
    void cancel();
    State state() const;
    Route route() const;
    QString code() const;
    QString error() const;
    QStringList localEndpoints() const;
    std::unique_ptr<TransferStateMachine> takeTransfer();

private:
    struct Private;
    std::unique_ptr<Private> d;
};
}
