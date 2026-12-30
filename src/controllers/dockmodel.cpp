// SPDX-License-Identifier: BSD-3-Clause
// Copyright 2026 Nitrux Latinoamericana S.C. <hello@nxos.org>

#include "dockmodel.h"

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <utility>

#include <QDir>
#include <QDirIterator>
#include <QDBusConnection>
#include <QFileDevice>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>

namespace
{
constexpr qsizetype kMaximumCompositorOutputSize = 8 * 1024 * 1024;
constexpr qsizetype kMaximumEventBufferSize = 256 * 1024;
constexpr qsizetype kMaximumEventLineSize = 64 * 1024;
constexpr qint64 kMaximumIconFileSize = 16 * 1024 * 1024;
constexpr int kMaximumIconDimension = 4096;
constexpr qint64 kMaximumIconPixelCount = 16 * 1024 * 1024;
constexpr int kCompositorCommandTimeout = 5000;

constexpr auto kDefaultPinnedApplications = std::to_array<const char *>({
    "org.kde.index",
    "org.kde.fiery",
    "org.kde.vvave",
    "org.kde.pix",
    "org.kde.nota",
    "org.kde.station"
});

QString trustedSystemExecutable(const QString &executable)
{
    const QString path = QStandardPaths::findExecutable(
        executable,
        {QStringLiteral("/usr/bin"), QStringLiteral("/bin")});
    if (path.isEmpty())
        return {};

    const QFileInfo info(path);
    const QFileDevice::Permissions unsafePermissions =
        QFileDevice::WriteGroup | QFileDevice::WriteOther;
    if (!info.isFile() || !info.isExecutable() || info.ownerId() != 0
        || (info.permissions() & unsafePermissions))
    {
        return {};
    }

    return info.canonicalFilePath();
}

QString hyprlandEventSocketPath()
{
    const QString signature =
        QString::fromLocal8Bit(qgetenv("HYPRLAND_INSTANCE_SIGNATURE")).trimmed();
    if (signature.isEmpty())
        return {};

    QString runtimeDirectory =
        QString::fromLocal8Bit(qgetenv("XDG_RUNTIME_DIR")).trimmed();
    if (runtimeDirectory.isEmpty())
        runtimeDirectory = QStringLiteral("/tmp");

    return QStringLiteral("%1/hypr/%2/.socket2.sock")
        .arg(runtimeDirectory, signature);
}
}

DockModel::DockModel(QObject *parent)
    : QAbstractListModel(parent)
{
    m_hyprctlProgram = trustedSystemExecutable(QStringLiteral("hyprctl"));
    m_terminalProgram = trustedSystemExecutable(QStringLiteral("xdg-terminal-exec"));

    initializeSettings();
    discoverDesktopEntries();

    // Waydroid can create the launcher and its PNG in either order after login.
    auto *waydroidWatcher = new QFileSystemWatcher(this);
    auto *waydroidReload = new QTimer(this);
    waydroidReload->setSingleShot(true);
    waydroidReload->setInterval(250);
    const auto waydroidFiles = [waydroidWatcher]() {
        const QString apps = QStandardPaths::writableLocation(QStandardPaths::ApplicationsLocation);
        const QString icons = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
            + QStringLiteral("/waydroid/data/icons");
        QStringList paths;
        for (QString path : {apps, icons})
        {
            // Watch the nearest existing parent until the first install creates the directory.
            while (!path.isEmpty() && !QFileInfo(path).isDir())
                path = QFileInfo(path).absolutePath();
            if (!path.isEmpty() && !QDir(path).isRoot() && !paths.contains(path))
                paths.append(path);
        }
        for (const auto &path : waydroidWatcher->directories())
            if (!paths.contains(path))
                waydroidWatcher->removePath(path);
        for (const auto &path : std::as_const(paths))
            if (!waydroidWatcher->directories().contains(path))
                waydroidWatcher->addPath(path);

        return QDir(apps).entryList({QStringLiteral("waydroid.*.desktop")}, QDir::Files)
            + QDir(icons).entryList({QStringLiteral("*.png")}, QDir::Files);
    };
    connect(waydroidWatcher, &QFileSystemWatcher::directoryChanged, waydroidReload,
            [waydroidReload] { waydroidReload->start(); });
    connect(waydroidReload, &QTimer::timeout, this, [this, waydroidFiles, previous = waydroidFiles()]() mutable {
        const auto current = waydroidFiles();
        if (current == previous)
            return;
        previous = current;
        m_desktopEntries.clear();
        m_desktopAliases.clear();
        m_desktopIconAliases.clear();
        discoverDesktopEntries();
        rebuild(m_lastClients);
    });

    QDBusConnection::sessionBus().connect(
        QString(),
        QString(),
        QStringLiteral("com.canonical.Unity.LauncherEntry"),
        QStringLiteral("Update"),
        this,
        SLOT(updateLauncherEntry(QString,QVariantMap)));

    const auto configureCompositorProcess =
        [this](QProcess *process, QByteArray *output, QTimer *timeoutTimer) {
            process->setProcessChannelMode(QProcess::SeparateChannels);
            timeoutTimer->setSingleShot(true);
            timeoutTimer->setInterval(kCompositorCommandTimeout);
            connect(timeoutTimer, &QTimer::timeout, process, [process]() {
                if (process->state() != QProcess::NotRunning)
                    process->kill();
            });
            connect(process,
                    &QProcess::readyReadStandardOutput,
                    this,
                    [this, process, output]() {
                        collectProcessOutput(process, output);
                    });
            connect(process,
                    &QProcess::readyReadStandardError,
                    this,
                    [process]() {
                        process->readAllStandardError();
                    });
            connect(process,
                    qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
                    timeoutTimer,
                    [timeoutTimer](int, QProcess::ExitStatus) {
                        timeoutTimer->stop();
                    });
        };
    configureCompositorProcess(
        &m_clientsProcess, &m_clientsOutput, &m_clientsTimeoutTimer);
    configureCompositorProcess(
        &m_monitorsProcess, &m_monitorsOutput, &m_monitorsTimeoutTimer);
    configureCompositorProcess(
        &m_activeWindowProcess, &m_activeWindowOutput, &m_activeWindowTimeoutTimer);

    connect(&m_clientsProcess,
            qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this,
            &DockModel::applyClientReply);
    connect(&m_monitorsProcess,
            qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this,
            &DockModel::applyMonitorReply);
    connect(&m_activeWindowProcess,
            qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this,
            &DockModel::applyActiveWindowReply);

    const auto connectFailedStart =
        [this](QProcess *process, QTimer *timeoutTimer, auto handler) {
            connect(process,
                    &QProcess::errorOccurred,
                    this,
                    [this, timeoutTimer, handler](QProcess::ProcessError error) {
                        if (error != QProcess::FailedToStart)
                            return;
                        timeoutTimer->stop();
                        (this->*handler)(-1, QProcess::CrashExit);
                    });
        };
    connectFailedStart(
        &m_clientsProcess, &m_clientsTimeoutTimer, &DockModel::applyClientReply);
    connectFailedStart(
        &m_monitorsProcess, &m_monitorsTimeoutTimer, &DockModel::applyMonitorReply);
    connectFailedStart(&m_activeWindowProcess,
                       &m_activeWindowTimeoutTimer,
                       &DockModel::applyActiveWindowReply);

    m_eventRefreshTimer.setSingleShot(true);
    m_eventRefreshTimer.setInterval(40);
    m_eventRefreshTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_eventRefreshTimer, &QTimer::timeout, this, &DockModel::refresh);

    m_eventReconnectTimer.setSingleShot(true);
    m_eventReconnectTimer.setInterval(2000);
    connect(&m_eventReconnectTimer,
            &QTimer::timeout,
            this,
            &DockModel::connectEventSocket);

    connect(&m_eventSocket, &QLocalSocket::readyRead, this, &DockModel::readEventSocket);
    connect(&m_eventSocket, &QLocalSocket::connected, &m_eventReconnectTimer, &QTimer::stop);
    connect(&m_eventSocket, &QLocalSocket::disconnected, this, [this]() {
        m_eventBuffer.clear();
        scheduleEventSocketReconnect();
    });
    connect(&m_eventSocket,
            &QLocalSocket::errorOccurred,
            this,
            [this](QLocalSocket::LocalSocketError) {
                scheduleEventSocketReconnect();
            });

    m_refreshTimer.setInterval(10000);
    m_refreshTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_refreshTimer, &QTimer::timeout, this, &DockModel::refresh);
    m_refreshTimer.start();

    rebuild({});
    refresh();
    connectEventSocket();
}

int DockModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_entries.size();
}

QVariant DockModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size())
        return {};

    const DockEntry &entry = m_entries.at(index.row());
    switch (role)
    {
        case AppIdRole:
            return entry.appId;
        case NameRole:
            return entry.name;
        case IconRole:
            return entry.icon;
        case WindowAddressesRole:
        {
            QStringList addresses;
            for (const auto &window : entry.windows)
                addresses.append(window.address);
            return addresses.join(QLatin1Char(','));
        }
        case RunningRole:
            return !entry.windows.isEmpty();
        case ActiveRole:
            return entry.active;
        case PinnedRole:
            return entry.pinned;
        case WindowCountRole:
            return entry.windows.size();
        case LaunchableRole:
            return !entry.executable.isEmpty();
        case ActiveWindowIndexRole:
            for (qsizetype windowIndex = 0; windowIndex < entry.windows.size(); ++windowIndex)
            {
                if (entry.windows.at(windowIndex).active)
                    return static_cast<int>(windowIndex);
            }
            return -1;
        case FloatingRole:
            for (const DockEntry::Window &window : entry.windows)
            {
                if (window.active)
                    return window.floating;
            }
            return entry.windows.isEmpty() ? false : entry.windows.first().floating;
        case MessageCountRole:
            return m_messageCounts.value(entry.appId, 0);
        case LaunchingRole:
            return m_launchingAppIds.contains(entry.appId);
        case RemovingRole:
            return m_removingAppIds.contains(entry.appId);
        case SeparatorRole:
            return !entry.pinned && index.row() > 0 && m_entries.at(index.row() - 1).pinned;
        default:
            return {};
    }
}

QHash<int, QByteArray> DockModel::roleNames() const
{
    return {
        {AppIdRole, "appId"},
        {NameRole, "name"},
        {IconRole, "iconName"},
        {RunningRole, "running"},
        {ActiveRole, "active"},
        {PinnedRole, "pinned"},
        {WindowCountRole, "windowCount"},
        {LaunchableRole, "launchable"},
        {ActiveWindowIndexRole, "activeWindowIndex"},
        {FloatingRole, "floating"},
        {MessageCountRole, "messageCount"},
        {LaunchingRole, "launching"},
        {SeparatorRole, "separatorBefore"},
        {RemovingRole, "removing"},
        {WindowAddressesRole, "windowAddresses"}
    };
}

int DockModel::dockWidth() const
{
    return m_dockWidth;
}

int DockModel::dockHeight() const
{
    return m_dockHeight;
}

int DockModel::iconSize() const
{
    return m_iconSize;
}

int DockModel::edgeMargin() const
{
    return m_edgeMargin;
}

QString DockModel::screenPlacement() const
{
    return m_screenPlacement;
}

QString DockModel::configFile() const
{
    return m_configFile;
}

bool DockModel::autoHide() const
{
    return m_autoHide;
}

int DockModel::autoHideDelay() const
{
    return m_autoHideDelay;
}

int DockModel::launcherHoldDelay() const
{
    return m_launcherHoldDelay;
}

int DockModel::launcherModeDuration() const
{
    return m_launcherModeDuration;
}

bool DockModel::launcherShortcutsEnabled() const
{
    return m_launcherShortcutsEnabled;
}

bool DockModel::showAboveFullscreen() const
{
    return m_showAboveFullscreen;
}

bool DockModel::fullscreenActive() const
{
    return m_fullscreenActive;
}

bool DockModel::fullscreenActiveOnScreen(const QString &screenName) const
{
    if (!m_fullscreenActive)
        return false;

    const QString trimmedName = screenName.trimmed();
    if (trimmedName.isEmpty() || m_monitorNames.isEmpty())
        return true;

    for (int monitorId : m_fullscreenMonitorIds)
    {
        if (m_monitorNames.value(monitorId) == trimmedName)
            return true;
    }
    return false;
}

bool DockModel::tilingEnabled() const
{
    return m_tilingEnabled;
}

bool DockModel::compositorAvailable() const
{
    return m_compositorAvailable;
}

void DockModel::trigger(int row)
{
    if (row < 0 || row >= m_entries.size())
        return;

    const DockEntry entry = m_entries.at(row);
    if (!entry.windows.isEmpty())
    {
        int windowIndex = 0;
        if (entry.windows.size() > 1)
        {
            const int storedIndex = m_cycleIndices.value(entry.appId, -1);
            if (storedIndex >= 0)
            {
                windowIndex = storedIndex % entry.windows.size();
            }
            else
            {
                for (qsizetype index = 0; index < entry.windows.size(); ++index)
                {
                    if (entry.windows.at(index).active)
                    {
                        windowIndex = (index + 1) % entry.windows.size();
                        break;
                    }
                }
            }
            m_cycleIndices.insert(entry.appId, (windowIndex + 1) % entry.windows.size());
        }
        activateWindow(entry.windows.at(windowIndex).address);
        return;
    }

    if (!launch(entry))
        emit launchFailed(entry.name);
}

void DockModel::launchNew(int row)
{
    if (row < 0 || row >= m_entries.size())
        return;

    const DockEntry entry = m_entries.at(row);
    if (!launch(entry))
        emit launchFailed(entry.name);
}

void DockModel::launchPinnedNew(int row)
{
    if (row < 0 || row >= m_entries.size() || !m_entries.at(row).pinned)
        return;

    launchNew(row);
}

void DockModel::closeWindows(int row)
{
    if (row < 0 || row >= m_entries.size())
        return;

    const QList<DockEntry::Window> windows = m_entries.at(row).windows;
    static const QRegularExpression addressPattern(
        QStringLiteral("^0x[0-9a-fA-F]+\\z"));
    for (const DockEntry::Window &window : windows)
    {
        const QString address = window.address.trimmed();
        if (!addressPattern.match(address).hasMatch())
            continue;
        if (m_hyprctlProgram.isEmpty())
            continue;

        auto *closeProcess = new QProcess(this);
        closeProcess->setProgram(m_hyprctlProgram);
        closeProcess->setArguments(
            {QStringLiteral("dispatch"),
             QStringLiteral("hl.dsp.window.close({ window = 'address:%1' })")
                 .arg(address)});
        closeProcess->setProcessChannelMode(QProcess::MergedChannels);
        connect(closeProcess,
                &QProcess::readyReadStandardOutput,
                closeProcess,
                [closeProcess]() {
                    closeProcess->readAllStandardOutput();
                });
        connect(closeProcess,
                qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
                closeProcess,
                &QObject::deleteLater);
        connect(closeProcess,
                &QProcess::errorOccurred,
                closeProcess,
                [closeProcess](QProcess::ProcessError) {
                    if (closeProcess->state() == QProcess::NotRunning)
                        closeProcess->deleteLater();
                });
        closeProcess->start(QIODevice::ReadOnly);
        QTimer::singleShot(kCompositorCommandTimeout, closeProcess, [closeProcess]() {
            if (closeProcess->state() != QProcess::NotRunning)
                closeProcess->kill();
        });
    }

    QTimer::singleShot(300, this, &DockModel::refresh);
}

void DockModel::toggleFloating(int row)
{
    reloadTilingSetting();
    if (!m_tilingEnabled)
        return;

    if (row < 0 || row >= m_entries.size() || m_hyprctlProgram.isEmpty())
        return;

    const DockEntry &entry = m_entries.at(row);
    if (entry.windows.isEmpty())
        return;

    const DockEntry::Window *target = nullptr;
    for (const DockEntry::Window &window : entry.windows)
    {
        if (window.active)
        {
            target = &window;
            break;
        }
    }
    if (!target)
        target = &entry.windows.first();

    static const QRegularExpression addressPattern(
        QStringLiteral("^0x[0-9a-fA-F]+\\z"));
    if (!addressPattern.match(target->address).hasMatch())
        return;

    auto *process = new QProcess(this);
    process->setProgram(m_hyprctlProgram);
    process->setArguments(
        {QStringLiteral("dispatch"),
         QStringLiteral("hl.dsp.window.float({ action = 'toggle', window = 'address:%1' })")
             .arg(target->address)});
    process->setProcessChannelMode(QProcess::MergedChannels);
    connect(process, &QProcess::readyReadStandardOutput, process, [process]() {
        process->readAllStandardOutput();
    });
    connect(process,
            qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            process,
            &QObject::deleteLater);
    connect(process, &QProcess::errorOccurred, process, [process](QProcess::ProcessError) {
        if (process->state() == QProcess::NotRunning)
            process->deleteLater();
    });
    process->start(QIODevice::ReadOnly);
    QTimer::singleShot(300, this, &DockModel::refresh);
    QTimer::singleShot(kCompositorCommandTimeout, process, [process]() {
        if (process->state() != QProcess::NotRunning)
            process->kill();
    });
}

void DockModel::togglePinned(int row)
{
    if (row < 0 || row >= m_entries.size())
        return;

    const QString appId = m_entries.at(row).appId;
    const int pinnedIndex = m_pinnedIds.indexOf(appId);
    if (pinnedIndex >= 0)
        m_pinnedIds.removeAt(pinnedIndex);
    else
        m_pinnedIds.append(appId);

    savePinnedIds();
    rebuild(m_lastClients);
    refresh();
}

void DockModel::movePinned(int fromRow, int toRow)
{
    if (fromRow < 0 || fromRow >= m_entries.size() || !m_entries.at(fromRow).pinned)
        return;

    int pinnedCount = 0;
    while (pinnedCount < m_entries.size() && m_entries.at(pinnedCount).pinned)
        ++pinnedCount;
    if (pinnedCount < 2)
        return;

    toRow = qBound(0, toRow, pinnedCount - 1);
    const QString sourceId = m_entries.at(fromRow).appId;
    const QString targetId = m_entries.at(toRow).appId;
    const int sourceIndex = m_pinnedIds.indexOf(sourceId);
    const int targetIndex = m_pinnedIds.indexOf(targetId);
    if (sourceIndex < 0 || targetIndex < 0 || sourceIndex == targetIndex)
        return;

    m_pinnedIds.move(sourceIndex, targetIndex);
    savePinnedIds();
    rebuild(m_lastClients);
}

void DockModel::activateWindow(const QString &address)
{
    const QString trimmedAddress = address.trimmed();
    static const QRegularExpression addressPattern(QStringLiteral("^0x[0-9a-fA-F]+$"));
    if (!addressPattern.match(trimmedAddress).hasMatch())
        return;
    if (m_hyprctlProgram.isEmpty())
        return;

    auto *focusProcess = new QProcess(this);
    focusProcess->setProgram(m_hyprctlProgram);
    focusProcess->setArguments(
        {QStringLiteral("dispatch"),
         QStringLiteral("hl.dsp.focus({ window = 'address:%1' })")
             .arg(trimmedAddress)});
    focusProcess->setProcessChannelMode(QProcess::MergedChannels);
    const auto focusOutput = std::make_shared<QByteArray>();
    connect(focusProcess,
            &QProcess::readyReadStandardOutput,
            focusProcess,
            [this, focusProcess, focusOutput]() {
                collectProcessOutput(focusProcess, focusOutput.get());
            });

    const auto finishFocusRequest = [this, focusProcess, focusOutput, trimmedAddress]() {
        if (focusProcess->property("marinaFocusRequestFinished").toBool())
            return;

        focusProcess->setProperty("marinaFocusRequestFinished", true);
        collectProcessOutput(focusProcess, focusOutput.get());
        if (focusOutput->toLower().contains(QByteArrayLiteral("window not found")))
        {
            m_unfocusableWindowAddresses.insert(trimmedAddress);
            rebuild(m_lastClients);
        }
        focusProcess->deleteLater();
        refresh();
    };
    connect(focusProcess,
            qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            focusProcess,
            [finishFocusRequest](int, QProcess::ExitStatus) {
                finishFocusRequest();
            });
    connect(focusProcess,
            &QProcess::errorOccurred,
            focusProcess,
            [focusProcess, finishFocusRequest](QProcess::ProcessError) {
                if (focusProcess->state() == QProcess::NotRunning)
                    finishFocusRequest();
            });
    focusProcess->start(QIODevice::ReadOnly);
    QTimer::singleShot(kCompositorCommandTimeout, focusProcess, [focusProcess]() {
        if (focusProcess->state() != QProcess::NotRunning)
            focusProcess->kill();
    });
}

void DockModel::refresh()
{
    if (m_clientsProcess.state() != QProcess::NotRunning
        || m_monitorsProcess.state() != QProcess::NotRunning
        || m_activeWindowProcess.state() != QProcess::NotRunning)
    {
        m_refreshPending = true;
        return;
    }

    m_refreshPending = false;
    if (m_hyprctlProgram.isEmpty())
    {
        const bool availabilityChanged = m_compositorAvailable;
        m_compositorAvailable = false;
        m_pendingClients = {};
        m_pendingActiveWindowAddress.clear();
        m_monitorNames.clear();
        m_clientsReady = true;
        m_monitorsReady = true;
        m_activeWindowReady = true;
        if (availabilityChanged)
            emit compositorAvailableChanged();
        rebuildWhenReady();
        return;
    }

    m_clientsReady = false;
    m_monitorsReady = false;
    m_clientsOutput.clear();
    m_monitorsOutput.clear();
    m_activeWindowOutput.clear();
    m_activeWindowReady = false;
    m_monitorsProcess.setProgram(m_hyprctlProgram);
    m_monitorsProcess.setArguments({QStringLiteral("-j"), QStringLiteral("monitors")});
    m_monitorsProcess.start(QIODevice::ReadOnly);
    m_monitorsTimeoutTimer.start();

    m_activeWindowProcess.setProgram(m_hyprctlProgram);
    m_activeWindowProcess.setArguments(
        {QStringLiteral("-j"), QStringLiteral("activewindow")});
    m_activeWindowProcess.start(QIODevice::ReadOnly);
    m_activeWindowTimeoutTimer.start();

    m_clientsProcess.setProgram(m_hyprctlProgram);
    // Do not request unmapped clients: during window teardown Hyprland can retain
    // a client entry after its Wayland surface has already been destroyed.
    m_clientsProcess.setArguments(
        {QStringLiteral("-j"), QStringLiteral("clients")});
    m_clientsProcess.start(QIODevice::ReadOnly);
    m_clientsTimeoutTimer.start();
}

void DockModel::initializeSettings()
{
    const QString configDirectory =
        QDir::home().filePath(QStringLiteral(".config/marina"));
    QDir().mkpath(configDirectory);
    m_configFile = configDirectory + QStringLiteral("/marina.conf");

    QSettings settings(m_configFile, QSettings::IniFormat);
    if (!settings.contains(QStringLiteral("Launchers/pinned")))
    {
        QStringList defaults;
        defaults.reserve(static_cast<qsizetype>(kDefaultPinnedApplications.size()));
        for (const char *desktopId : kDefaultPinnedApplications)
            defaults.append(QString::fromLatin1(desktopId));
        settings.setValue(QStringLiteral("Launchers/pinned"), defaults);
    }

    if (!settings.contains(QStringLiteral("Appearance/iconSize")))
        settings.setValue(QStringLiteral("Appearance/iconSize"), 48);
    if (!settings.contains(QStringLiteral("Appearance/edgeMargin")))
        settings.setValue(QStringLiteral("Appearance/edgeMargin"), 8);
    if (!settings.contains(QStringLiteral("Window/screenPlacement")))
        settings.setValue(QStringLiteral("Window/screenPlacement"), QStringLiteral("all"));
    if (!settings.contains(QStringLiteral("Window/width")))
        settings.setValue(QStringLiteral("Window/width"), 0);
    if (!settings.contains(QStringLiteral("Window/height")))
        settings.setValue(QStringLiteral("Window/height"), 0);
    if (!settings.contains(QStringLiteral("Window/showAboveFullscreen")))
        settings.setValue(QStringLiteral("Window/showAboveFullscreen"), false);
    if (!settings.contains(QStringLiteral("Behavior/autoHide")))
        settings.setValue(QStringLiteral("Behavior/autoHide"), false);
    if (!settings.contains(QStringLiteral("Behavior/autoHideDelay")))
        settings.setValue(QStringLiteral("Behavior/autoHideDelay"), 650);
    if (!settings.contains(QStringLiteral("Behavior/launcherHoldDelay")))
        settings.setValue(QStringLiteral("Behavior/launcherHoldDelay"), 3000);
    if (!settings.contains(QStringLiteral("Behavior/launcherModeDuration")))
        settings.setValue(QStringLiteral("Behavior/launcherModeDuration"), 1000);
    if (!settings.contains(QStringLiteral("Behavior/launcherShortcutsEnabled")))
        settings.setValue(QStringLiteral("Behavior/launcherShortcutsEnabled"), true);
    settings.remove(QStringLiteral("Behavior/currentWorkspaceOnly"));
    settings.sync();

    m_settingsReloadTimer.setSingleShot(true);
    m_settingsReloadTimer.setInterval(100);
    connect(&m_settingsReloadTimer,
            &QTimer::timeout,
            this,
            &DockModel::reloadSettings);
    connect(&m_settingsWatcher,
            &QFileSystemWatcher::fileChanged,
            this,
            &DockModel::scheduleSettingsReload);
    connect(&m_settingsWatcher,
            &QFileSystemWatcher::directoryChanged,
            this,
            &DockModel::scheduleSettingsReload);

    const QString configDirectoryPath = QFileInfo(m_configFile).absolutePath();
    m_settingsWatcher.addPath(configDirectoryPath);
    m_settingsWatcher.addPath(m_configFile);
    reloadSettings();
}

void DockModel::scheduleSettingsReload()
{
    m_settingsReloadTimer.start();
}

void DockModel::reloadTilingSetting()
{
    const QString configDirectory = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    const QString hyprDirectory = configDirectory + QStringLiteral("/hypr");
    const QString configPath = hyprDirectory + QStringLiteral("/hyprland.lua");
    for (const QString &directory : {configDirectory, hyprDirectory})
    {
        if (QDir(directory).exists() && !m_settingsWatcher.directories().contains(directory))
            m_settingsWatcher.addPath(directory);
    }
    if (QFileInfo::exists(configPath) && !m_settingsWatcher.files().contains(configPath))
        m_settingsWatcher.addPath(configPath);

    bool enabled = true;
    QFile file(configPath);
    if (file.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        // Read only the rule managed by Maui Settings, without executing Lua.
        const QString source = QString::fromUtf8(file.readAll());
        static const QRegularExpression ruleExpression(
            QStringLiteral("^\\s*hl\\.window_rule\\s*\\(\\s*\\{([\\s\\S]*?)^\\s*\\}\\s*\\)"),
            QRegularExpression::MultilineOption);
        static const QRegularExpression nameExpression(
            QStringLiteral("^\\s*name\\s*=\\s*\"maui-settings-disable-tiling\"\\s*,?\\s*(?:--[^\\n]*)?$"),
            QRegularExpression::MultilineOption);
        static const QRegularExpression disabledExpression(
            QStringLiteral("^\\s*enabled\\s*=\\s*false\\s*,?\\s*(?:--[^\\n]*)?$"),
            QRegularExpression::MultilineOption);
        auto rules = ruleExpression.globalMatch(source);
        while (rules.hasNext())
        {
            const QString rule = rules.next().captured(1);
            if (!nameExpression.match(rule).hasMatch())
                continue;
            enabled = disabledExpression.match(rule).hasMatch();
            break;
        }
    }
    else if (file.exists())
    {
        return;
    }

    if (m_tilingEnabled == enabled)
        return;
    m_tilingEnabled = enabled;
    emit tilingEnabledChanged();
}

void DockModel::reloadSettings()
{
    reloadTilingSetting();

    if (!QFileInfo::exists(m_configFile))
        return;

    if (!m_settingsWatcher.files().contains(m_configFile))
        m_settingsWatcher.addPath(m_configFile);

    QSettings settings(m_configFile, QSettings::IniFormat);
    const int iconSize = qBound(
        32, settings.value(QStringLiteral("Appearance/iconSize"), 48).toInt(), 96);
    const int edgeMargin = qBound(
        0, settings.value(QStringLiteral("Appearance/edgeMargin"), 8).toInt(), 48);
    const int requestedWidth =
        settings.value(QStringLiteral("Window/width"), 0).toInt();
    const int requestedHeight =
        settings.value(QStringLiteral("Window/height"), 0).toInt();
    const int dockWidth = requestedWidth <= 0
        ? 0
        : qBound(96, requestedWidth, 4096);
    const int dockHeight = requestedHeight <= 0
        ? iconSize + 24
        : qBound(iconSize + 8, requestedHeight, 256);
    QString screenPlacement =
        settings.value(QStringLiteral("Window/screenPlacement"),
                       QStringLiteral("all"))
            .toString().trimmed().toLower();
    if (screenPlacement != QLatin1String("active")
        && screenPlacement != QLatin1String("all"))
    {
        screenPlacement = QStringLiteral("all");
    }
    const bool showAboveFullscreen =
        settings.value(QStringLiteral("Window/showAboveFullscreen"), false).toBool();
    const bool autoHide =
        settings.value(QStringLiteral("Behavior/autoHide"), false).toBool();
    const int autoHideDelay = qBound(
        0,
        settings.value(QStringLiteral("Behavior/autoHideDelay"), 650).toInt(),
        5000);
    const int launcherHoldDelay = qBound(
        0,
        settings.value(QStringLiteral("Behavior/launcherHoldDelay"), 3000).toInt(),
        10000);
    const int launcherModeDuration = qBound(
        0,
        settings.value(QStringLiteral("Behavior/launcherModeDuration"), 1000).toInt(),
        10000);
    const bool launcherShortcutsEnabled =
        settings.value(QStringLiteral("Behavior/launcherShortcutsEnabled"), true).toBool();
    QStringList pinnedIds =
        settings.value(QStringLiteral("Launchers/pinned")).toStringList();
    pinnedIds.removeDuplicates();

    if (m_iconSize != iconSize)
    {
        m_iconSize = iconSize;
        emit iconSizeChanged();
    }
    if (m_edgeMargin != edgeMargin)
    {
        m_edgeMargin = edgeMargin;
        emit edgeMarginChanged();
    }
    if (m_dockWidth != dockWidth)
    {
        m_dockWidth = dockWidth;
        emit dockWidthChanged();
    }
    if (m_dockHeight != dockHeight)
    {
        m_dockHeight = dockHeight;
        emit dockHeightChanged();
    }
    if (m_screenPlacement != screenPlacement)
    {
        m_screenPlacement = screenPlacement;
        emit screenPlacementChanged();
    }
    if (m_showAboveFullscreen != showAboveFullscreen)
    {
        m_showAboveFullscreen = showAboveFullscreen;
        emit showAboveFullscreenChanged();
    }
    if (m_autoHide != autoHide)
    {
        m_autoHide = autoHide;
        emit autoHideChanged();
    }
    if (m_autoHideDelay != autoHideDelay)
    {
        m_autoHideDelay = autoHideDelay;
        emit autoHideDelayChanged();
    }
    if (m_launcherHoldDelay != launcherHoldDelay)
    {
        m_launcherHoldDelay = launcherHoldDelay;
        emit launcherHoldDelayChanged();
    }
    if (m_launcherModeDuration != launcherModeDuration)
    {
        m_launcherModeDuration = launcherModeDuration;
        emit launcherModeDurationChanged();
    }
    if (m_launcherShortcutsEnabled != launcherShortcutsEnabled)
    {
        m_launcherShortcutsEnabled = launcherShortcutsEnabled;
        emit launcherShortcutsEnabledChanged();
    }
    if (m_pinnedIds != pinnedIds)
    {
        m_pinnedIds = pinnedIds;
        rebuild(m_lastClients);
    }
}

void DockModel::savePinnedIds()
{
    QSettings settings(m_configFile, QSettings::IniFormat);
    settings.setValue(QStringLiteral("Launchers/pinned"), m_pinnedIds);
    settings.sync();
}

void DockModel::connectEventSocket()
{
    const QString socketPath = hyprlandEventSocketPath();
    if (socketPath.isEmpty())
        return;

    if (m_eventSocket.state() == QLocalSocket::ConnectedState
        || m_eventSocket.state() == QLocalSocket::ConnectingState)
    {
        return;
    }

    m_eventBuffer.clear();
    m_eventSocket.abort();
    m_eventSocket.connectToServer(socketPath, QIODevice::ReadOnly);
}

void DockModel::scheduleEventSocketReconnect()
{
    if (!m_eventReconnectTimer.isActive())
        m_eventReconnectTimer.start();
}

void DockModel::readEventSocket()
{
    const qint64 remainingCapacity =
        kMaximumEventBufferSize - m_eventBuffer.size();
    m_eventBuffer += m_eventSocket.read(remainingCapacity + 1);
    if (m_eventBuffer.size() > kMaximumEventBufferSize
        || (m_eventBuffer.indexOf('\n') < 0
            && m_eventBuffer.size() > kMaximumEventLineSize))
    {
        m_eventBuffer.clear();
        m_eventSocket.abort();
        scheduleEventSocketReconnect();
        return;
    }

    int newlineIndex = m_eventBuffer.indexOf('\n');
    while (newlineIndex >= 0)
    {
        if (newlineIndex > kMaximumEventLineSize)
        {
            m_eventBuffer.clear();
            m_eventSocket.abort();
            scheduleEventSocketReconnect();
            return;
        }

        const QByteArray line = m_eventBuffer.left(newlineIndex).trimmed();
        m_eventBuffer.remove(0, newlineIndex + 1);
        if (!line.isEmpty())
            handleEventLine(line);
        newlineIndex = m_eventBuffer.indexOf('\n');
    }
}

void DockModel::handleEventLine(const QByteArray &line)
{
    const int separatorIndex = line.indexOf(">>");
    if (separatorIndex <= 0)
        return;

    static const QSet<QByteArray> relevantEvents = {
        QByteArrayLiteral("activewindow"),
        QByteArrayLiteral("activewindowv2"),
        QByteArrayLiteral("windowtitle"),
        QByteArrayLiteral("windowtitlev2"),
        QByteArrayLiteral("openwindow"),
        QByteArrayLiteral("closewindow"),
        QByteArrayLiteral("movewindow"),
        QByteArrayLiteral("movewindowv2"),
        QByteArrayLiteral("workspace"),
        QByteArrayLiteral("workspacev2"),
        QByteArrayLiteral("focusedmon"),
        QByteArrayLiteral("focusedmonv2"),
        QByteArrayLiteral("createworkspace"),
        QByteArrayLiteral("createworkspacev2"),
        QByteArrayLiteral("destroyworkspace"),
        QByteArrayLiteral("destroyworkspacev2"),
        QByteArrayLiteral("moveworkspace"),
        QByteArrayLiteral("moveworkspacev2"),
        QByteArrayLiteral("fullscreen"),
        QByteArrayLiteral("monitoradded"),
        QByteArrayLiteral("monitoraddedv2"),
        QByteArrayLiteral("monitorremoved")
    };

    const QByteArray eventName = line.left(separatorIndex).trimmed();
    if (eventName == QByteArrayLiteral("closewindow"))
    {
        QString closedAddress =
            QString::fromUtf8(line.mid(separatorIndex + 2)).trimmed();
        if (!closedAddress.isEmpty())
        {
            if (!closedAddress.startsWith(QStringLiteral("0x"),
                                          Qt::CaseInsensitive))
            {
                closedAddress.prepend(QStringLiteral("0x"));
            }

            m_closedWindowAddresses.insert(closedAddress);
            rebuild(m_lastClients);
            QTimer::singleShot(200, this, &DockModel::refresh);
            return;
        }
    }

    if (eventName == QByteArrayLiteral("workspace")
        || eventName == QByteArrayLiteral("workspacev2"))
    {
        emit workspaceChanged();
    }

    if (relevantEvents.contains(eventName))
        m_eventRefreshTimer.start();
}

void DockModel::discoverDesktopEntries()
{
    const QStringList applicationDirectories =
        QStandardPaths::standardLocations(QStandardPaths::ApplicationsLocation);
    QSet<QString> visitedFiles;

    for (const QString &directory : applicationDirectories)
    {
        QDirIterator iterator(directory,
                              {QStringLiteral("*.desktop")},
                              QDir::Files,
                              QDirIterator::Subdirectories);
        while (iterator.hasNext())
        {
            const QString path = iterator.next();
            const QString canonicalPath = QFileInfo(path).canonicalFilePath();
            if (canonicalPath.isEmpty() || visitedFiles.contains(canonicalPath))
                continue;
            visitedFiles.insert(canonicalPath);

            QSettings desktopFile(path, QSettings::IniFormat);
            desktopFile.beginGroup(QStringLiteral("Desktop Entry"));
            const QString desktopType =
                desktopFile.value(QStringLiteral("Type"), QStringLiteral("Application")).toString();
            const bool hidden = desktopFile.value(QStringLiteral("Hidden"), false).toBool();
            const bool noDisplay = desktopFile.value(QStringLiteral("NoDisplay"), false).toBool();
            if (desktopType != QLatin1String("Application"))
            {
                desktopFile.endGroup();
                continue;
            }

            DesktopEntry entry;
            entry.id = QFileInfo(path).completeBaseName();
            entry.name = desktopFile.value(QStringLiteral("Name"), entry.id).toString().trimmed();
            entry.icon = validatedIconSource(
                desktopFile.value(QStringLiteral("Icon")).toString());
            entry.executable = desktopFile.value(QStringLiteral("Exec")).toString().trimmed();
            entry.startupWmClass =
                desktopFile.value(QStringLiteral("StartupWMClass")).toString().trimmed();
            entry.desktopEntryName =
                desktopFile.value(QStringLiteral("DesktopEntryName")).toString().trimmed();
            entry.terminal = desktopFile.value(QStringLiteral("Terminal"), false).toBool();
            registerDesktopIconAlias(entry.id, entry.icon);
            registerDesktopIconAlias(entry.name, entry.icon);
            registerDesktopIconAlias(entry.startupWmClass, entry.icon);
            registerDesktopIconAlias(entry.desktopEntryName, entry.icon);
            registerDesktopIconAlias(desktopFile.value(QStringLiteral("X-GNOME-WMClass")).toString(), entry.icon);
            registerDesktopIconAlias(desktopFile.value(QStringLiteral("X-KDE-WMClass")).toString(), entry.icon);
            registerDesktopIconAlias(executableFromExec(entry.executable), entry.icon);
            desktopFile.endGroup();

            if (hidden || noDisplay || entry.executable.isEmpty() || m_desktopEntries.contains(entry.id))
                continue;

            m_desktopEntries.insert(entry.id, entry);
            registerDesktopAlias(entry.id, entry.id);
            registerDesktopAlias(entry.name, entry.id);
            registerDesktopAlias(entry.startupWmClass, entry.id);
            registerDesktopAlias(entry.desktopEntryName, entry.id);
            registerDesktopAlias(desktopFile.value(QStringLiteral("Desktop Entry/X-GNOME-WMClass")).toString(), entry.id);
            registerDesktopAlias(desktopFile.value(QStringLiteral("Desktop Entry/X-KDE-WMClass")).toString(), entry.id);
            registerDesktopAlias(executableFromExec(entry.executable), entry.id);
        }
    }
}

void DockModel::registerDesktopAlias(const QString &alias, const QString &desktopId)
{
    const QString key = normalizedId(alias);
    if (!key.isEmpty() && !m_desktopAliases.contains(key))
        m_desktopAliases.insert(key, desktopId);
}

void DockModel::registerDesktopIconAlias(const QString &alias, const QString &icon)
{
    const QString source = icon.trimmed();
    if (source.isEmpty() || source == QLatin1String("application-x-executable"))
        return;

    for (const QString &key : identityCandidates(alias))
    {
        if (!m_desktopIconAliases.contains(key))
            m_desktopIconAliases.insert(key, source);
    }
}

QString DockModel::desktopIconForWindow(const QString &windowClass) const
{
    for (const QString &key : identityCandidates(windowClass))
    {
        const auto match = m_desktopIconAliases.constFind(key);
        if (match != m_desktopIconAliases.constEnd())
            return match.value();
    }
    return {};
}

QStringList DockModel::identityCandidates(const QString &value)
{
    QString candidate = value.trimmed();
    while (candidate.startsWith(QLatin1Char('/')))
        candidate.removeFirst();
    if (candidate.endsWith(QStringLiteral(".desktop"), Qt::CaseInsensitive))
        candidate.chop(8);

    QStringList candidates;
    const auto add = [&candidates](const QString &item) {
        const QString key = DockModel::normalizedId(item);
        if (!key.isEmpty() && !candidates.contains(key))
            candidates.append(key);
    };
    add(candidate);

    const QStringList dotParts = candidate.split(QLatin1Char('.'), Qt::SkipEmptyParts);
    for (qsizetype index = 1; index < dotParts.size(); ++index)
        add(dotParts.mid(index).join(QLatin1Char('.')));

    const QStringList separatorParts = candidate.split(QRegularExpression(QStringLiteral("[._-]+")), Qt::SkipEmptyParts);
    if (!separatorParts.isEmpty())
        add(separatorParts.constLast());
    return candidates;
}

QString DockModel::desktopIdForWindowClass(const QString &windowClass) const
{
    const QStringList candidates = identityCandidates(windowClass);
    for (const QString &key : candidates)
    {
        const auto exact = m_desktopAliases.constFind(key);
        if (exact != m_desktopAliases.constEnd())
            return exact.value();
    }

    const QString key = candidates.isEmpty() ? QString() : candidates.constFirst();
    for (auto iterator = m_desktopAliases.constBegin(); iterator != m_desktopAliases.constEnd(); ++iterator)
    {
        if (iterator.key().size() >= 4
            && (key.contains(iterator.key()) || iterator.key().contains(key)))
        {
            return iterator.value();
        }
    }
    return {};
}

QString DockModel::desktopIdForLauncherUri(const QString &applicationUri) const
{
    const QUrl uri(applicationUri.trimmed());
    QString launcherId;
    if (uri.scheme() == QLatin1String("application"))
    {
        launcherId = uri.host();
        if (launcherId.isEmpty())
            launcherId = uri.path();
    }
    else
    {
        launcherId = applicationUri.trimmed();
    }

    launcherId = QUrl::fromPercentEncoding(launcherId.toUtf8()).trimmed();
    while (launcherId.startsWith(QLatin1Char('/')))
        launcherId.removeFirst();
    if (launcherId.endsWith(QLatin1String(".desktop"), Qt::CaseInsensitive))
        launcherId.chop(8);
    if (launcherId.isEmpty())
        return {};

    if (m_desktopEntries.contains(launcherId))
        return launcherId;

    const QString key = normalizedId(launcherId);
    for (const DockEntry &entry : m_entries)
    {
        if (normalizedId(entry.appId) == key)
            return entry.appId;
    }

    return desktopIdForWindowClass(launcherId);
}

void DockModel::updateLauncherEntry(const QString &applicationUri,
                                    const QVariantMap &properties)
{
    const QString appId = desktopIdForLauncherUri(applicationUri);
    if (appId.isEmpty())
        return;

    const bool hasCount = properties.contains(QStringLiteral("count"));
    const bool hasCountVisible =
        properties.contains(QStringLiteral("count-visible"));
    if (!hasCount && !hasCountVisible)
        return;

    if (hasCount)
    {
        m_launcherEntryCounts.insert(
            appId,
            qMax<qint64>(0, properties.value(QStringLiteral("count")).toLongLong()));
    }
    if (hasCountVisible)
    {
        m_launcherEntryCountVisible.insert(
            appId,
            properties.value(QStringLiteral("count-visible")).toBool());
    }

    const qint64 count = m_launcherEntryCounts.value(appId, 0);
    const bool countVisible = m_launcherEntryCountVisible.value(appId, false);
    const int messageCount = countVisible
        ? static_cast<int>(qMin<qint64>(count, std::numeric_limits<int>::max()))
        : 0;
    if (m_messageCounts.value(appId, 0) == messageCount)
        return;

    if (messageCount > 0)
        m_messageCounts.insert(appId, messageCount);
    else
        m_messageCounts.remove(appId);

    for (qsizetype row = 0; row < m_entries.size(); ++row)
    {
        if (m_entries.at(row).appId == appId)
        {
            emit dataChanged(index(static_cast<int>(row), 0),
                             index(static_cast<int>(row), 0),
                             {MessageCountRole});
            break;
        }
    }
}

void DockModel::rebuild(const QJsonArray &clients)
{
    QHash<QString, DockEntry> runningEntries;
    QStringList runningOrder;
    QSet<int> fullscreenMonitorIds;
    QSet<QString> reportedAddresses;
    const auto isFullscreen = [](const QJsonValue &value) {
        return value.isBool() ? value.toBool() : value.toInt() > 0;
    };

    for (const QJsonValue &value : clients)
    {
        const QString address = value.toObject()
                                    .value(QStringLiteral("address"))
                                    .toString()
                                    .trimmed();
        if (!address.isEmpty())
            reportedAddresses.insert(address);
    }
    for (auto iterator = m_unfocusableWindowAddresses.begin();
         iterator != m_unfocusableWindowAddresses.end();)
    {
        if (!reportedAddresses.contains(*iterator))
            iterator = m_unfocusableWindowAddresses.erase(iterator);
        else
            ++iterator;
    }
    for (const QJsonValue &value : clients)
    {
        const QJsonObject client = value.toObject();
        const QString clientAddress =
            client.value(QStringLiteral("address")).toString().trimmed();
        if (m_closedWindowAddresses.contains(clientAddress)
            || clientAddress != m_activeWindowAddress)
            continue;

        if (isFullscreen(client.value(QStringLiteral("fullscreen")))
            || isFullscreen(client.value(QStringLiteral("fullscreenClient"))))
        {
            fullscreenMonitorIds.insert(client.value(QStringLiteral("monitor")).toInt(-1));
        }
        break;
    }

    const bool fullscreenStateChanged = fullscreenMonitorIds != m_fullscreenMonitorIds;
    m_fullscreenMonitorIds = fullscreenMonitorIds;
    m_fullscreenActive = !m_fullscreenMonitorIds.isEmpty();
    if (fullscreenStateChanged)
    {
        emit fullscreenActiveChanged();
    }

    for (const QJsonValue &value : clients)
    {
        const QJsonObject client = value.toObject();
        const QString clientAddress =
            client.value(QStringLiteral("address")).toString().trimmed();
        if (clientAddress.isEmpty()
            || m_closedWindowAddresses.contains(clientAddress)
            || m_unfocusableWindowAddresses.contains(clientAddress))
        {
            continue;
        }

        QString windowClass = client.value(QStringLiteral("class")).toString().trimmed();
        if (windowClass.isEmpty())
            windowClass = client.value(QStringLiteral("initialClass")).toString().trimmed();
        if (windowClass.isEmpty())
            continue;
        const qint64 pid = client.value(QStringLiteral("pid")).toVariant().toLongLong();
        const QString processName = processNameFromPid(pid);
        // Waydroid also launches through hcvl, so its executable alias is ambiguous.
        const bool hcvlDialog = windowClass.compare(QStringLiteral("org.nitrux.hcvl"), Qt::CaseInsensitive) == 0
            || windowClass.compare(QStringLiteral("hcvl"), Qt::CaseInsensitive) == 0;
        QString appId = hcvlDialog ? QStringLiteral("org.nitrux.hcvl") : desktopIdForWindowClass(windowClass);
        if (appId.isEmpty())
            appId = desktopIdForWindowClass(processName);
        if (appId.isEmpty())
            appId = normalizedId(windowClass);
        if (appId.isEmpty())
            continue;

        DockEntry &entry = runningEntries[appId];
        if (entry.appId.isEmpty())
        {
            runningOrder.append(appId);
            entry.appId = appId;
            const auto desktop = m_desktopEntries.constFind(appId);
            if (desktop != m_desktopEntries.constEnd())
            {
                entry.name = desktop->name;
                entry.icon = desktop->icon;
                entry.executable = desktop->executable;
                entry.terminal = desktop->terminal;
            }
            else
            {
                entry.name = displayNameForClass(windowClass);
                entry.icon = desktopIconForWindow(hcvlDialog ? appId : windowClass);
                if (entry.icon.isEmpty())
                    entry.icon = desktopIconForWindow(processName);
                if (entry.icon.isEmpty())
                    entry.icon = QStringLiteral("application-x-executable");
            }
        }

        setLaunching(entry.appId, false);

        DockEntry::Window window;
        window.address = clientAddress;
        window.active = clientAddress == m_activeWindowAddress;
        window.floating = client.value(QStringLiteral("floating")).toBool();
        if (!window.address.isEmpty())
            entry.windows.append(window);
        entry.active = entry.active || window.active;
    }

    QList<DockEntry> nextEntries;
    for (const QString &configuredId : std::as_const(m_pinnedIds))
    {
        QString appId = configuredId;
        if (!m_desktopEntries.contains(appId))
        {
            const QString resolvedId = desktopIdForWindowClass(appId);
            if (!resolvedId.isEmpty())
                appId = resolvedId;
        }

        DockEntry entry = runningEntries.take(appId);
        if (entry.appId.isEmpty())
        {
            const auto desktop = m_desktopEntries.constFind(appId);
            if (desktop == m_desktopEntries.constEnd())
                continue;

            entry.appId = appId;
            entry.name = desktop->name;
            entry.icon = desktop->icon;
            entry.executable = desktop->executable;
            entry.terminal = desktop->terminal;
        }
        entry.pinned = true;
        nextEntries.append(entry);
    }

    // Keep existing launchers in place, then append new apps in first-seen order.
    for (const DockEntry &entry : std::as_const(m_entries))
    {
        if (!entry.pinned && runningEntries.contains(entry.appId))
            nextEntries.append(runningEntries.take(entry.appId));
    }
    for (const QString &appId : std::as_const(runningOrder))
    {
        if (runningEntries.contains(appId))
            nextEntries.append(runningEntries.take(appId));
    }

    // Keep departing delegates alive until their QML exit animation finishes.
    for (qsizetype row = 0; row < m_entries.size(); ++row)
    {
        const DockEntry &entry = m_entries.at(row);
        const bool present = std::any_of(nextEntries.cbegin(), nextEntries.cend(),
                                        [&entry](const DockEntry &next) {
                                            return next.appId == entry.appId;
                                        });
        if (present)
            m_removingAppIds.remove(entry.appId);
        else
        {
            m_removingAppIds.insert(entry.appId);
            nextEntries.insert(qMin(row, nextEntries.size()), entry);
        }
    }

    // Reconcile by app identity so focus and membership changes keep delegates.
    for (qsizetype row = 0; row < nextEntries.size(); ++row)
    {
        qsizetype source = row;
        while (source < m_entries.size()
               && m_entries.at(source).appId != nextEntries.at(row).appId)
            ++source;

        if (source == m_entries.size())
        {
            beginInsertRows({}, static_cast<int>(row), static_cast<int>(row));
            m_entries.insert(row, nextEntries.at(row));
            endInsertRows();
        }
        else if (source != row)
        {
            beginMoveRows({}, static_cast<int>(source), static_cast<int>(source),
                          {}, static_cast<int>(row));
            m_entries.move(source, row);
            endMoveRows();
        }
        m_entries[row] = nextEntries.at(row);
    }

    if (!m_entries.isEmpty())
        emit dataChanged(index(0, 0), index(static_cast<int>(m_entries.size() - 1), 0));
}

void DockModel::finishRemoval(const QString &appId)
{
    if (!m_removingAppIds.remove(appId))
        return;

    for (qsizetype row = 0; row < m_entries.size(); ++row)
    {
        if (m_entries.at(row).appId != appId)
            continue;

        beginRemoveRows({}, static_cast<int>(row), static_cast<int>(row));
        m_entries.removeAt(row);
        endRemoveRows();
        if (!m_entries.isEmpty())
            emit dataChanged(index(0, 0), index(static_cast<int>(m_entries.size() - 1), 0),
                             {SeparatorRole});
        return;
    }
}

void DockModel::applyClientReply(int exitCode, QProcess::ExitStatus exitStatus)
{
    collectProcessOutput(&m_clientsProcess, &m_clientsOutput);
    const bool available = exitStatus == QProcess::NormalExit && exitCode == 0;
    if (available != m_compositorAvailable)
    {
        m_compositorAvailable = available;
        emit compositorAvailableChanged();
    }

    if (!available)
    {
        m_clientsOutput.clear();
        m_pendingClients = {};
        m_closedWindowAddresses.clear();
        m_clientsReady = true;
        rebuildWhenReady();
        return;
    }

    QJsonParseError parseError;
    const QJsonDocument document =
        QJsonDocument::fromJson(m_clientsOutput, &parseError);
    m_clientsOutput.clear();
    if (parseError.error != QJsonParseError::NoError || !document.isArray())
    {
        m_pendingClients = {};
        m_clientsReady = true;
        rebuildWhenReady();
        return;
    }

    m_pendingClients = document.array();
    QSet<QString> reportedAddresses;
    for (const QJsonValue &value : std::as_const(m_pendingClients))
    {
        const QString address = value.toObject()
                                    .value(QStringLiteral("address"))
                                    .toString()
                                    .trimmed();
        if (!address.isEmpty())
            reportedAddresses.insert(address);
    }
    for (auto iterator = m_closedWindowAddresses.begin();
         iterator != m_closedWindowAddresses.end();)
    {
        if (!reportedAddresses.contains(*iterator))
            iterator = m_closedWindowAddresses.erase(iterator);
        else
            ++iterator;
    }

    m_clientsReady = true;
    rebuildWhenReady();
}

void DockModel::applyMonitorReply(int exitCode, QProcess::ExitStatus exitStatus)
{
    collectProcessOutput(&m_monitorsProcess, &m_monitorsOutput);
    m_monitorNames.clear();
    if (exitStatus == QProcess::NormalExit && exitCode == 0)
    {
        QJsonParseError parseError;
        const QJsonDocument document =
            QJsonDocument::fromJson(m_monitorsOutput, &parseError);
        if (parseError.error == QJsonParseError::NoError && document.isArray())
        {
            for (const QJsonValue &value : document.array())
            {
                const QJsonObject monitor = value.toObject();
                const int monitorId = monitor.value(QStringLiteral("id")).toInt(-1);
                const QString monitorName = monitor.value(QStringLiteral("name")).toString();
                if (monitorId >= 0 && !monitorName.isEmpty())
                    m_monitorNames.insert(monitorId, monitorName);

            }
        }
    }
    m_monitorsOutput.clear();

    m_monitorsReady = true;
    rebuildWhenReady();
}

void DockModel::applyActiveWindowReply(int exitCode, QProcess::ExitStatus exitStatus)
{
    collectProcessOutput(&m_activeWindowProcess, &m_activeWindowOutput);
    m_pendingActiveWindowAddress.clear();
    if (exitStatus == QProcess::NormalExit && exitCode == 0)
    {
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(
            m_activeWindowOutput, &parseError);
        if (parseError.error == QJsonParseError::NoError && document.isObject())
        {
            m_pendingActiveWindowAddress = document.object()
                                               .value(QStringLiteral("address"))
                                               .toString()
                                               .trimmed();
        }
    }
    m_activeWindowOutput.clear();

    m_activeWindowReady = true;
    rebuildWhenReady();
}

void DockModel::rebuildWhenReady()
{
    if (!m_clientsReady || !m_monitorsReady || !m_activeWindowReady)
        return;

    m_lastClients = m_pendingClients;
    m_activeWindowAddress = m_pendingActiveWindowAddress;
    rebuild(m_lastClients);
    m_clientsReady = false;
    m_monitorsReady = false;
    m_activeWindowReady = false;
    if (m_refreshPending)
        QTimer::singleShot(0, this, &DockModel::refresh);
}

bool DockModel::launch(const DockEntry &entry)
{
    if (entry.appId.isEmpty())
        return false;

    const QStringList command = commandFromExec(entry.executable);
    if (command.isEmpty())
        return false;

    QString program = command.constFirst();
    QStringList arguments = command.sliced(1);
    if (entry.terminal)
    {
        if (m_terminalProgram.isEmpty())
            return false;
        arguments.prepend(program);
        program = m_terminalProgram;
    }

    if ((program == QLatin1String("waydroid") || program == QLatin1String("/usr/bin/waydroid"))
        && arguments.size() == 3 && arguments.at(0) == QLatin1String("app")
        && arguments.at(1) == QLatin1String("launch"))
    {
        const QString appId = entry.appId;
        if (m_launchingAppIds.contains(appId))
            return true;

        // A running session can precede Android's platform service by several seconds.
        setLaunching(appId, true);
        auto *timer = m_launchTimers.value(appId);
        timer->stop();
        auto *probe = new QProcess(timer);
        const auto fail = [this, appId, timer, name = entry.name]() {
            if (m_launchTimers.value(appId) != timer)
                return;
            setLaunching(appId, false);
            emit launchFailed(name);
        };
        QTimer::singleShot(60000, probe, fail);
        connect(probe, &QProcess::errorOccurred, probe, [fail](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart)
                fail();
        });
        connect(probe, &QProcess::finished, probe,
                [this, appId, timer, probe, program, arguments, fail](int code, QProcess::ExitStatus status) {
            if (m_launchTimers.value(appId) != timer)
                return;

            const QByteArray output = probe->readAllStandardOutput().trimmed();
            const bool checkingSession = probe->arguments().first() == QLatin1String("status");
            // Waydroid starts a stopped session itself and defers launch until unlock.
            const bool stopped = checkingSession && output.contains("Session:\tSTOPPED");
            if (code == 0 && status == QProcess::NormalExit && (stopped || (!checkingSession && output == "1")))
            {
                probe->deleteLater();
                if (!QProcess::startDetached(program, arguments))
                    return fail();
                timer->start();
                QTimer::singleShot(500, this, &DockModel::refresh);
                return;
            }

            QTimer::singleShot(checkingSession ? 0 : 1000, probe, [probe, program]() {
                probe->start(program, {QStringLiteral("prop"), QStringLiteral("get"), QStringLiteral("sys.boot_completed")});
            });
        });
        probe->start(program, {QStringLiteral("status")});
        return true;
    }

    const bool started = QProcess::startDetached(program, arguments);
    if (started)
    {
        setLaunching(entry.appId, true);
        QTimer::singleShot(500, this, &DockModel::refresh);
    }
    else
    {
        setLaunching(entry.appId, false);
    }
    return started;
}

void DockModel::setLaunching(const QString &appId, bool launching)
{
    if (appId.isEmpty())
        return;

    if (launching)
    {
        if (m_launchingAppIds.contains(appId))
            return;

        m_launchingAppIds.insert(appId);
        auto *timer = new QTimer(this);
        timer->setSingleShot(true);
        timer->setInterval(10000);
        m_launchTimers.insert(appId, timer);
        connect(timer, &QTimer::timeout, this, [this, appId]() {
            setLaunching(appId, false);
        });
        timer->start();
    }
    else
    {
        if (!m_launchingAppIds.remove(appId))
            return;

        if (auto *timer = m_launchTimers.take(appId))
            timer->deleteLater();
    }

    for (int row = 0; row < m_entries.size(); ++row)
    {
        if (m_entries.at(row).appId == appId)
        {
            emit dataChanged(index(row, 0), index(row, 0), {LaunchingRole});
            break;
        }
    }
}

void DockModel::collectProcessOutput(QProcess *process, QByteArray *output)
{
    if (!process || !output)
        return;

    const QByteArray chunk = process->readAllStandardOutput();
    if (chunk.size() > kMaximumCompositorOutputSize - output->size())
    {
        output->clear();
        if (process->state() != QProcess::NotRunning)
            process->kill();
        return;
    }

    output->append(chunk);
}

QString DockModel::validatedIconSource(const QString &value)
{
    const QString fallbackIcon = QStringLiteral("application-x-executable");
    const QString source = value.trimmed();
    if (source.isEmpty())
        return fallbackIcon;

    static const QRegularExpression themeIconPattern(
        QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._+-]*$"));
    if (themeIconPattern.match(source).hasMatch())
        return source;

    if (!QDir::isAbsolutePath(source))
        return fallbackIcon;

    const QFileInfo fileInfo(source);
    const QString canonicalPath = fileInfo.canonicalFilePath();
    if (canonicalPath.isEmpty() || !fileInfo.isFile() || !fileInfo.isReadable()
        || fileInfo.size() < 0 || fileInfo.size() > kMaximumIconFileSize)
    {
        return fallbackIcon;
    }

    static const QSet<QByteArray> safeRasterFormats = {
        QByteArrayLiteral("bmp"),
        QByteArrayLiteral("gif"),
        QByteArrayLiteral("jpeg"),
        QByteArrayLiteral("jpg"),
        QByteArrayLiteral("png"),
        QByteArrayLiteral("webp"),
        QByteArrayLiteral("xpm")
    };

    QImageReader reader(canonicalPath);
    reader.setDecideFormatFromContent(true);
    if (!reader.canRead() || !safeRasterFormats.contains(reader.format().toLower()))
        return fallbackIcon;

    const QSize dimensions = reader.size();
    const qint64 pixelCount =
        static_cast<qint64>(dimensions.width()) * dimensions.height();
    if (!dimensions.isValid() || dimensions.isEmpty()
        || dimensions.width() > kMaximumIconDimension
        || dimensions.height() > kMaximumIconDimension
        || pixelCount > kMaximumIconPixelCount)
        return fallbackIcon;

    return canonicalPath;
}

QString DockModel::normalizedId(const QString &value)
{
    QString result;
    result.reserve(value.size());
    for (const QChar character : value.toLower())
    {
        if (character.isLetterOrNumber())
            result.append(character);
    }
    return result;
}

QString DockModel::executableFromExec(const QString &exec)
{
    const QStringList command = commandFromExec(exec);
    return command.isEmpty() ? QString() : QFileInfo(command.constFirst()).fileName();
}

QStringList DockModel::commandFromExec(const QString &exec)
{
    QStringList command = QProcess::splitCommand(exec);
    for (qsizetype index = command.size() - 1; index >= 0; --index)
    {
        QString &argument = command[index];
        if (argument.size() == 2 && argument.startsWith(QLatin1Char('%')))
        {
            command.removeAt(index);
            continue;
        }

        static const QStringList fieldCodes = {
            QStringLiteral("%f"), QStringLiteral("%F"), QStringLiteral("%u"),
            QStringLiteral("%U"), QStringLiteral("%d"), QStringLiteral("%D"),
            QStringLiteral("%n"), QStringLiteral("%N"), QStringLiteral("%i"),
            QStringLiteral("%c"), QStringLiteral("%k"), QStringLiteral("%v"),
            QStringLiteral("%m")
        };
        for (const QString &fieldCode : fieldCodes)
            argument.remove(fieldCode);
        argument.replace(QStringLiteral("%%"), QStringLiteral("%"));
    }
    command.removeAll(QString());
    return command;
}

QString DockModel::processNameFromPid(qint64 pid)
{
    if (pid <= 0)
        return {};

    QFile commFile(QStringLiteral("/proc/%1/comm").arg(pid));
    if (commFile.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        const QString comm = QString::fromLocal8Bit(commFile.readLine()).trimmed();
        if (!comm.isEmpty())
            return comm;
    }

    const QFileInfo exeLink(QStringLiteral("/proc/%1/exe").arg(pid));
    const QString target = exeLink.symLinkTarget().trimmed();
    return target.isEmpty() ? QString() : QFileInfo(target).completeBaseName();
}

QString DockModel::displayNameForClass(const QString &windowClass)
{
    QString name = windowClass;
    name.replace(QLatin1Char('-'), QLatin1Char(' '));
    name.replace(QLatin1Char('_'), QLatin1Char(' '));
    if (!name.isEmpty())
        name[0] = name[0].toUpper();
    return name;
}
