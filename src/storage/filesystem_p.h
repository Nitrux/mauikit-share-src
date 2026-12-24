#pragma once

#include <QVariantMap>
#include <memory>

namespace MauiKit::Share::Storage {
constexpr int ChunkSize = 256 * 1024;
bool validName(const QString &name);
QVariantMap grant(const QString &path, bool writable);
struct Upload;
class Filesystem
{
public:
    Filesystem();
    ~Filesystem();
    QVariantMap execute(const QVariantMap &folders, const QVariantMap &request);
private:
    std::unique_ptr<Upload> upload;
};
}
