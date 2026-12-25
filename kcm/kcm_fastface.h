#pragma once

#include <KQuickConfigModule>

#include <QByteArray>
#include <QLocalSocket>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QTemporaryDir>
#include <QTimer>

#include <memory>

#include <cstdint>

#include "../src/presence.h"
#include "../src/proto.h"

class FastfaceKcm : public KQuickConfigModule
{
    Q_OBJECT

    Q_PROPERTY(QString socketPath READ socketPath WRITE setSocketPath NOTIFY socketPathChanged)
    Q_PROPERTY(QString currentUser READ currentUser CONSTANT)
    Q_PROPERTY(bool connected READ connected NOTIFY connectedChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(quint32 enrolledIr READ enrolledIr NOTIFY statusChanged)
    Q_PROPERTY(quint32 enrolledRgb READ enrolledRgb NOTIFY statusChanged)
    Q_PROPERTY(QString irPath READ irPath NOTIFY statusChanged)
    Q_PROPERTY(QString rgbPath READ rgbPath NOTIFY statusChanged)
    Q_PROPERTY(QString modelName READ modelName NOTIFY statusChanged)
    Q_PROPERTY(QString lastMessage READ lastMessage NOTIFY resultChanged)
    Q_PROPERTY(int lastStatus READ lastStatus NOTIFY resultChanged)
    Q_PROPERTY(bool hasResult READ hasResult NOTIFY resultChanged)
    Q_PROPERTY(quint32 lastLatencyMs READ lastLatencyMs NOTIFY resultChanged)
    Q_PROPERTY(double lastIdentityScore READ lastIdentityScore NOTIFY resultChanged)
    Q_PROPERTY(double lastLiveScore READ lastLiveScore NOTIFY resultChanged)
    Q_PROPERTY(bool lastBlinkSeen READ lastBlinkSeen NOTIFY resultChanged)
    Q_PROPERTY(bool lastUsedIrOnly READ lastUsedIrOnly NOTIFY resultChanged)
    Q_PROPERTY(bool allowDarkIr READ allowDarkIr NOTIFY optionsChanged)
    Q_PROPERTY(bool raceFprintd READ raceFprintd NOTIFY optionsChanged)
    Q_PROPERTY(bool sshBypass READ sshBypass NOTIFY optionsChanged)
    Q_PROPERTY(bool lockOnSpoof READ lockOnSpoof NOTIFY optionsChanged)
    Q_PROPERTY(bool lockOnImpostor READ lockOnImpostor NOTIFY optionsChanged)
    /* FF_FLAG_* in force. */
    Q_PROPERTY(quint32 activeFlags READ activeFlags NOTIFY optionsChanged)
    Q_PROPERTY(bool lockWhenAway READ lockWhenAway NOTIFY optionsChanged)
    /* Seconds: between checks, and after finding nobody. */
    Q_PROPERTY(QList<int> awayTimes READ awayTimes NOTIFY optionsChanged)
    Q_PROPERTY(bool calibrating READ calibrating NOTIFY calibrationChanged)
    Q_PROPERTY(int calibrationPhase READ calibrationPhase NOTIFY calibrationChanged)
    Q_PROPERTY(double calibrationProgress READ calibrationProgress NOTIFY calibrationChanged)
    Q_PROPERTY(QString calibrationHint READ calibrationHint NOTIFY calibrationChanged)
    /* Guided setup: live preview frame, gaze target (-1..1, 0 = centre) and distance step. */
    Q_PROPERTY(QString previewUrl READ previewUrl NOTIFY previewChanged)
    Q_PROPERTY(double targetX READ targetX NOTIFY calibrationChanged)
    Q_PROPERTY(double targetY READ targetY NOTIFY calibrationChanged)
    Q_PROPERTY(double depthRatio READ depthRatio NOTIFY calibrationChanged)
    Q_PROPERTY(double depthTarget READ depthTarget NOTIFY calibrationChanged)
    Q_PROPERTY(double depthProgress READ depthProgress NOTIFY calibrationChanged)
    Q_PROPERTY(bool pamEnabled READ pamEnabled NOTIFY pamChanged)
    Q_PROPERTY(bool lockEnabled READ lockEnabled NOTIFY pamChanged)
    Q_PROPERTY(bool loginEnabled READ loginEnabled NOTIFY pamChanged)
    Q_PROPERTY(bool sudoEnabled READ sudoEnabled NOTIFY pamChanged)
    Q_PROPERTY(bool pamBusy READ pamBusy NOTIFY pamBusyChanged)
    Q_PROPERTY(QString factors READ factors NOTIFY factorsChanged)
    /* Last step of a first face setup: choose the steps for sudo and admin prompts. */
    Q_PROPERTY(bool setupChoice READ setupChoice NOTIFY setupChoiceChanged)

    Q_PROPERTY(quint32 flagAllowDarkIr READ flagAllowDarkIr CONSTANT)
    Q_PROPERTY(quint32 flagRaceFprintd READ flagRaceFprintd CONSTANT)
    Q_PROPERTY(quint32 flagSshBypass READ flagSshBypass CONSTANT)
    Q_PROPERTY(quint32 flagLockOnSpoof READ flagLockOnSpoof CONSTANT)
    Q_PROPERTY(quint32 flagLockOnImpostor READ flagLockOnImpostor CONSTANT)
    Q_PROPERTY(quint32 flagFlash READ flagFlash CONSTANT)
    Q_PROPERTY(quint32 flagStartEarly READ flagStartEarly CONSTANT)
    Q_PROPERTY(quint32 flagKeepAwake READ flagKeepAwake CONSTANT)

public:
    enum OptionFlag {
        AllowDarkIr = static_cast<int>(FF_FLAG_ALLOW_DARK_IR),
        RaceFprintd = static_cast<int>(FF_FLAG_RACE_FPRINTD),
        SshBypass   = static_cast<int>(FF_FLAG_SSH_BYPASS),
    };
    Q_ENUM(OptionFlag)

    explicit FastfaceKcm(QObject *parent, const KPluginMetaData &metaData);
    ~FastfaceKcm() override;

    QString socketPath() const;
    void setSocketPath(const QString &path);

    QString currentUser() const;
    bool connected() const;
    bool busy() const;

    quint32 enrolledIr() const;
    quint32 enrolledRgb() const;
    QString irPath() const;
    QString rgbPath() const;
    QString modelName() const;

    QString lastMessage() const;
    int lastStatus() const;
    bool hasResult() const;
    quint32 lastLatencyMs() const;
    double lastIdentityScore() const;
    double lastLiveScore() const;
    bool lastBlinkSeen() const;
    bool lastUsedIrOnly() const;

    bool allowDarkIr() const;
    bool raceFprintd() const;
    bool sshBypass() const;
    bool lockOnSpoof() const;
    bool lockOnImpostor() const;
    bool lockWhenAway() const { return m_lockWhenAway; }
    QList<int> awayTimes() const { return { m_awayTimes.check, m_awayTimes.nobody }; }
    bool calibrating() const;
    int calibrationPhase() const;
    double calibrationProgress() const;
    QString calibrationHint() const;
    QString previewUrl() const { return m_previewUrl; }
    double targetX() const { return m_targetX; }
    double targetY() const { return m_targetY; }
    double depthRatio() const { return m_depthRatio; }
    double depthTarget() const { return m_depthTarget; }
    double depthProgress() const { return m_depthProgress; }

    quint32 flagAllowDarkIr() const { return FF_FLAG_ALLOW_DARK_IR; }
    quint32 flagRaceFprintd() const { return FF_FLAG_RACE_FPRINTD; }
    quint32 flagSshBypass() const { return FF_FLAG_SSH_BYPASS; }
    quint32 flagLockOnSpoof() const { return FF_FLAG_LOCK_ON_SPOOF; }
    quint32 flagLockOnImpostor() const { return FF_FLAG_LOCK_ON_IMPOSTOR; }
    quint32 flagFlash() const { return FF_FLAG_FLASH; }
    quint32 flagStartEarly() const { return FF_FLAG_START_EARLY; }
    quint32 flagKeepAwake() const { return FF_FLAG_KEEP_AWAKE; }
    quint32 activeFlags() const { return m_activeFlags; }

    Q_INVOKABLE void refreshStatus();
    Q_INVOKABLE void testVerify();
    Q_INVOKABLE void deleteTemplates();
    Q_INVOKABLE void cancelOperation();
    Q_INVOKABLE void setOption(quint32 flag, bool enabled);
    Q_INVOKABLE void setLockWhenAway(bool enabled);
    Q_INVOKABLE void setAwayTime(int index, int seconds);
    Q_INVOKABLE void startCalibration();
    Q_INVOKABLE void stopCalibration();
    Q_INVOKABLE void setPamEnabled(bool enabled);
    Q_INVOKABLE void setTargetEnabled(const QString &target, bool enabled);
    Q_INVOKABLE void setFactors(const QString &factors);
    Q_INVOKABLE void finishSetupChoice(const QString &factors);
    bool setupChoice() const { return m_setupChoice; }
    bool pamEnabled() const;
    bool lockEnabled() const;
    bool loginEnabled() const;
    bool sudoEnabled() const;
    bool pamBusy() const;
    QString factors() const;

Q_SIGNALS:
    void socketPathChanged();
    void connectedChanged();
    void busyChanged();
    void statusChanged();
    void resultChanged();
    void optionsChanged();
    void calibrationChanged();
    void previewChanged();
    void pamChanged();
    void pamBusyChanged();
    void factorsChanged();
    void setupChoiceChanged();

private Q_SLOTS:
    void onSocketConnected();
    void onSocketReadyRead();
    void onSocketDisconnected();
    void onSocketError(QLocalSocket::LocalSocketError socketError);
    void onRequestTimeout();

private:
    void sendRequest(enum ff_req_type type, uint32_t flags, uint32_t timeoutMs, int socketTimeoutMs);
    void runPrivilegedHelper(enum ff_req_type type, const QString &arg = QString());
    void handleResponse(const struct ff_response &resp);
    void finishRequest();
    void setConnected(bool value);
    void setBusy(bool value);
    void setErrorMessage(const QString &message, int statusCode = static_cast<int>(FF_RESP_ERROR));
    static QString statusSummary(uint16_t status);
    static QString decodeFixedString(const char *buf, std::size_t maxLen);
    static QString detectCurrentUser();

    QString m_socketPath = QStringLiteral(FF_DEFAULT_SOCKET);
    QString m_currentUser;

    bool m_connected = false;
    bool m_busy = false;

    uint32_t m_activeFlags = 0;
    quint32 m_enrolledIr = 0;
    quint32 m_enrolledRgb = 0;
    QString m_irPath;
    QString m_rgbPath;
    QString m_modelName;

    QString m_lastMessage;
    int m_lastStatus = -1;
    bool m_hasResult = false;
    quint32 m_lastLatencyMs = 0;
    double m_lastIdentityScore = 0.0;
    double m_lastLiveScore = 0.0;
    bool m_lastBlinkSeen = false;
    bool m_lastUsedIrOnly = false;

    bool m_allowDarkIr = false;
    bool m_raceFprintd = false;
    bool m_sshBypass = false;
    bool m_lockOnSpoof = false;
    bool m_lockOnImpostor = false;
    bool m_lockWhenAway = false;
    struct ff_pres_times m_awayTimes = FF_PRES_DEFAULTS;

    bool m_calibrating = false;
    int m_calPhase = 0;
    double m_calProgress = 0.0;
    QString m_calHint;
    bool m_pamEnabled = false;
    bool m_lockEnabled = false;
    bool m_loginEnabled = false;
    bool m_sudoEnabled = false;
    bool m_pamBusy = false;
    bool m_setupChoice = false;
    void setSetupChoice(bool value);
    QString m_factors = QStringLiteral("face,hand");
    static bool pamFileUsesFastface(const QString &path);
    void readPamState();
    void runPamCtl(const QStringList &args, const QString &okMessage);
    void startHudSession(const QString &factors, uint32_t timeoutMs);
    void sendHudLine(const QString &line);
    void closeHudSession(const QString &doneLine);
    void startFingerVerify();
    void stopFingerVerify();
    void maybeFinishTest();
    void finishTest(bool ok, const QString &hudReason = QString(),
                    const QString &message = QString(), int statusCode = -1);
    QProcess *m_calProc = nullptr;
    QPointer<QProcess> m_helperProc;
    QPointer<QProcess> m_fprintProc;
    QByteArray m_calBuf;
    std::unique_ptr<QTemporaryDir> m_setupDir;
    QString m_previewUrl;
    int m_previewSerial = 0;
    double m_targetX = 0.0;
    double m_targetY = 0.0;
    double m_depthRatio = 0.0;
    double m_depthTarget = 0.0;
    double m_depthProgress = 0.0;

    bool m_daemonPending = false;
    bool m_testActive = false;
    bool m_testNeedFace = false;
    bool m_testNeedHand = false;
    bool m_testNeedFinger = false;
    bool m_testNeedEnter = false;
    bool m_testFaceOk = false;
    bool m_testHandOk = false;
    bool m_testFingerOk = false;
    bool m_testEnterOk = false;
    bool m_testFaceSent = false;

    QLocalSocket *m_socket = nullptr;
    QPointer<QLocalSocket> m_cancelSocket;
    QPointer<QLocalSocket> m_hudSocket;
    QByteArray m_hudBuf;
    QTimer *m_timeoutTimer = nullptr;
    QByteArray m_readBuf;
    struct ff_request m_pendingReq{};
    enum ff_req_type m_pendingType = FF_REQ_STATUS;
};
