#pragma once

#include <QTcpServer>
#include <QUdpSocket>

namespace MauiKit::Share::Ports {
constexpr quint16 Fling = 40824;
constexpr quint16 Storage = 40834;
constexpr int Count = 10;

// Keep the default listeners within the packaged firewalld services.
template<typename Bind>
bool allocate(quint16 first, Bind bind)
{
    for (int offset = 0; offset < Count; ++offset)
        if (bind(first + offset))
            return true;
    return false;
}

inline bool listen(QTcpServer &server, quint16 requested, quint16 first)
{
    const auto bind = [&](quint16 port) { return server.listen(QHostAddress::Any, port); };
    return requested ? bind(requested) : allocate(first, bind);
}

inline bool bindFling(QUdpSocket &socket)
{
    return allocate(Fling, [&](quint16 port) {
        return socket.bind(QHostAddress(QHostAddress::AnyIPv4), port, QUdpSocket::DontShareAddress);
    });
}
}
