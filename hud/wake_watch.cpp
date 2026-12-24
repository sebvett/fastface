#include "wake_watch.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusVariant>

#include <cstring>
#include <pwd.h>
#include <unistd.h>

#include "../src/proto.h"

static const QString kLogin = QStringLiteral("org.freedesktop.login1");
static const QString kLoginPath = QStringLiteral("/org/freedesktop/login1");
static const QString kLoginManager = QStringLiteral("org.freedesktop.login1.Manager");
static const QString kPower = QStringLiteral("org.freedesktop.UPower");
static const QString kPowerPath = QStringLiteral("/org/freedesktop/UPower");
static const QString kProperties = QStringLiteral("org.freedesktop.DBus.Properties");
static const QString kSaver = QStringLiteral("org.freedesktop.ScreenSaver");
static const QString kSaverPath = QStringLiteral("/ScreenSaver");

/* No input for this long; the next one is then a sign that somebody has come to unlock. */
static constexpr int kPauseMs = 3000;

WakeWatch::WakeWatch(QObject *parent)
    : QObject(parent)
{
    m_giveUp.setSingleShot(true);
    m_giveUp.setInterval(3000);
    connect(&m_giveUp, &QTimer::timeout, this, &WakeWatch::coolDown);
    connect(&m_sock, &QLocalSocket::connected, this, [this]() {
        struct ff_request req;
        std::memset(&req, 0, sizeof(req));
        req.magic = FF_PROTO_MAGIC;
        req.version = FF_PROTO_VERSION;
        req.type = FF_REQ_WARM;
        if (const struct passwd *pw = ::getpwuid(::getuid())) {
            std::strncpy(req.user, pw->pw_name, sizeof(req.user) - 1);
        }
        m_sock.write(reinterpret_cast<const char *>(&req), sizeof(req));
    });
    connect(&m_sock, &QLocalSocket::readyRead, this, [this]() {
        struct ff_response resp;
        if (m_sock.bytesAvailable() < static_cast<qint64>(sizeof(resp))) {
            return;
        }
        m_sock.read(reinterpret_cast<char *>(&resp), sizeof(resp));
        m_giveUp.stop();
        if (resp.magic != FF_PROTO_MAGIC || resp.status != FF_RESP_OK) {
            coolDown();
        } /* else stay connected: that keeps the cameras on */
    });

    QDBusConnection bus = QDBusConnection::systemBus();
    bus.connect(kLogin, kLoginPath, kLoginManager, QStringLiteral("PrepareForSleep"),
                this, SLOT(onPrepareForSleep(bool)));
    /* logind knows about the lid but does not announce changes; UPower does. */
    bus.connect(kPower, kPowerPath, kProperties, QStringLiteral("PropertiesChanged"),
                this, SLOT(onPowerChanged(QString,QVariantMap,QStringList)));

    connect(&m_display, &DisplayWatch::turnedOn, this, &WakeWatch::warmUp);
    connect(&m_display, &DisplayWatch::turnedOff, this, &WakeWatch::coolDown);

    connect(&m_display, &DisplayWatch::inputAfterPause, this, &WakeWatch::warmUp);

    QDBusConnection::sessionBus().connect(kSaver, kSaverPath, kSaver, QStringLiteral("ActiveChanged"),
                                          this, SLOT(onScreenLocked(bool)));
    ifLocked([this]() { onScreenLocked(true); }); /* started while locked */
}

void WakeWatch::onScreenLocked(bool locked)
{
    m_locked = locked;
    m_display.watchInput(locked ? kPauseMs : 0);
    if (!locked) {
        coolDown();
    }
}

void WakeWatch::onPrepareForSleep(bool goingToSleep)
{
    if (goingToSleep) {
        coolDown();
    } else {
        warmUp();
    }
}

void WakeWatch::onPowerChanged(const QString &interface, const QVariantMap &changed, const QStringList &)
{
    const QVariant closed = changed.value(QStringLiteral("LidIsClosed"));
    if (interface != kPower || !closed.isValid()) {
        return;
    }
    if (closed.toBool()) {
        coolDown();
    } else {
        warmUp();
    }
}

void WakeWatch::stopUnless(const QString &path, const QString &interface, const QString &name, bool wanted)
{
    QDBusMessage get = QDBusMessage::createMethodCall(kLogin, path, kProperties, QStringLiteral("Get"));
    get << interface << name;
    const int checks = m_checks;
    auto *call = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(get, 1000), this);
    connect(call, &QDBusPendingCallWatcher::finished, this, [this, wanted, checks](QDBusPendingCallWatcher *done) {
        done->deleteLater();
        const QDBusPendingReply<QDBusVariant> value = *done;
        if (checks == m_checks && !(value.isValid() && value.value().variant().toBool() == wanted)) {
            coolDown();
        }
    });
}

void WakeWatch::warmUp()
{
    if (!m_locked || m_sock.state() != QLocalSocket::UnconnectedState) {
        return; /* in use, or on already */
    }
    /* The answers can take half a second while the display wakes up; the cameras need that time. */
    ask();
    stopUnless(kLoginPath, kLoginManager, QStringLiteral("LidClosed"), false);
    stopUnless(QStringLiteral("/org/freedesktop/login1/session/auto"),
               QStringLiteral("org.freedesktop.login1.Session"), QStringLiteral("Active"), true);
}

void WakeWatch::coolDown()
{
    ++m_checks;
    m_giveUp.stop();
    m_sock.abort();
}

void WakeWatch::ifLocked(std::function<void()> then)
{
    auto *call = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(
        QDBusMessage::createMethodCall(kSaver, kSaverPath, kSaver, QStringLiteral("GetActive")), 1000), this);
    connect(call, &QDBusPendingCallWatcher::finished, this, [then](QDBusPendingCallWatcher *done) {
        done->deleteLater();
        const QDBusPendingReply<bool> locked = *done;
        if (locked.isValid() && locked.value()) {
            then();
        }
    });
}

void WakeWatch::ask()
{
    m_giveUp.start();
    m_sock.connectToServer(QStringLiteral(FF_DEFAULT_SOCKET));
}
