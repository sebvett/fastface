#pragma once

#include <QDir>
#include <QSettings>
#include <QStandardPaths>
#include <QString>

#include "presence.h"

/* "Lock when away" is the user's own setting: written by System Settings, followed live by
 * fastface-hud. It has a folder of its own so that the HUD can watch it. */
inline QString presenceConfigDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + QStringLiteral("/fastface");
}

inline QString presenceConfigFile()
{
    return presenceConfigDir() + QStringLiteral("/settings.ini");
}

inline bool presenceEnabled()
{
    return QSettings(presenceConfigFile(), QSettings::IniFormat).value(QStringLiteral("lockWhenAway"), false).toBool();
}

inline struct ff_pres_times presenceTimes()
{
    struct ff_pres_times t = FF_PRES_DEFAULTS;
    const QSettings s(presenceConfigFile(), QSettings::IniFormat);
    const auto get = [&s](const char *key, int &v, int min) {
        bool ok = false;
        const int n = s.value(QLatin1String(key)).toInt(&ok);
        if (ok) {
            v = ff_pres_clamp(n, min);
        }
    };
    get("awayCheckSeconds", t.check, FF_PRES_MIN_CHECK_S);
    get("awayNobodySeconds", t.nobody, FF_PRES_MIN_S);
    return t;
}

inline bool savePresence(bool on, const struct ff_pres_times &t)
{
    QDir().mkpath(presenceConfigDir());
    QSettings s(presenceConfigFile(), QSettings::IniFormat);
    s.setValue(QStringLiteral("lockWhenAway"), on);
    s.setValue(QStringLiteral("awayCheckSeconds"), t.check);
    s.setValue(QStringLiteral("awayNobodySeconds"), t.nobody);
    s.sync();
    return s.status() == QSettings::NoError;
}
