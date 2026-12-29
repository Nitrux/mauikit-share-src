#include "igd_p.h"
#include "invitation_p.h"
#include <QCoreApplication>
#include <QNetworkDatagram>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QTimer>
#include <QMap>
#include <QUuid>
#include <QXmlStreamReader>

namespace MauiKit::Share {
using namespace Qt::StringLiterals;
namespace {
constexpr int MaxBody = 128 * 1024;
constexpr int Deadline = 6000;

QNetworkRequest request(const QUrl &url)
{
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setRawHeader("Accept-Encoding", "identity");
    req.setTransferTimeout(2000);
    return req;
}

QNetworkReply *soap(QNetworkAccessManager &http, const QUrl &url, const QByteArray &service,
                    const QByteArray &action, const QByteArray &args = {})
{
    auto req = request(url);
    req.setRawHeader("Content-Type", "text/xml; charset=\"utf-8\"");
    req.setRawHeader("SOAPAction", "\"" + service + "#" + action + "\"");
    const QByteArray body = "<?xml version=\"1.0\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:"
        + action + " xmlns:u=\"" + service + "\">" + args + "</u:" + action + "></s:Body></s:Envelope>";
    auto *reply = http.post(req, body);
    reply->setReadBufferSize(MaxBody + 1);
    return reply;
}

// Only the expected SOAP response or a UPnP fault may advance the request.
QMap<QString, QString> response(const QByteArray &body, const QString &action)
{
    QXmlStreamReader xml(body);
    QMap<QString, QString> fields;
    bool found = false;
    while (!xml.atEnd()) {
        if (xml.readNext() == QXmlStreamReader::DTD)
            return {};
        if (!xml.isStartElement())
            continue;
        if (xml.name() == action)
            found = true;
        else if (found && (xml.name() == u"NewExternalIPAddress" || xml.name() == u"errorCode"
                 || xml.name() == u"NewPortMappingDescription" || xml.name() == u"NewInternalClient"
                 || xml.name() == u"NewInternalPort")) {
            const auto name = xml.name().toString();
            fields.insert(name, xml.readElementText().trimmed());
        }
    }
    if (!found || xml.hasError())
        return {};
    fields.insert(u"action"_s, action);
    return fields;
}
}

Igd::Igd(QHostAddress gateway, QHostAddress client, quint16 discoveryPort, quint16 port, int seconds)
    : gateway(gateway), client(client), port(port), seconds(seconds)
{
    http.setProxy(QNetworkProxy::NoProxy);
    socket.setProxy(QNetworkProxy::NoProxy);
    if (!socket.bind(client, 0))
        return;
    socket.setSocketOption(QAbstractSocket::MulticastTtlOption, 1);
    // A unicast search also works on networks that filter multicast replies.
    const QByteArray target = "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n\r\n";
    const QByteArray direct = "M-SEARCH * HTTP/1.1\r\nHOST: " + gateway.toString().toLatin1()
        + ":" + QByteArray::number(discoveryPort) + "\r\nMAN: \"ssdp:discover\"\r\n" + target;
    bool sent = socket.writeDatagram(direct, gateway, discoveryPort) == direct.size();
    if (!gateway.isLoopback()) {
        const QByteArray search = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
            "MAN: \"ssdp:discover\"\r\nMX: 1\r\n" + target;
        if (socket.writeDatagram(search, QHostAddress(u"239.255.255.250"_s), discoveryPort) == search.size())
            sent = true;
    }
    if (sent) {
        step = Discovery;
        clock.start();
    }
}

bool Igd::localUrl(const QUrl &url) const
{
    return url.isValid() && url.scheme() == u"http" && url.host() == gateway.toString()
        && url.userInfo().isEmpty() && !url.hasFragment() && url.port(80) > 0;
}

void Igd::discover()
{
    if (clock.elapsed() >= 1600) {
        step = Done;
        return;
    }
    for (int i = 0; i < 16 && socket.hasPendingDatagrams(); ++i) {
        const auto packet = socket.receiveDatagram(8193);
        if (packet.senderAddress() != gateway || packet.data().size() > 8192
            || !packet.data().startsWith("HTTP/1.1 200 "))
            continue;
        const auto lines = packet.data().split('\n');
        for (const auto &line : lines) {
            if (!line.toLower().startsWith("location:"))
                continue;
            const auto url = QUrl::fromEncoded(line.mid(9).trimmed(), QUrl::StrictMode);
            if (!localUrl(url))
                continue;
            socket.close();
            step = Description;
            reply = http.get(request(url));
            reply->setReadBufferSize(MaxBody + 1);
            return;
        }
    }
}

bool Igd::readDescription(const QByteArray &body)
{
    QXmlStreamReader xml(body);
    QUrl base = reply->url();
    QString type, path;
    bool inService = false;
    while (!xml.atEnd()) {
        if (xml.readNext() == QXmlStreamReader::DTD)
            return false;
        if (xml.isStartElement()) {
            if (xml.name() == u"URLBase")
                base = QUrl(xml.readElementText().trimmed(), QUrl::StrictMode);
            else if (xml.name() == u"service") {
                inService = true;
                type.clear();
                path.clear();
            } else if (inService && xml.name() == u"serviceType")
                type = xml.readElementText().trimmed();
            else if (inService && xml.name() == u"controlURL")
                path = xml.readElementText().trimmed();
        } else if (xml.isEndElement() && xml.name() == u"service") {
            inService = false;
            if (type != u"urn:schemas-upnp-org:service:WANIPConnection:1"
                && type != u"urn:schemas-upnp-org:service:WANIPConnection:2"
                && type != u"urn:schemas-upnp-org:service:WANPPPConnection:1")
                continue;
            const auto url = base.resolved(QUrl(path, QUrl::StrictMode));
            if (!path.isEmpty() && localUrl(url) && service.isEmpty()) {
                control = url;
                service = type.toLatin1();
            }
        }
    }
    return !xml.hasError() && !service.isEmpty();
}

void Igd::process(int status, const QByteArray &body)
{
    const auto previous = step;
    step = Done;
    if (previous == Description && status == 200 && readDescription(body)) {
        step = Address;
        reply = soap(http, control, service, "GetExternalIPAddress");
    } else if (previous == Address && status == 200) {
        const auto fields = response(body, u"GetExternalIPAddressResponse"_s);
        external = QHostAddress(fields.value(u"NewExternalIPAddress"_s));
        if (external.protocol() != QAbstractSocket::IPv4Protocol || !Invitation::publicAddress(external))
            return;
        if (!port) {
            ready = true;
            return;
        }
        key = "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + QByteArray::number(port)
            + "</NewExternalPort><NewProtocol>TCP</NewProtocol>";
        step = Check;
        reply = soap(http, control, service, "GetSpecificPortMappingEntry", key);
    } else if (previous == Check && status == 500) {
        // 714 means the port is free. Never replace an existing mapping.
        const int lease = seconds - int((clock.elapsed() + 999) / 1000);
        if (lease <= 0 || response(body, u"Fault"_s).value(u"errorCode"_s) != u"714")
            return;
        marker = "Fling-" + QUuid::createUuid().toByteArray(QUuid::Id128).left(12);
        step = Add;
        reply = soap(http, control, service, "AddPortMapping", key
            + "<NewInternalPort>" + QByteArray::number(port) + "</NewInternalPort>"
            "<NewInternalClient>" + client.toString().toLatin1() + "</NewInternalClient>"
            "<NewEnabled>1</NewEnabled><NewPortMappingDescription>" + marker
            + "</NewPortMappingDescription><NewLeaseDuration>" + QByteArray::number(lease) + "</NewLeaseDuration>");
    } else if (previous == Add && status == 200 && !response(body, u"AddPortMappingResponse"_s).isEmpty()) {
        ready = true;
        mapped = external.toString() + u':' + QString::number(port);
    }
}

bool Igd::finished()
{
    if (step == Discovery)
        discover();
    if (step == Done)
        return true;
    if (reply && (clock.elapsed() >= Deadline || reply->bytesAvailable() > MaxBody)) {
        step = Done;
        reply->abort();
    } else if (reply && reply->isFinished()) {
        auto *completed = reply;
        const int status = completed->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        process(status, completed->readAll());
        completed->deleteLater();
        if (step == Done)
            reply = nullptr;
    }
    return step == Done;
}

Igd::~Igd()
{
    if (marker.isEmpty() || !QCoreApplication::instance())
        return;
    // The session worker can exit immediately. Finish cleanup on the application
    // event loop, checking ownership in case the router has reassigned the port.
    QMetaObject::invokeMethod(QCoreApplication::instance(),
        [url = control, type = service, args = key, id = QString::fromLatin1(marker),
         address = client.toString(), number = QString::number(port)] {
            auto *network = new QNetworkAccessManager(QCoreApplication::instance());
            network->setProxy(QNetworkProxy::NoProxy);
            QTimer::singleShot(5000, network, &QObject::deleteLater);
            auto *check = soap(*network, url, type, "GetSpecificPortMappingEntry", args);
            QObject::connect(check, &QNetworkReply::finished, network, [=] {
                if (check->error() != QNetworkReply::NoError || check->bytesAvailable() > MaxBody)
                    return;
                const auto fields = response(check->readAll(), u"GetSpecificPortMappingEntryResponse"_s);
                if (fields.value(u"NewPortMappingDescription"_s) != id
                    || fields.value(u"NewInternalClient"_s) != address || fields.value(u"NewInternalPort"_s) != number)
                    return;
                auto *remove = soap(*network, url, type, "DeletePortMapping", args);
                QObject::connect(remove, &QNetworkReply::finished, network, &QObject::deleteLater);
            });
        }, Qt::QueuedConnection);
}
}
