#pragma once

#include <QObject>
#include <QThread>
#include <QUrl>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

namespace MauiKit::Share {
class SessionWorker;

class DirectSession : public QObject
{
    Q_OBJECT
    QML_ANONYMOUS
    Q_PROPERTY(bool localOnly MEMBER localOnly NOTIFY localOnlyChanged)
    Q_PROPERTY(QStringList stunServers MEMBER stunServers NOTIFY stunServersChanged)
    Q_PROPERTY(int bandwidthLimit MEMBER bandwidthLimit NOTIFY bandwidthLimitChanged)
    Q_PROPERTY(qint64 bytesPerSecond READ bytesPerSecond NOTIFY countersChanged)
    Q_PROPERTY(int lanPort MEMBER lanPort NOTIFY lanPortChanged)
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    Q_PROPERTY(qint64 totalBytes READ totalBytes NOTIFY countersChanged)
    Q_PROPERTY(bool isLocalMode READ isLocalMode NOTIFY localModeChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)

public:
    ~DirectSession() override;
    QString state() const { return status; }
    qint64 bytesPerSecond() const { return speed; }
    qint64 totalBytes() const { return total; }
    bool isLocalMode() const { return local; }
    QString error() const { return failure; }
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void connectReturn(const QString &invitation, const QString &stunServer = {});

Q_SIGNALS:
    void internetListener(int port, QString protocol, QString family, int seconds);
    void returnReady(QString invitation);
    void replyExpected(bool expected);
    void returnFailed();
    void returnUnreachable();
    void localOnlyChanged();
    void bandwidthLimitChanged();
    void lanPortChanged();
    void stunServersChanged();
    void stateChanged();
    void countersChanged();
    void localModeChanged();
    void errorChanged();
    void failed(QString reason);

protected:
    explicit DirectSession(QObject *parent);
    SessionWorker *begin(bool internet);
    void launch();
    void setState(const QString &value);
    void fail(const QString &reason);
    SessionWorker *worker = nullptr;
    qint64 bytes = 0, total = 0;

    bool localOnly = false;
    QStringList stunServers;

private:
    bool local = true;
    int bandwidthLimit = 0;
    qint64 speed = 0;
    int lanPort = 0;
    QString status = QStringLiteral("idle"), failure;
    QThread *threadHandle = nullptr;
};

class SendSession : public DirectSession
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(int pairingTimeout MEMBER pairingTimeout NOTIFY pairingTimeoutChanged)
    Q_PROPERTY(int secondsRemaining READ secondsRemaining NOTIFY secondsRemainingChanged)
    Q_PROPERTY(bool requireConfirmation MEMBER requireConfirmation NOTIFY requireConfirmationChanged)
    Q_PROPERTY(QList<QUrl> files MEMBER files NOTIFY filesChanged)
    Q_PROPERTY(QString targetApp MEMBER targetApp NOTIFY targetAppChanged)
    Q_PROPERTY(QString code READ code NOTIFY codeChanged)
    Q_PROPERTY(QStringList localEndpoints READ localEndpoints NOTIFY localEndpointsChanged)
    Q_PROPERTY(qint64 bytesSent READ bytesSent NOTIFY countersChanged)

public:
    explicit SendSession(QObject *parent = nullptr);
    int secondsRemaining() const { return remaining; }
    QString code() const { return pairing; }
    QStringList localEndpoints() const { return endpoints; }
    qint64 bytesSent() const { return bytes; }
    Q_INVOKABLE void start();
    Q_INVOKABLE void confirmSend();
    Q_INVOKABLE void checkInternet();
    Q_SIGNAL void internetChecked(bool available);
    Q_INVOKABLE void requestInvitation();
    Q_SIGNAL void invitationReady(QString invitation);

Q_SIGNALS:
    void pairingTimeoutChanged();
    void secondsRemainingChanged();
    void requireConfirmationChanged();
    void filesChanged();
    void targetAppChanged();
    void codeChanged();
    void localEndpointsChanged();
    void codeReady(QString code);
    void progress(qint64 sent, qint64 total);
    void finished();

private:
    int pairingTimeout = 0; // Seconds, zero keeps the transport default.
    int remaining = 0;
    bool requireConfirmation = false;
    QList<QUrl> files;
    QString targetApp, pairing;
    QStringList endpoints;
};

class ReceiveSession : public DirectSession
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString code MEMBER code NOTIFY codeChanged)
    Q_PROPERTY(QString manualPeerAddress MEMBER manualPeerAddress NOTIFY manualPeerAddressChanged)
    Q_PROPERTY(QVariantMap manifest READ manifest NOTIFY manifestChanged)
    Q_PROPERTY(QStringList receivedPaths READ receivedPaths NOTIFY receivedPathsChanged)
    Q_PROPERTY(QString targetApp READ targetApp NOTIFY manifestChanged)
    Q_PROPERTY(qint64 bytesReceived READ bytesReceived NOTIFY countersChanged)

public:
    explicit ReceiveSession(QObject *parent = nullptr);
    QVariantMap manifest() const { return offer; }
    QStringList receivedPaths() const { return paths; }
    QString targetApp() const { return offer.value(QStringLiteral("target_app")).toString(); }
    qint64 bytesReceived() const { return bytes; }
    Q_INVOKABLE void start();
    // Explicit opt-in: a failed direct dial may open a temporary reverse listener.
    Q_INVOKABLE void startInternet();
    Q_INVOKABLE void tryUdpReturn();
    Q_INVOKABLE void startReturn(const QString &stunServer = {});
    Q_INVOKABLE void accept(QUrl destUrl);
    Q_INVOKABLE void reject(QString reason = {});

Q_SIGNALS:
    void codeChanged();
    void manualPeerAddressChanged();
    void manifestChanged();
    void receivedPathsChanged();
    void offerReceived(QVariantMap manifest);
    void progress(qint64 received, qint64 total);
    void finished(QStringList paths, QString targetApp);

private:
    void launchReceiver(bool reverse, const QString &server, bool automatic = false);
    QString code, manualPeerAddress;
    QVariantMap offer;
    QStringList paths;
};
}
