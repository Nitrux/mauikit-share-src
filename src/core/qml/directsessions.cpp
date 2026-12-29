#include "directsessions.h"
#include <lan/lansession.h>
#include <lan/invitation_p.h>
#include <lan/portmapping_p.h>
#include <transport/udp_p.h>
#include <QElapsedTimer>
#include <QTimer>
#include <utility>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
using Phase = TransferStateMachine::State;

class SessionWorker final : public QObject
{
    Q_OBJECT
public:
    quint16 port = 0;
    bool sender = false;
    int pairingTimeout = 0;
    bool requireConfirmation = false;
    QStringList sources;
    QString target, code, address;
    QStringList stunServers;
    bool reverse = false;

    void run()
    {
        lan = std::make_unique<LanSession>();
        if (reverse) {
            if (!lan->listenReturn(code, port))
                return stop(u"failed"_s, lan->error().isEmpty() ? u"invalid_lan_request"_s : lan->error());
            announced = lan->code();
            pairingClock.start();
            remaining = pairingTimeout;
            Q_EMIT status(u"return_wait"_s);
            prepareInvitation();
        } else if (!(sender ? lan->listen({}, port) : lan->join(code, address))) {
            return stop(u"failed"_s, u"invalid_lan_request"_s);
        }
        timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, &SessionWorker::advance);
        timer->start(10);
    }

    bool discoverNext()
    {
        // Each attempt owns its socket and DNS lookup. Keep the successful
        // socket for hole punching once its address has been shared.
        udp.reset();
        while (!stunServers.isEmpty()) {
            udp = std::make_unique<UdpPath>();
            if (udp->discover(stunServers.takeFirst()))
                return true;
            udp.reset();
        }
        return false;
    }

    void connectReturn(const QString &text, const QStringList &servers)
    {
        if (!lan || lan->state() != LanSession::State::Listening || ended || !peerAddress.isNull())
            return Q_EMIT returnFailed();
        if (sender && text.startsWith(u"fling-return://")) {
            if (!lan->connectReturn(text))
                return Q_EMIT returnFailed();
            Q_EMIT status(u"connecting"_s);
            return;
        }
        const auto prefix = sender ? u"fling-udp://"_s : u"fling-reply://"_s;
        if (!text.startsWith(prefix))
            return Q_EMIT returnFailed();
        const auto parsed = Invitation::open(prefix, announced, text);
        if (!parsed || parsed->endpoints.size() != 1)
            return Q_EMIT returnFailed();
        const QUrl endpoint(u"fling://"_s + parsed->endpoints.first());
        const QHostAddress ip(endpoint.host());
        if (ip.protocol() != QAbstractSocket::IPv4Protocol)
            return Q_EMIT returnFailed();
        if (sender) {
            stunServers = servers;
            if (!discoverNext())
                return Q_EMIT returnFailed();
        }
        if (!sender && (!reverse || !udp || !udp->punch(ip, endpoint.port())))
            return Q_EMIT returnFailed();
        peerAddress = ip;
        peerPort = endpoint.port();
        Q_EMIT status(u"connecting"_s);
    }

    void checkInternet()
    {
        if (!sender || !lan || lan->state() != LanSession::State::Listening)
            return;
        if (!Invitation::create(announced, endpoints).isEmpty()) {
            Q_EMIT internetChecked(true);
            return;
        }
        probe = std::make_unique<PortMapping>();
        probe->probe();
    }

    void requestInvitation()
    {
        if (!lan || lan->state() != LanSession::State::Listening || !sender || remaining <= 0) {
            Q_EMIT invitation({});
            return;
        }
        prepareInvitation();
    }

    void cancel()
    {
        if (!ended)
            stop(u"cancelled"_s);
    }

    void confirmSend()
    {
        if (!sender || !transfer || transfer->state() != Phase::Idle)
            return;
        if (!transfer->offer(sources, target))
            return stop(u"failed"_s, u"offer_failed"_s);
        total = transfer->manifest().value(u"total_bytes"_s).toInteger();
        update();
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
    void internetListener(int port, QString protocol, QString family, int seconds);
    void returnReady(QString invitation);
    void returnFailed();
    void internetChecked(bool available);
    void invitation(QString value);
    void countdown(int seconds);
    void available(QString pairing, QStringList endpoints);
    void offered(QVariantMap manifest);
    void counters(qint64 bytes, qint64 total);
    void completed(QStringList paths);
    void failure(QString reason);

private:
    QTimer *timer = nullptr;
    std::unique_ptr<LanSession> lan;
    std::unique_ptr<PortMapping> probe, mapping;
    bool preparingInvitation = false;
    std::unique_ptr<UdpPath> udp;
    QHostAddress peerAddress;
    quint16 peerPort = 0;
    bool udpAnnounced = false, usingUdp = false;
    QElapsedTimer drain;
    std::unique_ptr<TransferStateMachine> transfer;
    QElapsedTimer pairingClock;
    int remaining = 0;
    QString announced;
    QStringList endpoints;
    bool ended = false;
    Phase previous = Phase::Idle;
    qint64 total = 0, last = -1;

    void prepareInvitation()
    {
        if (!mapping) {
            mapping = std::make_unique<PortMapping>();
            if (Invitation::create(announced, lan->localEndpoints()).isEmpty())
                mapping->start(lan->port(), remaining);
        }
        preparingInvitation = true;
    }

    void stop(const QString &state, const QString &reason = {})
    {
        ended = true;
        if (timer)
            timer->stop();
        const auto paths = transfer ? transfer->receivedPaths() : QStringList{};
        transfer.reset();
        udp.reset();
        lan.reset();
        probe.reset();
        mapping.reset();
        code.clear();
        if (sender)
            announce({}, {});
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
        if (pairing != announced && pairingTimeout > 0) {
            if (pairing.isEmpty())
                pairingClock.invalidate();
            else
                pairingClock.start();
            remaining = pairing.isEmpty() ? 0 : pairingTimeout;
            Q_EMIT countdown(remaining);
        }
        announced = pairing;
        endpoints = addresses;
        Q_EMIT available(pairing, addresses);
    }

    void advance()
    {
        if (udp)
            udp->step();
        if (drain.isValid()) {
            if (drain.elapsed() > 4000 || (!udp->pending() && drain.elapsed() > 800))
                stop(previous == Phase::Finished ? u"finished"_s : u"rejected"_s);
            return;
        }
        if (transfer) {
            transfer->step();
            update();
            return;
        }
        if (pairingClock.isValid()) {
            const auto seconds = pairingTimeout - pairingClock.elapsed() / 1000;
            if (seconds <= 0)
                return reverse ? stop(u"failed"_s, u"return_failed"_s) : stop(u"expired"_s);
            if (seconds != remaining) {
                remaining = int(seconds);
                Q_EMIT countdown(remaining);
            }
        }
        using State = LanSession::State;
        if (udp && !usingUdp && lan->state() == State::Listening) {
            if (udp->failed() && udpAnnounced)
                return stop(u"failed"_s, u"return_failed"_s);
            if (!udpAnnounced && (udp->failed() || !udp->address().isEmpty())) {
                const auto text = udp->failed() ? QString{} : Invitation::seal(
                    sender ? u"fling-reply://"_s : u"fling-udp://"_s, announced, {udp->address()});
                if (text.isEmpty()) {
                    if (!discoverNext())
                        return stop(u"failed"_s, u"return_stun_failed"_s);
                    return;
                }
                if (sender && !udp->punch(peerAddress, peerPort))
                    return stop(u"failed"_s, u"return_failed"_s);
                udpAnnounced = true;
                Q_EMIT internetListener(udp->localPort(), u"udp"_s, u"ipv4"_s, remaining);
                Q_EMIT returnReady(text);
            }
            if (udp->connected()) {
                if (!lan->useDatagrams(udp->transport()))
                    return stop(u"failed"_s, u"return_failed"_s);
                usingUdp = true;
            }
        }
        lan->step();
        if (lan->state() == State::Failed || lan->state() == State::Collision)
            return stop(u"failed"_s, lan->state() == State::Collision ? u"room_collision"_s
                : lan->error().isEmpty() ? u"lan_failed"_s : lan->error());
        if ((sender || reverse) && lan->state() == State::Listening) {
            if (announced.isEmpty()) {
                announce(lan->code(), lan->localEndpoints());
                Q_EMIT status(u"waiting"_s);
            }
            if (probe && probe->finished()) {
                Q_EMIT internetChecked(probe->available());
                probe.reset();
            }
            if (preparingInvitation && mapping->finished()) {
                preparingInvitation = false;
                auto candidates = lan->localEndpoints();
                if (mapping->endpoint().isEmpty())
                    mapping.reset();
                else
                    candidates.append(mapping->endpoint());
                const auto text = Invitation::create(announced, candidates);
                if (const auto invitation = Invitation::parse(text)) {
                    // The public port may be translated. The host firewall needs the bound port.
                    const bool v6 = invitation->endpoints.first().startsWith(u'[');
                    const bool v4 = !invitation->endpoints.last().startsWith(u'[');
                    Q_EMIT internetListener(lan->port(), u"tcp"_s,
                        v4 && v6 ? u"both"_s : v6 ? u"ipv6"_s : u"ipv4"_s, remaining);
                }
                if (reverse) {
                    if (text.isEmpty()) {
                        // Only use STUN after exhausting TCP endpoints.
                        if (stunServers.isEmpty())
                            return stop(u"failed"_s, u"return_no_endpoint"_s);
                        if (!discoverNext())
                            return stop(u"failed"_s, u"return_stun_failed"_s);
                        return;
                    }
                }
                const auto link = Invitation::seal(reverse ? u"fling-return://"_s : u"fling://"_s, announced, candidates);
                if (reverse && link.isEmpty())
                    return stop(u"failed"_s, u"return_failed"_s);
                if (reverse)
                    Q_EMIT returnReady(link);
                else
                    Q_EMIT invitation(link);
            }
        }
        transfer = lan->takeTransfer();
        if (!transfer)
            return;
        lan.reset();
        if (!usingUdp)
            udp.reset();
        timer->setInterval(2);
        if (sender) {
            announce({}, {});
            if (requireConfirmation)
                Q_EMIT status(u"confirm_send"_s);
            else
                confirmSend();
            return;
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
        if (usingUdp && (phase == Phase::Finished || phase == Phase::Rejected)) {
            drain.start();
            return;
        }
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

SessionWorker *DirectSession::begin(bool internet)
{
    if (status != u"idle")
        return nullptr;
    if (lanPort < 0 || lanPort > 65535) {
        fail(u"invalid_port"_s);
        return nullptr;
    }
    threadHandle = new QThread(this);
    worker = new SessionWorker;
    worker->port = quint16(lanPort);
    if (internet) {
        local = false;
        Q_EMIT localModeChanged();
    }
    connect(threadHandle, &QThread::finished, worker, &QObject::deleteLater);
    connect(worker, &SessionWorker::internetListener, this, &DirectSession::internetListener);
    connect(worker, &SessionWorker::returnReady, this, &DirectSession::returnReady);
    connect(worker, &SessionWorker::returnFailed, this, &DirectSession::returnFailed);
    connect(worker, &SessionWorker::status, this, &DirectSession::setState);
    connect(worker, &SessionWorker::failure, this, &DirectSession::fail);
    connect(worker, &SessionWorker::counters, this, [this](qint64 count, qint64 size) {
        bytes = count;
        total = size;
        Q_EMIT countersChanged();
    });
    connect(threadHandle, &QThread::started, worker, &SessionWorker::run);
    return worker;
}

void DirectSession::connectReturn(const QString &invitation, const QString &server)
{
    if (localOnly || !worker || (state() != u"waiting" && state() != u"return_wait"))
        return Q_EMIT returnFailed();
    const auto servers = server.isEmpty() ? stunServers : QStringList{server};
    QMetaObject::invokeMethod(worker, &SessionWorker::connectReturn, Qt::QueuedConnection, invitation, servers);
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
    connect(worker, &SessionWorker::internetChecked, this, &SendSession::internetChecked);
    connect(worker, &SessionWorker::invitation, this, &SendSession::invitationReady);
    worker->pairingTimeout = pairingTimeout;
    connect(worker, &SessionWorker::countdown, this, [this](int seconds) {
        remaining = seconds;
        Q_EMIT secondsRemainingChanged();
    });
    worker->requireConfirmation = requireConfirmation;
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

void SendSession::checkInternet()
{
    if (!localOnly && state() == u"waiting" && worker)
        QMetaObject::invokeMethod(worker, &SessionWorker::checkInternet, Qt::QueuedConnection);
}

void SendSession::requestInvitation()
{
    if (localOnly || state() != u"waiting" || !worker) {
        Q_EMIT invitationReady({});
        return;
    }
    QMetaObject::invokeMethod(worker, &SessionWorker::requestInvitation, Qt::QueuedConnection);
}

void SendSession::confirmSend()
{
    if (state() != u"confirm_send")
        return;
    setState(u"preparing"_s);
    QMetaObject::invokeMethod(worker, &SessionWorker::confirmSend, Qt::QueuedConnection);
}

ReceiveSession::ReceiveSession(QObject *parent) : DirectSession(parent)
{
    connect(this, &DirectSession::countersChanged, this, [this] { Q_EMIT progress(bytes, total); });
}

void ReceiveSession::start()
{
    launchReceiver(false, {});
}

void ReceiveSession::startReturn(const QString &server)
{
    launchReceiver(true, server);
}

void ReceiveSession::launchReceiver(bool reverse, const QString &server)
{
    const bool internet = reverse || code.startsWith(u"fling://") || manualPeerAddress.startsWith(u"fling://");
    if (internet && localOnly)
        return fail(u"invalid_lan_request"_s);
    if (!begin(internet))
        return;
    worker->reverse = reverse;
    worker->stunServers = server.isEmpty() ? stunServers : QStringList{server};
    worker->pairingTimeout = reverse ? 300 : 0;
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
