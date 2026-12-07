#pragma once

#include <QObject>
#include <QJsonObject>
#include <QLocalSocket>
#include <QTcpSocket>
#include <QQueue>
#include <QString>
#include <QTimer>
#include <QVariantMap>

class TransactionClient final : public QObject
{
    Q_OBJECT

    Q_PROPERTY(bool available READ available NOTIFY stateChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(bool planning READ planning NOTIFY stateChanged)
    Q_PROPERTY(bool submitting READ submitting NOTIFY stateChanged)
    Q_PROPERTY(bool hasInstallPlan READ hasInstallPlan NOTIFY planChanged)
    Q_PROPERTY(QVariantMap installPlan READ installPlan NOTIFY planChanged)
    Q_PROPERTY(QString taskId READ taskId NOTIFY taskChanged)
    Q_PROPERTY(QString status READ status NOTIFY taskChanged)
    Q_PROPERTY(QString actionName READ actionName NOTIFY taskChanged)
    Q_PROPERTY(QString stage READ stage NOTIFY taskChanged)
    Q_PROPERTY(QVariantList sourceUpdates READ sourceUpdates NOTIFY taskChanged)
    Q_PROPERTY(QString authenticationPrompt READ authenticationPrompt NOTIFY taskChanged)
    Q_PROPERTY(QString speed READ speed NOTIFY taskChanged)
    Q_PROPERTY(QString log READ log NOTIFY taskChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY stateChanged)
    Q_PROPERTY(QString errorDetail READ errorDetail NOTIFY stateChanged)
    Q_PROPERTY(QString errorCategory READ errorCategory NOTIFY stateChanged)
    Q_PROPERTY(QString taskName READ taskName NOTIFY taskChanged)
    Q_PROPERTY(QString taskKind READ taskKind NOTIFY taskChanged)
    Q_PROPERTY(QString taskSource READ taskSource NOTIFY taskChanged)
    Q_PROPERTY(double progress READ progress NOTIFY taskChanged)

public:
    explicit TransactionClient(QObject *parent = nullptr);
    ~TransactionClient() override;

    bool available() const { return m_available; }
    bool busy() const { return m_submitting || m_status == QStringLiteral("queued") || m_status == QStringLiteral("running"); }
    bool planning() const { return m_planning; }
    bool submitting() const { return m_submitting; }
    bool hasInstallPlan() const { return !m_installPlan.isEmpty(); }
    QVariantMap installPlan() const { return m_installPlan.toVariantMap(); }
    QString taskId() const { return m_taskId; }
    QString status() const { return m_status; }
    QString actionName() const { return m_actionName; }
    QString stage() const { return m_stage; }
    QVariantList sourceUpdates() const { return m_sourceUpdates; }
    QString authenticationPrompt() const { return m_authenticationPrompt; }
    QString speed() const { return m_speed; }
    QString log() const { return m_log; }
    QString errorMessage() const { return m_errorMessage; }
    QString errorDetail() const { return m_errorDetail; }
    QString errorCategory() const;
    QString taskName() const { return m_taskName; }
    QString taskKind() const { return m_taskKind; }
    QString taskSource() const { return m_taskSource; }
    double progress() const { return m_progress; }

    Q_INVOKABLE void reconnect();
    Q_INVOKABLE void planInstall(const QString &name, const QString &source,
                                 const QString &url = {});
    Q_INVOKABLE void applyInstallPlan();
    Q_INVOKABLE void clearInstallPlan();
    Q_INVOKABLE void removeApp(const QString &name, const QString &source);
    Q_INVOKABLE void updateApp(const QString &name, const QString &source);
    Q_INVOKABLE void updateAll();
    Q_INVOKABLE void clearError();

signals:
    void stateChanged();
    void planChanged();
    void taskChanged();
    void operationFinished(const QString &action, bool success);

private:
    enum class RequestKind { None, List, Plan, Submit, Get };

    struct PendingRequest {
        RequestKind kind = RequestKind::None;
        QJsonObject payload;
    };

    QString resolveSocketPath() const;
    void startUserService();
    void enqueue(RequestKind kind, const QJsonObject &payload);
    void startNext();
    void sendCurrent();
    void consumeSocketData();
    void handleResponse(RequestKind kind, const QJsonObject &response);
    void applyTask(const QJsonObject &task);
    void scheduleReconnect();
    void submit(const QString &kind, const QString &name,
                const QString &source, const QString &url = {});
    static bool terminalStatus(const QString &status);

    // Unix-domain socket (Linux, macOS) or token-authenticated loopback TCP (Windows).
    QLocalSocket m_local;
    QTcpSocket m_tcp;
    bool m_useTcp = false;
    bool m_daemonSpawned = false;
    bool m_systemdManaged = false;
    QString m_tcpToken;
    bool transportConnected() const;
    bool transportIdle() const;
    void transportAbort();
    void transportConnect();
    QString transportError() const;
    qint64 transportWrite(const QByteArray &data);
    QByteArray transportReadAll();
    void onTransportConnected();
    void onTransportDisconnected();
    void onTransportError();
    void spawnDaemon(bool fallback = false);
    QString tcpFilePath() const;
    QTimer m_pollTimer;
    QTimer m_reconnectTimer;
    QQueue<PendingRequest> m_queue;
    PendingRequest m_current;
    QByteArray m_buffer;
    QString m_socketPath;

    bool m_available = false;
    bool m_requestInFlight = false;
    bool m_planning = false;
    bool m_submitting = false;
    int m_reconnectAttempts = 0;

    QJsonObject m_installPlan;
    QString m_taskId;
    QString m_status;
    QString m_actionName;
    QString m_stage;
    QVariantList m_sourceUpdates;
    QString m_authenticationPrompt;
    QString m_speed;
    QString m_log;
    QString m_errorMessage;
    QString m_errorDetail;  // raw backend text, for the log only
    QString m_taskName;
    QString m_taskKind;
    QString m_taskSource;
    double m_progress = -1.0;
};
