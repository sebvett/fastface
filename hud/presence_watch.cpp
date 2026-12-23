#include "presence_watch.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDBusVariant>

#include <cstring>
#include <pwd.h>
#include <unistd.h>

#include "../src/presence.h"
#include "../src/presence_setting.h"

static const QString kSaver = QStringLiteral("org.freedesktop.ScreenSaver");
static const QString kSaverPath = QStringLiteral("/ScreenSaver");

PresenceWatch::PresenceWatch(QObject *parent)
    : QObject(parent)
{
    m_timer.setSingleShot(true);
    m_giveUp.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &PresenceWatch::check);
    connect(&m_giveUp, &QTimer::timeout, this, [this]() { answer(FF_RESP_ERROR); });

    connect(&m_sock, &QLocalSocket::connected, this, [this]() {
        struct ff_request req;
        std::memset(&req, 0, sizeof(req));
        req.magic = FF_PROTO_MAGIC;
        req.version = FF_PROTO_VERSION;
        req.type = FF_REQ_PRESENCE;
        if (const struct passwd *pw = ::getpwuid(::getuid())) {
            std::strncpy(req.user, pw->pw_name, sizeof(req.user) - 1);
        }
        m_sock.write(reinterpret_cast<const char *>(&req), sizeof(req));
    });
    connect(&m_sock, &QLocalSocket::readyRead, this, [this]() {
        m_buf.append(m_sock.readAll());
        struct ff_response resp;
        if (m_buf.size() < static_cast<int>(sizeof(resp))) {
            return;
        }
        std::memcpy(&resp, m_buf.constData(), sizeof(resp));
        answer(resp.magic == FF_PROTO_MAGIC ? resp.status : FF_RESP_ERROR);
    });
    connect(&m_sock, &QLocalSocket::errorOccurred, this, [this]() { answer(FF_RESP_ERROR); });

    QDBusConnection::sessionBus().connect(kSaver, kSaverPath, kSaver, QStringLiteral("ActiveChanged"),
                                          this, SLOT(onScreenLocked(bool)));

    /* Settings are replaced, not rewritten in place, so watch the folder. */
    QDir().mkpath(presenceConfigDir());
    m_watcher.addPath(presenceConfigDir());
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &PresenceWatch::readSetting);
    readSetting();
}

void PresenceWatch::readSetting()
{
    const bool on = presenceEnabled();
    const struct ff_pres_times t = presenceTimes();
    if (on == m_on && t.check == m_times.check && t.nobody == m_times.nobody) {
        return;
    }
    const bool wasOn = m_on;
    m_on = on;
    m_times = t;
    m_misses = 0;
    if (!on) {
        stop();
        if (wasOn) {
            qInfo("lock when away: off");
        }
        return;
    }
    const QDBusReply<bool> locked = QDBusConnection::sessionBus().call(
        QDBusMessage::createMethodCall(kSaver, kSaverPath, kSaver, QStringLiteral("GetActive")), QDBus::Block, 500);
    m_locked = locked.isValid() && locked.value();
    qInfo("lock when away: on (every %d s; %d s after nobody)", m_times.check, m_times.nobody);
    schedule(1000 * m_times.check);
}

void PresenceWatch::schedule(int ms)
{
    if (m_on && !m_locked) {
        m_timer.start(ms);
    }
}

void PresenceWatch::stop()
{
    m_asking = false;
    m_timer.stop();
    m_giveUp.stop();
    m_sock.abort();
}

void PresenceWatch::onScreenLocked(bool locked)
{
    m_locked = locked;
    m_misses = 0;
    if (locked) {
        /* Leave the cameras to face unlock. */
        stop();
    } else {
        schedule(1000 * m_times.check);
    }
}

bool PresenceWatch::lidClosed()
{
    QDBusMessage get = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
        QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
    get << QStringLiteral("org.freedesktop.login1.Manager") << QStringLiteral("LidClosed");
    const QDBusReply<QDBusVariant> closed = QDBusConnection::systemBus().call(get, QDBus::Block, 500);
    return closed.isValid() && closed.value().variant().toBool();
}

void PresenceWatch::check()
{
    if (lidClosed()) { /* working on another screen; the camera sees nothing */
        m_misses = 0;
        schedule(1000 * m_times.check);
        return;
    }
    m_buf.clear();
    m_sock.abort();
    m_asking = true;
    m_giveUp.start(FF_PRES_TIMEOUT_MS + 5000);
    m_sock.connectToServer(QStringLiteral(FF_DEFAULT_SOCKET));
}

void PresenceWatch::answer(int status)
{
    if (!m_asking) {
        return; /* late error of a check that is already settled */
    }
    m_asking = false;
    m_giveUp.stop();
    m_buf.clear();
    m_sock.abort();
    const int wait = ff_presence_step(&m_times, &m_misses, status);
    if (m_misses > 0 || wait == 0) {
        qInfo("lock when away: check failed (status %d), %s", status, wait ? "checking again soon" : "locking");
    }
    if (wait == 0) {
        QDBusConnection::sessionBus().asyncCall(
            QDBusMessage::createMethodCall(kSaver, kSaverPath, kSaver, QStringLiteral("Lock")));
        schedule(1000 * m_times.check); /* in case it did not lock; stopped when it does */
        return;
    }
    schedule(wait);
}
