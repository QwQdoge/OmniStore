#include "systembridge.h"
#include "backendlocator.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

namespace {
constexpr qsizetype MaxOutput = 8 * 1024 * 1024;
}

SystemBridge::SystemBridge(QObject *parent)
    : QObject(parent)
{
    resolveBackend();
}

SystemBridge::~SystemBridge()
{
    if (!m_process)
        return;
    m_process->terminate();
    if (!m_process->waitForFinished(800)) {
        m_process->kill();
        m_process->waitForFinished(800);
    }
}

void SystemBridge::resolveBackend()
{
    const BackendCommand command = BackendLocator::locate();
    if (command.valid()) {
        m_backendProgram = command.program;
        m_backendPrefixArguments = command.prefixArguments;
        m_workingDirectory = command.workingDirectory;
        return;
    }
    m_errorMessage = tr("OmniStore backend is unavailable.");
}

bool SystemBridge::validPlanHash(const QString &hash)
{
    static const QRegularExpression expression(QStringLiteral("^[0-9a-f]{64}$"));
    return expression.match(hash.trimmed()).hasMatch();
}

void SystemBridge::enqueue(const Request &request)
{
    if (request.mutating) {
        if (m_process) {
            m_errorMessage = tr("Finish the current system action before changing the update channel.");
            emit stateChanged();
            return;
        }
        m_queue.clear();
        start(request);
        return;
    }

    if (m_process) {
        for (const Request &queued : std::as_const(m_queue)) {
            if (queued.action == request.action)
                return;
        }
        m_queue.enqueue(request);
        return;
    }
    start(request);
}

void SystemBridge::start(const Request &request)
{
    if (m_backendProgram.isEmpty()) {
        if (m_errorMessage.isEmpty())
            m_errorMessage = tr("OmniStore backend is unavailable.");
        emit stateChanged();
        return;
    }

    m_current = request;
    m_statusMessage = request.status;
    m_errorMessage.clear();
    m_stdout.clear();
    m_stderr.clear();

    auto *process = new QProcess(this);
    m_process = process;
    process->setProcessChannelMode(QProcess::SeparateChannels);
    if (!m_workingDirectory.isEmpty())
        process->setWorkingDirectory(m_workingDirectory);
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("PYTHONUNBUFFERED"), QStringLiteral("1"));
    process->setProcessEnvironment(environment);

    connect(process, &QProcess::readyReadStandardOutput, this, &SystemBridge::readOutput);
    connect(process, &QProcess::readyReadStandardError, this, [this] {
        if (!m_process)
            return;
        m_stderr.append(m_process->readAllStandardError());
        if (m_stderr.size() > MaxOutput)
            m_stderr = m_stderr.right(MaxOutput);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (m_process != process || error != QProcess::FailedToStart)
            return;
        m_errorMessage = tr("System backend could not start: %1").arg(process->errorString());
        m_statusMessage = tr("System status action failed.");
        m_process = nullptr;
        m_current = {};
        process->deleteLater();
        emit stateChanged();
        startNext();
    });
    connect(process, &QProcess::finished, this, &SystemBridge::finish);

    QStringList arguments = m_backendPrefixArguments;
    arguments.append(request.arguments);
    process->start(m_backendProgram, arguments);
    const int timeoutMs = request.mutating ? 180000 : 60000;
    QTimer::singleShot(timeoutMs, process, [this, process, request] {
        if (m_process != process)
            return;
        m_errorMessage = tr("%1 timed out.").arg(request.status);
        process->terminate();
        QTimer::singleShot(800, process, [process] {
            if (process->state() != QProcess::NotRunning)
                process->kill();
        });
    });
    emit stateChanged();
}

void SystemBridge::startNext()
{
    if (m_process || m_queue.isEmpty())
        return;
    const Request request = m_queue.dequeue();
    start(request);
}

void SystemBridge::readOutput()
{
    if (!m_process)
        return;
    m_stdout.append(m_process->readAllStandardOutput());
    if (m_stdout.size() > MaxOutput) {
        m_errorMessage = tr("System status response exceeded the safe output limit.");
        m_stdout = m_stdout.right(MaxOutput);
        emit stateChanged();
    }
}

QVariantMap SystemBridge::lastJsonObject() const
{
    QVariantMap result;
    for (const QByteArray &raw : m_stdout.split('\n')) {
        const QByteArray line = raw.trimmed();
        if (line.isEmpty() || line.startsWith("[CALLBACK]"))
            continue;
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(line, &error);
        if (error.error == QJsonParseError::NoError && document.isObject())
            result = document.object().toVariantMap();
    }
    return result;
}

void SystemBridge::apply(Action action, const QVariantMap &payload)
{
    switch (action) {
    case Action::ChannelStatus:
    case Action::SwitchBeta:
        m_channelState = payload;
        if (payload.value(QStringLiteral("status")).toString() == QStringLiteral("success"))
            m_stablePreview.clear();
        break;
    case Action::SwitchStable:
        if (payload.value(QStringLiteral("status")).toString() == QStringLiteral("confirmation_required"))
            m_stablePreview = payload;
        else {
            m_channelState = payload;
            m_stablePreview.clear();
        }
        break;
    case Action::ConfirmStable:
        m_channelState = payload;
        m_stablePreview.clear();
        break;
    case Action::UpdateState:
        m_updateState = payload;
        break;
    case Action::UpdatePlan:
        m_updatePlan = payload;
        break;
    case Action::Environment:
        m_environmentState = payload;
        break;
    case Action::Bootstrap:
    case Action::None:
        break;
    }
    emit dataChanged();
}

void SystemBridge::finish(int exitCode, QProcess::ExitStatus exitStatus)
{
    if (!m_process)
        return;
    readOutput();
    m_stderr.append(m_process->readAllStandardError());

    const Request finished = m_current;
    const QVariantMap payload = lastJsonObject();
    bool success = exitStatus == QProcess::NormalExit && exitCode == 0 && !payload.isEmpty();
    const QString payloadStatus = payload.value(QStringLiteral("status")).toString();
    if (payloadStatus == QStringLiteral("error"))
        success = false;

    if (success)
        apply(finished.action, payload);
    else if (m_errorMessage.isEmpty()) {
        QString detail = payload.value(QStringLiteral("error")).toString();
        if (detail.isEmpty())
            detail = QString::fromUtf8(m_stderr).trimmed();
        if (detail.size() > 1000)
            detail = detail.right(1000);
        m_errorMessage = detail.isEmpty()
            ? tr("The system status operation failed.") : detail;
    }

    m_statusMessage = success ? tr("System status is up to date.")
                              : tr("System status action failed.");
    QProcess *process = m_process;
    m_process = nullptr;
    m_current = {};
    process->deleteLater();
    emit stateChanged();

    if (success && finished.action == Action::Bootstrap)
        refreshEnvironment();
    if (success && (finished.action == Action::SwitchBeta
                    || finished.action == Action::ConfirmStable)) {
        refreshChannel();
        refreshUpdateState();
    }
    startNext();
}

void SystemBridge::refreshAll()
{
    refreshChannel();
    refreshUpdateState();
    refreshUpdatePlan();
    refreshEnvironment();
}

void SystemBridge::refreshChannel()
{
    enqueue({Action::ChannelStatus,
             {QStringLiteral("--meo-channel"), QStringLiteral("status"), QStringLiteral("--json")},
             tr("Reading Meo update channel…"), false});
}

void SystemBridge::refreshUpdateState()
{
    enqueue({Action::UpdateState,
             {QStringLiteral("--update-status"), QStringLiteral("--json")},
             tr("Reading update state…"), false});
}

void SystemBridge::refreshUpdatePlan()
{
    enqueue({Action::UpdatePlan,
             {QStringLiteral("--update-plan"), QStringLiteral("--json")},
             tr("Checking unified update plan…"), false});
}

void SystemBridge::refreshEnvironment()
{
    enqueue({Action::Environment,
             {QStringLiteral("--check-env"), QStringLiteral("--json")},
             tr("Checking OmniStore environment…"), false});
}

void SystemBridge::bootstrapEnvironment()
{
    enqueue({Action::Bootstrap,
             {QStringLiteral("--bootstrap"), QStringLiteral("--json")},
             tr("Preparing OmniStore environment…"), true});
}

void SystemBridge::switchBeta()
{
    enqueue({Action::SwitchBeta,
             {QStringLiteral("--meo-channel"), QStringLiteral("beta"), QStringLiteral("--json")},
             tr("Switching to Meo Beta…"), true});
}

void SystemBridge::switchStable()
{
    enqueue({Action::SwitchStable,
             {QStringLiteral("--meo-channel"), QStringLiteral("stable"), QStringLiteral("--json")},
             tr("Preparing Meo Stable…"), true});
}

void SystemBridge::confirmStable(const QString &planHash)
{
    const QString normalized = planHash.trimmed();
    if (!validPlanHash(normalized)) {
        m_errorMessage = tr("The Stable rollback preview has an invalid plan hash. Refresh and review it again.");
        emit stateChanged();
        return;
    }
    enqueue({Action::ConfirmStable,
             {QStringLiteral("--meo-channel"), QStringLiteral("stable"),
              QStringLiteral("--confirm-meo-stable-downgrades"),
              QStringLiteral("--meo-stable-plan-hash"), normalized,
              QStringLiteral("--json")},
             tr("Applying the reviewed Stable rollback plan…"), true});
}

void SystemBridge::clearStablePreview()
{
    if (m_stablePreview.isEmpty())
        return;
    m_stablePreview.clear();
    emit dataChanged();
}

void SystemBridge::clearError()
{
    if (m_errorMessage.isEmpty())
        return;
    m_errorMessage.clear();
    emit stateChanged();
}


bool SystemBridge::taskNotifications() const
{
    QSettings settings(QStringLiteral("MeoArch"), QStringLiteral("OmniStore"));
    return settings.value(QStringLiteral("notifications/taskcompletion"), true).toBool();
}

void SystemBridge::setTaskNotifications(bool enabled)
{
    if (taskNotifications() == enabled)
        return;
    QSettings settings(QStringLiteral("MeoArch"), QStringLiteral("OmniStore"));
    settings.setValue(QStringLiteral("notifications/taskcompletion"), enabled);
    emit taskNotificationsChanged();
}

bool SystemBridge::canOpenMeoSettings() const
{
    return !QStandardPaths::findExecutable(QStringLiteral("meo-settings")).isEmpty();
}

bool SystemBridge::notify(const QString &title, const QString &body)
{
    if (title.trimmed().isEmpty())
        return false;
    const QString shortTitle = title.left(120);
    const QString shortBody = body.left(300);
#if defined(Q_OS_MACOS)
    // Text travels as arguments, never spliced into the script.
    const QString osascript = QStandardPaths::findExecutable(QStringLiteral("osascript"));
    if (osascript.isEmpty())
        return false;
    return QProcess::startDetached(osascript, {
        QStringLiteral("-e"), QStringLiteral("on run argv"),
        QStringLiteral("-e"), QStringLiteral("display notification (item 2 of argv) with title \"OmniStore\" subtitle (item 1 of argv)"),
        QStringLiteral("-e"), QStringLiteral("end run"),
        shortTitle, shortBody});
#elif defined(Q_OS_WIN)
    const QString powershell = QStandardPaths::findExecutable(QStringLiteral("powershell"));
    if (powershell.isEmpty())
        return false;
    // Title and body are passed through the environment and XML-escaped by PowerShell.
    const QString script = QStringLiteral(
        "[Windows.UI.Notifications.ToastNotificationManager, Windows.UI.Notifications, ContentType = WindowsRuntime] | Out-Null;"
        "$x = [Windows.UI.Notifications.ToastNotificationManager]::GetTemplateContent([Windows.UI.Notifications.ToastTemplateType]::ToastText02);"
        "$n = $x.GetElementsByTagName('text');"
        "$n.Item(0).AppendChild($x.CreateTextNode($env:OMNISTORE_NOTIFY_TITLE)) | Out-Null;"
        "$n.Item(1).AppendChild($x.CreateTextNode($env:OMNISTORE_NOTIFY_BODY)) | Out-Null;"
        "[Windows.UI.Notifications.ToastNotificationManager]::CreateToastNotifier('OmniStore').Show([Windows.UI.Notifications.ToastNotification]::new($x))");
    QProcess process;
    process.setProgram(powershell);
    process.setArguments({QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
                          QStringLiteral("-Command"), script});
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("OMNISTORE_NOTIFY_TITLE"), shortTitle);
    environment.insert(QStringLiteral("OMNISTORE_NOTIFY_BODY"), shortBody);
    process.setProcessEnvironment(environment);
    return process.startDetached();
#else
    const QString program = QStandardPaths::findExecutable(QStringLiteral("notify-send"));
    if (program.isEmpty())
        return false;
    return QProcess::startDetached(program, {
        QStringLiteral("--app-name=OmniStore"),
        QStringLiteral("--icon=org.meo.OmniStore"),
        QStringLiteral("--hint=string:desktop-entry:org.meo.OmniStore"),
        QStringLiteral("--"), shortTitle, shortBody});
#endif
}

bool SystemBridge::openMeoSettings(const QString &route)
{
    static const QRegularExpression valid(QStringLiteral("^[a-z][a-z0-9-]{0,40}$"));
    const QString program = QStandardPaths::findExecutable(QStringLiteral("meo-settings"));
    if (program.isEmpty() || !valid.match(route).hasMatch())
        return false;
    return QProcess::startDetached(program, {QStringLiteral("--route"), route});
}

bool SystemBridge::openAppInMeoSettings(const QString &appId, const QString &appName, const QString &section)
{
    const QString program = QStandardPaths::findExecutable(QStringLiteral("meo-settings"));
    const QString cleanId = appId.trimmed();
    const QString cleanName = appName.trimmed();
    if (program.isEmpty() || (cleanId.isEmpty() && cleanName.isEmpty()))
        return false;
    QUrl deepLink;
    deepLink.setScheme(QStringLiteral("meosettings"));
    deepLink.setHost(QStringLiteral("applications"));
    QUrlQuery query;
    if (!cleanId.isEmpty())
        query.addQueryItem(QStringLiteral("appId"), cleanId);
    if (!cleanName.isEmpty())
        query.addQueryItem(QStringLiteral("appName"), cleanName);
    const QString cleanSection = (section == QLatin1String("config") || section == QLatin1String("settings"))
        ? QStringLiteral("config") : QStringLiteral("info");
    query.addQueryItem(QStringLiteral("section"), cleanSection);
    deepLink.setQuery(query);
    return QProcess::startDetached(program, {deepLink.toString()});
}
