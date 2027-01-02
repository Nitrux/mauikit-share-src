#pragma once

#include <crypto/session.h>
#include <transport/transport.h>
#include <QCborMap>
#include <QStringList>

namespace MauiKit::Share {
class TransferStateMachine final
{
public:
    enum class State {
        Idle, AwaitOffer, Offered, AwaitDecision, Sending, Receiving, AwaitDone,
        Finished, Rejected, Cancelled, Failed
    };

    TransferStateMachine(Role role, Endpoint transport, std::unique_ptr<AeadChannel> channel);
    ~TransferStateMachine();
    // Payload bytes per second, set before offering or accepting. Zero is unlimited, minimum 1 KiB/s.
    void setBandwidthLimit(int bytesPerSecond);
    bool offer(const QStringList &paths, const QString &targetApp = {});
    bool accept(const QString &destination);
    bool reject(const QString &reason = {});
    void cancel();
    // Advance by at most one incoming or outgoing frame. False means no progress.
    bool step();
    State state() const;
    QCborMap manifest() const;
    qint64 transferred() const;
    QStringList receivedPaths() const;

private:
    friend class SessionWorker;
    bool canSendCancellation() const;
    struct Private;
    std::unique_ptr<Private> d;
};
}
