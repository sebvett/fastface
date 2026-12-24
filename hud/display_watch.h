#pragma once

#include <QObject>
#include <QSocketNotifier>
#include <QTimer>

#include <cstdint>
#include <list>
#include <memory>

struct ext_idle_notification_v1;
struct ext_idle_notifier_v1;
struct org_kde_kwin_dpms;
struct org_kde_kwin_dpms_manager;
struct wl_display;
struct wl_output;
struct wl_registry;
struct wl_seat;

/*
 * Says when the displays go off and come back on (KWin's DPMS state) and, on request, when
 * there is input after a pause (ext-idle-notify; that there was some, not what). Uses a
 * Wayland connection of its own, so it can simply connect again when KWin restarts. Either
 * signal stays silent if the compositor does not offer it.
 */
class DisplayWatch : public QObject
{
    Q_OBJECT

public:
    explicit DisplayWatch(QObject *parent = nullptr);
    ~DisplayWatch() override;

    /* Pauses shorter than `pauseMs` do not count. 0: stop watching for input. */
    void watchInput(int pauseMs);

Q_SIGNALS:
    void turnedOn();
    void turnedOff();    /* all of them */
    void inputAfterPause();

private:
    struct Output {
        DisplayWatch *watch;
        uint32_t name;
        wl_output *output;
        org_kde_kwin_dpms *dpms;
        bool supported;
        int mode;        /* -1: not known yet */
    };
    friend struct DisplayWatchEvents;

    void open();
    void close();
    void lost();
    void addDpms(Output &o);
    void removeOutput(uint32_t name);
    void update();
    void updateIdle();

    wl_display *m_display = nullptr;
    wl_registry *m_registry = nullptr;
    org_kde_kwin_dpms_manager *m_manager = nullptr;
    ext_idle_notifier_v1 *m_notify = nullptr;
    ext_idle_notification_v1 *m_idle = nullptr;
    wl_seat *m_seat = nullptr;
    uint32_t m_notifyVersion = 0;
    int m_pauseMs = 0;
    std::list<Output> m_outputs;
    std::unique_ptr<QSocketNotifier> m_notifier;
    QTimer m_retry;
    int m_on = -1;       /* -1: not known yet */
};
