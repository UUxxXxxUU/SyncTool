#pragma once

#include "appconfig.h"
#include "memagentclient.h"
#include "memmonitor.h"
#include "memreportgenerator.h"
#include "memsymbolizer.h"
#include "remotetroubleshoot.h"
#include "roundedwindow.h"

#include <QHash>
#include <QVector>
#include <QWidget>
#include <functional>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QTabWidget;
class QTableWidget;
class QTextBrowser;
class QTimer;

namespace MemMon {

class WindowCrosshairButton;

// 原生 QPainter 自适应缩放双趋势图（默认按数据范围智能放大，支持一键切回从 0 起算 + 悬停读数 + 事件标记）。
class MemTrendChartWidget : public QWidget
{
    Q_OBJECT

public:
    explicit MemTrendChartWidget(QWidget *parent = nullptr);

    void setData(const QVector<MemSample> &samples, const QVector<MemTimelineMarker> &markers);
    void appendSample(const MemSample &sample);
    void setMarkers(const QVector<MemTimelineMarker> &markers);
    void setZeroBaseline(bool zeroBase);
    void setHostCpuCores(int cores);
    void clearData();

protected:
    void paintEvent(QPaintEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;

private:
    QVector<MemSample> m_samples;
    QVector<MemTimelineMarker> m_markers;
    bool m_zeroBaseline = false;
    int m_hostCpuCores = 0;
    int m_hoverIndex = -1;
};

// 纯 C++ 原生探针（默认 64KB 泊松无偏采样 / 全量精准 Hook / 零侵入只读 + DbgHelp PDB）内存泄漏监控工作台。
class MemMonitorDialog : public RoundedDialog
{
    Q_OBJECT

public:
    explicit MemMonitorDialog(QWidget *parent = nullptr);
    ~MemMonitorDialog() override;

    void setHosts(const QVector<HostEntry> &hosts, const QString &localReleaseDir, int selectHostIndex = -1);
    void setSyncBusyChecker(const std::function<bool(const QString &hostId, const QString &server)> &checker);

    bool isMonitoringActive() const;
    QVector<ActiveMonitorInfo> activeMonitors() const;

    // 主窗口联动：同步/Dump 时间轴标记、同步前归档远端 PDB、停止指定主机监控、VS 远程附加联动直启监控
    void recordExternalMarker(const QString &hostId, const QString &server, const QString &kind, const QString &label);
    int archiveRemotePdbsForMonitor(const QString &hostId, const QString &server);
    void stopMonitoringForHost(const QString &hostId, const QString &server, const QString &reason);
    void stopActiveMonitoring(const QString &reason);
    bool startMonitoringForAttachedProcess(int selectHostIndex,
                                           const QString &processName,
                                           quint32 pid,
                                           const QString &processPath,
                                           StackEngineMode engine,
                                           quint64 hookSampleBytes,
                                           QString *error = nullptr);

    static void showHelpDialog(QWidget *parent = nullptr);
    static int onboardingTourVersion();

    void startOnboardingTour();
    bool isOnboardingTourVisible() const;

signals:
    void activeMonitorStateChanged();
    void hiddenWhileRunning();

protected:
    void showEvent(QShowEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private:
    void setupUi();
    void updateControlStates();
    void updateIdleSummaryText();
    void updateElapsedLabel();
    int resolvedHostCpuCores() const;
    void updateKpiCards();
    void refreshAnalysisTab();
    void refreshLiveStacksTab();
    void refreshSelectedStackDetail();
    void refreshCycleTable();
    void appendLogLine(const QString &line);
    void saveCurrentManifest(bool completed);
    void generateHtmlReport(bool openAfter, bool interim = false);

    MemRunConfig buildCurrentRunConfig() const;
    void onTargetChanged();
    void onPickProcessClicked();
    void onStartOrStopClicked();
    void onApplyStackEngineClicked();
    void onSetBaselineClicked();
    void onReparseWithCustomPdb();
    void onInterimReportClicked();
    void onOpenLatestReport();
    void onOpenRunDir();
    void onExportBundleClicked();
    void onShowHistoryDialog();
    void onStartCycleGroup();
    void onRecordCycleRound();
    void onEndCycleGroup();
    void openLocalSourceLine(const QString &sourceFile, int line);

    QVector<HostEntry> m_hosts;
    QString m_localReleaseDir;
    TargetProcessInfo m_selectedProcess;
    bool m_waitForStartSelected = false;
    QString m_detectedRemoteRunId;
    QString m_detectedRemoteProcName;
    quint32 m_detectedRemotePid = 0;
    QString m_detectedRemoteUnc;
    RemoteTroubleshoot::Context m_lastTroubleshoot;

    MemAgentClient *m_client = nullptr;
    NativeSymbolizerRunner *m_symbolizer = nullptr;
    bool m_symbolizing = false;
    bool m_hasPendingRawProfile = false;
    LiveAllocProfile m_pendingRawProfile;

    QString m_runId;
    QString m_runDir;
    QString m_latestReportHtml;
    QDateTime m_monitorStartedUtc;
    double m_finalElapsedSec = 0.0;
    bool m_baselineSetInRun = false;
    bool m_generatingReport = false;
    bool m_pendingFinalReport = false;
    bool m_pendingFinalOpenAfter = false;
    QTimer *m_elapsedTimer = nullptr;
    MemRunConfig m_activeConfig;
    QVector<MemSample> m_samples;
    QVector<MemTimelineMarker> m_markers;
    MemVerdict m_verdict;
    Layer1Snapshot m_layer1Base;
    Layer1Snapshot m_layer1Latest;
    Layer1Diff m_layer1Diff;
    QVector<Layer1Snapshot> m_layer1History;
    LiveAllocProfile m_liveProfile;
    QHash<QString, QVector<qint64>> m_funcCheckpoints;
    qint64 m_lastFuncCheckpointMs = 0;
    qint64 m_checkpointIntervalMs = 20000;
    int m_checkpointRoundCount = 0;
    QVector<CycleGroup> m_cycleGroups;
    bool m_cycleActive = false;
    double m_cyclePeakMB = 0.0;

    // 顶部目标与引擎控制
    QComboBox *m_targetCombo = nullptr;
    QCheckBox *m_sharePortableCheck = nullptr;
    QLineEdit *m_processEdit = nullptr;
    WindowCrosshairButton *m_crosshairBtn = nullptr;
    QPushButton *m_pickProcessBtn = nullptr;
    QComboBox *m_engineCombo = nullptr;
    QSpinBox *m_intervalSpin = nullptr;
    QComboBox *m_durationCombo = nullptr;
    QLineEdit *m_customPdbEdit = nullptr;
    QPushButton *m_browsePdbBtn = nullptr;
    QCheckBox *m_autoBaselineCheck = nullptr;
    QPushButton *m_startStopBtn = nullptr;
    QPushButton *m_advancedToggleBtn = nullptr;
    QWidget *m_advancedPanel = nullptr;
    QPushButton *m_historyBtn = nullptr;
    QPushButton *m_tourBtn = nullptr;
    QPushButton *m_helpBtn = nullptr;
    QWidget *m_tourOverlay = nullptr;
    bool m_onboardingChecked = false;

    // 状态条与快捷动作
    QLabel *m_riskBadge = nullptr;
    QLabel *m_elapsedLabel = nullptr;
    QLabel *m_statusLabel = nullptr;
    QPushButton *m_reconnectRemoteBtn = nullptr;
    QPushButton *m_stopRemoteBtn = nullptr;
    QPushButton *m_troubleshootBtn = nullptr;
    QPushButton *m_baselineBtn = nullptr;
    QPushButton *m_applyEngineBtn = nullptr;
    QPushButton *m_interimReportBtn = nullptr;
    QPushButton *m_openReportBtn = nullptr;
    QPushButton *m_openDirBtn = nullptr;
    QPushButton *m_exportBundleBtn = nullptr;

    // KPI 卡片
    QLabel *m_kpiPrivVal = nullptr;
    QLabel *m_kpiPrivSub = nullptr;
    QLabel *m_kpiSlopeVal = nullptr;
    QLabel *m_kpiSlopeSub = nullptr;
    QLabel *m_kpiWsVal = nullptr;
    QLabel *m_kpiWsSub = nullptr;
    QLabel *m_kpiCpuVal = nullptr;
    QLabel *m_kpiCpuSub = nullptr;
    QLabel *m_kpiResVal = nullptr;
    QLabel *m_kpiResSub = nullptr;
    QLabel *m_kpiStackVal = nullptr;
    QLabel *m_kpiStackSub = nullptr;

    // 自适应趋势图
    MemTrendChartWidget *m_chart = nullptr;
    QCheckBox *m_zeroBaseCheck = nullptr;

    // 4 个功能页签
    QTabWidget *m_tabs = nullptr;
    QTextBrowser *m_analysisBrowser = nullptr;
    QLabel *m_stackSummaryLabel = nullptr;
    QPushButton *m_reparsePdbBtn = nullptr;
    QTableWidget *m_funcTable = nullptr;
    QPlainTextEdit *m_stackDetailEdit = nullptr;
    QPushButton *m_copyStackBtn = nullptr;

    // 业务循环
    QLineEdit *m_cycleNameEdit = nullptr;
    QDoubleSpinBox *m_cycleLimitSpin = nullptr;
    QPushButton *m_cycleStartBtn = nullptr;
    QPushButton *m_cycleRecordBtn = nullptr;
    QPushButton *m_cycleEndBtn = nullptr;
    QLabel *m_cycleVerdictLabel = nullptr;
    QTableWidget *m_cycleTable = nullptr;

    // 运行日志
    QPlainTextEdit *m_logEdit = nullptr;
};

} // namespace MemMon
