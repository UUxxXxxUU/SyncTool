#pragma once

#include "memmonitor.h"
#include "remotetroubleshoot.h"

#include <QList>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QRect>
#include <QString>
#include <QVector>
#include <functional>

class QTimer;

namespace MemMon {

namespace LocalNative {

QString findAgentExecutable();
QString findHookDllPath();
bool isCurrentProcessElevated();
void setPreventSleep(bool enable);
enum class CursorPickResult {
    Found = 0,
    FoundViaTaskbar,
    SelfWindow,
    TaskbarSurface,
    TaskbarPinnedNotRunning,
    DesktopSurface,
    AccessDeniedOrNone
};

QString normalizeTaskbarButtonLabel(const QString &rawLabel);
int scoreTaskbarLabelMatch(const QString &normalizedLabel,
                           const QString &windowTitle,
                           const QString &exeBaseName,
                           const QString &fileDescription,
                           const QString &productName);

bool resolveProcessAtScreenPos(int screenX, int screenY, quint32 excludePid, TargetProcessInfo *out,
                               QRect *outWindowPhysRect = nullptr,
                               CursorPickResult *outResult = nullptr,
                               QString *outFailReason = nullptr);
bool resolveProcessAtCursor(quint32 excludePid, TargetProcessInfo *out,
                            QRect *outWindowPhysRect = nullptr,
                            CursorPickResult *outResult = nullptr,
                            QString *outFailReason = nullptr);
QVector<TargetProcessInfo> enumerateLocalProcesses(const QString &highlightDir = {});

} // namespace LocalNative

// 统一本机/远端原生探针控制器（全部通过 RrsMemAgent.exe + 可选 RrsMemHook64.dll 采集）。
class MemAgentClient : public QObject
{
    Q_OBJECT

public:
    explicit MemAgentClient(QObject *parent = nullptr);
    ~MemAgentClient() override;

    void setSyncBusyChecker(const std::function<bool(const QString &hostId, const QString &server)> &checker);

    bool isRunning() const { return m_running; }
    QString runId() const { return m_runId; }
    QString runDir() const { return m_runDir; }
    const MemRunConfig &config() const { return m_config; }
    quint32 activePid() const { return m_activePid; }
    QString activeProcessPath() const { return m_activeProcessPath; }
    QString activeStackEngine() const { return m_activeStackEngine; }
    QString hostSystemSummary() const { return m_hostSystemSummary; }

    // 进程枚举（本机异步调 RrsMemAgent --enum-processes；远端走 memmon-remote.ps1 拉起 RrsMemAgent）
    void requestProcessList(const MemRunConfig &target);

    // 探测 / 接管 / 停止远端正在运行的监控会话
    void probeRemoteSession(const MemRunConfig &target);
    bool attachToRemoteSession(const MemRunConfig &target,
                               const QString &existingRunId,
                               const QString &remoteUnc,
                               const QString &localRunDir,
                               QString *error = nullptr);
    void stopRemoteSession(const MemRunConfig &target,
                           const std::function<void(bool ok, const QString &message)> &done);

    // 生成共享目录便携采集包（内含 RrsMemAgent.exe + RrsMemHook64.dll + 一键启动脚本）
    bool deployPortableSharePackage(const MemRunConfig &target, QString *outDir, QString *error);

    // 启动 / 停止监控
    bool startMonitoring(const MemRunConfig &config, const QString &runId, const QString &runDir, QString *error);
    void stopMonitoring(const QString &reason = QStringLiteral("用户手动停止"));

    // 运行中即时控制指令（实时切换零侵入 ETW / 研发精准 Hook / pprof 设基准 / 采 Layer 1）
    void sendStartEtw();
    void sendStartHook(quint64 sampleBytes);
    void sendStopStackEngine();
    void sendSetBaseline();
    void sendCaptureLayer1();

signals:
    void processListReady(const QVector<TargetProcessInfo> &processes);
    void processListFailed(const QString &error, const RemoteTroubleshoot::Context &ctx);
    void remoteSessionDetected(const QString &runId, const QString &processName, quint32 pid, double elapsedSec, const QString &remoteUnc);

    void sampleReceived(const MemSample &sample);
    void layer1Received(const Layer1Snapshot &snapshot, bool isBaseline);
    void liveStacksRawReady(const LiveAllocProfile &rawProfile);
    void statusChanged(const QString &state, const QString &detail, const QString &stackEngine, const QString &engineMsg);
    void logMessage(const QString &line);
    void monitoringStopped(const QString &reason);
    void remoteErrorOccurred(const QString &error, const RemoteTroubleshoot::Context &ctx);

private:
    struct PollBatchResult
    {
        bool dirAccessible = false;
        qint64 nextCsvOffset = 0;
        QByteArray csvChunk;
        qint64 nextLayer1Offset = 0;
        QByteArray layer1Chunk;
        bool hasNewStacks = false;
        QDateTime stacksMtime;
        qint64 stacksSize = -1;
        QByteArray stacksRaw;
        QByteArray statusRaw;
    };

    void pollAgentDirectory();
    void pollAgentDirectorySync();
    void applyPollBatch(const PollBatchResult &batch);
    void archiveRemoteArtifacts();
    void writeCommandJson(const QJsonObject &cmdObj);
    void runRemoteControl(const QString &operation, const QJsonObject &extra,
                          const std::function<void(bool ok, const QJsonObject &resp, const QString &err)> &done);
    bool launchLocalAgent(const QString &workDir, bool requireElevation, QString *error);

    std::function<bool(const QString &, const QString &)> m_syncBusyChecker;
    MemRunConfig m_config;
    QString m_runId;
    QString m_runDir;
    QString m_agentWorkDir; // 本机为 m_runDir，远端为 \\server\ADMIN$\Temp\...\<runId> 或 share\.rrs-memmon\active
    bool m_running = false;
    bool m_stopEmitted = false;
    bool m_pollInFlight = false;
    int m_consecutivePollFailures = 0;
    quint32 m_activePid = 0;
    QString m_activeProcessPath;
    QString m_activeStackEngine = QStringLiteral("none");
    QString m_hostSystemSummary;

    qint64 m_csvOffset = 0;
    qint64 m_layer1Offset = 0;
    bool m_hasLayer1Baseline = false;
    QDateTime m_lastStacksMtime;
    qint64 m_lastStacksSize = -1;
    QString m_lastStatusKey;

    QPointer<QProcess> m_localAgentProc;
    QList<QPointer<QProcess>> m_remoteControlProcs;
    QTimer *m_pollTimer = nullptr;
};

} // namespace MemMon
