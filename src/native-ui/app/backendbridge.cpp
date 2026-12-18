#include "backendbridge.h"
#include "backendlocator.h"
#include "friendlyerror.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QLocale>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QTimer>
#include <QUrl>
#include <cmath>

namespace {
constexpr qsizetype MaxTaskLog = 256 * 1024;
constexpr qsizetype MaxJsonLine = 16 * 1024 * 1024;

qint64 parseHumanSizeBytes(const QString &raw)
{
    static const QRegularExpression expr(
        QStringLiteral("^\\s*([0-9]+(?:\\.[0-9]+)?)\\s*([KMGTP]?i?B)\\s*$"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = expr.match(raw);
    if (!match.hasMatch())
        return 0;
    const double number = match.captured(1).toDouble();
    const QString unit = match.captured(2).toUpper();
    double multiplier = 1.0;
    if (unit == QLatin1String("KB") || unit == QLatin1String("KIB")) multiplier = 1024.0;
    else if (unit == QLatin1String("MB") || unit == QLatin1String("MIB")) multiplier = 1024.0 * 1024.0;
    else if (unit == QLatin1String("GB") || unit == QLatin1String("GIB")) multiplier = 1024.0 * 1024.0 * 1024.0;
    else if (unit == QLatin1String("TB") || unit == QLatin1String("TIB")) multiplier = 1024.0 * 1024.0 * 1024.0 * 1024.0;
    return static_cast<qint64>(std::llround(number * multiplier));
}

QVariantMap summarizeInstalledUsage(const QVariantList &apps)
{
    qint64 knownBytes = 0;
    int unknownCount = 0;
    QSet<QString> sources;
    for (const QVariant &entry : apps) {
        const QVariantMap app = entry.toMap();
        const QString source = app.value(QStringLiteral("primary_source"),
                                         app.value(QStringLiteral("source"))).toString().trimmed();
        if (!source.isEmpty())
            sources.insert(source);
        qint64 bytes = app.value(QStringLiteral("disk_size")).toLongLong();
        if (bytes <= 0)
            bytes = parseHumanSizeBytes(app.value(QStringLiteral("installed_size")).toString());
        if (bytes > 0)
            knownBytes += bytes;
        else
            ++unknownCount;
    }
    QVariantList sourceList;
    for (const QString &s : sources)
        sourceList.append(s);
    return {
        {QStringLiteral("schema"), QStringLiteral("org.meo.omnistore.installed-usage")},
        {QStringLiteral("version"), 1},
        {QStringLiteral("status"), QStringLiteral("success")},
        {QStringLiteral("applicationCount"), apps.size()},
        {QStringLiteral("knownSizeBytes"), knownBytes},
        {QStringLiteral("unknownSizeCount"), unknownCount},
        {QStringLiteral("sources"), sourceList},
    };
}

QString sourceOrNative(const QString &source)
{
    const QString normalized = source.trimmed();
    return normalized.isEmpty() ? QStringLiteral("Native") : normalized;
}

bool boundedWholeNumber(const QVariant &value, double maximum)
{
    const auto type = value.metaType().id();
    if (type != QMetaType::Double && type != QMetaType::LongLong &&
        type != QMetaType::ULongLong && type != QMetaType::Int && type != QMetaType::UInt)
        return false;
    const double number = value.toDouble();
    return std::isfinite(number) && number >= 0 && number <= maximum && std::floor(number) == number;
}
}

BackendBridge::BackendBridge(QObject *parent)
    : QObject(parent)
{
    resolveBackend();
    // Read-only views are refreshed periodically so a backend that was briefly
    // unavailable (starting up, package DB locked, bundle upgraded) recovers
    // without the user having to reopen the app.
    m_autoRefreshTimer.setInterval(5 * 60 * 1000);
    connect(&m_autoRefreshTimer, &QTimer::timeout, this, &BackendBridge::autoRefresh);
    m_autoRefreshTimer.start();
}

BackendBridge::~BackendBridge()
{
    if (!m_process)
        return;
    m_process->terminate();
    if (!m_process->waitForFinished(800)) {
        m_process->kill();
        m_process->waitForFinished(800);
    }
}

void BackendBridge::resolveBackend()
{
    const BackendCommand command = BackendLocator::locate();
    m_backendDescription = command.description;
    if (!command.valid()) {
        m_errorMessage = QStringLiteral(
            "OmniStore could not find its backend. Install the release backend or set OMNISTORE_BACKEND.");
        return;
    }
    m_backendProgram = command.program;
    m_backendPrefixArguments = command.prefixArguments;
    m_workingDirectory = command.workingDirectory;
}

void BackendBridge::enqueueRead(Operation operation, const QString &label,
                                const QStringList &arguments, int attempt)
{
    Request request{operation, label, arguments, false, attempt};
    if (m_process || !m_queue.isEmpty()) {
        for (Request &queued : m_queue) {
            if (queued.operation == operation) {
                queued = request;
                return;
            }
        }
        m_queue.enqueue(request);
        if (!m_process)
            startNextQueued();
        return;
    }
    startRequest(request);
}

void BackendBridge::startMutation(Operation operation, const QString &label,
                                  const QStringList &arguments)
{
    if (m_process) {
        m_errorMessage = tr("Finish or cancel the current operation before starting another package action.");
        emit stateChanged();
        return;
    }
    m_queue.clear();
    startRequest(Request{operation, label, arguments, true});
}

void BackendBridge::startRequest(const Request &request)
{
    if (m_backendProgram.isEmpty()) {
        if (m_errorMessage.isEmpty())
            m_errorMessage = tr("OmniStore backend is unavailable.");
        emit stateChanged();
        return;
    }

    m_current = request;
    m_busyAction = request.label;
    m_statusMessage = tr("Running %1…").arg(request.label);
    m_errorMessage.clear();
    m_stdoutBuffer.clear();
    m_stderrBuffer.clear();
    m_lastJson.clear();
    m_callbackError = false;
    if (request.mutating) {
        m_progress = -1.0;
        m_taskStage.clear();
        m_taskSpeed.clear();
        appendTaskLog(tr("Starting %1").arg(request.label));
    }

    auto *process = new QProcess(this);
    m_process = process;
    process->setProcessChannelMode(QProcess::SeparateChannels);
    if (!m_workingDirectory.isEmpty())
        process->setWorkingDirectory(m_workingDirectory);

    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("PYTHONUNBUFFERED"), QStringLiteral("1"));
    process->setProcessEnvironment(environment);

    connect(process, &QProcess::readyReadStandardOutput, this, &BackendBridge::consumeStdout);
    connect(process, &QProcess::readyReadStandardError, this, &BackendBridge::consumeStderr);
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (m_process != process || error != QProcess::FailedToStart)
            return;
        m_errorDetail = process->errorString();
        m_errorMessage = tr("The store service isn't running.");
        appendTaskLog(m_errorMessage);
        emit stateChanged();
        emit taskChanged();
        finishProcess(1, QProcess::CrashExit);
    });
    connect(process, &QProcess::finished, this, &BackendBridge::finishProcess);

    QStringList arguments = m_backendPrefixArguments;
    arguments.append(request.arguments);
    process->start(m_backendProgram, arguments);
    const int timeoutMs = request.operation == Operation::InstalledUsage
        ? 30000
        : (request.mutating ? 300000 : 90000);
    QTimer::singleShot(timeoutMs, process, [this, process, request] {
        if (m_process != process)
            return;
        m_errorMessage = request.operation == Operation::InstalledUsage
            ? tr("Installed app usage took too long to load.")
            : tr("%1 timed out.").arg(request.label);
        process->terminate();
        QTimer::singleShot(800, process, [process] {
            if (process->state() != QProcess::NotRunning)
                process->kill();
        });
    });
    emit stateChanged();
}

void BackendBridge::startNextQueued()
{
    if (m_process || m_queue.isEmpty())
        return;
    QTimer::singleShot(0, this, [this] {
        if (m_process || m_queue.isEmpty())
            return;
        startRequest(m_queue.dequeue());
    });
}

void BackendBridge::consumeStdout()
{
    if (!m_process)
        return;
    m_stdoutBuffer.append(m_process->readAllStandardOutput());
    while (true) {
        const qsizetype newline = m_stdoutBuffer.indexOf('\n');
        if (newline < 0)
            break;
        const QByteArray line = m_stdoutBuffer.left(newline);
        m_stdoutBuffer.remove(0, newline + 1);
        consumeLine(QString::fromUtf8(line).trimmed());
    }
    if (m_stdoutBuffer.size() > MaxJsonLine) {
        m_errorMessage = tr("Backend output exceeded the safe single-line JSON limit.");
        m_callbackError = true;
        m_stdoutBuffer.clear();
        emit stateChanged();
    }
}

void BackendBridge::consumeStderr()
{
    if (!m_process)
        return;
    m_stderrBuffer.append(m_process->readAllStandardError());
    while (true) {
        const qsizetype newline = m_stderrBuffer.indexOf('\n');
        if (newline < 0)
            break;
        const QByteArray line = m_stderrBuffer.left(newline);
        m_stderrBuffer.remove(0, newline + 1);
        const QString text = QString::fromUtf8(line).trimmed();
        if (!text.isEmpty())
            appendTaskLog(text);
    }
    if (m_stderrBuffer.size() > 64 * 1024)
        m_stderrBuffer = m_stderrBuffer.right(64 * 1024);
}

void BackendBridge::consumeLine(const QString &line)
{
    if (line.isEmpty())
        return;
    static const QString callbackPrefix = QStringLiteral("[CALLBACK] ");
    if (line.startsWith(callbackPrefix)) {
        consumeCallback(line.mid(callbackPrefix.size()).toUtf8());
        return;
    }

    const QByteArray utf8 = line.toUtf8();
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(utf8, &error);
    if (error.error == QJsonParseError::NoError && (document.isObject() || document.isArray())) {
        m_lastJson = utf8;
        return;
    }

    appendTaskLog(line);
}

void BackendBridge::consumeCallback(const QByteArray &json)
{
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        appendTaskLog(QString::fromUtf8(json));
        return;
    }

    const QJsonObject object = document.object();
    const QString type = object.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("progress")) {
        const QJsonValue value = object.value(QStringLiteral("progress"));
        bool ok = false;
        double progressValue = value.isDouble() ? value.toDouble()
                                                : value.toString().toDouble(&ok);
        if (value.isDouble() || ok) {
            if (progressValue > 1.0)
                progressValue /= 100.0;
            m_progress = qBound(0.0, progressValue, 1.0);
        }
    } else if (type == QStringLiteral("stage")) {
        m_taskStage = object.value(QStringLiteral("stage")).toString();
        appendTaskLog(m_taskStage);
    } else if (type == QStringLiteral("speed")) {
        m_taskSpeed = object.value(QStringLiteral("speed")).toString();
    } else {
        const QString message = object.value(QStringLiteral("message")).toString();
        if (!message.isEmpty())
            appendTaskLog(message);
        if (type == QStringLiteral("error")) {
            m_callbackError = true;
            if (!message.isEmpty()) {
                m_errorDetail = message;
                m_errorMessage = FriendlyError::message(message);
            }
        }
    }
    emit taskChanged();
    emit stateChanged();
}

void BackendBridge::appendTaskLog(const QString &line)
{
    if (line.trimmed().isEmpty())
        return;
    if (!m_taskLog.isEmpty())
        m_taskLog.append(QLatin1Char('\n'));
    m_taskLog.append(line.left(8192));
    if (m_taskLog.size() > MaxTaskLog)
        m_taskLog = m_taskLog.right(MaxTaskLog);
    emit taskChanged();
}

QVariant BackendBridge::payloadFromDocument(bool *ok)
{
    if (ok)
        *ok = false;
    if (m_lastJson.isEmpty())
        return {};

    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(m_lastJson, &error);
    if (error.error != QJsonParseError::NoError)
        return {};

    if (document.isArray()) {
        if (ok)
            *ok = true;
        return document.array().toVariantList();
    }

    const QJsonObject object = document.object();
    if (object.contains(QStringLiteral("status"))) {
        const QString status = object.value(QStringLiteral("status")).toString();
        if (status == QStringLiteral("error")) {
            m_errorDetail = object.value(QStringLiteral("message")).toString();
            if (m_errorDetail.isEmpty())
                m_errorDetail = object.value(QStringLiteral("error")).toString();
            m_errorMessage = m_errorDetail.isEmpty() ? tr("The backend reported an error.")
                                                     : FriendlyError::message(m_errorDetail);
            return {};
        }
        if (object.contains(QStringLiteral("response"))) {
            if (ok)
                *ok = true;
            return object.value(QStringLiteral("response")).toVariant();
        }
    }

    if (ok)
        *ok = true;
    return object.toVariantMap();
}

QVariantList BackendBridge::asList(const QVariant &value)
{
    return value.canConvert<QVariantList>() ? value.toList() : QVariantList{};
}

QVariantMap BackendBridge::asMap(const QVariant &value)
{
    return value.canConvert<QVariantMap>() ? value.toMap() : QVariantMap{};
}

void BackendBridge::applyResponse(Operation operation)
{
    bool ok = false;
    const QVariant payload = payloadFromDocument(&ok);
    if (!ok) {
        if (operation == Operation::InstalledUsage)
            m_errorMessage = tr("The installed usage information was not in the expected format.");
        return;
    }

    switch (operation) {
    case Operation::Recommendations: {
        const QVariantMap response = asMap(payload);
        m_featuredApps = response.value(QStringLiteral("featured")).toList();
        m_trendingApps = response.value(QStringLiteral("trending")).toList();
        m_forYouApps = response.value(QStringLiteral("for_you")).toList();
        break;
    }
    case Operation::Category:
        m_categoryResults = asList(payload);
        break;
    case Operation::Search:
        m_searchResults = asList(payload);
        break;
    case Operation::Installed:
        m_installedApps = asList(payload);
        m_installedUsage = summarizeInstalledUsage(m_installedApps);
        emit usageChanged();
        break;
    case Operation::InstalledUsage: {
        const QVariantMap snapshot = asMap(payload);
        if (snapshot.value(QStringLiteral("schema")).toString() == QStringLiteral("org.meo.omnistore.installed-usage") &&
            boundedWholeNumber(snapshot.value(QStringLiteral("version")), 1) &&
            snapshot.value(QStringLiteral("version")).toInt() == 1 &&
            snapshot.value(QStringLiteral("status")).toString() == QStringLiteral("success") &&
            boundedWholeNumber(snapshot.value(QStringLiteral("applicationCount")), 1000000) &&
            boundedWholeNumber(snapshot.value(QStringLiteral("knownSizeBytes")), 9007199254740991.0) &&
            boundedWholeNumber(snapshot.value(QStringLiteral("unknownSizeCount")), 1000000) &&
            snapshot.value(QStringLiteral("unknownSizeCount")).toLongLong() <= snapshot.value(QStringLiteral("applicationCount")).toLongLong() &&
            snapshot.value(QStringLiteral("sources")).metaType().id() == QMetaType::QVariantList) {
            m_installedUsage = snapshot;
        }
        break;
    }
    case Operation::Updates:
        m_updates = asList(payload);
        break;
    case Operation::Plugins:
        m_plugins = asList(payload);
        break;
    case Operation::Bottles:
        m_bottles = asMap(payload);
        break;
    case Operation::AppPrefs:
        m_appPreferences = asMap(payload);
        break;
    case Operation::SettingsSnapshot: {
        const QVariantMap snapshot = asMap(payload);
        m_plugins = asList(snapshot.value(QStringLiteral("plugins")));
        m_bottles = asMap(snapshot.value(QStringLiteral("bottles")));
        m_appPreferences = asMap(snapshot.value(QStringLiteral("appPreferences")));
        m_systemProfile = asMap(snapshot.value(QStringLiteral("system")));
        if (snapshot.contains(QStringLiteral("config"))) {
            m_config = asMap(snapshot.value(QStringLiteral("config")));
            emit configChanged();
        }
        emit pluginsChanged();
        emit bottlesChanged();
        emit preferencesChanged();
        break;
    }
    case Operation::Config:
        m_config = asMap(payload);
        break;
    case Operation::Storage:
        m_storageInfo = asMap(payload);
        break;
    case Operation::Details:
        m_selectedApp = asMap(payload);
        break;
    default:
        break;
    }
    emitDataChanged(operation);
}

void BackendBridge::emitDataChanged(Operation operation)
{
    switch (operation) {
    case Operation::Recommendations: emit recommendationsChanged(); break;
    case Operation::Search: emit searchChanged(); break;
    case Operation::Category: emit categoryChanged(); break;
    case Operation::Installed: emit installedChanged(); break;
    case Operation::InstalledUsage: emit usageChanged(); break;
    case Operation::Updates: emit updatesChanged(); break;
    case Operation::Plugins: emit pluginsChanged(); break;
    case Operation::Bottles: emit bottlesChanged(); break;
    case Operation::AppPrefs: emit preferencesChanged(); break;
    case Operation::SettingsSnapshot: break;  // emitted per list above
    case Operation::Config: emit configChanged(); break;
    case Operation::Storage: emit storageChanged(); break;
    case Operation::Details: emit selectedChanged(); break;
    default: break;
    }
    emit dataChanged();
}

void BackendBridge::finishProcess(int exitCode, QProcess::ExitStatus exitStatus)
{
    if (!m_process)
        return;

    consumeStdout();
    consumeStderr();
    if (!m_stdoutBuffer.trimmed().isEmpty())
        consumeLine(QString::fromUtf8(m_stdoutBuffer).trimmed());
    if (!m_stderrBuffer.trimmed().isEmpty())
        appendTaskLog(QString::fromUtf8(m_stderrBuffer).trimmed());
    m_stdoutBuffer.clear();
    m_stderrBuffer.clear();

    const Request finished = m_current;
    const bool processSucceeded = exitStatus == QProcess::NormalExit && exitCode == 0;
    if (!finished.mutating && processSucceeded)
        applyResponse(finished.operation);

    if (finished.mutating && processSucceeded && !m_lastJson.isEmpty())
        payloadFromDocument();

    bool success = processSucceeded && !m_callbackError && m_errorMessage.isEmpty();
    if (!processSucceeded && m_errorMessage.isEmpty()) {
        m_errorMessage = tr("The store service stopped unexpectedly.");
        // The reason stays in the log (errorDetail), not in the message.
        m_errorDetail = (exitStatus == QProcess::CrashExit ? tr("The backend process crashed.")
                                                           : tr("The backend exited with code %1.").arg(exitCode))
            + QLatin1Char(' ') + m_taskLog.section(QLatin1Char('\n'), -1).trimmed().left(300);
    }

    if (finished.mutating) {
        m_progress = success ? 1.0 : m_progress;
        m_statusMessage = success ? tr("%1 finished.").arg(finished.label)
                                  : tr("%1 failed.").arg(finished.label);
        appendTaskLog(m_statusMessage);
    } else {
        m_statusMessage = success ? tr("%1 is ready.").arg(finished.label)
                                  : tr("%1 could not be loaded.").arg(finished.label);
    }

    QProcess *process = m_process;
    m_process = nullptr;
    m_busyAction.clear();
    process->deleteLater();
    m_current = {};

    emit stateChanged();
    emit taskChanged();
    emit operationFinished(finished.label, success);

    if (!finished.mutating) {
        if (success) {
            m_offline = false;
            m_lastUpdated = QLocale().toString(QDateTime::currentDateTime(), QLocale::ShortFormat);
        } else {
            m_offline = FriendlyError::isNetwork(m_errorDetail);
        }
        emit stateChanged();
    }

    if (!success && !finished.mutating) {
        m_readFailedSinceRefresh = true;
        scheduleRetry(finished);
    } else if (success && !finished.mutating) {
        m_readFailedSinceRefresh = false;
    }

    if (success) {
        if (finished.operation == Operation::Install || finished.operation == Operation::Remove) {
            enqueueRead(Operation::Installed, tr("installed apps"),
                        {QStringLiteral("--list-installed"), QStringLiteral("--force-refresh"),
                         QStringLiteral("--json")});
            enqueueRead(Operation::Updates, tr("updates"),
                        {QStringLiteral("--check-updates"), QStringLiteral("--json")});
        } else if (finished.operation == Operation::Update || finished.operation == Operation::UpdateAll) {
            enqueueRead(Operation::Updates, tr("updates"),
                        {QStringLiteral("--check-updates"), QStringLiteral("--json")});
            enqueueRead(Operation::Installed, tr("installed apps"),
                        {QStringLiteral("--list-installed"), QStringLiteral("--json")});
        } else if (finished.operation == Operation::PluginToggle
                   || finished.operation == Operation::CatalogAdd) {
            loadSettingsSnapshot();
        } else if (finished.operation == Operation::AppPrefsSet) {
            enqueueRead(Operation::AppPrefs, tr("preferences"),
                        {QStringLiteral("--app-preferences")});
        } else if (finished.operation == Operation::ConfigSet) {
            loadConfig();
        } else if (finished.operation == Operation::BottleListed) {
            enqueueRead(Operation::Bottles, tr("Windows app containers"),
                        {QStringLiteral("--bottles-status"), QStringLiteral("--json")});
            enqueueRead(Operation::Installed, tr("installed apps"),
                        {QStringLiteral("--list-installed"), QStringLiteral("--force-refresh"),
                         QStringLiteral("--json")});
        }
    }
    startNextQueued();
}

void BackendBridge::scheduleRetry(const Request &failed)
{
    // Bounded exponential backoff: 2s, 6s, 18s. Usage export is expensive and
    // has its own timeout, so it is left to the periodic refresh.
    constexpr int MaxAttempts = 3;
    if (failed.attempt >= MaxAttempts || failed.operation == Operation::InstalledUsage ||
        failed.operation == Operation::None)
        return;
    int delay = 2000;
    for (int i = 0; i < failed.attempt; ++i)
        delay *= 3;
    QTimer::singleShot(delay, this, [this, failed] {
        // A newer request for the same view supersedes the retry.
        if (m_process && m_current.operation == failed.operation)
            return;
        for (const Request &queued : std::as_const(m_queue))
            if (queued.operation == failed.operation)
                return;
        if (m_backendProgram.isEmpty())
            resolveBackend();
        enqueueRead(failed.operation, failed.label, failed.arguments, failed.attempt + 1);
    });
}

void BackendBridge::autoRefresh()
{
    if (m_process || !m_queue.isEmpty())
        return;
    loadSettingsSnapshot();
    loadUpdates();
    if (m_readFailedSinceRefresh)
        loadConfig();
}

QString BackendBridge::operationName(Operation operation)
{
    switch (operation) {
    case Operation::Recommendations: return QStringLiteral("recommendations");
    case Operation::Search: return QStringLiteral("search");
    case Operation::Category: return QStringLiteral("category");
    case Operation::Installed: return QStringLiteral("installed");
    case Operation::InstalledUsage: return QStringLiteral("installed-usage");
    case Operation::Updates: return QStringLiteral("updates");
    case Operation::Plugins: return QStringLiteral("plugins");
    case Operation::Bottles: return QStringLiteral("bottles");
    case Operation::AppPrefs: return QStringLiteral("preferences");
    case Operation::SettingsSnapshot: return QStringLiteral("settings");
    case Operation::Config: return QStringLiteral("config");
    case Operation::Storage: return QStringLiteral("storage");
    case Operation::Details: return QStringLiteral("details");
    case Operation::Install: return QStringLiteral("install");
    case Operation::Remove: return QStringLiteral("remove");
    case Operation::Update: return QStringLiteral("update");
    case Operation::UpdateAll: return QStringLiteral("update-all");
    case Operation::Launch: return QStringLiteral("launch");
    case Operation::Locate: return QStringLiteral("locate");
    case Operation::PluginToggle: return QStringLiteral("plugin-toggle");
    case Operation::BottleListed: return QStringLiteral("bottle-listed");
    case Operation::AppPrefsSet: return QStringLiteral("preferences-set");
    case Operation::ConfigSet: return QStringLiteral("config-set");
    case Operation::CatalogAdd: return QStringLiteral("catalog-add");
    default: return QStringLiteral("idle");
    }
}

void BackendBridge::loadRecommendations()
{
    enqueueRead(Operation::Recommendations, tr("recommendations"),
                {QStringLiteral("--recommend"), QStringLiteral("--json")});
}

void BackendBridge::search(const QString &query)
{
    const QString normalized = query.trimmed();
    if (normalized.isEmpty()) {
        m_searchResults.clear();
        emit searchChanged();
        emit dataChanged();
        return;
    }
    enqueueRead(Operation::Search, tr("search"),
                {QStringLiteral("--search"), normalized, QStringLiteral("--json")});
}

void BackendBridge::browseCategory(const QString &category)
{
    m_categoryResults.clear();
    emit categoryChanged();
    emit dataChanged();
    enqueueRead(Operation::Category, tr("category"),
                {QStringLiteral("--search"), QStringLiteral("category:") + category.trimmed(),
                 QStringLiteral("--json")});
}

void BackendBridge::locateApp(const QString &name, const QString &source)
{
    startMutation(Operation::Locate, tr("open folder for %1").arg(name.trimmed()),
                  {QStringLiteral("--locate"), name.trimmed(), QStringLiteral("--source"),
                   sourceOrNative(source), QStringLiteral("--json")});
}

void BackendBridge::loadInstalled(bool forceRefresh)
{
    QStringList arguments{QStringLiteral("--list-installed"), QStringLiteral("--json")};
    if (forceRefresh)
        arguments.insert(1, QStringLiteral("--force-refresh"));
    enqueueRead(Operation::Installed, tr("installed apps"), arguments);
}

void BackendBridge::loadInstalledUsage()
{
    if (!m_installedApps.isEmpty() && m_installedUsage.isEmpty()) {
        m_installedUsage = summarizeInstalledUsage(m_installedApps);
        emit usageChanged();
        emit dataChanged();
    }
    enqueueRead(Operation::InstalledUsage, tr("installed app usage"),
                {QStringLiteral("--export-installed-usage")});
}

void BackendBridge::loadUpdates()
{
    enqueueRead(Operation::Updates, tr("updates"),
                {QStringLiteral("--check-updates"), QStringLiteral("--json")});
}

void BackendBridge::loadPlugins()
{
    enqueueRead(Operation::Plugins, tr("sources"),
                {QStringLiteral("--list-plugins"), QStringLiteral("--json")});
}

void BackendBridge::loadConfig()
{
    enqueueRead(Operation::Config, tr("settings"),
                {QStringLiteral("--get-config"), QStringLiteral("--json")});
}

void BackendBridge::saveConfigValue(const QString &section, const QString &key, const QVariant &value)
{
    const QString cleanSection = section.trimmed();
    const QString cleanKey = key.trimmed();
    if (cleanSection.isEmpty() || cleanKey.isEmpty())
        return;
    QVariantMap nextConfig = m_config;
    QVariantMap sectionMap = nextConfig.value(cleanSection).toMap();
    sectionMap.insert(cleanKey, value);
    nextConfig.insert(cleanSection, sectionMap);
    m_config = nextConfig;
    emit configChanged();
    emit dataChanged();

    const QByteArray payload = QJsonDocument::fromVariant(nextConfig).toJson(QJsonDocument::Compact);
    startMutation(Operation::ConfigSet, tr("save setting %1").arg(cleanKey),
                  {QStringLiteral("--set-config"), QString::fromUtf8(payload)});
}

void BackendBridge::loadStorageInfo()
{
    enqueueRead(Operation::Storage, tr("storage information"),
                {QStringLiteral("--storage-info"), QStringLiteral("--json")});
}

void BackendBridge::loadDetails(const QString &appId, const QString &source)
{
    const QString id = appId.trimmed();
    if (id.isEmpty())
        return;
    QStringList arguments{QStringLiteral("--details"), id};
    if (!source.trimmed().isEmpty())
        arguments.append({QStringLiteral("--source"), source.trimmed()});
    arguments.append(QStringLiteral("--json"));
    enqueueRead(Operation::Details, tr("app details"), arguments);
}

void BackendBridge::installApp(const QString &name, const QString &source, const QString &url)
{
    QStringList arguments{QStringLiteral("--install"), name.trimmed(),
                          QStringLiteral("--source"), sourceOrNative(source)};
    if (!url.trimmed().isEmpty())
        arguments.append({QStringLiteral("--url"), url.trimmed()});
    arguments.append(QStringLiteral("--json"));
    startMutation(Operation::Install, tr("install %1").arg(name.trimmed()), arguments);
}

void BackendBridge::removeApp(const QString &name, const QString &source)
{
    startMutation(Operation::Remove, tr("remove %1").arg(name.trimmed()),
                  {QStringLiteral("--remove"), name.trimmed(), QStringLiteral("--source"),
                   sourceOrNative(source), QStringLiteral("--json")});
}

void BackendBridge::updateApp(const QString &name, const QString &source)
{
    startMutation(Operation::Update, tr("update %1").arg(name.trimmed()),
                  {QStringLiteral("--update"), name.trimmed(), QStringLiteral("--source"),
                   sourceOrNative(source), QStringLiteral("--json")});
}

void BackendBridge::updateAll()
{
    startMutation(Operation::UpdateAll, tr("update all apps"),
                  {QStringLiteral("--update"), QStringLiteral("all"), QStringLiteral("--source"),
                   QStringLiteral("all"), QStringLiteral("--json")});
}

void BackendBridge::launchApp(const QString &name, const QString &source)
{
    startMutation(Operation::Launch, tr("launch %1").arg(name.trimmed()),
                  {QStringLiteral("--launch"), name.trimmed(), QStringLiteral("--source"),
                   sourceOrNative(source), QStringLiteral("--json")});
}

void BackendBridge::loadSettingsSnapshot()
{
    enqueueRead(Operation::SettingsSnapshot, tr("settings"),
                {QStringLiteral("--settings-snapshot"), QStringLiteral("--json")});
}

void BackendBridge::loadAppPreferences()
{
    enqueueRead(Operation::AppPrefs, tr("preferences"), {QStringLiteral("--app-preferences")});
}

void BackendBridge::setAppPreference(const QString &key, const QVariant &value)
{
    static const QStringList allowed{QStringLiteral("autoUpdate"), QStringLiteral("notifyUpdates"),
                                     QStringLiteral("cacheLimitMb")};
    if (!allowed.contains(key))
        return;
    QJsonObject change;
    change.insert(key, key == QLatin1String("cacheLimitMb") ? QJsonValue(value.toInt())
                                                           : QJsonValue(value.toBool()));
    startMutation(Operation::AppPrefsSet, tr("save preference"),
                  {QStringLiteral("--set-app-preferences"),
                   QString::fromUtf8(QJsonDocument(change).toJson(QJsonDocument::Compact))});
}

void BackendBridge::loadBottles()
{
    enqueueRead(Operation::Bottles, tr("Windows app containers"),
                {QStringLiteral("--bottles-status"), QStringLiteral("--json")});
}

void BackendBridge::addCatalog(const QString &url)
{
    startMutation(Operation::CatalogAdd, tr("add source list"),
                  {QStringLiteral("--add-catalog"), url.trimmed(), QStringLiteral("--json")});
}

void BackendBridge::setBottleListed(const QString &bottle, bool listed)
{
    const QString value = bottle.trimmed() + QLatin1Char('=')
        + (listed ? QStringLiteral("true") : QStringLiteral("false"));
    startMutation(Operation::BottleListed, tr("change %1").arg(bottle.trimmed()),
                  {QStringLiteral("--set-bottle-listed"), value, QStringLiteral("--json")});
}

void BackendBridge::setPluginEnabled(const QString &pluginId, bool enabled)
{
    const QString value = pluginId.trimmed() + QLatin1Char('=')
        + (enabled ? QStringLiteral("true") : QStringLiteral("false"));
    startMutation(Operation::PluginToggle, tr("change source %1").arg(pluginId.trimmed()),
                  {QStringLiteral("--set-plugin-enabled"), value, QStringLiteral("--json")});
}

void BackendBridge::cancelOperation()
{
    if (!m_process)
        return;
    m_queue.clear();
    m_callbackError = true;
    m_errorMessage = tr("Operation cancelled by the user.");
    appendTaskLog(m_errorMessage);
    QProcess *process = m_process;
    process->terminate();
    QTimer::singleShot(1200, process, [process] {
        if (process->state() != QProcess::NotRunning)
            process->kill();
    });
    emit stateChanged();
}

void BackendBridge::clearTaskLog()
{
    m_taskLog.clear();
    m_progress = -1.0;
    m_taskStage.clear();
    m_taskSpeed.clear();
    emit taskChanged();
}

void BackendBridge::startBackend()
{
    if (m_process)
        return;
    m_backendProgram.clear();
    m_backendPrefixArguments.clear();
    m_workingDirectory.clear();
    m_errorMessage.clear();
    resolveBackend();
    if (m_backendProgram.isEmpty()) {
        emit stateChanged();
        return;
    }
    m_statusMessage = tr("Starting the OmniStore backend…");
    emit stateChanged();
    loadRecommendations();
    loadInstalled(true);
    loadSettingsSnapshot();  // sources, Bottles, preferences and config in one start
    loadUpdates();
}

void BackendBridge::clearError()
{
    if (m_errorMessage.isEmpty())
        return;
    m_errorMessage.clear();
    emit stateChanged();
}

QString BackendBridge::resolveIconSource(const QString &rawIcon) const
{
    const QString trimmed = rawIcon.trimmed();
    if (trimmed.isEmpty())
        return {};
    if (trimmed.startsWith(QLatin1String("http://"))
        || trimmed.startsWith(QLatin1String("https://"))
        || trimmed.startsWith(QLatin1String("file://"))
        || trimmed.startsWith(QLatin1String("image://"))
        || trimmed.startsWith(QLatin1String("qrc:/"))) {
        return trimmed;
    }
    if (trimmed.startsWith(QLatin1Char('/'))) {
        return QFileInfo::exists(trimmed) ? QUrl::fromLocalFile(trimmed).toString() : QString{};
    }
    return QStringLiteral("image://theme/") + trimmed;
}
