#pragma once

#include "appconfig.h"
#include "roundedwindow.h"
#include "syncactivityindicator.h"

#include <atomic>
#include <memory>
#include <QByteArray>
#include <QColor>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QHash>
#include <QMainWindow>
#include <QPointer>
#include <QSet>
#include <QSystemTrayIcon>
#include <QStringList>
#include <QUrl>
#include <QVersionNumber>
#include <QVector>

QT_BEGIN_NAMESPACE
class QAction;
class QCheckBox;
class QCloseEvent;
class QComboBox;
class QDialog;
class QEvent;
class QFile;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QMenu;
class QNetworkAccessManager;
class QNetworkReply;
class QPoint;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTableWidgetItem;
class QThread;
class QTimer;
QT_END_NAMESPACE

class ProcessResourceMonitor;
class NetworkResourceMonitor;
struct SyncCancelContext;
class SyncWorker;
namespace Dumps { class Monitor; }
namespace MemMon { class MemMonitorDialog; }
class ShortcutManager;
class RecentCopyPreview;
class SyncCompletionToast;
class FeedbackDialog;
class RemoteDebugger;
namespace Ui { class MainWindow; }

// 更新说明中的一个分类，例如“修复问题”“新增功能”。
struct UpdateNoteSection
{
    QString title;
    QStringList items;
};

class MainWindow : public RoundedMainWindow
{
    Q_OBJECT
    Q_PROPERTY(QColor linkFastColor MEMBER m_linkFastColor)
    Q_PROPERTY(QColor linkLimitedColor MEMBER m_linkLimitedColor)
    Q_PROPERTY(QColor linkSlowColor MEMBER m_linkSlowColor)
    Q_PROPERTY(QColor linkUnknownColor MEMBER m_linkUnknownColor)

public:
    explicit MainWindow(QWidget *parent = nullptr, const QString &configPath = QString(), bool manageSystemStartup = true);
    ~MainWindow() override;

protected:
    bool event(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
#ifdef Q_OS_WIN
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    bool nativeEvent(const QByteArray &eventType, void *message, qintptr *result) override;
#else
    bool nativeEvent(const QByteArray &eventType, void *message, long *result) override;
#endif
#endif

private slots:
    void browseReleaseDir();
    void addOrUpdateHost(bool updateExisting);
    void removeSelectedHost();
    void clearHostEditor();
    void loadSelectedHostToEditor();
    void saveConfiguration();
    void syncNow();
    void stopAllOperations();
    void checkForUpdates();
    void addFileType();
    void removeSelectedFileType();
    void handleTypeItemChanged(QListWidgetItem *item);
    void populateHostModes(QMenu *menu, int row);
    void applyHostMode(int row, const HostEntry &mode);
    void displayEditorMode(const HostEntry &host);
    void expireElapsedHostModes(const QString &completedOnce = {});
    void handleHostTableCellClicked(int row, int column);
    void handleHostTableCellDoubleClicked(int row, int column);
    void showHostTableContextMenu(const QPoint &position);
    void handleWorkerProgress(const QString &hostId, int percent, const QString &detail);
    void handleWorkerState(const QString &hostId,
                           int state,
                           int mismatchPercent,
                           const QString &statusText,
                           const QString &detail,
                           const QString &detailTooltip);
    void handleWorkerFinished(const QString &hostId);
    void refreshLastSyncTimes();
    void pollForChanges();
    void trayIconActivated(QSystemTrayIcon::ActivationReason reason);
    void realExit();
    void onReleaseDirEditFinished(bool explicitSelection);

private:
    friend class SyncTests;

    struct RowWidgets
    {
        QProgressBar *progressBar = nullptr;
    };

    struct HostRuntimeState
    {
        bool hasState = false;
        int state = 0;
        int mismatchPercent = 0;
        QString statusText;
        QString detail;
        QString detailTooltip;
        int progressPercent = 0;
    };

    void setupUi();
    void showPreferences();
    void applyShortcuts();
    bool applyPreferences(const AppConfig &preferences, QString *errorMessage);
    void updateSettingsSummary();
    void refreshTheme();
    void showUsageTips();
    void showFeatureGuide(bool interactive);
    void maybeShowFeatureGuide();
    void showRemoteDebugger();
    void showMemMonitor(int hostRow = -1);
    void setPasswordVisible(bool visible);
    void scanNetworkHosts();
    void showHostnameHelp();
    void showNotice(const QString &title, const QString &message, bool warning, const QString &details = {});
    void updateUptime();
    void showResourceUsage();
    void saveExclusions();
    void showExclusionsExample();
    void editSyncRule(bool editExisting);
    void removeSyncRule();
    void refreshRuleTable();
    void refreshSyncTabBadges();
    void openShareInExplorer(const QString &sharePath);
    void updateRulePreview();
    void syncRulesChanged();
    void startUpdateCheck(bool interactive);
    void requestUpdateInfo(bool useRawFallback);
    void finishUpdateCheck(const QString &errorMessage = QString());
    void showAvailableUpdate();
    void updateUpdateIndicators();
    void stopUpdateChecks();
    void openUpdateUrl(const QUrl &url);
    void showUpdateHistoryLink(const QString &message);
    void startInstallerDownload(bool interactive);
    void requestInstallerChecksum();
    void requestInstallerFile(const QString &expectedSha256);
    bool appendInstallerChunk(QNetworkReply *reply);
    void failInstallerDownload(const QString &errorMessage);
    void abortInstallerDownload();
    void finishInstallerDownload();
    void setUpdateDialogStatus(const QString &text, int percent = -1);
    bool isReadyInstallerCurrent() const;
    bool installSilentUpdateIfIdle();
    bool canUsePatchUpdate(const QVersionNumber &currentVersion) const;
    bool launchInstaller(bool silent, QString *errorMessage);
    bool launchPatchUpdater(bool silent, QString *errorMessage);
    bool ensureRcloneComponentAvailable(QWidget *dialogParent = nullptr);
    void installUpdateNow();
    void loadConfiguration();
    void applyConfigToUi();
    void applyActiveProfileToUi();
    void applyHostTableColumnWidths();
    void saveHostTableColumnWidths();
    void refreshReleaseProfilesUi();
    void refreshCopySettingsUi();
    void saveCopySettings();
    void switchReleaseProfile(const QString &profileId);
    void createReleaseProfile();
    void renameReleaseProfile();
    void removeReleaseProfile();
    void toggleActiveProfileEnabled(bool enabled);
    void importHostsFromOtherProfiles();
    QVector<HostEntry> allConfiguredHosts() const;
    QString activeProfileName() const;
    int hostRowForId(const QString &hostId) const;
    bool findRemoteConflict(const AppConfig &config, QString *conflictMessage) const;
    void collectUiToConfig();
    void refreshTypeList();
    void refreshHostTable();
    void updateDumpBadge(int row);
    void showDumps(const HostEntry &host);
    Dumps::Monitor *m_dumps = nullptr;
    quint64 m_dumpCopyRequest = 0;
    void refreshHostLinks();
    bool handleWorkerCopySucceeded(const QString &hostId, const QDateTime &completedUtc, quint64 revision);
    void addToReleaseDirHistory(const QString &path);
    void removeReleaseDirHistory(const QString &path);
    void refreshReleaseDirHistory(const QString &currentText);
    void updateHostRow(int row,
                       int state,
                       int mismatchPercent,
                       const QString &statusText,
                       const QString &detail,
                       const QString &detailTooltip,
                       int progressPercent);
    void updateCopyActivityForHostState(const QString &hostId, int state);
    SyncProgressSummary currentSyncProgressSummary() const;
    void updateSyncProgressIndicators();
    QColor colorForState(int state, int mismatchPercent) const;
    QString normalizedExtension(const QString &value) const;
    QVector<int> targetRows() const;
    void copyHostNameFromRow(int row);
    void requestAutoSync(const QString &statusMessage);
    void requestManualSync(bool strict);
    void positionFeedbackUnreadBadge();
    void startOperations(bool performCopy, bool backgroundPoll = false, bool fromShortcut = false,
                         const QString &onlyProfileId = QString(), bool strict = false);
    bool hasRunningWorkers() const;
    bool hasActiveCopyWorkers() const;
    void updateSyncLockState();
    void requestWorkerToStop(const QString &hostId);
    void requestWorkersToStop();
    void finishExit();
    void updateTimerInterval();
    bool isSystemAutoStartEnabled() const;
    bool setSystemAutoStartEnabled(bool enabled, QString *errorMessage = nullptr) const;

    std::unique_ptr<Ui::MainWindow> m_ui;
    std::unique_ptr<ShortcutManager> m_shortcuts;
    std::unique_ptr<SyncCompletionToast> m_syncCompletionToast;
    FeedbackDialog *m_feedback = nullptr;
    QPushButton *m_feedbackUnreadBadge = nullptr;
    int m_feedbackUnreadCount = 0;
    AppConfig m_config;
    QString m_configPath;
    bool m_manageSystemStartup = true;
    QHash<QString, HostRuntimeState> m_hostRuntimeStates;
    QString m_lastShareOpenPath;
    QElapsedTimer m_shareOpenClickTimer;
    QElapsedTimer m_uptime;
    bool m_isOpeningShare = false;
    bool m_isRefreshingTable = false;
    bool m_isApplyingColumnWidths = false;
    bool m_isRefreshingProfiles = false;
    bool m_featureGuideCheckedOnShow = false;
    bool m_pendingSyncAfterCurrentRun = false;
    bool m_pendingStrictSync = false;
    bool m_startupCheckPending = true;
    bool m_pendingShortcut = false;
    bool m_backgroundTasksPaused = false;
    bool m_isClosing = false;
    bool m_exitFinished = false;
    QString m_pendingSyncStatusMessage;

    QComboBox *m_releaseDirEdit = nullptr;
    QListWidget *m_typeList = nullptr;
    QLineEdit *m_newTypeEdit = nullptr;
    QPointer<QDialog> m_usageTipsDialog;
    QPointer<QDialog> m_featureGuideDialog;
    QPointer<QDialog> m_preferencesDialog;
    QTimer *m_columnWidthSaveTimer = nullptr;
    RemoteDebugger *m_remoteDebugger = nullptr;
    QPointer<MemMon::MemMonitorDialog> m_memMonitorDialog;
    QHash<QString, QString> m_lastNotifiedDumpByHost;
    QNetworkAccessManager *m_updateNetworkManager = nullptr;
    QPointer<QNetworkReply> m_updateReply;
    QTimer *m_updateCheckTimer = nullptr;
    bool m_updateCheckInProgress = false;
    bool m_updateCheckInteractive = false;
    bool m_updateDialogOpen = false;
    QString m_availableUpdateVersion;
    QString m_availableUpdateNotes;
    QUrl m_availableUpdateUrl;
    QUrl m_availableReleaseUrl;
    QUrl m_availableInstallerUrl;
    QUrl m_availablePatchUrl;
    QString m_availableMinPatchBaseVersion;
    QVector<UpdateNoteSection> m_availableUpdateSections;
    QString m_dismissedUpdateVersion;

    // 安装包下载状态：先下载 .sha256 校验文件，再下载安装包并边下边计算摘要。
    QPointer<QNetworkReply> m_installerReply;
    QFile *m_installerFile = nullptr;
    std::unique_ptr<QCryptographicHash> m_installerHash;
    QString m_installerDownloadVersion;
    QUrl m_installerDownloadUrl;
    bool m_installerDownloadInteractive = false;
    QString m_installerProgressText;
    int m_installerProgressPercent = 0;
    bool m_installAfterDownload = false;
    QString m_readyInstallerPath;
    QString m_readyInstallerVersion;
    bool m_installerDownloadIsPatch = false;
    bool m_readyInstallerIsPatch = false;
    bool m_isInstallingUpdate = false;
    QString m_silentInstallFailedVersion;
    QPointer<QDialog> m_updateDialog;
    QPointer<QProgressBar> m_updateDialogProgress;
    QPointer<QLabel> m_updateDialogStatus;
    QPointer<QPushButton> m_updateDialogInstallButton;

    HostEntry m_editorMode;
    QLineEdit *m_hostNameEdit = nullptr;
    QLineEdit *m_hostPathEdit = nullptr;
    QLineEdit *m_hostUserEdit = nullptr;
    QLineEdit *m_hostPasswordEdit = nullptr;

    QTableWidget *m_hostTable = nullptr;
    QTimer *m_pollTimer = nullptr;
    std::shared_ptr<ProcessResourceMonitor> m_resourceMonitor;
    std::shared_ptr<NetworkResourceMonitor> m_networkMonitor;
    QColor m_linkFastColor, m_linkLimitedColor, m_linkSlowColor, m_linkUnknownColor;
    QPointer<QDialog> m_resourceUsageDialog;
    RecentCopyPreview *m_copyPreview = nullptr;

    QHash<QString, RowWidgets> m_rowWidgets;
    struct CheckDisplay { quint64 revision = 0; QByteArray signature; };
    QHash<QString, CheckDisplay> m_checkDisplays;
    QHash<QString, QThread *> m_runningThreads;
    QHash<QString, QPointer<SyncWorker>> m_runningWorkers;
    QHash<QString, std::shared_ptr<std::atomic<bool>>> m_cancellationFlags;
    QHash<QString, std::shared_ptr<SyncCancelContext>> m_cancelContexts;
    QHash<QString, std::shared_ptr<std::atomic<bool>>> m_verificationYieldFlags;
    QSet<QString> m_activeCopyHostIds;
    QSet<QString> m_strictRunningHostIds;
    QHash<QString, quint64> m_deferredCopies;
    QSet<QString> m_stoppingHostIds;
    QSet<QString> m_hostsCopying;
    QSet<QString> m_notifiedProxyConflictServers;
    bool m_syncControlsLocked = false;
    QHash<QWidget *, QString> m_savedSyncLockToolTips;
    QString m_stopButtonDefaultText;
    QLabel *m_syncEtaLabel = nullptr;
    struct HostCopySpeedState {
        double activeBytesPerSecond = -1.0;
        qint64 activeElapsedMs = 0;
        qint64 etaSeconds = -1;
        double lastBytesPerSecond = -1.0;
        QDateTime lastUpdated;
    };
    QHash<QString, HostCopySpeedState> m_hostCopySpeeds;
    QHash<QString, quint64> m_syncContextRevisions;

    SyncActivityIndicator m_copyActivity;
    QSystemTrayIcon *m_trayIcon = nullptr;
    QMenu *m_trayMenu = nullptr;
    QAction *m_showAction = nullptr;
    QAction *m_exitAction = nullptr;
};
