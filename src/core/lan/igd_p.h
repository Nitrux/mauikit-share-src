#pragma once

#include <QElapsedTimer>
#include <QNetworkAccessManager>
#include <QUdpSocket>
#include <QUrl>

namespace MauiKit::Share {
class Igd {
public:
    Igd(QHostAddress gateway, QHostAddress client, quint16 discoveryPort, quint16 port, int seconds);
    ~Igd();
    bool finished();
    bool available() const { return ready; }
    QString endpoint() const { return mapped; }

private:
    enum Step { Discovery, Description, Address, Check, Add, Done } step = Done;
    QHostAddress gateway, client, external;
    quint16 port;
    int seconds;
    QUdpSocket socket;
    QElapsedTimer clock;
    QNetworkAccessManager http;
    QNetworkReply *reply = nullptr;
    QUrl control;
    QByteArray service, key, marker;
    bool ready = false;
    QString mapped;

    bool localUrl(const QUrl &url) const;
    bool readDescription(const QByteArray &xml);
    void discover();
    void process(int status, const QByteArray &body);
};
}
