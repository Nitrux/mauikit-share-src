#include <transport/online.h>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTimer>
#include <QWebSocket>
#include <QWebSocketServer>
#include <QtTest>

using namespace MauiKit::Share;
using namespace Qt::StringLiterals;
using State = OnlineSession::State;
using Route = OnlineSession::Route;

namespace {
template<typename Predicate>
bool until(Predicate ready)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 6000) {
        if (ready())
            return true;
        QTest::qWait(5);
    }
    return false;
}

struct Mock : QObject {
    QWebSocketServer server{u"test"_s, QWebSocketServer::NonSecureMode};
    QWebSocket *sender = nullptr, *receiver = nullptr, *a = nullptr, *b = nullptr;
    QByteArray digest;
    int closeCode = 0, intros = 0, messages = 0;
    QString serverError;
    bool unavailable = false, silent = false, invalid = false, done = false, burned = false, paired = false;

    Mock()
    {
        connect(&server, &QWebSocketServer::newConnection, this, [this] {
            auto *ws = server.nextPendingConnection();
            ws->setParent(this);
            const auto url = ws->requestUrl();
            const bool relay = url.path() == u"/v1/relay";
            if (url.hasQuery() || (!relay && url.path() != u"/v1/signal"))
                invalid = true;
            connect(ws, &QWebSocket::textMessageReceived, this, [this, ws, relay](const QString &text) {
                if (relay || text.toUtf8().size() > 4096) {
                    invalid = true;
                    return;
                }
                if (silent)
                    return;
                if (!serverError.isEmpty()) {
                    const QJsonObject reply{{u"t"_s, u"err"_s}, {u"code"_s, serverError}};
                    ws->sendTextMessage(QString::fromUtf8(QJsonDocument(reply).toJson(QJsonDocument::Compact)));
                    return;
                }
                const auto object = QJsonDocument::fromJson(text.toUtf8()).object();
                const auto type = object.value(u"t"_s).toString();
                if (type == u"create") {
                    sender = ws;
                    ws->sendTextMessage(uR"({"t":"created","room":"1234","ttl_s":180})"_s);
                } else if (type == u"join" && unavailable) {
                    ws->sendTextMessage(uR"({"t":"err","code":"room_unavailable"})"_s);
                } else if (type == u"join" && sender && object.value(u"room"_s).toString() == u"1234") {
                    receiver = ws;
                    ws->sendTextMessage(uR"({"t":"joined"})"_s);
                    sender->sendTextMessage(uR"({"t":"peer_joined"})"_s);
                } else if (type == u"msg" && sender && receiver) {
                    ++messages;
                    (ws == sender ? receiver : sender)->sendTextMessage(text);
                } else if (type == u"relay_auth" && ws == sender) {
                    digest = QByteArray::fromBase64(object.value(u"h"_s).toString().toLatin1(), QByteArray::Base64UrlEncoding);
                    ws->sendTextMessage(uR"({"t":"relay_ok","ttl_s":30})"_s);
                } else if (type == u"done" && ws == sender) {
                    done = true;
                } else if (type == u"fail") {
                    burned = true;
                } else {
                    invalid = true;
                }
            });
            connect(ws, &QWebSocket::binaryMessageReceived, this, [this, ws, relay](const QByteArray &bytes) {
                if (!relay) {
                    invalid = true;
                    return;
                }
                if (ws != a && ws != b) {
                    if (bytes.size() != 33 || QCryptographicHash::hash(bytes.mid(1), QCryptographicHash::Sha256) != digest
                        || (bytes.front() != 1 && bytes.front() != 2)) {
                        invalid = true;
                        return;
                    }
                    auto &slot = bytes.front() == 1 ? a : b;
                    if (slot)
                        invalid = true;
                    slot = ws;
                    ++intros;
                    if (closeCode) {
                        ws->close(static_cast<QWebSocketProtocol::CloseCode>(closeCode));
                    } else if (a && b) {
                        QTimer::singleShot(30, this, [this] {
                            paired = true;
                            a->sendBinaryMessage(QByteArray(1, 0));
                            b->sendBinaryMessage(QByteArray(1, 0));
                        });
                    }
                } else if (!paired || bytes.size() < 21) {
                    invalid = true;
                } else {
                    (ws == a ? b : a)->sendBinaryMessage(bytes);
                }
            });
        });
    }

    bool start() { return server.listen(QHostAddress::LocalHost, 0); }
    OnlineSession::Options options(bool direct = false) const
    {
        return {QUrl(u"ws://127.0.0.1:%1"_s.arg(server.serverPort())), true, direct};
    }
};

bool startPair(OnlineSession &a, OnlineSession &b, bool wrong = false)
{
    if (!a.create() || !until([&] { a.step(); return a.state() == State::Waiting; }))
        return false;
    auto code = a.code();
    if (wrong)
        code = code.left(5) + (code.mid(5) == u"apple-apple" ? u"apple-copper"_s : u"apple-apple"_s);
    return b.join(code);
}
}

class OnlineTest : public QObject
{
    Q_OBJECT
private slots:
    void urls()
    {
        for (const auto &url : {u"ws://example.org"_s, u"ws://127.0.0.1"_s, u"wss://example.org/?token=x"_s}) {
            OnlineSession session({QUrl(url)});
            QVERIFY(!session.create());
        }
    }

    void serverErrors()
    {
        for (const auto &code : {u"rate_limited"_s, u"unknown"_s}) {
            Mock mock;
            mock.serverError = code;
            QVERIFY(mock.start());
            OnlineSession session(mock.options());
            QVERIFY(session.create());
            QVERIFY(until([&] { session.step(); return session.state() == State::Failed; }));
            QCOMPARE(session.error(), code == u"rate_limited" ? code : u"bad_frame"_s);
        }
    }

    void routes_data()
    {
        QTest::addColumn<bool>("direct");
        QTest::newRow("prefer-direct") << true;
        QTest::newRow("fallback-relay") << false;
    }

    void routes()
    {
        QFETCH(bool, direct);
        Mock mock;
        QVERIFY(mock.start());
        OnlineSession a(mock.options(true)), b(mock.options(direct));
        QVERIFY(startPair(a, b));
        QVERIFY(until([&] {
            a.step();
            b.step();
            return a.state() == State::Ready && b.state() == State::Ready;
        }));
        QCOMPARE(a.route(), direct ? Route::Direct : Route::Relay);
        QCOMPARE(a.route(), b.route());
        QCOMPARE(mock.intros, direct ? 0 : 2);
        if (direct)
            QVERIFY(until([&] { return mock.done; }));
        else
            QVERIFY(mock.paired);
        auto tx = a.takeTransfer();
        auto rx = b.takeTransfer();
        QVERIFY(tx && rx);
        QTemporaryDir src, dest;
        QVERIFY(src.isValid() && dest.isValid());
        QFile file(src.filePath(u"payload"_s));
        QVERIFY(file.open(QIODevice::WriteOnly));
        const QByteArray data(300000, 'x');
        QCOMPARE(file.write(data), data.size());
        file.close();
        QVERIFY(tx->offer({file.fileName()}));
        using Phase = TransferStateMachine::State;
        QVERIFY(until([&] {
            tx->step();
            rx->step();
            if (rx->state() == Phase::Offered)
                rx->accept(dest.path());
            return tx->state() == Phase::Finished && rx->state() == Phase::Finished;
        }));
        QFile result(dest.filePath(u"payload"_s));
        QVERIFY(result.open(QIODevice::ReadOnly));
        QVERIFY(result.readAll() == data);
        QVERIFY(!mock.invalid);
    }

    void wrongCode()
    {
        Mock mock;
        QVERIFY(mock.start());
        OnlineSession a(mock.options()), b(mock.options());
        QVERIFY(startPair(a, b, true));
        QVERIFY(until([&] {
            a.step();
            b.step();
            return mock.burned && a.state() == State::Failed;
        }));
        QCOMPARE(mock.messages, 3);
        QCOMPARE(a.error(), u"auth_failed"_s);
        QCOMPARE(mock.intros, 0);
    }

    void asymmetricSweep()
    {
        Mock mock;
        mock.unavailable = true;
        QVERIFY(mock.start());
        OnlineSession b(mock.options());
        QVERIFY(b.join(u"1234-apple-copper"_s));
        QVERIFY(until([&] { b.step(); return b.state() == State::Offline; }));
        QVERIFY(until([&] { b.step(); return b.state() == State::Failed; }));
        QCOMPARE(b.error(), u"room_unavailable"_s);
    }

    void timeoutFallback()
    {
        Mock mock;
        mock.silent = true;
        QVERIFY(mock.start());
        OnlineSession a(mock.options());
        QVERIFY(a.create());
        QVERIFY(until([&] { a.step(); return a.state() == State::Offline; }));
        QCOMPARE(a.route(), Route::Offline);
        QVERIFY(!a.code().isEmpty());
        a.cancel();
    }

    void closeCodes()
    {
        const QStringList errors{u"protocol_error"_s, u"unknown_token"_s, u"duplicate_role"_s,
                                 u"peer_timeout"_s, u"quota_reached"_s};
        for (int i = 0; i < 5; ++i) {
            Mock mock;
            mock.closeCode = 4000 + i;
            QVERIFY(mock.start());
            OnlineSession a(mock.options()), b(mock.options());
            QVERIFY(startPair(a, b));
            QVERIFY(until([&] {
                a.step();
                b.step();
                return a.state() == State::Failed && b.state() == State::Failed;
            }));
            QCOMPARE(a.error(), errors.at(i));
            QCOMPARE(b.error(), errors.at(i));
            QVERIFY(!mock.invalid);
        }
    }
};

QTEST_GUILESS_MAIN(OnlineTest)
#include "onlinetest.moc"
