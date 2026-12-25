#include "presence_watch.h"

#include <LayerShellQt/Window>

#include <KGlobalAccel>

#include <QAction>
#include <QByteArray>
#include <QFile>
#include <QGuiApplication>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMargins>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QScreen>
#include <QStringList>
#include <QTimer>
#include <QUrl>

#include "wake_watch.h"

#include <csignal>
#include <sys/stat.h>
#include <unistd.h>

/*
 * fastface-hud: a notch under the laptop camera that shows the steps of a fastface
 * authentication (face, then optional finger / hand / Enter).
 *
 * Protocol from pam_fastface (one line each):
 *   START <service> <factors> <race_fprintd> <timeout_ms>   factors e.g. face,hand
 *   FROM <process name>        display hint only (forgeable)
 *   CMD <command line>         shell-quoted, control bytes escaped as \xNN
 *   HINT turn                  the face step also needs a head turn
 *   HINT wait|lower|raise      the hand step: not yet / the hand is still up / now
 *   STEP face|finger|hand|enter
 *   LOST finger                the reader stopped listening
 *   DONE ok | DONE fail <reason> | DONE cancel
 * Legacy: START <service> 0|1|2 <race> [detail], BIO_OK <method>.
 *
 * Replies: CONFIRMED (Enter pressed), CANCELLED (Esc).
 *
 * This process runs as the user, so anything it shows or sends can be forged by other
 * software running as the user. PAM only trusts CONFIRMED for a configured Enter step,
 * and the command shown here is informational.
 */
class HudController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString state READ state NOTIFY changed)
    Q_PROPERTY(QString service READ service NOTIFY changed)
    Q_PROPERTY(QStringList steps READ steps NOTIFY changed)
    Q_PROPERTY(QStringList doneSteps READ doneSteps NOTIFY changed)
    Q_PROPERTY(QString nextStep READ nextStep NOTIFY changed)
    Q_PROPERTY(QStringList configSteps READ configSteps NOTIFY changed)
    Q_PROPERTY(QStringList activeSteps READ activeSteps NOTIFY changed)
    Q_PROPERTY(QStringList rowItems READ rowItems NOTIFY changed)
    Q_PROPERTY(bool raceFprintd READ raceFprintd NOTIFY changed)
    Q_PROPERTY(bool fingerAvailable READ fingerAvailable NOTIFY changed)
    Q_PROPERTY(QString source READ source NOTIFY changed)
    Q_PROPERTY(QString command READ command NOTIFY changed)
    Q_PROPERTY(QStringList warnings READ warnings NOTIFY changed)
    Q_PROPERTY(bool turnHint READ turnHint NOTIFY changed)
    Q_PROPERTY(QString handHint READ handHint NOTIFY changed)
    Q_PROPERTY(QString failReason READ failReason NOTIFY changed)
    Q_PROPERTY(int timeoutMs READ timeoutMs NOTIFY changed)
    Q_PROPERTY(int session READ session NOTIFY changed)

public:
    explicit HudController(const QString &sockPath, QObject *parent = nullptr)
        : QObject(parent)
        , m_sockPath(sockPath)
        , m_server(new QLocalServer(this))
        , m_hideTimer(new QTimer(this))
        , m_focusTimer(new QTimer(this))
        , m_escape(new QAction(this))
    {
        m_hideTimer->setSingleShot(true);
        m_focusTimer->setSingleShot(true);
        connect(m_hideTimer, &QTimer::timeout, this, &HudController::doHide);
        connect(m_focusTimer, &QTimer::timeout, this, &HudController::reclaimFocus);
        connect(m_server, &QLocalServer::newConnection, this, &HudController::onNewConnection);

        m_escape->setObjectName(QStringLiteral("cancel"));
        m_escape->setText(QStringLiteral("Cancel face authentication"));
        m_escape->setProperty("componentName", QStringLiteral("fastface-hud"));
        m_escape->setProperty("componentDisplayName", QStringLiteral("Face Authentication"));
        connect(m_escape, &QAction::triggered, this, &HudController::cancel);
        connect(this, &HudController::changed, this, &HudController::updateEscape);
    }

    ~HudController() override
    {
        m_state = QStringLiteral("idle");
        updateEscape();
        cleanup();
    }

    QString state() const { return m_state; }
    QString service() const { return m_service; }
    /* Display order: steps in the order they completed, then the remaining ones in
     * configured order. So a fingerprint touched before the face moves to the front. */
    QStringList steps() const
    {
        QStringList out;
        for (const QString &s : m_done) {
            if (m_steps.contains(s) && !out.contains(s)) {
                out << s;
            }
        }
        for (const QString &s : m_steps) {
            if (!out.contains(s)) {
                out << s;
            }
        }
        return out;
    }
    QStringList doneSteps() const { return m_done; }
    /* Selected steps in speed order; stable identity for the notch's icons. */
    QStringList configSteps() const { return m_steps; }
    bool raceFprintd() const { return m_race; }
    bool fingerAvailable() const { return !m_fingerLost; }
    QString source() const { return m_source; }
    bool turnHint() const { return m_turnHint; }
    QString handHint() const { return m_handHint; }
    QString command() const { return m_command; }
    QStringList warnings() const { return m_warnings; }
    QString failReason() const { return m_failReason; }
    int timeoutMs() const { return m_timeoutMs; }
    int session() const { return m_session; }


    /* The step being waited on, shown large. Steps are listed in speed order (as sent
     * by PAM); all of them are required and may complete in any order. */
    QStringList activeSteps() const
    {
        if (m_state != QStringLiteral("active")) {
            return {};
        }
        const QString n = nextStep();
        return n.isEmpty() ? QStringList() : QStringList{ n };
    }

    /* Status row: finished steps in the order they completed (so a step done out of
     * turn moves to the end of the ticked row), "@active" for the next step, then the
     * remaining steps in speed order. */
    QStringList rowItems() const
    {
        const QStringList act = activeSteps();
        QStringList out;
        for (const QString &s : steps()) {
            if (m_done.contains(s)) {
                out << s;
            }
        }
        if (!act.isEmpty()) {
            out << QStringLiteral("@active");
        }
        for (const QString &s : steps()) {
            if (!m_done.contains(s) && !act.contains(s)) {
                out << s;
            }
        }
        return out;
    }

    QString nextStep() const
    {
        for (const QString &s : m_steps) {
            if (!m_done.contains(s)) {
                return s;
            }
        }
        return QString();
    }

    static QScreen *findCameraScreen()
    {
        const auto screens = QGuiApplication::screens();
        for (QScreen *s : screens) {
            const QString n = s->name();
            if (n.startsWith(QLatin1String("eDP"), Qt::CaseInsensitive) ||
                n.startsWith(QLatin1String("LVDS"), Qt::CaseInsensitive) ||
                n.startsWith(QLatin1String("DSI"), Qt::CaseInsensitive)) {
                return s;
            }
        }
        return QGuiApplication::primaryScreen();
    }

    void applyLayerScreen(bool grabKeys)
    {
        if (!m_window) {
            return;
        }
        QScreen *camScreen = findCameraScreen();
        if (camScreen && m_window->screen() != camScreen) {
            if (!m_window->isVisible()) {
                m_window->destroy();
            }
            m_window->setScreen(camScreen);
        }
        if (auto *layerWin = LayerShellQt::Window::get(m_window)) {
            layerWin->setWantsToBeOnActiveScreen(false);
            if (camScreen) {
                layerWin->setScreen(camScreen);
            }
            layerWin->setLayer(LayerShellQt::Window::LayerOverlay);
            /* Notch: flush against the top edge, directly under the camera. */
            layerWin->setAnchors(LayerShellQt::Window::AnchorTop);
            layerWin->setMargins(QMargins(0, 0, 0, 0));
            layerWin->setExclusiveZone(-1);
            layerWin->setScope(QStringLiteral("fastface-hud"));
            layerWin->setKeyboardInteractivity(
                grabKeys ? LayerShellQt::Window::KeyboardInteractivityExclusive
                         : LayerShellQt::Window::KeyboardInteractivityNone);
        }
    }

    void setWindow(QQuickWindow *win)
    {
        m_window = win;
        if (!m_window) {
            return;
        }
        applyLayerScreen(false);
        m_window->hide();
    }

    bool startServer()
    {
        QLocalServer::removeServer(m_sockPath);
        if (!m_server->listen(m_sockPath)) {
            qWarning("fastface-hud: failed to listen on %s: %s",
                     qPrintable(m_sockPath), qPrintable(m_server->errorString()));
            return false;
        }
        ::chmod(QFile::encodeName(m_sockPath).constData(), 0600);
        return true;
    }

    void cleanup()
    {
        closeClient();
        if (m_server && m_server->isListening()) {
            m_server->close();
        }
        QLocalServer::removeServer(m_sockPath);
    }

    Q_INVOKABLE void confirm()
    {
        if (m_state != QStringLiteral("active") || !m_steps.contains(QStringLiteral("enter")) ||
            m_done.contains(QStringLiteral("enter"))) {
            return;
        }
        sendLine(QStringLiteral("CONFIRMED"));
        markDone(QStringLiteral("enter"));
    }

    Q_INVOKABLE void cancel()
    {
        if (m_state != QStringLiteral("active")) {
            return;
        }
        sendLine(QStringLiteral("CANCELLED"));
        m_failReason = QStringLiteral("cancel");
        m_state = QStringLiteral("fail");
        Q_EMIT changed();
        m_hideTimer->start(350);
    }

Q_SIGNALS:
    void changed();

private Q_SLOTS:
    void onNewConnection()
    {
        while (QLocalSocket *sock = m_server->nextPendingConnection()) {
            closeClient();
            m_client = sock;
            m_readBuf.clear();
            connect(sock, &QLocalSocket::readyRead, this, &HudController::onReadyRead);
            connect(sock, &QLocalSocket::disconnected, this, &HudController::onClientDisconnected);
        }
    }

    void onReadyRead()
    {
        if (!m_client) {
            return;
        }
        m_readBuf.append(m_client->readAll());
        if (m_readBuf.size() > 65536) {
            m_readBuf.clear();
            return;
        }
        int nl = -1;
        while ((nl = m_readBuf.indexOf('\n')) >= 0) {
            const QByteArray raw = m_readBuf.left(nl);
            m_readBuf.remove(0, nl + 1);
            handleCommand(raw);
        }
    }

    void onClientDisconnected()
    {
        if (m_state == QStringLiteral("active")) {
            m_hideTimer->start(150);
        } else {
            closeClient();
        }
    }

    void reclaimFocus()
    {
        if (!wantsKeys() || !m_window || !m_window->isVisible() || m_window->isActive()) {
            return;
        }
        /* Async Wayland commit: drop interactivity, wait 40ms, re-request Exclusive. */
        if (auto *layerWin = LayerShellQt::Window::get(m_window)) {
            layerWin->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityNone);
        }
        m_window->requestUpdate();
        QPointer<HudController> self(this);
        QTimer::singleShot(40, this, [self]() {
            if (!self || !self->wantsKeys() || !self->m_window) {
                return;
            }
            if (auto *layerWin = LayerShellQt::Window::get(self->m_window)) {
                layerWin->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityExclusive);
            }
            self->m_window->requestActivate();
            self->m_window->requestUpdate();
        });
    }

    void doHide()
    {
        m_focusTimer->stop();
        m_state = QStringLiteral("idle");
        Q_EMIT changed();
        if (m_window) {
            if (auto *layerWin = LayerShellQt::Window::get(m_window)) {
                layerWin->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityNone);
            }
            m_window->hide();
        }
        closeClient();
    }

private:
    /* Keyboard is only grabbed while Enter is the step being waited on, so typing in
     * the terminal (or Ctrl+C) keeps working during face / finger / hand steps. */
    bool wantsKeys() const
    {
        return m_state == QStringLiteral("active") && nextStep() == QStringLiteral("enter");
    }

    /* Esc cancels at every step, but the keyboard stays with the focused window until the
     * Enter step. So take just that key, as a global shortcut, while a prompt is active. */
    void updateEscape()
    {
        const bool want = m_state == QStringLiteral("active");
        if (want == m_escapeHeld) {
            return;
        }
        m_escapeHeld = want;
        if (want) {
            KGlobalAccel::self()->setShortcut(m_escape, { QKeySequence(Qt::Key_Escape) },
                                              KGlobalAccel::NoAutoloading);
        } else {
            KGlobalAccel::self()->removeAllShortcuts(m_escape);
        }
    }

    void updateKeyboard()
    {
        if (!m_window || !m_window->isVisible()) {
            return;
        }
        const bool grab = wantsKeys();
        if (auto *layerWin = LayerShellQt::Window::get(m_window)) {
            layerWin->setKeyboardInteractivity(grab ? LayerShellQt::Window::KeyboardInteractivityExclusive
                                                    : LayerShellQt::Window::KeyboardInteractivityNone);
        }
        if (grab) {
            m_window->requestActivate();
            m_focusTimer->start(250);
        }
    }

    void showWindow()
    {
        if (!m_window) {
            return;
        }
        applyLayerScreen(wantsKeys());
        m_window->show();
        updateKeyboard();
    }

    void markDone(const QString &step)
    {
        if (!m_done.contains(step)) {
            m_done.append(step);
        }
        Q_EMIT changed();
        updateKeyboard();
    }

    void closeClient()
    {
        if (m_client) {
            m_client->disconnect(this);
            m_client->abort();
            m_client->deleteLater();
            m_client = nullptr;
        }
    }

    void sendLine(const QString &line)
    {
        if (m_client && m_client->state() == QLocalSocket::ConnectedState) {
            m_client->write((line + QLatin1Char('\n')).toUtf8());
            m_client->flush();
        }
    }

    /* Make the command honest to read: show invisible / direction-changing characters as
     * code points, never cut it silently, and flag patterns worth a second look. */
    void setCommand(const QString &in)
    {
        m_warnings.clear();
        QString out;
        bool hidden = false, nonAscii = false;
        for (const QChar ch : in) {
            const auto cat = ch.category();
            const ushort u = ch.unicode();
            if (cat == QChar::Other_Format || cat == QChar::Other_Control ||
                cat == QChar::Other_NotAssigned || cat == QChar::Other_PrivateUse ||
                u == 0xFFFD || ch.isSurrogate() || (ch.isSpace() && u != ' ')) {
                out += QStringLiteral("⟨U+%1⟩").arg(QString::number(u, 16).toUpper().rightJustified(4, QLatin1Char('0')));
                hidden = true;
            } else {
                if (u > 0x7e) {
                    nonAscii = true;
                }
                out += ch;
            }
        }
        if (hidden) {
            m_warnings << QStringLiteral("Contains hidden or direction-changing characters");
        }
        if (nonAscii) {
            m_warnings << QStringLiteral("Contains non-ASCII characters; check for look-alikes");
        }
        if (in.contains(QStringLiteral("\\x"))) {
            m_warnings << QStringLiteral("Contains control characters");
        }
        static const QRegularExpression relPath(QStringLiteral("(^|\\s)'?\\.\\.?/"));
        if (relPath.match(in).hasMatch()) {
            m_warnings << QStringLiteral("Runs a program from a relative path");
        }
        static const QRegularExpression shellC(QStringLiteral("(^|[\\s/])(sh|bash|zsh|dash|fish|ksh)\\s+-c\\b"));
        if (shellC.match(in).hasMatch()) {
            m_warnings << QStringLiteral("Runs a shell command; read all of it");
        }
        static const QRegularExpression notShown(QStringLiteral("\\[\\+\\d+ bytes not shown\\]$"));
        if (notShown.match(in).hasMatch()) {
            m_warnings << QStringLiteral("Too long to show in full");
        }
        if (out.size() > 900) {
            out = out.left(520) + QStringLiteral(" … ⟨%1 characters hidden⟩ … ").arg(out.size() - 820) +
                  out.right(300);
            if (!m_warnings.contains(QStringLiteral("Too long to show in full"))) {
                m_warnings << QStringLiteral("Too long to show in full");
            }
        }
        m_command = out;
    }

    void handleCommand(const QByteArray &raw)
    {
        const QString line = QString::fromUtf8(raw).trimmed();
        if (line.isEmpty()) {
            return;
        }
        const int sp = line.indexOf(QLatin1Char(' '));
        const QString cmd = sp < 0 ? line : line.left(sp);
        const QString rest = sp < 0 ? QString() : line.mid(sp + 1);
        const QStringList parts = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);

        if (cmd == QStringLiteral("START")) {
            m_hideTimer->stop();
            m_session++;
            m_service = parts.value(0, QStringLiteral("auth"));
            const QString f = parts.value(1, QStringLiteral("face"));
            if (f == QStringLiteral("1")) {
                m_steps = { QStringLiteral("face"), QStringLiteral("enter") };
            } else if (f == QStringLiteral("2")) {
                m_steps = { QStringLiteral("face"), QStringLiteral("hand") };
            } else if (f == QStringLiteral("0")) {
                m_steps = { QStringLiteral("face") };
            } else {
                m_steps.clear();
                const QStringList known = { QStringLiteral("face"), QStringLiteral("finger"),
                                            QStringLiteral("hand"), QStringLiteral("enter") };
                for (const QString &s : f.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
                    if (known.contains(s) && !m_steps.contains(s)) {
                        m_steps << s;
                    }
                }
                if (m_steps.isEmpty()) {
                    m_steps << QStringLiteral("face");
                }
            }
            m_race = (parts.value(2) == QStringLiteral("1"));
            bool ok = false;
            const int t = parts.value(3).toInt(&ok);
            m_timeoutMs = ok ? t : 0;
            m_done.clear();
            m_fingerLost = false;
            m_source.clear();
            m_turnHint = false;
            m_handHint.clear();
            m_command.clear();
            m_warnings.clear();
            m_failReason.clear();
            /* Legacy START carried "parent -> command" as trailing text. */
            if (parts.size() > 4 && !ok) {
                setCommand(parts.mid(3).join(QLatin1Char(' ')));
            }
            m_state = QStringLiteral("active");
            Q_EMIT changed();
            showWindow();
        } else if (cmd == QStringLiteral("FROM")) {
            /* Only worth showing when it is unexpected (a script, an app, a package
             * manager calling sudo); an interactive shell is the normal case. */
            static const QStringList shells = {
                QStringLiteral("bash"), QStringLiteral("zsh"), QStringLiteral("fish"), QStringLiteral("sh"),
                QStringLiteral("dash"), QStringLiteral("ksh"), QStringLiteral("tcsh"), QStringLiteral("csh"),
                QStringLiteral("nu"), QStringLiteral("xonsh"), QStringLiteral("elvish"),
            };
            const QString name = rest.left(64).trimmed();
            m_source = shells.contains(name) ? QString() : name;
            Q_EMIT changed();
        } else if (cmd == QStringLiteral("HINT")) {
            const QString hint = parts.value(0);
            if (hint == QStringLiteral("turn")) {
                m_turnHint = true;
            } else if (hint == QStringLiteral("wait") || hint == QStringLiteral("lower")) {
                m_handHint = hint;
            } else if (hint == QStringLiteral("raise")) {
                m_handHint.clear();
                m_done.removeAll(QStringLiteral("hand")); /* one seen before no longer counts */
            }
            Q_EMIT changed();
        } else if (cmd == QStringLiteral("CMD")) {
            if (m_service.startsWith(QStringLiteral("polkit"))) {
                m_command.clear(); /* the agent helper's argv says nothing about the action */
            } else {
                setCommand(rest);
            }
            Q_EMIT changed();
        } else if (cmd == QStringLiteral("STEP") || cmd == QStringLiteral("BIO_OK")) {
            const QString step = parts.value(0, QStringLiteral("face"));
            markDone(step);
        } else if (cmd == QStringLiteral("LOST")) {
            /* The fingerprint reader stopped listening (no match / could not claim it). */
            if (parts.value(0) == QStringLiteral("finger")) {
                m_fingerLost = true;
                Q_EMIT changed();
            }
        } else if (cmd == QStringLiteral("DONE")) {
            const QString outcome = parts.value(0, QStringLiteral("cancel"));
            m_focusTimer->stop();
            if (outcome == QStringLiteral("ok")) {
                for (const QString &s : m_steps) {
                    if (!m_done.contains(s)) {
                        m_done << s;
                    }
                }
                m_state = QStringLiteral("ok");
                Q_EMIT changed();
                updateKeyboard();
                m_hideTimer->start(900);
            } else if (outcome == QStringLiteral("fail")) {
                m_failReason = parts.value(1, QStringLiteral("error"));
                m_state = QStringLiteral("fail");
                Q_EMIT changed();
                updateKeyboard();
                m_hideTimer->start(1800);
            } else {
                doHide();
            }
        }
    }

    QString m_sockPath;
    QLocalServer *m_server = nullptr;
    QPointer<QLocalSocket> m_client;
    QPointer<QQuickWindow> m_window;
    QTimer *m_hideTimer = nullptr;
    QTimer *m_focusTimer = nullptr;
    QAction *m_escape = nullptr;
    bool m_escapeHeld = false;
    QByteArray m_readBuf;

    QString m_state = QStringLiteral("idle");
    QString m_service = QStringLiteral("auth");
    QStringList m_steps;
    QStringList m_done;
    bool m_race = false;
    bool m_fingerLost = false;
    QString m_source;
    bool m_turnHint = false;
    QString m_handHint;
    QString m_command;
    QStringList m_warnings;
    QString m_failReason;
    int m_timeoutMs = 0;
    int m_session = 0;
};

static QCoreApplication *g_app = nullptr;

static void handleSignal(int)
{
    if (g_app) {
        g_app->quit();
    }
}

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    g_app = &app;
    std::signal(SIGTERM, handleSignal);
    std::signal(SIGINT, handleSignal);

    QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtimeDir.isEmpty()) {
        runtimeDir = QStringLiteral("/run/user/%1").arg(::getuid());
    }
    const QString sockPath = runtimeDir + QStringLiteral("/fastface-hud.sock");

    HudController controller(sockPath);
    if (!controller.startServer()) {
        return 1;
    }

    WakeWatch wake;

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("hud"), &controller);
    engine.load(QUrl(QStringLiteral("qrc:/hud/Hud.qml")));
    if (engine.rootObjects().isEmpty()) {
        return 1;
    }
    auto *win = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
    controller.setWindow(win);

    PresenceWatch presence;

    return app.exec();
}

#include "main.moc"
