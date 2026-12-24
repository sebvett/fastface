#pragma once

#include <QLocalSocket>
#include <QObject>
#include <QTimer>
#include <QVariantMap>

#include <functional>

#include "display_watch.h"

/*
 * The lock screen asks for the face once a key or button is pressed. Usually something comes
 * first: the laptop wakes up, the display turns on, or the mouse is moved after a while. On
 * those signs, while the screen is locked, this tells fastfaced (FF_REQ_WARM) to have the
 * cameras running by then. The daemon keeps them on while it sees a face, whoever's it is, and
 * while this stays connected; nobody is recognised, let alone let in, until the lock screen
 * itself asks. All that KWin says about input is that there was some.
 *
 * Once a period is over, the next one needs a new sign; input counts again only after a pause.
 */
class WakeWatch : public QObject
{
    Q_OBJECT

public:
    explicit WakeWatch(QObject *parent = nullptr);

private Q_SLOTS:
    void onPrepareForSleep(bool goingToSleep);
    void onPowerChanged(const QString &interface, const QVariantMap &changed, const QStringList &invalidated);
    void onScreenLocked(bool locked);

private:
    /* If the screen is locked: asks at once, and stops again if the lid turns out to be closed
     * or another session to be in front. */
    void warmUp();
    void coolDown();
    void ask();
    void ifLocked(std::function<void()> then);
    void stopUnless(const QString &path, const QString &interface, const QString &name, bool wanted);

    QLocalSocket m_sock;
    QTimer m_giveUp;
    DisplayWatch m_display;
    bool m_locked = false;
    int m_checks = 0; /* changed by coolDown, so that checks under way come to nothing */
};
