#include "transport.h"
#include <protocol/protocol.h>
#include <QtEndian>

namespace MauiKit::Share {
namespace {
struct Pipe {
    QByteArray pending;
    bool closed = false;
};

// Single event loop, one frame of capacity per direction.
class Loopback final : public ITransport
{
    std::shared_ptr<Pipe> in, out;
public:
    Loopback(std::shared_ptr<Pipe> input, std::shared_ptr<Pipe> output)
        : in(std::move(input)), out(std::move(output)) {}
    ~Loopback() override { close(); }
    bool writable() const override { return !in->closed && !out->closed && out->pending.isEmpty(); }
    bool writeFrame(QByteArray frame) override
    {
        if (!writable() || frame.size() < 21 || frame.size() > MaxCiphertext + 4
            || qFromBigEndian<quint32>(frame.constData()) != frame.size() - 4)
            return false;
        out->pending = std::move(frame);
        return true;
    }
    QByteArray readFrame() override { return std::exchange(in->pending, QByteArray{}); }
    bool disconnected() const override { return out->closed || (in->closed && in->pending.isEmpty()); }
    void close() override { out->closed = true; }
};
}

std::pair<Endpoint, Endpoint> loopbackPair()
{
    auto a = std::make_shared<Pipe>();
    auto b = std::make_shared<Pipe>();
    return {std::make_unique<Loopback>(a, b), std::make_unique<Loopback>(b, a)};
}
}
