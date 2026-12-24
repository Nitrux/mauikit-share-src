#pragma once

#include "transport.h"

class QTcpSocket;

namespace MauiKit::Share {
// Takes ownership of a connected socket after the handshake.
Endpoint tcpTransport(std::unique_ptr<QTcpSocket> socket);
}
