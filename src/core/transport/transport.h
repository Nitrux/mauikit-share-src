#pragma once

#include <QByteArray>
#include <memory>
#include <utility>

namespace MauiKit::Share {
// Each operation is nonblocking. Backends reassemble bounded ciphertext frames
// before delivery and drain accepted writes on close.
class ITransport
{
public:
    virtual ~ITransport() = default;
    virtual bool writable() const = 0;
    virtual bool writeFrame(QByteArray frame) = 0;
    virtual QByteArray readFrame() = 0;
    virtual bool disconnected() const = 0;
    virtual void close() = 0;
};

using Endpoint = std::unique_ptr<ITransport>;
std::pair<Endpoint, Endpoint> loopbackPair();
}
