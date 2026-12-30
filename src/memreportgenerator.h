#pragma once

#include "memmonitor.h"

#include <QString>
#include <QVector>

namespace MemMon {

struct ReportContext
{
    QString runId;
    QString reportKind = QStringLiteral("Final");
    QString toolVersion;
    QString hostSystemSummary;
    MemRunConfig config;
    MemVerdict verdict;
    QVector<MemSample> samples;
    QVector<MemTimelineMarker> markers;
    Layer1Snapshot layer1Base;
    Layer1Snapshot layer1Latest;
    Layer1Diff layer1Diff;
    QVector<Layer1Snapshot> layer1History;
    LiveAllocProfile liveProfile;
    QVector<CycleGroup> cycleGroups;
};

struct ShareMapping
{
    QString shareName;
    QString localPath;
};

// 根据共享映射表按最长路径前缀把本机/远端物理路径换算为真实网络共享路径（UNC，自动忽略 C$/ADMIN$ 等管理共享）。
QString mapLocalPathToShareUnc(const QString &hostName,
                               const QString &localPath,
                               const QVector<ShareMapping> &shares);

// 自动解析目标可执行文件对应的真实网络共享路径（本机通过 NetShareEnum 反查，远端结合 sharePath 与远端共享反查）。
QString resolveTargetNetworkPath(const MemRunConfig &config);

// 生成离线自包含 HTML 报告（纯 UTF-8 字节流写入零乱码 + 自适应缩放矢量 SVG 双趋势图）。
bool writeHtmlReport(const QString &outputHtmlPath, const ReportContext &ctx, QString *error = nullptr);

// 读写 run_manifest.json 并扫描本地历史报告与异常中断的原始数据场次。
bool saveRunManifest(const QString &runDir, const MemRunManifest &manifest);
QVector<MemRunManifest> scanHistoryRuns(const QString &rootDir = {});

// 导出轻量诊断包（HTML 报告 + CSV + layer1.jsonl + live_stacks.json，支持离线重新符号化）。
bool exportDiagnosticBundleZip(const QString &runDir, const QString &outputZipPath, QString *error = nullptr);

// 生成两次历史监控记录的前后复测对照 HTML（指标对比 + DLL 版本变化 + 模块净增变化）。
QString buildRunComparisonHtml(const MemRunManifest &olderRun, const MemRunManifest &newerRun);

// 导入离线诊断包（.zip）或 live_stacks.json，返回导入目录与清单。
bool importOfflineBundle(const QString &sourcePath,
                         QString *importedRunDir,
                         MemRunManifest *outManifest,
                         QString *error = nullptr);

} // namespace MemMon
