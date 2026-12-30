#pragma once

#include "memmonitor.h"

#include <QObject>
#include <QString>
#include <QStringList>

namespace MemMon {

// PDB 优先级解析结果（严格遵循：运行机 PDB -> 用户自定义目录 -> 本机 ReleaseDir 兜底）。
struct PdbResolutionPlan
{
    QStringList localSymbolDirs;      // 喂给 DbgHelp 的本地有效目录列表（已跳过慢速 UNC）
    QStringList cachedRemotePdbs;     // 从运行机按需拉取到本地缓存的 PDB 文件路径
    QStringList warnings;
};

// 从 PE/EXE/DLL 读取 RSDS 调试目录中的 PDB 名称与 GUID+Age（用于本地缓存隔离，永不互相覆盖）。
bool readPePdbIdentity(const QString &peFilePath, QString *pdbFileName, QString *guidAgeKey);

// 从 MSVC MSF 7.00 .pdb 文件读取内部 GUID（32 位大写十六进制）与 Age，用于严格校验防止误绑错版 PDB。
bool readPdbGuidAge(const QString &pdbFilePath, QString *guidHex32, quint32 *age);

// 按「运行机优先」策略准备本地 PDB 目录列表（远程模式下仅按需拉取涉及的业务模块 PDB 到本地 GUID+Age 缓存）。
PdbResolutionPlan prepareSymbolDirs(const MemRunConfig &config,
                                    const QString &targetExePath,
                                    const QVector<AgentModuleEntry> &involvedModules = {});

// 手动同步覆盖前，主动将远端共享目录中运行中的 .pdb 归档到本地 PdbCache。
int archiveRemotePdbsForHost(const QString &sharePath,
                             const QString &runId,
                             QStringList *archivedFiles = nullptr);

// 纯 C++ 原生 DbgHelp.dll 符号解析器（线程安全互斥保护，零 .NET / 零 TraceProcessor / 零 WPR 依赖）。
// 输入 raw LiveAllocProfile，就地解析全部调用栈帧的函数名与源码行号，跳过运行时/CRT帧精准标注业务归属帧。
bool symbolizeLiveProfileBlocking(LiveAllocProfile &profile,
                                  const MemRunConfig &config,
                                  const QStringList &overrideSymbolDirs = {});

// 异步封装（不阻塞 UI 线程）
class NativeSymbolizerRunner : public QObject
{
    Q_OBJECT

public:
    explicit NativeSymbolizerRunner(QObject *parent = nullptr);

    void symbolizeAsync(const LiveAllocProfile &profile,
                        const MemRunConfig &config,
                        const QStringList &overrideSymbolDirs = {});

signals:
    void symbolizeFinished(const LiveAllocProfile &resolved);
};

} // namespace MemMon
