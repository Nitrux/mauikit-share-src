#pragma once

#include <KAboutData>
#include <QString>
#include "share_export.h"

namespace MauiKitShare
{
SHARE_EXPORT QString versionString();
SHARE_EXPORT QString buildVersion();
SHARE_EXPORT KAboutComponent aboutData();
}
