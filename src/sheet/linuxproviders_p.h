#pragma once

#include "share.h"

namespace MauiKit::Share {
QStringList emailArguments(const ShareRequest &request);
QList<QStringList> desktopCommands(const QString &exec, const ShareRequest &request,
                                   const QString &name, const QString &icon, const QString &desktopFile);
struct Application {
    QString name, icon;
    QList<QStringList> commands;
};
QList<Application> matchingApps(const ShareRequest &request);
QStringList telegramArguments(const ShareRequest &request);
bool canAttach(const ShareRequest &request);
QVariantMap mailApplication(const QString &desktopId);
}
