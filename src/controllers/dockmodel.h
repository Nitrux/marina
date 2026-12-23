// SPDX-License-Identifier: BSD-3-Clause
// Copyright 2026 Nitrux Latinoamericana S.C. <hello@nxos.org>

#pragma once

#include <QAbstractListModel>
#include <QByteArray>
#include <QFileSystemWatcher>
#include <QHash>
#include <QJsonArray>
#include <QLocalSocket>
#include <QProcess>
#include <QSet>
#include <QTimer>
#include <QVariant>

class DockModel final : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int dockWidth READ dockWidth NOTIFY dockWidthChanged)
    Q_PROPERTY(int dockHeight READ dockHeight NOTIFY dockHeightChanged)
    Q_PROPERTY(int iconSize READ iconSize NOTIFY iconSizeChanged)
    Q_PROPERTY(int edgeMargin READ edgeMargin NOTIFY edgeMarginChanged)
    Q_PROPERTY(QString screenPlacement READ screenPlacement NOTIFY screenPlacementChanged)
    Q_PROPERTY(QString configFile READ configFile CONSTANT)
    Q_PROPERTY(bool autoHide READ autoHide NOTIFY autoHideChanged)
    Q_PROPERTY(int autoHideDelay READ autoHideDelay NOTIFY autoHideDelayChanged)
    Q_PROPERTY(int launcherHoldDelay READ launcherHoldDelay NOTIFY launcherHoldDelayChanged)
    Q_PROPERTY(int launcherModeDuration READ launcherModeDuration NOTIFY launcherModeDurationChanged)
    Q_PROPERTY(bool launcherShortcutsEnabled READ launcherShortcutsEnabled NOTIFY launcherShortcutsEnabledChanged)
    Q_PROPERTY(bool showAboveFullscreen READ showAboveFullscreen NOTIFY showAboveFullscreenChanged)
    Q_PROPERTY(bool fullscreenActive READ fullscreenActive NOTIFY fullscreenActiveChanged)
    Q_PROPERTY(bool tilingEnabled READ tilingEnabled NOTIFY tilingEnabledChanged)
    Q_PROPERTY(bool compositorAvailable READ compositorAvailable NOTIFY compositorAvailableChanged)

public:
    enum Role
    {
        AppIdRole = Qt::UserRole + 1,
        NameRole,
        IconRole,
        RunningRole,
        ActiveRole,
        PinnedRole,
        WindowCountRole,
        LaunchableRole,
        ActiveWindowIndexRole,
        FloatingRole,
        MessageCountRole,
        LaunchingRole,
        SeparatorRole,
        RemovingRole,
        WindowAddressesRole
    };
    Q_ENUM(Role)

    explicit DockModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int dockWidth() const;
    int dockHeight() const;
    int iconSize() const;
    int edgeMargin() const;
    QString screenPlacement() const;
    QString configFile() const;
    bool autoHide() const;
    int autoHideDelay() const;
    int launcherHoldDelay() const;
    int launcherModeDuration() const;
    bool launcherShortcutsEnabled() const;
    bool showAboveFullscreen() const;
    bool fullscreenActive() const;
    bool fullscreenActiveOnScreen(const QString &screenName) const;
    bool tilingEnabled() const;
    bool compositorAvailable() const;

    Q_INVOKABLE void trigger(int row);
    Q_INVOKABLE void launchNew(int row);
    Q_INVOKABLE void launchPinnedNew(int row);
    Q_INVOKABLE void closeWindows(int row);
    Q_INVOKABLE void toggleFloating(int row);
    Q_INVOKABLE void togglePinned(int row);
    Q_INVOKABLE void movePinned(int fromRow, int toRow);
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void finishRemoval(const QString &appId);

signals:
    void dockWidthChanged();
    void dockHeightChanged();
    void iconSizeChanged();
    void edgeMarginChanged();
    void screenPlacementChanged();
    void autoHideChanged();
    void autoHideDelayChanged();
    void launcherHoldDelayChanged();
    void launcherModeDurationChanged();
    void launcherShortcutsEnabledChanged();
    void showAboveFullscreenChanged();
    void tilingEnabledChanged();
    void compositorAvailableChanged();
    void fullscreenActiveChanged();
    void workspaceChanged();
    void launchFailed(const QString &applicationName);

private slots:
    void updateLauncherEntry(const QString &applicationUri,
                             const QVariantMap &properties);

private:
    struct DesktopEntry
    {
        QString id;
        QString name;
        QString icon;
        QString executable;
        QString startupWmClass;
        QString desktopEntryName;
        bool terminal = false;
    };

    struct DockEntry
    {
        struct Window
        {
            QString address;
            bool active = false;
            bool floating = false;
        };

        QString appId;
        QString name;
        QString icon;
        QString executable;
        QList<Window> windows;
        bool terminal = false;
        bool active = false;
        bool pinned = false;
    };

    void initializeSettings();
    void reloadSettings();
    void reloadTilingSetting();
    void scheduleSettingsReload();
    void discoverDesktopEntries();
    void registerDesktopAlias(const QString &alias, const QString &desktopId);
    void registerDesktopIconAlias(const QString &alias, const QString &icon);
    QString desktopIconForWindow(const QString &windowClass) const;
    QString desktopIdForWindowClass(const QString &windowClass) const;
    QString desktopIdForLauncherUri(const QString &applicationUri) const;
    void activateWindow(const QString &address);
    void rebuild(const QJsonArray &clients);
    void applyClientReply(int exitCode, QProcess::ExitStatus exitStatus);
    void applyMonitorReply(int exitCode, QProcess::ExitStatus exitStatus);
    void applyActiveWindowReply(int exitCode, QProcess::ExitStatus exitStatus);
    void rebuildWhenReady();
    void savePinnedIds();
    void connectEventSocket();
    void scheduleEventSocketReconnect();
    void readEventSocket();
    void handleEventLine(const QByteArray &line);
    void collectProcessOutput(QProcess *process, QByteArray *output);
    bool launch(const DockEntry &entry);
    void setLaunching(const QString &appId, bool launching);
    static QString validatedIconSource(const QString &value);
    static QString normalizedId(const QString &value);
    static QString executableFromExec(const QString &exec);
    static QStringList commandFromExec(const QString &exec);
    static QString displayNameForClass(const QString &windowClass);
    static QStringList identityCandidates(const QString &value);
    static QString processNameFromPid(qint64 pid);

    QHash<QString, DesktopEntry> m_desktopEntries;
    QHash<QString, QString> m_desktopAliases;
    QHash<QString, QString> m_desktopIconAliases;
    QList<DockEntry> m_entries;
    QSet<QString> m_removingAppIds;
    QStringList m_pinnedIds;
    QString m_configFile;
    int m_dockWidth = 0;
    int m_dockHeight = 72;
    int m_iconSize = 48;
    int m_edgeMargin = 8;
    QString m_screenPlacement = QStringLiteral("all");
    bool m_autoHide = false;
    int m_autoHideDelay = 650;
    int m_launcherHoldDelay = 3000;
    int m_launcherModeDuration = 1000;
    bool m_launcherShortcutsEnabled = true;
    bool m_showAboveFullscreen = false;
    bool m_fullscreenActive = false;
    bool m_tilingEnabled = true;
    bool m_compositorAvailable = false;
    bool m_clientsReady = false;
    bool m_monitorsReady = false;
    bool m_activeWindowReady = false;
    bool m_refreshPending = false;
    QJsonArray m_lastClients;
    QJsonArray m_pendingClients;
    QString m_activeWindowAddress;
    QString m_pendingActiveWindowAddress;
    QSet<int> m_fullscreenMonitorIds;
    QSet<QString> m_closedWindowAddresses;
    QSet<QString> m_unfocusableWindowAddresses;
    QHash<int, QString> m_monitorNames;
    QHash<QString, int> m_cycleIndices;
    QHash<QString, qint64> m_launcherEntryCounts;
    QHash<QString, bool> m_launcherEntryCountVisible;
    QHash<QString, int> m_messageCounts;
    QSet<QString> m_launchingAppIds;
    QHash<QString, QTimer *> m_launchTimers;
    QString m_hyprctlProgram;
    QString m_terminalProgram;
    QProcess m_clientsProcess;
    QProcess m_monitorsProcess;
    QProcess m_activeWindowProcess;
    QByteArray m_clientsOutput;
    QByteArray m_monitorsOutput;
    QByteArray m_activeWindowOutput;
    QTimer m_clientsTimeoutTimer;
    QTimer m_monitorsTimeoutTimer;
    QTimer m_activeWindowTimeoutTimer;
    QLocalSocket m_eventSocket;
    QByteArray m_eventBuffer;
    QTimer m_eventRefreshTimer;
    QTimer m_eventReconnectTimer;
    QTimer m_refreshTimer;
    QFileSystemWatcher m_settingsWatcher;
    QTimer m_settingsReloadTimer;
};
