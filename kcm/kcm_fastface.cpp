#include "kcm_fastface.h"

#include <KLocalizedString>
#include <KPluginFactory>

#include <QFile>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUrl>
#include <QTimer>

#include <algorithm>
#include <cstring>
#include <pwd.h>
#include <unistd.h>

#include "../src/presence_setting.h"
#include <QHash>
#include "../src/proto.h"

K_PLUGIN_CLASS_WITH_JSON(FastfaceKcm, "kcm_fastface.json")

namespace
{
constexpr uint32_t kDefaultVerifyTimeoutMs = 5000;
constexpr int kQuickSocketTimeoutMs = 5000;
constexpr int kVerifySocketTimeoutMs = 10000;
}

FastfaceKcm::FastfaceKcm(QObject *parent, const KPluginMetaData &metaData)
    : KQuickConfigModule(parent, metaData)
    , m_currentUser(detectCurrentUser())
    , m_socket(new QLocalSocket(this))
    , m_timeoutTimer(new QTimer(this))
{
    /* Settings toggle directly on the live daemon; no Apply/Save bar needed. */
    setButtons(KQuickConfigModule::NoAdditionalButton);

    m_timeoutTimer->setSingleShot(true);

    connect(m_socket, &QLocalSocket::connected,
            this, &FastfaceKcm::onSocketConnected);
    connect(m_socket, &QLocalSocket::readyRead,
            this, &FastfaceKcm::onSocketReadyRead);
    connect(m_socket, &QLocalSocket::disconnected,
            this, &FastfaceKcm::onSocketDisconnected);
    connect(m_socket, &QLocalSocket::errorOccurred,
            this, &FastfaceKcm::onSocketError);
    connect(m_timeoutTimer, &QTimer::timeout,
            this, &FastfaceKcm::onRequestTimeout);

    readPamState();
    m_lockWhenAway = presenceEnabled();
    m_awayTimes = presenceTimes();

    QTimer::singleShot(0, this, &FastfaceKcm::refreshStatus);
}

FastfaceKcm::~FastfaceKcm()
{
    m_timeoutTimer->stop();
    m_daemonPending = false;
    m_testActive = false;
    stopFingerVerify();
    closeHudSession(QStringLiteral("DONE fail cancel"));
    if (m_socket->state() != QLocalSocket::UnconnectedState) {
        m_socket->abort();
    }
    if (m_cancelSocket) {
        m_cancelSocket->abort();
    }
    if (m_calProc) {
        m_calProc->kill();
        m_calProc->waitForFinished(500);
    }
}

bool FastfaceKcm::calibrating() const { return m_calibrating; }
int FastfaceKcm::calibrationPhase() const { return m_calPhase; }
double FastfaceKcm::calibrationProgress() const { return m_calProgress; }
QString FastfaceKcm::calibrationHint() const { return m_calHint; }

/*
 * "Set Up Face": the guided capture runs unprivileged (so it can stream a live preview
 * to this page) into a private temp dir under $XDG_RUNTIME_DIR. The result only reaches
 * the system store through pkexec fastface-enroll-helper install-setup, i.e. after the
 * user re-authenticates, exactly like enrollment.
 */
void FastfaceKcm::startCalibration()
{
    if (m_calibrating || m_busy) {
        return;
    }
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    m_setupDir = std::make_unique<QTemporaryDir>(runtime + QStringLiteral("/fastface-setup-XXXXXX"));
    if (!m_setupDir->isValid()) {
        m_setupDir.reset();
        m_lastMessage = i18n("Could not create a temporary folder for setup.");
        m_lastStatus = static_cast<int>(FF_RESP_ERROR);
        Q_EMIT resultChanged();
        return;
    }
    const QString dir = m_setupDir->path();

    if (!m_calProc) {
        m_calProc = new QProcess(this);
        connect(m_calProc, &QProcess::readyReadStandardOutput, this, [this]() {
            m_calBuf.append(m_calProc->readAllStandardOutput());
            static const QRegularExpression phaseRe(QStringLiteral(R"(^PHASE\s+(\d+)\s+\S+\s+(\d+)%(?:\s+—\s+(.*))?$)"));
            static const QRegularExpression targetRe(QStringLiteral(R"(^TARGET\s+(-?[\d.]+)\s+(-?[\d.]+)$)"));
            static const QRegularExpression depthRe(QStringLiteral(R"(^DEPTH\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)$)"));
            static const QRegularExpression previewRe(QStringLiteral(R"(^PREVIEW\s+(\d+)$)"));
            bool changed = false;
            int nl;
            while ((nl = m_calBuf.indexOf('\n')) >= 0) {
                const QString line = QString::fromUtf8(m_calBuf.left(nl)).trimmed();
                m_calBuf.remove(0, nl + 1);
                QRegularExpressionMatch m;
                if ((m = phaseRe.match(line)).hasMatch()) {
                    m_calPhase = m.captured(1).toInt();
                    m_calProgress = m.captured(2).toDouble() / 100.0;
                    switch (m_calPhase) {
                    case 0: m_calHint = i18n("Look at the dot"); break;
                    case 1: m_calHint = i18n("Follow the dot with your head"); break;
                    case 2: m_calHint = i18n("Lean back slowly"); break;
                    default: m_calHint = i18n("Lean in slowly"); break;
                    }
                    changed = true;
                } else if ((m = targetRe.match(line)).hasMatch()) {
                    m_targetX = m.captured(1).toDouble();
                    m_targetY = m.captured(2).toDouble();
                    changed = true;
                } else if ((m = depthRe.match(line)).hasMatch()) {
                    m_depthRatio = m.captured(1).toDouble();
                    m_depthTarget = m.captured(2).toDouble();
                    m_depthProgress = m.captured(3).toDouble();
                    changed = true;
                } else if ((m = previewRe.match(line)).hasMatch() && m_setupDir) {
                    /* A changing query string makes QML reload the (atomically replaced) file. */
                    m_previewUrl = QUrl::fromLocalFile(m_setupDir->path() + QStringLiteral("/preview.ppm")).toString()
                        + QStringLiteral("?") + QString::number(++m_previewSerial);
                    Q_EMIT previewChanged();
                }
            }
            if (changed) {
                Q_EMIT calibrationChanged();
            }
        });
        connect(m_calProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this, [this](int exitCode, QProcess::ExitStatus status) {
            m_calibrating = false;
            m_previewUrl.clear();
            Q_EMIT previewChanged();
            /* The guide hides once capture ends, so results go to the page's message banner. */
            if (status == QProcess::NormalExit && exitCode == 0 && m_setupDir) {
                m_calProgress = 1.0;
                m_lastMessage = i18n("Confirm it's you to save");
                m_lastStatus = static_cast<int>(FF_RESP_OK);
                Q_EMIT calibrationChanged();
                Q_EMIT resultChanged();
                runPrivilegedHelper(FF_REQ_INSTALL, m_setupDir->path());
                return;
            }
            /* Map the CLI's (untranslated) errors to our own strings. */
            const QString err = QString::fromUtf8(m_calProc->readAllStandardError());
            if (status != QProcess::NormalExit) {
                m_lastMessage = i18n("Setup stopped.");
            } else if (err.contains(QLatin1String("no face found"))) {
                m_lastMessage = i18n("No face found. Look at the camera and try again.");
            } else if (err.contains(QLatin1String("IR templates captured"))) {
                m_lastMessage = i18n("Not enough clear views of your face. Try again facing the camera.");
            } else if (err.contains(QLatin1String("No IR camera"))) {
                m_lastMessage = i18n("No infrared camera found.");
            } else {
                m_lastMessage = i18n("Setup didn't finish. Try again.");
            }
            m_lastStatus = static_cast<int>(status == QProcess::NormalExit ? FF_RESP_ERROR : FF_RESP_CANCELLED);
            m_setupDir.reset();
            Q_EMIT calibrationChanged();
            Q_EMIT resultChanged();
        });
    }

    m_calBuf.clear();
    m_calibrating = true;
    m_calPhase = 0;
    m_calProgress = 0.0;
    m_targetX = m_targetY = 0.0;
    m_depthRatio = m_depthTarget = m_depthProgress = 0.0;
    m_calHint = i18n("Look at the dot");
    Q_EMIT calibrationChanged();

    const QStringList args = {
        QStringLiteral("setup"), QStringLiteral("--seconds"), QStringLiteral("8"),
        QStringLiteral("--store"), dir + QStringLiteral("/user.fftpl"),
        QStringLiteral("--cal-file"), dir + QStringLiteral("/calibration.bin"),
        QStringLiteral("--preview"), dir + QStringLiteral("/preview.ppm"),
    };
    const QString bin = QFile::exists(QStringLiteral("/usr/bin/fastface"))
        ? QStringLiteral("/usr/bin/fastface")
        : QStringLiteral("/usr/local/bin/fastface");
    m_calProc->start(bin, args);
}

void FastfaceKcm::stopCalibration()
{
    if (m_calProc && m_calProc->state() != QProcess::NotRunning) {
        m_calProc->terminate();
    }
}

bool FastfaceKcm::pamEnabled() const
{
    return m_pamEnabled;
}

bool FastfaceKcm::lockEnabled() const
{
    return m_lockEnabled;
}

bool FastfaceKcm::loginEnabled() const
{
    return m_loginEnabled;
}

bool FastfaceKcm::sudoEnabled() const
{
    return m_sudoEnabled;
}

bool FastfaceKcm::pamBusy() const
{
    return m_pamBusy;
}

void FastfaceKcm::setPamEnabled(bool enabled)
{
    runPamCtl({ enabled ? QStringLiteral("enable") : QStringLiteral("disable") },
              enabled ? i18n("Enabled face authentication for lock screen, login, and sudo.")
                      : i18n("Disabled face authentication for lock screen, login, and sudo."));
}

void FastfaceKcm::setTargetEnabled(const QString &target, bool enabled)
{
    QString label;
    if (target == QStringLiteral("lock")) {
        label = i18n("lock screen");
    } else if (target == QStringLiteral("login")) {
        label = i18n("login");
    } else if (target == QStringLiteral("sudo")) {
        label = i18n("sudo and admin prompts");
    } else {
        return;
    }

    const QString verb = enabled ? QStringLiteral("enable") : QStringLiteral("disable");
    const QString msg = enabled
        ? i18n("Enabled face authentication for %1.", label)
        : i18n("Disabled face authentication for %1.", label);
    runPamCtl({ verb, target }, msg);
}

bool FastfaceKcm::pamFileUsesFastface(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QStringList lines = QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        if (line.contains(QStringLiteral("pam_fastface.so")) && !line.trimmed().startsWith(QLatin1Char('#'))) {
            return true;
        }
    }
    return false;
}

/* Read per-target enable state from each PAM file and the configured steps from
 * /etc/pam.d/sudo (falling back to /var/lib/fastface/factors when sudo is off). */
void FastfaceKcm::readPamState()
{
    const QString prevFactors = m_factors;

    m_lockEnabled = pamFileUsesFastface(QStringLiteral("/etc/pam.d/kde-face"));
    m_loginEnabled = pamFileUsesFastface(QStringLiteral("/etc/pam.d/plasmalogin"));
    m_sudoEnabled = false;
    m_factors = QStringLiteral("face,hand");

    bool factorsFromSudo = false;
    QFile sudoPam(QStringLiteral("/etc/pam.d/sudo"));
    if (sudoPam.open(QIODevice::ReadOnly)) {
        const QStringList lines = QString::fromUtf8(sudoPam.readAll()).split(QLatin1Char('\n'));
        for (const QString &line : lines) {
            if (!line.contains(QStringLiteral("pam_fastface.so")) || line.trimmed().startsWith(QLatin1Char('#'))) {
                continue;
            }
            m_sudoEnabled = true;
            static const QRegularExpression fre(QStringLiteral("\\bfactors=([a-z,]+)"));
            const auto m = fre.match(line);
            if (m.hasMatch()) {
                m_factors = m.captured(1);
                factorsFromSudo = true;
            } else if (line.contains(QStringLiteral("gesture_confirm"))) {
                m_factors = QStringLiteral("face,hand");
                factorsFromSudo = true;
            } else {
                m_factors = line.contains(QStringLiteral(" confirm")) ? QStringLiteral("face,enter")
                                                                      : QStringLiteral("face");
                factorsFromSudo = true;
            }
            break;
        }
    }

    if (!factorsFromSudo) {
        QFile factorsFile(QStringLiteral("/var/lib/fastface/factors"));
        if (factorsFile.open(QIODevice::ReadOnly)) {
            const QString saved = QString::fromUtf8(factorsFile.readAll()).trimmed();
            static const QRegularExpression ok(QStringLiteral("^(face|finger|hand|turn|enter)(,(face|finger|hand|turn|enter))*$"));
            if (ok.match(saved).hasMatch()) {
                m_factors = saved;
            }
        }
    }

    m_pamEnabled = m_lockEnabled || m_loginEnabled || m_sudoEnabled;

    if (m_factors != prevFactors) {
        Q_EMIT factorsChanged();
    }
}

QString FastfaceKcm::factors() const
{
    return m_factors;
}

void FastfaceKcm::setFactors(const QString &factors)
{
    /* Any of face, finger, hand, turn, enter; fastface-pam-ctl normalises, always adds
     * the face, and is the authority. */
    static const QRegularExpression ok(QStringLiteral("^(face|finger|hand|turn|enter)(,(face|finger|hand|turn|enter))*$"));
    if (!ok.match(factors).hasMatch()) {
        return;
    }
    /* No success message: the switch settling into place says it. */
    runPamCtl({ QStringLiteral("factors"), factors }, QString());
}

void FastfaceKcm::setSetupChoice(bool value)
{
    if (m_setupChoice != value) {
        m_setupChoice = value;
        Q_EMIT setupChoiceChanged();
    }
}

void FastfaceKcm::finishSetupChoice(const QString &factors)
{
    if (factors == m_factors) {
        setSetupChoice(false); /* nothing to change, so no password prompt */
    } else {
        /* Closes the step once saved; stays open if cancelled. */
        runPamCtl({ QStringLiteral("factors"), factors }, i18n("Face set up and ready to use."));
    }
}

/* PAM changes are root-only and go through pkexec + polkit (auth_admin). Afterwards
 * re-read each PAM file so switches reflect what is actually configured. */
void FastfaceKcm::runPamCtl(const QStringList &args, const QString &okMessage)
{
    if (m_pamBusy) {
        return;
    }
    m_pamBusy = true;
    Q_EMIT pamBusyChanged();

    const QString ctl = QFile::exists(QStringLiteral("/usr/libexec/fastface-pam-ctl"))
        ? QStringLiteral("/usr/libexec/fastface-pam-ctl")
        : QStringLiteral("/usr/local/libexec/fastface-pam-ctl");
    auto *proc = new QProcess(this);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this, proc, args, okMessage](int exitCode, QProcess::ExitStatus st) {
        const QString err = QString::fromUtf8(proc->readAllStandardError()).trimmed();
        proc->deleteLater();
        m_pamBusy = false;
        m_hasResult = false;
        readPamState();
        if (st == QProcess::NormalExit && exitCode == 0) {
            m_lastMessage = okMessage;
            m_lastStatus = static_cast<int>(FF_RESP_OK);
            if (args.first() == QLatin1String("factors")) {
                setSetupChoice(false);
            }
        } else if (exitCode == 126 || exitCode == 127) {
            m_lastMessage = i18n("Authentication cancelled or denied.");
            m_lastStatus = static_cast<int>(FF_RESP_DENIED);
        } else {
            m_lastMessage = err.isEmpty() ? i18n("Failed to update PAM configuration.") : err;
            m_lastStatus = static_cast<int>(FF_RESP_ERROR);
        }
        Q_EMIT pamBusyChanged();
        Q_EMIT pamChanged();
        Q_EMIT resultChanged();
        if (args.first() == QLatin1String("option")) {
            refreshStatus(); /* fastfaced says what is in force now */
        }
    });
    proc->start(QStringLiteral("pkexec"), QStringList{ ctl } + args);
}

QString FastfaceKcm::socketPath() const
{
    return m_socketPath;
}

void FastfaceKcm::setSocketPath(const QString &path)
{
    const QString trimmed = path.trimmed().isEmpty()
        ? QStringLiteral(FF_DEFAULT_SOCKET)
        : path.trimmed();
    if (m_socketPath == trimmed) {
        return;
    }
    m_socketPath = trimmed;
    Q_EMIT socketPathChanged();
    refreshStatus();
}

QString FastfaceKcm::currentUser() const
{
    return m_currentUser;
}

bool FastfaceKcm::connected() const
{
    return m_connected;
}

bool FastfaceKcm::busy() const
{
    return m_busy;
}

quint32 FastfaceKcm::enrolledIr() const
{
    return m_enrolledIr;
}

quint32 FastfaceKcm::enrolledRgb() const
{
    return m_enrolledRgb;
}

QString FastfaceKcm::irPath() const
{
    return m_irPath;
}

QString FastfaceKcm::rgbPath() const
{
    return m_rgbPath;
}

QString FastfaceKcm::modelName() const
{
    return m_modelName;
}

QString FastfaceKcm::lastMessage() const
{
    return m_lastMessage;
}

int FastfaceKcm::lastStatus() const
{
    return m_lastStatus;
}

bool FastfaceKcm::hasResult() const
{
    return m_hasResult;
}

quint32 FastfaceKcm::lastLatencyMs() const
{
    return m_lastLatencyMs;
}

double FastfaceKcm::lastIdentityScore() const
{
    return m_lastIdentityScore;
}

double FastfaceKcm::lastLiveScore() const
{
    return m_lastLiveScore;
}

bool FastfaceKcm::lastBlinkSeen() const
{
    return m_lastBlinkSeen;
}

bool FastfaceKcm::lastUsedIrOnly() const
{
    return m_lastUsedIrOnly;
}

bool FastfaceKcm::allowDarkIr() const
{
    return m_allowDarkIr;
}

bool FastfaceKcm::raceFprintd() const
{
    return m_raceFprintd;
}

bool FastfaceKcm::sshBypass() const
{
    return m_sshBypass;
}

bool FastfaceKcm::lockOnSpoof() const
{
    return m_lockOnSpoof;
}

bool FastfaceKcm::lockOnImpostor() const
{
    return m_lockOnImpostor;
}

void FastfaceKcm::refreshStatus()
{
    sendRequest(FF_REQ_STATUS, m_activeFlags, 0, kQuickSocketTimeoutMs);
}

void FastfaceKcm::startHudSession(const QString &factors, uint32_t timeoutMs)
{
    closeHudSession(QString());

    const QString sockPath = QStringLiteral("/run/user/%1/fastface-hud.sock").arg(getuid());
    auto *sock = new QLocalSocket(this);
    m_hudSocket = sock;
    m_hudBuf.clear();

    connect(sock, &QLocalSocket::connected, sock, [this, sock, factors, timeoutMs]() {
        if (!m_testActive || sock != m_hudSocket) {
            return;
        }
        /* As in pam_fastface: the head turn is part of the face step, sent as a hint. */
        QStringList steps = factors.split(QLatin1Char(','), Qt::SkipEmptyParts);
        const bool turn = steps.removeAll(QStringLiteral("turn")) > 0;
        sendHudLine(QStringLiteral("START test %1 0 %2").arg(steps.join(QLatin1Char(','))).arg(timeoutMs));
        if (turn) {
            sendHudLine(QStringLiteral("HINT turn"));
        }
        sendHudLine(QStringLiteral("FROM systemsettings"));
        sendHudLine(QStringLiteral("CMD Test authentication"));
    });

    connect(sock, &QLocalSocket::readyRead, sock, [this, sock]() {
        if (!m_testActive || sock != m_hudSocket) {
            return;
        }
        m_hudBuf.append(sock->readAll());
        int nl = -1;
        while ((nl = m_hudBuf.indexOf('\n')) >= 0) {
            const QString line = QString::fromUtf8(m_hudBuf.left(nl)).trimmed();
            m_hudBuf.remove(0, nl + 1);
            if (line == QStringLiteral("CONFIRMED")) {
                m_testEnterOk = true;
                maybeFinishTest();
                return;
            } else if (line == QStringLiteral("CANCELLED")) {
                finishTest(false, QStringLiteral("cancel"),
                           i18n("Operation cancelled."),
                           static_cast<int>(FF_RESP_CANCELLED));
                return;
            }
        }
    });

    connect(sock, &QLocalSocket::errorOccurred, sock, [this, sock](QLocalSocket::LocalSocketError) {
        if (m_testActive && sock == m_hudSocket && m_testNeedEnter && !m_testEnterOk) {
            finishTest(false, QString(),
                       i18n("fastface-hud is not running (needed for Enter step)."),
                       static_cast<int>(FF_RESP_ERROR));
        }
    });

    sock->connectToServer(sockPath, QIODevice::ReadWrite);
}

void FastfaceKcm::sendHudLine(const QString &line)
{
    if (!m_hudSocket || m_hudSocket->state() != QLocalSocket::ConnectedState) {
        return;
    }
    const QByteArray payload = line.toUtf8() + '\n';
    m_hudSocket->write(payload);
    m_hudSocket->flush();
}

void FastfaceKcm::closeHudSession(const QString &doneLine)
{
    if (!m_hudSocket) {
        return;
    }
    QLocalSocket *sock = m_hudSocket.data();
    m_hudSocket = nullptr;
    if (!doneLine.isEmpty() && sock->state() == QLocalSocket::ConnectedState) {
        const QByteArray payload = doneLine.toUtf8() + '\n';
        sock->write(payload);
        sock->flush();
        sock->disconnectFromServer();
    } else {
        sock->abort();
    }
    sock->deleteLater();
}

void FastfaceKcm::startFingerVerify()
{
    stopFingerVerify();
    auto *proc = new QProcess(this);
    m_fprintProc = proc;
    connect(proc, &QProcess::readyReadStandardOutput, proc, [this, proc]() {
        const QString out = QString::fromUtf8(proc->readAllStandardOutput());
        if (m_testActive && out.contains(QStringLiteral("verify-match"))) {
            m_testFingerOk = true;
            sendHudLine(QStringLiteral("STEP finger"));
            maybeFinishTest();
        }
    });
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this, proc](int exitCode, QProcess::ExitStatus status) {
        if (proc != m_fprintProc) {
            proc->deleteLater();
            return;
        }
        m_fprintProc = nullptr;
        proc->deleteLater();
        if (!m_testActive || m_testFingerOk) {
            return;
        }
        if (status == QProcess::NormalExit && exitCode == 0) {
            m_testFingerOk = true;
            sendHudLine(QStringLiteral("STEP finger"));
            maybeFinishTest();
        } else {
            sendHudLine(QStringLiteral("LOST finger"));
            finishTest(false, QStringLiteral("nofinger"),
                       i18n("Fingerprint verification failed."),
                       static_cast<int>(FF_RESP_NO_MATCH));
        }
    });
    proc->start(QStringLiteral("fprintd-verify"), { m_currentUser });
}

void FastfaceKcm::stopFingerVerify()
{
    if (!m_fprintProc) {
        return;
    }
    QProcess *proc = m_fprintProc.data();
    m_fprintProc = nullptr;
    if (proc->state() != QProcess::NotRunning) {
        proc->terminate();
        if (!proc->waitForFinished(300)) {
            proc->kill();
        }
    }
    proc->deleteLater();
}

void FastfaceKcm::maybeFinishTest()
{
    if (!m_testActive) {
        return;
    }
    const bool faceDone = !m_testNeedFace || m_testFaceOk;
    const bool handDone = !m_testNeedHand || m_testHandOk;
    const bool fingerDone = !m_testNeedFinger || m_testFingerOk;
    const bool enterDone = !m_testNeedEnter || m_testEnterOk;
    if (faceDone && handDone && fingerDone && enterDone) {
        finishTest(true);
    }
}

void FastfaceKcm::finishTest(bool ok, const QString &hudReason, const QString &message, int statusCode)
{
    const bool wasDaemonPending = m_daemonPending;
    m_testActive = false;
    m_daemonPending = false;
    m_timeoutTimer->stop();
    stopFingerVerify();

    if (ok) {
        closeHudSession(QStringLiteral("DONE ok"));
    } else {
        const QString reason = hudReason.isEmpty() ? QStringLiteral("fail") : hudReason;
        closeHudSession(QStringLiteral("DONE fail %1").arg(reason));
        if (wasDaemonPending && m_socket->state() == QLocalSocket::ConnectedState) {
            auto *cancelSock = new QLocalSocket(this);
            connect(cancelSock, &QLocalSocket::connected, cancelSock, [this, cancelSock]() {
                struct ff_request req{};
                req.magic = FF_PROTO_MAGIC;
                req.version = FF_PROTO_VERSION;
                req.type = static_cast<uint16_t>(FF_REQ_CANCEL);
                const QByteArray userBytes = m_currentUser.toUtf8();
                const std::size_t copyLen = static_cast<std::size_t>(
                    std::min<qsizetype>(userBytes.size(), FF_USER_MAX - 1));
                if (copyLen > 0) {
                    std::memcpy(req.user, userBytes.constData(), copyLen);
                }
                cancelSock->write(reinterpret_cast<const char *>(&req), static_cast<qint64>(sizeof(req)));
                cancelSock->flush();
                cancelSock->disconnectFromServer();
            });
            connect(cancelSock, &QLocalSocket::disconnected, cancelSock, &QObject::deleteLater);
            connect(cancelSock, &QLocalSocket::errorOccurred, cancelSock, [cancelSock](QLocalSocket::LocalSocketError) {
                cancelSock->deleteLater();
            });
            cancelSock->connectToServer(m_socketPath, QIODevice::ReadWrite);
        }
    }

    if (!message.isEmpty()) {
        m_lastMessage = message;
    }
    if (statusCode >= 0) {
        m_lastStatus = statusCode;
    }
    if (ok && m_lastMessage.isEmpty()) {
        m_lastMessage = i18n("Authentication succeeded.");
        m_lastStatus = static_cast<int>(FF_RESP_OK);
    }

    setBusy(false);
    if (m_socket->state() != QLocalSocket::UnconnectedState) {
        m_socket->abort();
    }
    Q_EMIT resultChanged();
}

void FastfaceKcm::testVerify()
{
    if (m_busy) {
        return;
    }

    QString activeFactors = m_factors.isEmpty() ? QStringLiteral("face,hand") : m_factors;
    if (!activeFactors.split(QLatin1Char(',')).contains(QStringLiteral("face"))) {
        activeFactors.prepend(QStringLiteral("face,")); /* always required */
    }
    const QStringList list = activeFactors.split(QLatin1Char(','), Qt::SkipEmptyParts);
    m_testNeedFace = true;
    m_testNeedHand = list.contains(QStringLiteral("hand"));
    m_testNeedFinger = list.contains(QStringLiteral("finger"));
    m_testNeedEnter = list.contains(QStringLiteral("enter"));
    m_testFaceOk = false;
    m_testHandOk = false;
    m_testFingerOk = false;
    m_testEnterOk = false;
    m_testFaceSent = false;
    m_testActive = true;

    constexpr uint32_t kFullTestTimeoutMs = 15000;
    constexpr int kFullTestSocketTimeoutMs = 20000;

    setBusy(true);
    startHudSession(activeFactors, kFullTestTimeoutMs);

    if (m_testNeedFinger) {
        startFingerVerify();
    }

    if (m_testNeedFace) {
        uint32_t flags = m_activeFlags;
        if (m_testNeedHand) {
            flags |= FF_FLAG_GESTURE_CONFIRM;
        } else {
            flags &= ~FF_FLAG_GESTURE_CONFIRM;
        }
        if (list.contains(QStringLiteral("turn"))) {
            flags |= FF_FLAG_HEAD_TURN;
        } else {
            flags &= ~FF_FLAG_HEAD_TURN;
        }
        std::memset(&m_pendingReq, 0, sizeof(m_pendingReq));
        m_pendingReq.magic = FF_PROTO_MAGIC;
        m_pendingReq.version = FF_PROTO_VERSION;
        m_pendingReq.type = static_cast<uint16_t>(FF_REQ_VERIFY);
        m_pendingReq.flags = flags;
        m_pendingReq.timeout_ms = kFullTestTimeoutMs;

        const QByteArray userBytes = m_currentUser.toUtf8();
        const std::size_t copyLen = static_cast<std::size_t>(
            std::min<qsizetype>(userBytes.size(), FF_USER_MAX - 1));
        if (copyLen > 0) {
            std::memcpy(m_pendingReq.user, userBytes.constData(), copyLen);
        }

        m_pendingType = FF_REQ_VERIFY;
        m_readBuf.clear();
        m_daemonPending = true;
        if (m_socket->state() != QLocalSocket::UnconnectedState) {
            m_socket->abort();
        }
        m_timeoutTimer->start(kFullTestSocketTimeoutMs);
        m_socket->connectToServer(m_socketPath, QIODevice::ReadWrite);
    } else {
        m_hasResult = false;
        m_lastMessage.clear();
        m_lastStatus = -1;
    }
}

void FastfaceKcm::deleteTemplates()
{
    runPrivilegedHelper(FF_REQ_DELETE);
}

/*
 * fastfaced only accepts install/delete from root. Go through pkexec so polkit makes the
 * user re-authenticate (auth_self) before the set of faces that unlock the account changes.
 */
void FastfaceKcm::runPrivilegedHelper(enum ff_req_type type, const QString &arg)
{
    if (m_busy) {
        return;
    }
    const QString helper = QFile::exists(QStringLiteral("/usr/libexec/fastface-enroll-helper"))
        ? QStringLiteral("/usr/libexec/fastface-enroll-helper")
        : QStringLiteral("/usr/local/libexec/fastface-enroll-helper");

    m_pendingType = type;
    setBusy(true);
    const bool firstFace = m_enrolledIr == 0 && m_enrolledRgb == 0;

    auto *proc = new QProcess(this);
    m_helperProc = proc;
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this, proc, type, firstFace](int exitCode, QProcess::ExitStatus st) {
        const QString out = QString::fromUtf8(proc->readAllStandardOutput()).trimmed();
        proc->deleteLater();
        m_helperProc = nullptr;

        static const QRegularExpression re(
            QStringLiteral("^status=(\\d+) ir=(\\d+) rgb=(\\d+) message=(.*)$"),
            QRegularExpression::MultilineOption);
        const auto m = re.match(out);
        if (st == QProcess::NormalExit && m.hasMatch()) {
            const auto status = static_cast<uint16_t>(m.captured(1).toUInt());
            const QString msg = m.captured(4);
            m_lastStatus = status;
            m_hasResult = false;
            m_lastLatencyMs = 0;
            m_lastIdentityScore = 0.0;
            m_lastLiveScore = 0.0;
            m_lastBlinkSeen = false;
            m_lastUsedIrOnly = false;
            if (status == FF_RESP_OK && type == FF_REQ_DELETE) {
                m_lastMessage = i18n("Face templates deleted.");
            } else {
                m_lastMessage = msg.isEmpty() ? statusSummary(status) : msg;
            }
        } else if (exitCode == 126 || exitCode == 127) {
            /* pkexec: authentication dismissed or not authorized. */
            m_lastStatus = static_cast<int>(FF_RESP_DENIED);
            m_hasResult = false;
            m_lastMessage = i18n("Authentication is required to change enrolled faces.");
        } else {
            m_lastStatus = static_cast<int>(FF_RESP_ERROR);
            m_hasResult = false;
            m_lastMessage = i18n("Failed to run fastface-enroll-helper.");
        }
        if (type == FF_REQ_INSTALL) {
            m_setupDir.reset(); /* removes the captured templates and preview */
            if (m_lastStatus == FF_RESP_OK) {
                m_lastMessage = i18n("Face set up and ready to use.");
                /* Not when the steps were already customised to something it does not offer. */
                static const QStringList offered = { QStringLiteral("face"), QStringLiteral("face,hand"),
                                                     QStringLiteral("face,hand,turn") };
                setSetupChoice(firstFace && offered.contains(m_factors));
            }
        }
        Q_EMIT resultChanged();
        setBusy(false);
        refreshStatus();
    });
    QStringList args = { helper };
    if (type == FF_REQ_INSTALL) {
        args << QStringLiteral("install-setup") << arg;
    } else {
        args << QStringLiteral("delete");
    }
    proc->start(QStringLiteral("pkexec"), args);
}

void FastfaceKcm::cancelOperation()
{
    if (m_helperProc) {
        /* The helper runs as root; we cannot signal it, but it aborts on "cancel" / stdin EOF. */
        m_helperProc->write("cancel\n");
        m_helperProc->closeWriteChannel();
        return;
    }
    if (m_testActive) {
        finishTest(false, QStringLiteral("cancel"),
                   i18n("Operation cancelled."),
                   static_cast<int>(FF_RESP_CANCELLED));
        return;
    }
    if (!m_busy || m_cancelSocket) {
        return;
    }

    auto *cancelSock = new QLocalSocket(this);
    m_cancelSocket = cancelSock;

    connect(cancelSock, &QLocalSocket::connected, cancelSock, [this, cancelSock]() {
        struct ff_request req{};
        req.magic = FF_PROTO_MAGIC;
        req.version = FF_PROTO_VERSION;
        req.type = static_cast<uint16_t>(FF_REQ_CANCEL);
        req.flags = 0;
        req.timeout_ms = 0;

        const QByteArray userBytes = m_currentUser.toUtf8();
        const std::size_t copyLen = static_cast<std::size_t>(
            std::min<qsizetype>(userBytes.size(), FF_USER_MAX - 1));
        if (copyLen > 0) {
            std::memcpy(req.user, userBytes.constData(), copyLen);
        }

        cancelSock->write(reinterpret_cast<const char *>(&req), static_cast<qint64>(sizeof(req)));
        cancelSock->flush();
        cancelSock->disconnectFromServer();
    });
    connect(cancelSock, &QLocalSocket::disconnected, cancelSock, &QObject::deleteLater);
    connect(cancelSock, &QLocalSocket::errorOccurred, cancelSock, [cancelSock](QLocalSocket::LocalSocketError) {
        cancelSock->deleteLater();
    });

    cancelSock->connectToServer(m_socketPath, QIODevice::ReadWrite);
}

void FastfaceKcm::setOption(quint32 flag, bool enabled)
{
    /* Saved for all users by root; fastfaced reads them from there. */
    static const QHash<quint32, QString> saved = {
        { FF_FLAG_ALLOW_DARK_IR, QStringLiteral("dark-ir") },
        { FF_FLAG_LOCK_ON_SPOOF, QStringLiteral("lock-on-spoof") },
        { FF_FLAG_LOCK_ON_IMPOSTOR, QStringLiteral("lock-on-impostor") },
        { FF_FLAG_FLASH, QStringLiteral("flash") },
        { FF_FLAG_START_EARLY, QStringLiteral("start-early") },
        { FF_FLAG_KEEP_AWAKE, QStringLiteral("keep-awake") },
    };
    if (saved.contains(flag)) {
        runPamCtl({ QStringLiteral("option"), saved.value(flag), enabled ? QStringLiteral("on") : QStringLiteral("off") },
                  QString());
        return;
    }

    const uint32_t allowedMask = FF_FLAG_ALLOW_DARK_IR | FF_FLAG_RACE_FPRINTD | FF_FLAG_SSH_BYPASS |
                                 FF_FLAG_LOCK_ON_SPOOF | FF_FLAG_LOCK_ON_IMPOSTOR;
    if ((flag & ~allowedMask) != 0 || flag == 0) {
        return;
    }

    uint32_t nextFlags = m_activeFlags;
    if (enabled) {
        nextFlags |= flag;
    } else {
        nextFlags &= ~flag;
    }

    sendRequest(FF_REQ_CONFIG, nextFlags, 0, kQuickSocketTimeoutMs);
}

void FastfaceKcm::setLockWhenAway(bool enabled)
{
    /* fastface-hud does the checking and follows this setting. */
    if (enabled && !QFile::exists(QStringLiteral("/run/user/%1/fastface-hud.sock").arg(getuid()))) {
        setErrorMessage(i18n("Helper (fastface-hud) isn't running; start it to enable this."));
        return;
    }
    if (!savePresence(enabled, m_awayTimes)) {
        setErrorMessage(i18n("Could not save the setting."));
        return;
    }
    m_lockWhenAway = enabled;
    Q_EMIT optionsChanged();
}

void FastfaceKcm::setAwayTime(int index, int seconds)
{
    struct ff_pres_times t = m_awayTimes;
    int *const fields[] = { &t.check, &t.nobody };
    if (index < 0 || index > 1) {
        return;
    }
    *fields[index] = ff_pres_clamp(seconds, index == 0 ? FF_PRES_MIN_CHECK_S : FF_PRES_MIN_S);
    if (savePresence(m_lockWhenAway, t)) {
        m_awayTimes = t;
    } else {
        setErrorMessage(i18n("Could not save the setting."));
    }
    Q_EMIT optionsChanged(); /* also puts a corrected value back in the box */
}

void FastfaceKcm::sendRequest(enum ff_req_type type, uint32_t flags, uint32_t timeoutMs, int socketTimeoutMs)
{
    if (m_busy) {
        return;
    }

    std::memset(&m_pendingReq, 0, sizeof(m_pendingReq));
    m_pendingReq.magic = FF_PROTO_MAGIC;
    m_pendingReq.version = FF_PROTO_VERSION;
    m_pendingReq.type = static_cast<uint16_t>(type);
    m_pendingReq.flags = flags;
    m_pendingReq.timeout_ms = timeoutMs;

    const QByteArray userBytes = m_currentUser.toUtf8();
    const std::size_t copyLen = static_cast<std::size_t>(
        std::min<qsizetype>(userBytes.size(), FF_USER_MAX - 1));
    if (copyLen > 0) {
        std::memcpy(m_pendingReq.user, userBytes.constData(), copyLen);
    }

    m_pendingType = type;
    m_readBuf.clear();
    m_daemonPending = true;
    setBusy(true);

    if (m_socket->state() != QLocalSocket::UnconnectedState) {
        m_socket->abort();
    }

    m_timeoutTimer->start(socketTimeoutMs);
    m_socket->connectToServer(m_socketPath, QIODevice::ReadWrite);
}

void FastfaceKcm::onSocketConnected()
{
    const qint64 bytesWritten = m_socket->write(
        reinterpret_cast<const char *>(&m_pendingReq),
        static_cast<qint64>(sizeof(m_pendingReq)));
    if (bytesWritten != static_cast<qint64>(sizeof(m_pendingReq))) {
        setErrorMessage(i18n("Failed to send request to fastfaced."));
        finishRequest();
        return;
    }
    m_socket->flush();
}

void FastfaceKcm::onSocketReadyRead()
{
    m_readBuf.append(m_socket->readAll());
    while (m_readBuf.size() >= static_cast<qsizetype>(sizeof(struct ff_response))) {
        struct ff_response resp{};
        std::memcpy(&resp, m_readBuf.constData(), sizeof(resp));
        m_readBuf.remove(0, static_cast<qsizetype>(sizeof(resp)));

        if (m_testActive && resp.status == FF_RESP_PROGRESS) {
            if (resp.flags & FF_RESP_FLAG_HAND_SEEN) {
                sendHudLine(QStringLiteral("STEP hand")); /* display only until the final answer */
                continue;
            }
            m_testFaceOk = true;
            if (!m_testFaceSent) {
                sendHudLine(QStringLiteral("STEP face"));
                m_testFaceSent = true;
            }
            continue;
        }

        handleResponse(resp);

        if (m_testActive) {
            m_daemonPending = false;
            m_timeoutTimer->stop();
            if (m_socket->state() != QLocalSocket::UnconnectedState) {
                m_socket->abort();
            }
            if (resp.status == FF_RESP_OK) {
                m_testFaceOk = true;
                if (!m_testFaceSent) {
                    sendHudLine(QStringLiteral("STEP face"));
                    m_testFaceSent = true;
                }
                if (m_testNeedHand) {
                    m_testHandOk = true;
                    sendHudLine(QStringLiteral("STEP hand"));
                }
                maybeFinishTest();
            } else {
                const QString reason = (resp.status == FF_RESP_SPOOF) ? QStringLiteral("spoof")
                    : (resp.status == FF_RESP_TIMEOUT) ? QStringLiteral("timeout")
                    : (resp.status == FF_RESP_CANCELLED) ? QStringLiteral("cancel")
                    : QStringLiteral("fail");
                finishTest(false, reason);
            }
            return;
        }

        finishRequest();
        return;
    }
}

void FastfaceKcm::onSocketDisconnected()
{
    if (!m_daemonPending) {
        return;
    }

    if (m_readBuf.size() >= static_cast<qsizetype>(sizeof(struct ff_response))) {
        struct ff_response resp{};
        std::memcpy(&resp, m_readBuf.constData(), sizeof(resp));
        m_readBuf.clear();
        handleResponse(resp);
    } else {
        setConnected(false);
        setErrorMessage(i18n("Connection to fastfaced closed before a response was received."));
    }
    if (m_testActive) {
        finishTest(false, QStringLiteral("fail"));
    } else {
        finishRequest();
    }
}

void FastfaceKcm::onSocketError(QLocalSocket::LocalSocketError socketError)
{
    if (!m_daemonPending) {
        return;
    }

    setConnected(false);
    switch (socketError) {
    case QLocalSocket::ServerNotFoundError:
        setErrorMessage(i18n("fastfaced daemon is not running (socket %1 not found).", m_socketPath));
        break;
    case QLocalSocket::ConnectionRefusedError:
        setErrorMessage(i18n("fastfaced refused the connection at %1.", m_socketPath));
        break;
    case QLocalSocket::SocketAccessError:
        setErrorMessage(i18n("Permission denied accessing %1.", m_socketPath),
                        static_cast<int>(FF_RESP_DENIED));
        break;
    case QLocalSocket::PeerClosedError:
        if (m_readBuf.size() >= static_cast<qsizetype>(sizeof(struct ff_response))) {
            struct ff_response resp{};
            std::memcpy(&resp, m_readBuf.constData(), sizeof(resp));
            m_readBuf.clear();
            handleResponse(resp);
            if (m_testActive) {
                finishTest(resp.status == FF_RESP_OK, resp.status == FF_RESP_OK ? QString() : QStringLiteral("fail"));
            } else {
                finishRequest();
            }
            return;
        }
        setErrorMessage(i18n("fastfaced closed the connection unexpectedly."));
        break;
    default:
        setErrorMessage(i18n("Socket error communicating with fastfaced: %1", m_socket->errorString()));
        break;
    }
    if (m_testActive) {
        finishTest(false, QStringLiteral("fail"));
    } else {
        finishRequest();
    }
}

void FastfaceKcm::onRequestTimeout()
{
    if (!m_daemonPending) {
        return;
    }
    setErrorMessage(i18n("Timed out waiting for a response from fastfaced."),
                    static_cast<int>(FF_RESP_TIMEOUT));
    if (m_testActive) {
        finishTest(false, QStringLiteral("timeout"));
    } else {
        finishRequest();
    }
}

void FastfaceKcm::handleResponse(const struct ff_response &resp)
{
    if (resp.magic != FF_PROTO_MAGIC || resp.version != FF_PROTO_VERSION) {
        setConnected(false);
        setErrorMessage(i18n("Protocol mismatch with fastfaced (expected version %1).", FF_PROTO_VERSION));
        return;
    }

    setConnected(true);

    const QString nextIrPath = decodeFixedString(resp.ir_path, sizeof(resp.ir_path));
    const QString nextRgbPath = decodeFixedString(resp.rgb_path, sizeof(resp.rgb_path));
    const QString nextModelName = decodeFixedString(resp.model_name, sizeof(resp.model_name));

    /* Dry-run verify responses skip template loading and report 0/0; only update
     * enrolled counts from requests/responses that actually carry them. */
    const bool hasEnrolledCounts =
        m_pendingType == FF_REQ_STATUS ||
        m_pendingType == FF_REQ_DELETE ||
        resp.status == FF_RESP_NOT_ENROLLED ||
        resp.enrolled_ir > 0 ||
        resp.enrolled_rgb > 0;

    const quint32 nextEnrolledIr = hasEnrolledCounts ? resp.enrolled_ir : m_enrolledIr;
    const quint32 nextEnrolledRgb = hasEnrolledCounts ? resp.enrolled_rgb : m_enrolledRgb;

    const bool statusChangedNow =
        m_enrolledIr != nextEnrolledIr ||
        m_enrolledRgb != nextEnrolledRgb ||
        m_irPath != nextIrPath ||
        m_rgbPath != nextRgbPath ||
        m_modelName != nextModelName;

    m_enrolledIr = nextEnrolledIr;
    m_enrolledRgb = nextEnrolledRgb;
    m_irPath = nextIrPath;
    m_rgbPath = nextRgbPath;
    m_modelName = nextModelName;

    if (statusChangedNow) {
        Q_EMIT statusChanged();
    }

    const bool nextDarkIr = (resp.flags & FF_FLAG_ALLOW_DARK_IR) != 0;
    const bool nextRaceFprintd = (resp.flags & FF_FLAG_RACE_FPRINTD) != 0;
    const bool nextSshBypass = (resp.flags & FF_FLAG_SSH_BYPASS) != 0;
    const bool nextLockSpoof = (resp.flags & FF_FLAG_LOCK_ON_SPOOF) != 0;
    const bool nextLockImpostor = (resp.flags & FF_FLAG_LOCK_ON_IMPOSTOR) != 0;
    const bool optsChanged =
        m_activeFlags != resp.flags ||
        m_allowDarkIr != nextDarkIr ||
        m_raceFprintd != nextRaceFprintd ||
        m_sshBypass != nextSshBypass ||
        m_lockOnSpoof != nextLockSpoof ||
        m_lockOnImpostor != nextLockImpostor;

    m_activeFlags = resp.flags;
    m_allowDarkIr = nextDarkIr;
    m_raceFprintd = nextRaceFprintd;
    m_sshBypass = nextSshBypass;
    m_lockOnSpoof = nextLockSpoof;
    m_lockOnImpostor = nextLockImpostor;

    if (optsChanged) {
        Q_EMIT optionsChanged();
    }

    const QString daemonMsg = decodeFixedString(resp.message, sizeof(resp.message));
    m_lastStatus = static_cast<int>(resp.status);

    if (m_pendingType == FF_REQ_VERIFY) {
        m_hasResult = true;
        m_lastLatencyMs = resp.latency_ms;
        m_lastIdentityScore = static_cast<double>(resp.identity_score);
        m_lastLiveScore = static_cast<double>(resp.live_score);
        m_lastBlinkSeen = (resp.blink_seen != 0);
        m_lastUsedIrOnly = (resp.used_ir_only != 0);
        m_lastMessage = daemonMsg.isEmpty() ? statusSummary(resp.status) : daemonMsg;
    } else if (m_pendingType == FF_REQ_DELETE) {
        m_hasResult = false;
        m_lastLatencyMs = 0;
        m_lastIdentityScore = 0.0;
        m_lastLiveScore = 0.0;
        m_lastBlinkSeen = false;
        m_lastUsedIrOnly = false;
        m_lastMessage = daemonMsg.isEmpty()
            ? (resp.status == FF_RESP_OK ? i18n("Face templates deleted.") : statusSummary(resp.status))
            : daemonMsg;
    } else if (m_pendingType == FF_REQ_CONFIG) {
        if (!daemonMsg.isEmpty() || resp.status != FF_RESP_OK) {
            m_lastMessage = daemonMsg.isEmpty() ? statusSummary(resp.status) : daemonMsg;
        }
    } else if (m_pendingType == FF_REQ_STATUS && !daemonMsg.isEmpty()) {
        m_lastMessage = daemonMsg;
    }

    Q_EMIT resultChanged();
}

void FastfaceKcm::finishRequest()
{
    m_timeoutTimer->stop();
    m_daemonPending = false;
    /* Clear busy before abort() so re-entrant disconnected/errorOccurred
     * callbacks do not overwrite the already-recorded result or error. */
    setBusy(false);
    if (m_socket->state() != QLocalSocket::UnconnectedState) {
        m_socket->abort();
    }
}

void FastfaceKcm::setConnected(bool value)
{
    if (m_connected == value) {
        return;
    }
    m_connected = value;
    Q_EMIT connectedChanged();
}

void FastfaceKcm::setBusy(bool value)
{
    if (m_busy == value) {
        return;
    }
    m_busy = value;
    Q_EMIT busyChanged();
}

void FastfaceKcm::setErrorMessage(const QString &message, int statusCode)
{
    m_lastMessage = message;
    m_lastStatus = statusCode;
    Q_EMIT resultChanged();
}

QString FastfaceKcm::statusSummary(uint16_t status)
{
    switch (status) {
    case FF_RESP_OK:
        return i18n("Operation succeeded.");
    case FF_RESP_NO_MATCH:
        return i18n("Face did not match the enrolled template.");
    case FF_RESP_SPOOF:
        return i18n("Liveness check failed (possible spoof detected).");
    case FF_RESP_NO_FACE:
        return i18n("No face detected in front of the camera.");
    case FF_RESP_NOT_ENROLLED:
        return i18n("No face templates are enrolled for this user.");
    case FF_RESP_TIMEOUT:
        return i18n("Verification timed out.");
    case FF_RESP_BUSY:
        return i18n("Daemon is busy with another authentication request.");
    case FF_RESP_DENIED:
        return i18n("Request denied by fastfaced.");
    case FF_RESP_CANCELLED:
        return i18n("Operation cancelled.");
    case FF_RESP_LOCKED_OUT:
        return i18n("Face unlock is locked after 5 rejected faces. To end this, run sudo in a terminal with your password, or set up your face again.");
    case FF_RESP_ERROR:
    default:
        return i18n("Daemon reported an error.");
    }
}

QString FastfaceKcm::decodeFixedString(const char *buf, std::size_t maxLen)
{
    const std::size_t len = strnlen(buf, maxLen);
    return QString::fromUtf8(buf, static_cast<qsizetype>(len));
}

QString FastfaceKcm::detectCurrentUser()
{
    const QByteArray envUser = qgetenv("USER");
    if (!envUser.isEmpty()) {
        return QString::fromLocal8Bit(envUser);
    }
    if (const struct passwd *pw = getpwuid(getuid())) {
        if (pw->pw_name != nullptr) {
            return QString::fromLocal8Bit(pw->pw_name);
        }
    }
    return QStringLiteral("unknown");
}

#include "kcm_fastface.moc"
