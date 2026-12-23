#include <LayerShellQt/Window>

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
#include <QScreen>
#include <QTimer>
#include <QUrl>

#include <csignal>
#include <sys/stat.h>
#include <unistd.h>

class HudController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString state READ state NOTIFY changed)
    Q_PROPERTY(QString service READ service NOTIFY changed)
    Q_PROPERTY(bool confirmRequired READ confirmRequired NOTIFY changed)
    Q_PROPERTY(bool gestureRequired READ gestureRequired NOTIFY changed)
    Q_PROPERTY(bool raceFprintd READ raceFprintd NOTIFY changed)
    Q_PROPERTY(QString bioMethod READ bioMethod NOTIFY changed)
    Q_PROPERTY(QString detail READ detail NOTIFY changed)

public:
    explicit HudController(const QString &sockPath, QObject *parent = nullptr)
        : QObject(parent)
        , m_sockPath(sockPath)
        , m_server(new QLocalServer(this))
        , m_hideTimer(new QTimer(this))
        , m_focusTimer(new QTimer(this))
    {
        m_hideTimer->setSingleShot(true);
        m_focusTimer->setSingleShot(true);
        connect(m_hideTimer, &QTimer::timeout, this, &HudController::doHide);
        connect(m_focusTimer, &QTimer::timeout, this, &HudController::reclaimFocus);
        connect(m_server, &QLocalServer::newConnection, this, &HudController::onNewConnection);
    }

    ~HudController() override
    {
        cleanup();
    }

    QString state() const { return m_state; }
    QString service() const { return m_service; }
    bool confirmRequired() const { return m_confirm; }
    bool gestureRequired() const { return m_gesture; }
    bool raceFprintd() const { return m_race; }
    QString bioMethod() const { return m_bioMethod; }
    QString detail() const { return m_detail; }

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
            layerWin->setAnchors(LayerShellQt::Window::AnchorTop);
            layerWin->setMargins(QMargins(0, 10, 0, 0));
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
        if (m_server->isListening()) {
            m_server->close();
        }
        QLocalServer::removeServer(m_sockPath);
    }

    Q_INVOKABLE void confirm()
    {
        if (m_userConfirmed) {
            return;
        }
        if (m_state != QStringLiteral("scanning") && m_state != QStringLiteral("wait_enter")) {
            return;
        }
        m_userConfirmed = true;
        sendLine(QStringLiteral("CONFIRMED"));
        if (m_state == QStringLiteral("scanning")) {
            m_state = QStringLiteral("confirmed_early");
            Q_EMIT changed();
        } else if (m_state == QStringLiteral("wait_enter")) {
            m_state = QStringLiteral("ok");
            Q_EMIT changed();
            m_hideTimer->start(280);
        }
    }

    Q_INVOKABLE void cancel()
    {
        if (m_state != QStringLiteral("scanning") &&
            m_state != QStringLiteral("confirmed_early") &&
            m_state != QStringLiteral("wait_enter")) {
            return;
        }
        sendLine(QStringLiteral("CANCELLED"));
        m_state = QStringLiteral("fail");
        Q_EMIT changed();
        m_hideTimer->start(250);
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
        int nl = -1;
        while ((nl = m_readBuf.indexOf('\n')) >= 0) {
            const QString line = QString::fromUtf8(m_readBuf.left(nl)).trimmed();
            m_readBuf.remove(0, nl + 1);
            handleCommand(line);
        }
    }

    void onClientDisconnected()
    {
        if (m_state == QStringLiteral("scanning") ||
            m_state == QStringLiteral("confirmed_early") ||
            m_state == QStringLiteral("wait_enter")) {
            m_hideTimer->start(120);
        } else {
            closeClient();
        }
    }

    bool isWaitingConfirm() const
    {
        return m_window && m_window->isVisible() && m_confirm &&
               (m_state == QStringLiteral("scanning") || m_state == QStringLiteral("wait_enter"));
    }

    void reclaimFocus()
    {
        if (!isWaitingConfirm() || m_window->isActive()) {
            return;
        }
        /* Real async Wayland commit: drop interactivity, wait 40ms, re-request Exclusive. */
        if (auto *layerWin = LayerShellQt::Window::get(m_window)) {
            layerWin->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityNone);
        }
        m_window->requestUpdate();

        QPointer<HudController> self(this);
        QTimer::singleShot(40, this, [self]() {
            if (!self || !self->isWaitingConfirm()) {
                return;
            }
            if (auto *layerWin = LayerShellQt::Window::get(self->m_window)) {
                layerWin->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityExclusive);
            }
            self->m_window->requestActivate();
            self->m_window->requestUpdate();

            /* Fallback if compositor still withheld focus (e.g. polkit dialog mapped late). */
            QTimer::singleShot(80, self, [self]() {
                if (!self || !self->isWaitingConfirm() || self->m_window->isActive()) {
                    return;
                }
                self->m_window->hide();
                QTimer::singleShot(15, self, [self]() {
                    if (!self || !self->m_confirm ||
                        (self->m_state != QStringLiteral("scanning") &&
                         self->m_state != QStringLiteral("wait_enter"))) {
                        return;
                    }
                    self->applyLayerScreen(true);
                    self->m_window->show();
                    self->m_window->requestActivate();
                });
            });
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
    void closeClient()
    {
        if (m_client) {
            m_client->disconnect(this);
            m_client->deleteLater();
            m_client = nullptr;
        }
        m_readBuf.clear();
    }

    void sendLine(const QString &line)
    {
        if (!m_client || m_client->state() != QLocalSocket::ConnectedState) {
            return;
        }
        QByteArray data = line.toUtf8();
        data.append('\n');
        m_client->write(data);
        m_client->flush();
    }

    void showWindow(bool grabKeys)
    {
        if (!m_window) {
            return;
        }
        applyLayerScreen(grabKeys);
        m_window->show();
        if (grabKeys) {
            m_window->requestActivate();
        }
    }

    void handleCommand(const QString &line)
    {
        if (line.isEmpty()) {
            return;
        }
        const QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        const QString cmd = parts.value(0);

        if (cmd == QStringLiteral("START")) {
            m_hideTimer->stop();
            m_service = parts.value(1, QStringLiteral("auth"));
            /* Mode 1: press Enter. Mode 2: raise a hand; approval is decided by fastfaced
             * from the camera, so this HUD only displays it (Esc can still cancel). */
            m_confirm = (parts.value(2) == QStringLiteral("1"));
            m_gesture = (parts.value(2) == QStringLiteral("2"));
            m_race = (parts.value(3) == QStringLiteral("1"));
            m_detail = parts.size() > 4 ? parts.mid(4).join(QLatin1Char(' ')) : QString();
            m_userConfirmed = false;
            m_bioMethod.clear();
            m_state = QStringLiteral("scanning");
            Q_EMIT changed();
            showWindow(m_confirm || m_gesture);
            if (m_confirm) {
                m_focusTimer->start(350);
            }
        } else if (cmd == QStringLiteral("BIO_OK")) {
            m_bioMethod = parts.value(1, QStringLiteral("face"));
            if (m_confirm && !m_userConfirmed) {
                m_state = QStringLiteral("wait_enter");
                Q_EMIT changed();
                showWindow(true);
                reclaimFocus();
            } else {
                m_state = QStringLiteral("ok");
                Q_EMIT changed();
                m_hideTimer->start(300);
            }
        } else if (cmd == QStringLiteral("DONE")) {
            const QString outcome = parts.value(1, QStringLiteral("cancel"));
            if (outcome == QStringLiteral("ok")) {
                m_state = QStringLiteral("ok");
                Q_EMIT changed();
                m_hideTimer->start(280);
            } else if (outcome == QStringLiteral("fail")) {
                m_state = QStringLiteral("fail");
                Q_EMIT changed();
                m_hideTimer->start(320);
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
    QByteArray m_readBuf;

    QString m_state = QStringLiteral("idle");
    QString m_service = QStringLiteral("auth");
    bool m_confirm = false;
    bool m_gesture = false;
    bool m_race = false;
    bool m_userConfirmed = false;
    QString m_bioMethod;
    QString m_detail;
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

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("hud"), &controller);
    engine.load(QUrl(QStringLiteral("qrc:/hud/Hud.qml")));
    if (engine.rootObjects().isEmpty()) {
        return 1;
    }
    auto *win = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
    controller.setWindow(win);

    return app.exec();
}

#include "main.moc"
