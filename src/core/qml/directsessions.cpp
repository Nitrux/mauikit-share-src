#include "directsessions.h"
#include <lan/lansession.h>
#include <transport/online.h>
#include <QTimer>
#include <utility>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
using Phase = TransferStateMachine::State;

class SessionWorker final : public QObject
{
    Q_OBJECT
public:
    OnlineSession::Options options;
    bool local = false;
    bool sender = false;
    QStringList sources;
    QString target, code, address;

    void run()
    {
        if (local) {
            lan = std::make_unique<LanSession>(options.discoveryPort);
            if (!(sender ? lan->listen({}, options.lanPort) : lan->join(code, address)))
                return stop(u"failed"_s, u"invalid_lan_request"_s);
        } else {
            online = std::make_unique<OnlineSession>(options);
            if (!(sender ? online->create() : online->join(code)))
                return stop(u"failed"_s, online->error());
        }
        timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, &SessionWorker::advance);
        timer->start(10);
    }

    void cancel()
    {
        if (!ended)
            stop(u"cancelled"_s);
    }

    void decide(bool accepted, const QString &value)
    {
        if (!transfer || transfer->state() != Phase::Offered)
            return;
        if (!(accepted ? transfer->accept(value) : transfer->reject(value)))
            return stop(u"failed"_s, u"decision_failed"_s);
        update();
    }

Q_SIGNALS:
    void status(QString value);
    void mode(bool local);
    void available(QString pairing, QStringList endpoints);
    void offered(QVariantMap manifest);
    void counters(qint64 bytes, qint64 total);
    void completed(QStringList paths);
    void failure(QString reason);

private:
    QTimer *timer = nullptr;
    std::unique_ptr<LanSession> lan;
    std::unique_ptr<OnlineSession> online;
    std::unique_ptr<TransferStateMachine> transfer;
    QString announced;
    QStringList endpoints;
    bool ended = false;
    Phase previous = Phase::Idle;
    qint64 total = 0, last = -1;

    void stop(const QString &state, const QString &reason = {})
    {
        ended = true;
        if (timer)
            timer->stop();
        const auto paths = transfer ? transfer->receivedPaths() : QStringList{};
        transfer.reset();
        lan.reset();
        online.reset();
        code.clear();
        if (sender)
            Q_EMIT available({}, {});
        if (state == u"failed")
            Q_EMIT failure(reason);
        else {
            Q_EMIT status(state);
            if (state == u"finished")
                Q_EMIT completed(paths);
        }
    }

    void announce(const QString &pairing, const QStringList &addresses)
    {
        if (announced == pairing && endpoints == addresses)
            return;
        announced = pairing;
        endpoints = addresses;
        Q_EMIT available(pairing, addresses);
    }

    void advance()
    {
        if (transfer) {
            transfer->step();
            update();
            return;
        }
        if (lan) {
            lan->step();
            using State = LanSession::State;
            if (lan->state() == State::Failed || lan->state() == State::Collision)
                return stop(u"failed"_s, lan->state() == State::Collision ? u"room_collision"_s : u"lan_failed"_s);
            if (sender && lan->state() == State::Listening && announced.isEmpty()) {
                announce(lan->code(), lan->localEndpoints());
                Q_EMIT status(u"waiting"_s);
            }
            transfer = lan->takeTransfer();
        } else {
            online->step();
            if (online->state() == OnlineSession::State::Failed)
                return stop(u"failed"_s, online->error());
            if (!local && online->route() == OnlineSession::Route::Offline) {
                local = true;
                Q_EMIT mode(true);
            }
            if (sender && (online->state() == OnlineSession::State::Waiting
                           || online->state() == OnlineSession::State::Offline)) {
                const auto pairing = online->code();
                if (pairing != announced) {
                    announce(pairing, online->localEndpoints());
                    Q_EMIT status(u"waiting"_s);
                } else if (local && endpoints.isEmpty()) {
                    announce(pairing, online->localEndpoints());
                }
            }
            transfer = online->takeTransfer();
        }
        if (!transfer)
            return;
        lan.reset();
        online.reset();
        timer->setInterval(2);
        if (sender) {
            announce({}, {});
            if (!transfer->offer(sources, target))
                return stop(u"failed"_s, u"offer_failed"_s);
            total = transfer->manifest().value(u"total_bytes"_s).toInteger();
        }
        update();
    }

    void update()
    {
        const auto phase = transfer->state();
        const bool changed = previous != phase;
        previous = phase;
        if (phase == Phase::Offered && changed)
            total = transfer->manifest().value(u"total_bytes"_s).toInteger();
        if (last != transfer->transferred() || (phase == Phase::Offered && changed)) {
            last = transfer->transferred();
            Q_EMIT counters(last, total);
        }
        if (!changed)
            return;
        switch (phase) {
        case Phase::AwaitOffer: Q_EMIT status(u"awaiting_offer"_s); break;
        case Phase::Offered:
            Q_EMIT offered(transfer->manifest().toVariantMap());
            break;
        case Phase::AwaitDecision: Q_EMIT status(u"awaiting_decision"_s); break;
        case Phase::Sending: Q_EMIT status(u"sending"_s); break;
        case Phase::Receiving: Q_EMIT status(u"receiving"_s); break;
        case Phase::AwaitDone: Q_EMIT status(u"awaiting_done"_s); break;
        case Phase::Finished: stop(u"finished"_s); break;
        case Phase::Rejected: stop(u"rejected"_s); break;
        case Phase::Cancelled: stop(u"cancelled"_s); break;
        case Phase::Failed: stop(u"failed"_s, u"transfer_failed"_s); break;
        case Phase::Idle: break;
        }
    }
};

DirectSession::DirectSession(QObject *parent) : QObject(parent) {}

DirectSession::~DirectSession()
{
    if (threadHandle) {
        threadHandle->quit();
        threadHandle->wait();
    }
}

void DirectSession::setState(const QString &value)
{
    if (status == value)
        return;
    status = value;
    Q_EMIT stateChanged();
}

void DirectSession::fail(const QString &reason)
{
    failure = reason;
    Q_EMIT errorChanged();
    setState(u"failed"_s);
    Q_EMIT failed(reason);
}

SessionWorker *DirectSession::begin(bool manual)
{
    if (status != u"idle")
        return nullptr;
    if (lanPort < 0 || lanPort > 65535) {
        fail(u"invalid_port"_s);
        return nullptr;
    }
    threadHandle = new QThread(this);
    worker = new SessionWorker;
    worker->options.server = relayUrl;
    worker->options.lanPort = quint16(lanPort);
    local = worker->local = manual || localOnly || relayUrl.isEmpty();
    connect(threadHandle, &QThread::finished, worker, &QObject::deleteLater);
    connect(worker, &SessionWorker::status, this, &DirectSession::setState);
    connect(worker, &SessionWorker::failure, this, &DirectSession::fail);
    connect(worker, &SessionWorker::mode, this, [this](bool value) {
        local = value;
        Q_EMIT localModeChanged();
    });
    connect(worker, &SessionWorker::counters, this, [this](qint64 count, qint64 size) {
        bytes = count;
        total = size;
        Q_EMIT countersChanged();
    });
    connect(threadHandle, &QThread::started, worker, &SessionWorker::run);
    return worker;
}

void DirectSession::cancel()
{
    if (worker)
        QMetaObject::invokeMethod(worker, &SessionWorker::cancel, Qt::QueuedConnection);
}

SendSession::SendSession(QObject *parent) : DirectSession(parent)
{
    connect(this, &DirectSession::countersChanged, this, [this] { Q_EMIT progress(bytes, total); });
}

void SendSession::start()
{
    if (state() != u"idle")
        return;
    QStringList paths;
    for (const auto &url : std::as_const(files)) {
        if (!url.isLocalFile() || url.toLocalFile().isEmpty())
            return fail(u"invalid_file"_s);
        paths.append(url.toLocalFile());
    }
    if (paths.isEmpty())
        return fail(u"no_files"_s);
    if (!begin(false))
        return;
    worker->sender = true;
    worker->sources = paths;
    worker->target = targetApp;
    connect(worker, &SessionWorker::available, this, [this](const QString &value, const QStringList &addresses) {
        if (addresses != endpoints) {
            endpoints = addresses;
            Q_EMIT localEndpointsChanged();
        }
        if (value != pairing) {
            pairing = value;
            Q_EMIT codeChanged();
            if (!pairing.isEmpty())
                Q_EMIT codeReady(pairing);
        }
    });
    connect(worker, &SessionWorker::completed, this, &SendSession::finished);
    launch();
}

ReceiveSession::ReceiveSession(QObject *parent) : DirectSession(parent)
{
    connect(this, &DirectSession::countersChanged, this, [this] { Q_EMIT progress(bytes, total); });
}

void ReceiveSession::start()
{
    if (!begin(!manualPeerAddress.isEmpty()))
        return;
    worker->code = code;
    worker->address = manualPeerAddress;
    connect(worker, &SessionWorker::offered, this, [this](const QVariantMap &value) {
        offer = value;
        Q_EMIT manifestChanged();
        setState(u"offered"_s);
        Q_EMIT offerReceived(offer);
    });
    connect(worker, &SessionWorker::completed, this, [this](const QStringList &value) {
        paths = value;
        Q_EMIT receivedPathsChanged();
        Q_EMIT finished(paths, targetApp());
    });
    launch();
}

void ReceiveSession::accept(QUrl destUrl)
{
    if (state() != u"offered")
        return;
    const auto path = destUrl.toLocalFile();
    setState(u"accepting"_s);
    QMetaObject::invokeMethod(worker, [w = worker, path] { w->decide(true, path); }, Qt::QueuedConnection);
}

void ReceiveSession::reject(QString reason)
{
    if (state() != u"offered")
        return;
    setState(u"rejecting"_s);
    QMetaObject::invokeMethod(worker, [w = worker, reason] { w->decide(false, reason); }, Qt::QueuedConnection);
}

void DirectSession::launch()
{
    worker->moveToThread(threadHandle);
    setState(u"connecting"_s);
    Q_EMIT localModeChanged();
    threadHandle->start();
}
}

#include "directsessions.moc"
