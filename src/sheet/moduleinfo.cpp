#include "moduleinfo.h"

QString MauiKitShare::versionString()
{
    return QStringLiteral(SHARE_VERSION_STRING);
}

QString MauiKitShare::buildVersion()
{
    return QStringLiteral(SHARE_BUILD_VERSION);
}

KAboutComponent MauiKitShare::aboutData()
{
    return KAboutComponent(QStringLiteral("MauiKit Share"),
                           QStringLiteral("File transfers and storage sharing."),
                           versionString(),
                           QStringLiteral("https://mauikit.org"),
                           KAboutLicense::LGPL_V3);
}
