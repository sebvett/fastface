#include "display_watch.h"

#include <cstring>

#include <wayland-client.h>

#include "dpms-client-protocol.h"
#include "ext-idle-notify-client-protocol.h"

struct DisplayWatchEvents {
    using Output = DisplayWatch::Output;

    static void global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
    {
        auto *w = static_cast<DisplayWatch *>(data);
        if (std::strcmp(interface, org_kde_kwin_dpms_manager_interface.name) == 0 && !w->m_manager) {
            w->m_manager = static_cast<org_kde_kwin_dpms_manager *>(
                wl_registry_bind(registry, name, &org_kde_kwin_dpms_manager_interface, 1));
            for (Output &o : w->m_outputs) {
                w->addDpms(o);
            }
        } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
            auto *output = static_cast<wl_output *>(wl_registry_bind(registry, name, &wl_output_interface, 1));
            w->m_outputs.push_back({ w, name, output, nullptr, false, -1 });
            w->addDpms(w->m_outputs.back());
        } else if (std::strcmp(interface, wl_seat_interface.name) == 0 && !w->m_seat) {
            w->m_seat = static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, 1));
            w->updateIdle();
        } else if (std::strcmp(interface, ext_idle_notifier_v1_interface.name) == 0 && !w->m_notify) {
            w->m_notifyVersion = qMin(version, 2u);
            w->m_notify = static_cast<ext_idle_notifier_v1 *>(
                wl_registry_bind(registry, name, &ext_idle_notifier_v1_interface, w->m_notifyVersion));
            w->updateIdle();
        }
    }
    static void idled(void *, ext_idle_notification_v1 *) { }
    static void resumed(void *data, ext_idle_notification_v1 *)
    {
        Q_EMIT static_cast<DisplayWatch *>(data)->inputAfterPause();
    }
    static void globalRemove(void *data, wl_registry *, uint32_t name)
    {
        static_cast<DisplayWatch *>(data)->removeOutput(name);
    }
    static void supported(void *data, org_kde_kwin_dpms *, uint32_t yes)
    {
        static_cast<Output *>(data)->supported = yes != 0;
    }
    static void mode(void *data, org_kde_kwin_dpms *, uint32_t mode)
    {
        static_cast<Output *>(data)->mode = static_cast<int>(mode);
    }
    static void done(void *data, org_kde_kwin_dpms *)
    {
        static_cast<Output *>(data)->watch->update();
    }
};

static const wl_registry_listener kRegistry = { DisplayWatchEvents::global, DisplayWatchEvents::globalRemove };
static const org_kde_kwin_dpms_listener kDpms = { DisplayWatchEvents::supported, DisplayWatchEvents::mode,
                                                  DisplayWatchEvents::done };
static const ext_idle_notification_v1_listener kIdle = { DisplayWatchEvents::idled, DisplayWatchEvents::resumed };

DisplayWatch::DisplayWatch(QObject *parent)
    : QObject(parent)
{
    m_retry.setSingleShot(true);
    m_retry.setInterval(5000);
    connect(&m_retry, &QTimer::timeout, this, &DisplayWatch::open);
    open();
}

DisplayWatch::~DisplayWatch()
{
    close();
}

void DisplayWatch::open()
{
    m_display = wl_display_connect(nullptr);
    if (!m_display) {
        m_retry.start();
        return;
    }
    m_registry = wl_display_get_registry(m_display);
    wl_registry_add_listener(m_registry, &kRegistry, this);
    m_notifier = std::make_unique<QSocketNotifier>(wl_display_get_fd(m_display), QSocketNotifier::Read);
    connect(m_notifier.get(), &QSocketNotifier::activated, this, [this]() {
        if (wl_display_dispatch(m_display) < 0 || wl_display_flush(m_display) < 0) {
            lost();
        }
    });
    if (wl_display_flush(m_display) < 0) {
        lost();
    }
}

void DisplayWatch::close()
{
    if (m_notifier) {
        m_notifier->setEnabled(false);
        m_notifier.release()->deleteLater(); /* may be the one calling */
    }
    while (!m_outputs.empty()) {
        removeOutput(m_outputs.front().name);
    }
    if (m_idle) {
        ext_idle_notification_v1_destroy(m_idle);
        m_idle = nullptr;
    }
    if (m_notify) {
        ext_idle_notifier_v1_destroy(m_notify);
        m_notify = nullptr;
    }
    if (m_seat) {
        wl_seat_destroy(m_seat);
        m_seat = nullptr;
    }
    if (m_manager) {
        org_kde_kwin_dpms_manager_destroy(m_manager);
        m_manager = nullptr;
    }
    if (m_registry) {
        wl_registry_destroy(m_registry);
        m_registry = nullptr;
    }
    if (m_display) {
        wl_display_disconnect(m_display);
        m_display = nullptr;
    }
}

void DisplayWatch::lost()
{
    close();
    m_on = -1;
    m_retry.start();
}

void DisplayWatch::watchInput(int pauseMs)
{
    if (m_idle) {
        ext_idle_notification_v1_destroy(m_idle);
        m_idle = nullptr;
    }
    m_pauseMs = pauseMs;
    updateIdle();
    if (m_display) {
        wl_display_flush(m_display); /* an error shows up again on the notifier */
    }
}

void DisplayWatch::updateIdle()
{
    if (!m_pauseMs || !m_notify || !m_seat || m_idle) {
        return;
    }
    /* Version 2 can disregard programs that keep the screen awake, such as a video player. */
    m_idle = m_notifyVersion >= 2
        ? ext_idle_notifier_v1_get_input_idle_notification(m_notify, static_cast<uint32_t>(m_pauseMs), m_seat)
        : ext_idle_notifier_v1_get_idle_notification(m_notify, static_cast<uint32_t>(m_pauseMs), m_seat);
    ext_idle_notification_v1_add_listener(m_idle, &kIdle, this);
}

void DisplayWatch::addDpms(Output &o)
{
    if (m_manager && !o.dpms) {
        o.dpms = org_kde_kwin_dpms_manager_get(m_manager, o.output);
        org_kde_kwin_dpms_add_listener(o.dpms, &kDpms, &o);
    }
}

void DisplayWatch::removeOutput(uint32_t name)
{
    for (auto o = m_outputs.begin(); o != m_outputs.end(); ++o) {
        if (o->name == name) {
            if (o->dpms) {
                org_kde_kwin_dpms_release(o->dpms);
            }
            wl_output_destroy(o->output);
            m_outputs.erase(o);
            return;
        }
    }
}

void DisplayWatch::update()
{
    int on = -1;
    for (const Output &o : m_outputs) {
        if (o.supported && o.mode >= 0) {
            on = qMax(on, o.mode == ORG_KDE_KWIN_DPMS_MODE_ON ? 1 : 0);
        }
    }
    const int was = m_on;
    if (on < 0 || on == was) {
        return;
    }
    m_on = on;
    if (was >= 0) {
        if (on) {
            Q_EMIT turnedOn();
        } else {
            Q_EMIT turnedOff();
        }
    }
}
