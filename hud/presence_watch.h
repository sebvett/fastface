#pragma once

#include <QByteArray>
#include <QFileSystemWatcher>
#include <QLocalSocket>
#include <QObject>
#include <QTimer>

#include "../src/presence.h"

/*
 * "Lock when away": asks fastfaced now and then whether the owner is still there, and
 * locks the session when they are not (see src/presence.h). Off unless switched on. It
 * only ever locks; if anything fails, the session is left alone.
 */
class PresenceWatch : public QObject
{
    Q_OBJECT

public:
    explicit PresenceWatch(QObject *parent = nullptr);

private Q_SLOTS:
    void onScreenLocked(bool locked);

private:
    void readSetting();
    void check();
    void answer(int status);
    void schedule(int ms);
    void stop();
    static bool lidClosed();

    bool m_on = false;
    bool m_locked = false;
    bool m_asking = false;
    int m_misses = 0;
    struct ff_pres_times m_times = FF_PRES_DEFAULTS;
    QTimer m_timer;     /* next check */
    QTimer m_giveUp;    /* the daemon did not answer */
    QFileSystemWatcher m_watcher;
    QLocalSocket m_sock;
    QByteArray m_buf;
};
