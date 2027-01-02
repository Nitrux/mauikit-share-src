// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QThread>
#include <QVariantMap>

namespace MauiKit::Share {
// One LocalSend operation. All TLS, network and file I/O lives on the worker.
class LocalSend : public QObject
{
    Q_OBJECT
public:
    explicit LocalSend(QObject *parent = nullptr);
    ~LocalSend() override;
    void start(const QStringList &paths, quint16 port = 53317);
    void command(const QVariantMap &command);
    void cancel();

Q_SIGNALS:
    void finished();
    void updated(QVariantMap event);

private:
    class Session;
    QThread thread;
    Session *session;
};
}
