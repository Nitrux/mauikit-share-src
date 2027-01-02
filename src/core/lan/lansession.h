#pragma once

#include <session/transferstatemachine.h>

class QTcpSocket;

namespace MauiKit::Share {
// Drive step() from the Qt event loop until ready or terminal.
class LanSession final
{
public:
    enum class State { Idle, CheckingRoom, Listening, Discovering, Connecting, Handshake,
                       Ready, Taken, Collision, Failed, Cancelled };
    explicit LanSession(quint16 discoveryPort = 40822);
    ~LanSession();
    bool listen(const QString &code = {}, quint16 lanPort = 0);
    bool join(const QString &code, const QString &manualEndpoint = {});
    bool listenReturn(const QString &code, quint16 port = 0);
    bool connectReturn(const QString &invitation);
    bool useDatagrams(Endpoint endpoint);
    void step();
    void cancel();
    State state() const;
    QString code() const;
    QString error() const;
    quint16 port() const;
    QStringList localEndpoints() const;
    std::unique_ptr<TransferStateMachine> takeTransfer();

private:
    friend class SessionWorker;
    bool dialReturn(const QString &invitation, QString &udpEndpoint);
    QTcpSocket *transferSocket() const;
    struct Private;
    std::unique_ptr<Private> d;
};
}
