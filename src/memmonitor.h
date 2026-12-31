#pragma once

#include "appconfig.h"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QtGlobal>

namespace MemMon {

enum class TargetMode {
    Local,
    RemoteScheduledTask,
    RemoteShare
};

enum class StackEngineMode {
    None,           // 仅趋势 + Layer 1 虚拟内存构成
    ZeroIntrusionEtw, // 默认主引擎：零侵入实时双源 ETW（VirtualAlloc + Heap）
    DevPrecisionHook  // 可选研发模式：IAT Hook（全量 0 丢包 / 泊松采样）
};

struct TargetProcessInfo
{
    quint32 pid = 0;
    QString name;
    QString imagePath;
    QString arch;              // "x64", "x86", "ARM64"
    int sessionId = -1;
    QString windowTitle;
    qint64 startTimeUtcTicks = 0;
    double privateMB = 0.0;
    double wsMB = 0.0;
    int handles = -1;
    int threads = -1;
    int gdi = -1;
    int user = -1;
    bool inShareDir = false;

    QString processKey() const;
    QString displayLabel() const;
};

struct MemSample
{
    int batch = 0;
    int idx = 0;
    qint64 timestampUtcMs = 0;
    QString timestampText;     // "yyyy-MM-dd HH:mm:ss"
    double elapsedSec = 0.0;
    quint32 pid = 0;
    QString processKey;
    double privateMB = 0.0;
    double wsMB = 0.0;
    int handles = -1;
    int threads = -1;
    int gdi = -1;
    int user = -1;
    double cpuPercent = -1.0;
    double gpuDedicatedMB = -1.0;
    double gpuSharedMB = -1.0;
    bool gap = false;
};

struct MemTimelineMarker
{
    double elapsedSec = 0.0;
    QString timeText;
    QString kind;              // "Restart", "Sync", "Dump", "Baseline", "Engine", "Cycle"
    QString label;
};

struct MemRunConfig
{
    TargetMode mode = TargetMode::Local;
    QString hostId;            // "__local__" 表示本机
    QString hostName;
    QString server;
    QString sharePath;
    QString username;
    QString password;
    QString localReleaseDir;

    QString targetName;
    QString targetPath;
    quint32 initialPid = 0;
    qint64 initialStartTicks = 0;
    QString targetArch = QStringLiteral("x64");
    bool waitForStart = false;

    int durationHours = 24;    // 0 表示不限时长
    int sampleIntervalSec = 5;
    int layer1IntervalSec = 60;
    double warmupMinutes = 5.0;
    double minSteadyHours = 0.1;

    StackEngineMode stackEngine = StackEngineMode::DevPrecisionHook;
    quint64 hookSampleBytes = 65536; // 默认 64KB Chrome 同款泊松无偏采样；0 = 全量 0 丢包
    int autoBaselineSec = 120;   // >0 = 监控满 N 秒后自动设为对比基准（免人工操作，滤除起步缓存）

    QString customSymbolDirs;  // 多个本地 PDB 目录，用 ';' 分隔
};

struct LinearTrend
{
    int count = 0;
    double first = 0.0;
    double last = 0.0;
    double minVal = 0.0;
    double maxVal = 0.0;
    double slope = 0.0;        // 单位 / 小时
    double intercept = 0.0;
    double r2 = 0.0;
    double mono = 0.0;
    double growth = 0.0;
};

struct WindowAnalysis
{
    int minutes = 0;           // 15 / 60 / 180
    bool ready = false;
    int count = 0;
    double spanMinutes = 0.0;
    LinearTrend trend;
    bool hasBaseline = false;
    LinearTrend baseline;
};

struct SegmentAnalysis
{
    int segmentIndex = 1;
    quint32 pid = 0;
    QString processKey;
    QString startTimeText;
    QString endTimeText;
    QString splitReason;
    int totalSamples = 0;
    double totalHours = 0.0;
    double steadyHours = 0.0;
    double warmupRemainSec = 0.0;
    bool inWarmup = false;

    LinearTrend priv;
    LinearTrend ws;
    LinearTrend handles;
    LinearTrend threads;
    LinearTrend gdi;
    LinearTrend user;
    LinearTrend gpuDedicated;
    LinearTrend gpuShared;
    LinearTrend cpu;
    bool hasBaseline = false;
    LinearTrend baseline;
    QVector<WindowAnalysis> windows;

    int level = -1;            // -1=预热/观察中, 0=正常, 1=轻微/趋稳, 2=疑似, 3=高风险
    QString title;
    QString reason;
    bool hasProjection = false;
    double projection24h = 0.0;
    QStringList alerts;
};

struct BucketSummary
{
    int bucketIndex = 0;
    QString startTimeText;
    QString endTimeText;
    int sampleCount = 0;
    double minPrivMB = 0.0;
    double avgPrivMB = 0.0;
    double maxPrivMB = 0.0;
    double deltaPrivMB = 0.0;
    double avgWsMB = 0.0;
    double avgHandles = -1.0;
};

struct MemVerdict
{
    bool ok = false;
    QString reason;
    int level = -1;
    QString title;
    double steadyHours = 0.0;
    bool hasProjection = false;
    double projection24h = 0.0;
    QStringList alerts;
    int mainSegmentIndex = -1;
    QVector<SegmentAnalysis> segments;
    QVector<BucketSummary> buckets;
    int totalSamples = 0;
    double avgIntervalSec = 0.0;
    double maxIntervalSec = 0.0;
    int gapCount = 0;
    int restartCount = 0;
};

// ===== 业务循环复测（5 轮快速复现）=====
struct CyclePoint
{
    int number = 0;
    QString timeText;
    double elapsedSec = 0.0;
    double peakMB = 0.0;
    double privateMB = 0.0;
    double wsMB = 0.0;
    double deltaMB = 0.0;
    double cumulativeMB = 0.0;
    int handles = -1;
    int threads = -1;
    int gdi = -1;
    int user = -1;
    int handleDelta = 0;
    int threadDelta = 0;
    int gdiDelta = 0;
    int userDelta = 0;
};

struct CycleGroup
{
    int id = 1;
    QString name;
    quint32 pid = 0;
    int periodSec = 0;
    int delaySec = 3;
    double limitMB = 0.10;
    QString startedText;
    QString endReason;
    QVector<CyclePoint> points;
};

struct CycleVerdict
{
    bool suspect = false;
    QString title;
    QString detail;
    double slopePerCycle = 0.0;
    double r2 = 0.0;
    int rises = 0;
    int intervals = 0;
    int tailRises = 0;
    QStringList resourceAlerts;
};

// ===== Layer 1 虚拟内存构成与线程模块归因 =====
struct VmRegionInfo
{
    QString baseAddressHex;
    double sizeMB = 0.0;
    QString protect;
};

struct NamedSizeInfo
{
    QString name;
    double sizeMB = 0.0;
    int regionCount = 0;
};

struct ThreadModuleCount
{
    QString moduleName;
    int count = 0;
};

struct Layer1Snapshot
{
    bool ok = false;
    QString error;
    QString timestampText;
    quint32 pid = 0;
    double privateTotalMB = 0.0;
    double privateSmallMB = 0.0;
    double privateLargeMB = 0.0;
    int privateLargeCount = 0;
    double mappedMB = 0.0;
    double imageMB = 0.0;
    double reserveMB = 0.0;
    int moduleCount = 0;
    int totalThreads = 0;
    QVector<VmRegionInfo> topLargePrivate;
    QVector<NamedSizeInfo> topMappedFiles;
    QVector<ThreadModuleCount> threadsByModule;
};

struct Layer1Diff
{
    bool valid = false;
    QString baseTimeText;
    QString currentTimeText;
    double deltaPrivateTotalMB = 0.0;
    double deltaPrivateSmallMB = 0.0;
    double deltaPrivateLargeMB = 0.0;
    int deltaPrivateLargeCount = 0;
    double deltaMappedMB = 0.0;
    double deltaImageMB = 0.0;
    double deltaReserveMB = 0.0;
    int deltaTotalThreads = 0;
    QVector<ThreadModuleCount> threadModuleDeltas;
    QVector<NamedSizeInfo> mappedFileDeltas;
};

// ===== 原生双引擎实时调用栈与符号化结果（ETW / Hook 统一模型）=====
struct AgentModuleEntry
{
    QString name;
    QString fullPath;
    quint64 baseAddress = 0;
    quint64 size = 0;
    QString pdbName;
    QString guidAge;
    QString fileVersion;       // PE VS_FIXEDFILEINFO 文件版本号（如 "2.3.1.45"）
    QString peTimestamp;       // PE COFF TimeDateStamp 编译链接时间
    QString fileMtime;         // 磁盘文件修改时间
    quint64 fileSize = 0;      // 磁盘文件字节大小
    // 符号解析阶段回填的 PDB 审计结果：
    bool usedInStacks = false;
    QString pdbMatchStatus;    // "matched" / "mismatch" / "missing" / "no_rsds"
    QString pdbMatchDetail;
    QString resolvedPdbPath;
    QString resolvedPdbMtime;
    QString resolvedPdbGuidAge;
};

struct RawFrameRef
{
    int moduleIndex = -1;      // -1 表示未知模块，rva 为绝对地址
    quint64 rvaOrAddr = 0;
};

struct ResolvedFrame
{
    QString moduleName;
    QString functionName;      // 无符号时为 "module+0xRVA"
    QString sourceFile;
    int sourceLine = 0;
    quint64 rva = 0;
    bool hasSymbol = false;
    bool isRuntime = false;

    QString formatLine() const;
};

struct AllocStackRecord
{
    QString kind;              // "Heap", "CRT", "VirtualAlloc", "CoTaskMem"
    qint64 liveBytes = 0;
    qint64 liveCount = 0;
    qint64 deltaBytes = 0;     // 相对 pprof 基准的净增字节
    qint64 deltaCount = 0;
    qint64 ageSec = 0;
    QVector<RawFrameRef> rawFrames;
    QVector<ResolvedFrame> frames;
    int ownerFrameIndex = -1;
    QString ownerModule;
    QString ownerFunction;
    QString ownerSourceFile;
    int ownerSourceLine = 0;
    bool ownerHasSymbol = false;
    QString callerModule;
    QString callerFunction;
    QString callerSourceFile;
    int callerSourceLine = 0;
};

struct AllocFunctionSummary
{
    QString module;
    QString moduleVersion;
    QString function;
    QString kind;
    QString sourceFile;
    int sourceLine = 0;
    bool hasSymbol = false;
    QString callerModule;
    QString callerFunction;
    QString callerSourceFile;
    int callerSourceLine = 0;
    qint64 liveBytes = 0;
    qint64 liveCount = 0;
    qint64 deltaBytes = 0;
    qint64 deltaCount = 0;
    qint64 maxAgeSec = 0;
    int checkpointCount = 0;
    int risingSteps = 0;
    bool sustainedGrowth = false;
    QVector<AllocStackRecord> stacks;
};

struct AllocModuleSummary
{
    QString module;
    QString moduleVersion;
    qint64 liveBytes = 0;
    qint64 deltaBytes = 0;
    qint64 liveCount = 0;
    qint64 deltaCount = 0;
    int functionCount = 0;
    bool hasSustained = false;
    QString topFunction;
};

struct LiveAllocProfile
{
    bool valid = false;
    QString engine;            // "ETW" 或 "Hook"
    quint32 pid = 0;
    QString timestampText;
    quint64 sampleBytes = 0;   // 0 = 全量 0 丢包，>0 = 泊松采样字节步长
    quint64 totalAllocEvents = 0;
    quint64 totalFreeEvents = 0;
    quint64 lostEvents = 0;
    qint64 totalLiveBytes = 0;
    qint64 totalLiveCount = 0;
    qint64 totalDeltaBytes = 0;
    qint64 totalDeltaCount = 0;
    bool symbolsResolved = false;
    bool hasMissingSymbols = false;
    QString symbolStatus;
    QString symbolWarning;
    QVector<AgentModuleEntry> modules;
    QVector<AllocStackRecord> stacks;
    QVector<AllocFunctionSummary> topFunctions;
    QVector<AllocModuleSummary> topModules;
};

// ===== 会话清单与历史记录 =====
struct MemRunManifest
{
    QString runId;
    QString targetMode;
    QString hostId;
    QString hostName;
    QString server;
    QString sharePath;
    QString processName;
    QString processPath;
    QString processVersion;
    QString hostSystemSummary;
    QString topSuspectSummary;
    quint32 pid = 0;
    QString arch;
    QString stackEngine;       // "ETW", "Hook", "None"
    QString startedAt;
    QString endedAt;
    double durationHours = 0.0;
    int riskLevel = -1;
    QString verdictTitle;
    double privDeltaMB = 0.0;
    double privSlopeMBh = 0.0;
    int sampleCount = 0;
    int stackCount = 0;
    int cycleGroupCount = 0;
    QString csvFile;
    QString layer1File;
    QString liveStacksFile;
    QString finalReportHtml;
    bool completed = false;
};

struct ActiveMonitorInfo
{
    QString hostId;
    QString hostName;
    QString server;
    QString sharePath;
    QString processName;
    QString processPath;
    double elapsedHours = 0.0;
    bool isLocal = false;
};

// ===== 核心算法接口 =====
LinearTrend computeLinearRegression(const QVector<double> &xsHours, const QVector<double> &ys);
bool computeBaselineEnvelope(const QVector<double> &xsHours, const QVector<double> &ys, LinearTrend *out);

MemVerdict analyzeSamples(const QVector<MemSample> &samples,
                          double warmupMinutes = 5.0,
                          double minSteadyHours = 0.1,
                          int sampleIntervalSec = 5,
                          bool activeSegmentMode = false);

CyclePoint createCyclePoint(const QVector<CyclePoint> &history,
                            const QVector<MemSample> &trailingThree,
                            double peakMB);
CycleVerdict evaluateCycleGroup(const CycleGroup &group);

Layer1Diff compareLayer1Snapshots(const Layer1Snapshot &base, const Layer1Snapshot &current);
QStringList buildCrossDiagnosis(const MemVerdict &verdict,
                                const Layer1Diff &l1Diff,
                                const LiveAllocProfile *liveProfile = nullptr);

// 解析 RrsMemAgent / RrsMemHook64 输出的 live_stacks.json，并按函数/模块聚合排行
bool isRuntimeModuleName(const QString &moduleName);
LiveAllocProfile parseLiveStacksJson(const QByteArray &jsonBytes, QString *error = nullptr);
void rebuildFunctionSummaries(LiveAllocProfile &profile);
QString allocFunctionHistoryKey(const AllocFunctionSummary &fn);
void recordFunctionCheckpointRound(QHash<QString, QVector<qint64>> &history, const LiveAllocProfile &profile);
void compactFunctionCheckpoints(QHash<QString, QVector<qint64>> &history, int compactThreshold = 14);
void annotateSustainedGrowth(LiveAllocProfile &profile, const QHash<QString, QVector<qint64>> &history);
struct CpuUsageSummary
{
    bool valid = false;
    bool normalized = false; // true=已按主机核数归一化为任务管理器 0~100% 口径；false=单核 100% 原始口径
    double current = -1.0;
    double avg = 0.0;
    double max = 0.0;
    int sampleCount = 0;
};

double normalizeCpuPercent(double rawCpuPercent, int hostCpuCores);
int parseHostCpuCoresFromSummary(const QString &hostSystemSummary);
CpuUsageSummary summarizeCpuUsage(const QVector<MemSample> &samples, int hostCpuCores);
QString formatAllocKindZh(const QString &kind);
QString formatAllocKindTip(const QString &kind);
QString formatModuleVersionBrief(const AgentModuleEntry &mod);

// CSV / JSONL / Manifest 持久化工具
QString csvHeaderLine();
QString formatSampleCsvLine(const MemSample &sample);
bool parseSampleCsvLine(const QString &line, MemSample *out);
QVector<MemSample> loadSamplesFromCsv(const QString &csvPath);

Layer1Snapshot layer1FromJson(const QJsonObject &obj);
QJsonObject layer1ToJson(const Layer1Snapshot &snap);
QJsonObject manifestToJson(const MemRunManifest &manifest);
MemRunManifest manifestFromJson(const QJsonObject &obj);

QString formatBytes(qint64 bytes);
QString formatSignedBytes(qint64 bytes);
QString formatDurationHms(double seconds);
QString riskBadgeColorHex(int level);
QString dataRootDirectory();
QByteArray stripUtf8Bom(QByteArray raw);

enum class ReconnectDecision { NotFound, UniqueMatch, Ambiguous };
struct ReconnectResult
{
    ReconnectDecision decision = ReconnectDecision::NotFound;
    TargetProcessInfo matched;
    QVector<TargetProcessInfo> candidates;
};
ReconnectResult resolveReconnectTarget(const QVector<TargetProcessInfo> &processes,
                                       const QString &expectedName,
                                       const QString &expectedPath,
                                       const QSet<quint32> &excludePids = {});

QVector<ActiveMonitorInfo> findSyncConflictingMonitors(const QVector<ActiveMonitorInfo> &activeMonitors,
                                                       const QVector<HostEntry> &targetHosts,
                                                       const QString &localReleaseDir = {});

} // namespace MemMon
