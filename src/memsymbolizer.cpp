#pragma execution_character_set("utf-8")
#include "memsymbolizer.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QPointer>
#include <QSet>
#include <QThread>
#include <QtEndian>
#include <algorithm>
#include <cstring>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#endif

namespace MemMon {

namespace {

QMutex g_dbgHelpMutex;

bool isUncPath(const QString &path)
{
    const QString t = path.trimmed();
    return t.startsWith(QStringLiteral("\\\\")) || t.startsWith(QStringLiteral("//"));
}

bool isCrtEntryFunction(const QString &fn)
{
    const QString t = fn.trimmed();
    return t.contains(QStringLiteral("__scrt_common_main"), Qt::CaseInsensitive)
        || t.compare(QStringLiteral("mainCRTStartup"), Qt::CaseInsensitive) == 0
        || t.compare(QStringLiteral("WinMainCRTStartup"), Qt::CaseInsensitive) == 0
        || t.compare(QStringLiteral("wmainCRTStartup"), Qt::CaseInsensitive) == 0
        || t.compare(QStringLiteral("wWinMainCRTStartup"), Qt::CaseInsensitive) == 0
        || t.compare(QStringLiteral("BaseThreadInitThunk"), Qt::CaseInsensitive) == 0
        || t.compare(QStringLiteral("RtlUserThreadStart"), Qt::CaseInsensitive) == 0
        || t == QStringLiteral("operator new")
        || t == QStringLiteral("operator new[]")
        || t == QStringLiteral("`string'")
        || t.compare(QStringLiteral("malloc"), Qt::CaseInsensitive) == 0
        || t.compare(QStringLiteral("calloc"), Qt::CaseInsensitive) == 0
        || t.compare(QStringLiteral("realloc"), Qt::CaseInsensitive) == 0
        || t.startsWith(QStringLiteral("std::_Allocate"))
        || t.startsWith(QStringLiteral("std::allocator<"));
}

QString pdbCacheRoot()
{
    const QString dir = QDir(dataRootDirectory()).filePath(QStringLiteral("PdbCache"));
    QDir().mkpath(dir);
    return dir;
}

void addUniqueLocalDir(QStringList &dirs, const QString &candidate, QStringList *warnings = nullptr)
{
    const QString trimmed = candidate.trimmed();
    if (trimmed.isEmpty()) return;
    if (isUncPath(trimmed)) {
        if (warnings) warnings->append(QStringLiteral("已跳过慢速网络符号路径（UNC）：%1").arg(trimmed));
        return;
    }
    const QString norm = QDir::cleanPath(trimmed);
    if (!QFileInfo(norm).isDir()) return;
    for (const QString &e : dirs) {
        if (e.compare(norm, Qt::CaseInsensitive) == 0) return;
    }
    dirs.append(norm);
}

QString cacheSingleRemotePdb(const QString &remotePdbPath, const QString &guidAgeHint)
{
    QFileInfo fi(remotePdbPath);
    if (!fi.isFile()) return {};
    const QString bucket = guidAgeHint.isEmpty()
        ? QStringLiteral("%1_%2").arg(fi.size()).arg(fi.lastModified().toMSecsSinceEpoch())
        : guidAgeHint;
    const QString destDir = QDir(pdbCacheRoot()).filePath(fi.fileName().toLower() + QLatin1Char('/') + bucket);
    QDir().mkpath(destDir);
    const QString destFile = QDir(destDir).filePath(fi.fileName());
    if (QFileInfo::exists(destFile) && QFileInfo(destFile).size() == fi.size()) {
        return destFile;
    }
    QFile::remove(destFile);
    if (QFile::copy(remotePdbPath, destFile)) return destFile;
    return {};
}

#ifdef Q_OS_WIN
struct DbgHelpApi
{
    HMODULE dll = nullptr;
    decltype(&SymSetOptions) pSymSetOptions = nullptr;
    decltype(&SymInitializeW) pSymInitializeW = nullptr;
    decltype(&SymCleanup) pSymCleanup = nullptr;
    decltype(&SymLoadModuleExW) pSymLoadModuleExW = nullptr;
    decltype(&SymFromAddrW) pSymFromAddrW = nullptr;
    decltype(&SymGetLineFromAddrW64) pSymGetLineFromAddrW64 = nullptr;

    bool ensureLoaded()
    {
        if (dll) return pSymInitializeW != nullptr;
        const QString appDir = QCoreApplication::applicationDirPath();
        const QStringList candidates = {
            QDir(appDir).filePath(QStringLiteral("dbghelp.dll")),
            QStringLiteral("C:/Program Files (x86)/Windows Kits/10/Debuggers/x64/dbghelp.dll"),
            QStringLiteral("C:/Program Files/Microsoft Visual Studio/2022/Enterprise/Common7/IDE/Remote Debugger/x64/dbghelp.dll"),
            QStringLiteral("C:/Program Files/Microsoft Visual Studio/2022/Professional/Common7/IDE/Remote Debugger/x64/dbghelp.dll"),
            QStringLiteral("C:/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/Remote Debugger/x64/dbghelp.dll"),
            QDir(qEnvironmentVariable("SystemRoot", QStringLiteral("C:\\Windows"))).filePath(QStringLiteral("System32/dbghelp.dll"))
        };
        for (const QString &c : candidates) {
            if (!QFileInfo(c).isFile()) continue;
            HMODULE h = LoadLibraryW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(c).utf16()));
            if (!h) continue;
            auto fSetOpt = reinterpret_cast<decltype(&SymSetOptions)>(GetProcAddress(h, "SymSetOptions"));
            auto fInit = reinterpret_cast<decltype(&SymInitializeW)>(GetProcAddress(h, "SymInitializeW"));
            auto fClean = reinterpret_cast<decltype(&SymCleanup)>(GetProcAddress(h, "SymCleanup"));
            auto fLoad = reinterpret_cast<decltype(&SymLoadModuleExW)>(GetProcAddress(h, "SymLoadModuleExW"));
            auto fFrom = reinterpret_cast<decltype(&SymFromAddrW)>(GetProcAddress(h, "SymFromAddrW"));
            auto fLine = reinterpret_cast<decltype(&SymGetLineFromAddrW64)>(GetProcAddress(h, "SymGetLineFromAddrW64"));
            if (fSetOpt && fInit && fClean && fLoad && fFrom && fLine) {
                dll = h;
                pSymSetOptions = fSetOpt;
                pSymInitializeW = fInit;
                pSymCleanup = fClean;
                pSymLoadModuleExW = fLoad;
                pSymFromAddrW = fFrom;
                pSymGetLineFromAddrW64 = fLine;
                return true;
            }
            FreeLibrary(h);
        }
        return false;
    }
};

DbgHelpApi &dbgHelpApi()
{
    static DbgHelpApi api;
    return api;
}

bool pdbIdentityMatches(const QString &pdbFilePath, const QString &expectedGuidAge, QString *actualGuidAgeOut = nullptr)
{
    if (expectedGuidAge.size() < 33) return false;
    QString actualGuid;
    quint32 actualAge = 0;
    if (!readPdbGuidAge(pdbFilePath, &actualGuid, &actualAge)) {
        return false;
    }
    if (actualGuidAgeOut) {
        *actualGuidAgeOut = (actualGuid + QString::number(actualAge, 16)).toUpper();
    }
    const QString wantGuid = expectedGuidAge.left(32).toUpper();
    bool ageOk = false;
    const quint32 wantAge = expectedGuidAge.mid(32).toUInt(&ageOk, 16);
    if (!ageOk) return false;
    // GUID 必须严格一致，Age 允许增量链接时 PDB Age >= PE RSDS Age
    return actualGuid.compare(wantGuid, Qt::CaseInsensitive) == 0 && actualAge >= wantAge;
}

struct PdbLookupResult
{
    QString status;          // "matched" / "mismatch" / "missing" / "no_rsds"
    QString matchedPath;
    QString resolvedGuidAge;
    QString mismatchPath;
    QString mismatchActualGa;
};

PdbLookupResult lookupPdbInDirs(const QStringList &dirs,
                                const QString &pdbFileName,
                                const QString &guidAge,
                                QStringList *warnings = nullptr)
{
    PdbLookupResult res;
    if (pdbFileName.isEmpty() || guidAge.size() < 33) {
        res.status = QStringLiteral("no_rsds");
        return res;
    }

    // 1. 优先查 GUID+Age 精确匹配的缓存路径（仍校验内部 MSF GUID+Age）
    const QString exactCache = QDir(pdbCacheRoot()).filePath(
        pdbFileName.toLower() + QLatin1Char('/') + guidAge + QLatin1Char('/') + pdbFileName);
    QString actualGa;
    if (QFileInfo(exactCache).isFile() && pdbIdentityMatches(exactCache, guidAge, &actualGa)) {
        res.status = QStringLiteral("matched");
        res.matchedPath = QDir::toNativeSeparators(exactCache);
        res.resolvedGuidAge = actualGa;
        return res;
    }

    // 2. 依次在优先目录中查找同名 PDB，并严格校验内部 GUID+Age 一致
    for (const QString &d : dirs) {
        const QString direct = QDir(d).filePath(pdbFileName);
        if (!QFileInfo(direct).isFile()) continue;
        actualGa.clear();
        if (pdbIdentityMatches(direct, guidAge, &actualGa)) {
            res.status = QStringLiteral("matched");
            res.matchedPath = QDir::toNativeSeparators(direct);
            res.resolvedGuidAge = actualGa;
            return res;
        }
        if (res.mismatchPath.isEmpty()) {
            res.mismatchPath = QDir::toNativeSeparators(direct);
            res.mismatchActualGa = actualGa.isEmpty() ? QStringLiteral("无法解析") : actualGa;
        }
    }
    if (!res.mismatchPath.isEmpty()) {
        res.status = QStringLiteral("mismatch");
        if (warnings) {
            warnings->append(QStringLiteral("已拒绝版本不匹配的 PDB：%1（期望 %2，实际 %3）")
                                 .arg(pdbFileName, guidAge, res.mismatchActualGa));
        }
        return res;
    }
    res.status = QStringLiteral("missing");
    return res;
}
#endif

} // namespace

bool readPdbGuidAge(const QString &pdbFilePath, QString *guidHex32, quint32 *age)
{
    QFile f(pdbFilePath);
    if (!f.open(QIODevice::ReadOnly)) return false;

    static constexpr char kMsf7Magic[32] = {
        'M','i','c','r','o','s','o','f','t',' ','C','/','C','+','+',' ',
        'M','S','F',' ','7','.','0','0','\r','\n',0x1A,'D','S',0,0,0
    };
    const QByteArray super = f.read(56);
    if (super.size() < 56 || std::memcmp(super.constData(), kMsf7Magic, 32) != 0) return false;

    const quint32 blockSize = qFromLittleEndian<quint32>(reinterpret_cast<const uchar *>(super.constData() + 32));
    const quint32 numBlocks = qFromLittleEndian<quint32>(reinterpret_cast<const uchar *>(super.constData() + 40));
    const quint32 dirBytes = qFromLittleEndian<quint32>(reinterpret_cast<const uchar *>(super.constData() + 44));
    const quint32 blockMapAddr = qFromLittleEndian<quint32>(reinterpret_cast<const uchar *>(super.constData() + 52));
    if (blockSize < 512 || blockSize > 65536 || (blockSize & (blockSize - 1)) != 0) return false;
    if (dirBytes < 16 || dirBytes > 32 * 1024 * 1024 || blockMapAddr >= numBlocks) return false;

    const quint32 dirBlockCount = (dirBytes + blockSize - 1) / blockSize;
    if (dirBlockCount == 0 || dirBlockCount * 4 > blockSize) return false;

    if (!f.seek(qint64(blockMapAddr) * qint64(blockSize))) return false;
    const QByteArray dirIdxRaw = f.read(qint64(dirBlockCount) * 4);
    if (dirIdxRaw.size() < qint64(dirBlockCount) * 4) return false;

    QByteArray dirBuf;
    dirBuf.reserve(int(dirBytes));
    for (quint32 i = 0; i < dirBlockCount; ++i) {
        const quint32 blk = qFromLittleEndian<quint32>(reinterpret_cast<const uchar *>(dirIdxRaw.constData() + i * 4));
        if (blk >= numBlocks) return false;
        if (!f.seek(qint64(blk) * qint64(blockSize))) return false;
        const qint64 want = std::min<qint64>(blockSize, qint64(dirBytes) - dirBuf.size());
        const QByteArray chunk = f.read(want);
        if (chunk.size() < want) return false;
        dirBuf.append(chunk);
    }

    if (dirBuf.size() < 12) return false;
    const uchar *dp = reinterpret_cast<const uchar *>(dirBuf.constData());
    const quint32 numStreams = qFromLittleEndian<quint32>(dp);
    if (numStreams < 2 || qint64(4) + qint64(numStreams) * 4 > dirBuf.size()) return false;

    const quint32 s0Size = qFromLittleEndian<quint32>(dp + 4);
    const quint32 s1Size = qFromLittleEndian<quint32>(dp + 8);
    if (s1Size == 0xFFFFFFFFu || s1Size < 28) return false;

    const quint32 s0Blocks = (s0Size == 0xFFFFFFFFu || s0Size == 0) ? 0u : ((s0Size + blockSize - 1) / blockSize);
    const qint64 s1BlkOff = qint64(4) + qint64(numStreams) * 4 + qint64(s0Blocks) * 4;
    if (s1BlkOff + 4 > dirBuf.size()) return false;
    const quint32 s1Block0 = qFromLittleEndian<quint32>(dp + s1BlkOff);
    if (s1Block0 >= numBlocks) return false;

    if (!f.seek(qint64(s1Block0) * qint64(blockSize))) return false;
    const QByteArray hdr = f.read(28);
    if (hdr.size() < 28) return false;
    const uchar *hp = reinterpret_cast<const uchar *>(hdr.constData());
    const quint32 pdbAge = qFromLittleEndian<quint32>(hp + 8);
    const quint32 d1 = qFromLittleEndian<quint32>(hp + 12);
    const quint16 d2 = qFromLittleEndian<quint16>(hp + 16);
    const quint16 d3 = qFromLittleEndian<quint16>(hp + 18);
    QString guid = QStringLiteral("%1%2%3")
        .arg(d1, 8, 16, QLatin1Char('0'))
        .arg(d2, 4, 16, QLatin1Char('0'))
        .arg(d3, 4, 16, QLatin1Char('0'));
    for (int k = 20; k < 28; ++k) {
        guid += QStringLiteral("%1").arg(hp[k], 2, 16, QLatin1Char('0'));
    }
    if (guidHex32) *guidHex32 = guid.toUpper();
    if (age) *age = pdbAge;
    return true;
}

bool readPePdbIdentity(const QString &peFilePath, QString *pdbFileName, QString *guidAgeKey)
{
    QFile f(peFilePath);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const qint64 totalSize = f.size();
    if (totalSize < 64) return false;

    // 优先使用内存映射访问完整 PE 文件，彻底消除 >16MB 大型视觉/Qt DLL 尾部 RSDS 调试目录漏读问题
    QByteArray fallbackBuf;
    const uchar *base = f.map(0, totalSize);
    qint64 mappedLen = totalSize;
    if (!base) {
        fallbackBuf = f.read(std::min<qint64>(totalSize, 128LL * 1024 * 1024));
        if (fallbackBuf.size() < 64) return false;
        base = reinterpret_cast<const uchar *>(fallbackBuf.constData());
        mappedLen = fallbackBuf.size();
    }
    if (base[0] != 'M' || base[1] != 'Z') return false;

    const quint32 peOff = qFromLittleEndian<quint32>(base + 0x3C);
    if (qint64(peOff) + 24 > mappedLen) return false;
    if (qFromLittleEndian<quint32>(base + peOff) != 0x00004550u) return false;

    const quint16 numSec = qFromLittleEndian<quint16>(base + peOff + 6);
    const quint16 optSize = qFromLittleEndian<quint16>(base + peOff + 20);
    const qint64 optOff = qint64(peOff) + 24;
    if (optOff + qint64(optSize) > mappedLen || optSize < 120) return false;

    const quint16 magic = qFromLittleEndian<quint16>(base + optOff);
    const qint64 dataDirOff = (magic == 0x20B) ? (optOff + 112) : (optOff + 96);
    const qint64 dbgEntry = dataDirOff + 6 * 8;
    if (dbgEntry + 8 > mappedLen) return false;

    const quint32 dbgRva = qFromLittleEndian<quint32>(base + dbgEntry);
    const quint32 dbgSize = qFromLittleEndian<quint32>(base + dbgEntry + 4);
    if (dbgRva == 0 || dbgSize < 28) return false;

    const qint64 secOff = optOff + qint64(optSize);
    auto rvaToFileOff = [&](quint32 rva) -> qint64 {
        for (quint16 i = 0; i < numSec; ++i) {
            const qint64 s = secOff + qint64(i) * 40;
            if (s + 40 > mappedLen) break;
            const quint32 vSz = qFromLittleEndian<quint32>(base + s + 8);
            const quint32 vAddr = qFromLittleEndian<quint32>(base + s + 12);
            const quint32 rSz = qFromLittleEndian<quint32>(base + s + 16);
            const quint32 rPtr = qFromLittleEndian<quint32>(base + s + 20);
            const quint32 span = std::max(vSz, rSz);
            if (rva >= vAddr && rva < vAddr + span) return qint64(rPtr) + qint64(rva - vAddr);
        }
        return -1;
    };

    const qint64 dbgOff = rvaToFileOff(dbgRva);
    if (dbgOff < 0) return false;
    const quint32 count = dbgSize / 28;
    for (quint32 i = 0; i < count; ++i) {
        const qint64 entry = dbgOff + qint64(i) * 28;
        if (entry + 28 > mappedLen) break;
        const quint32 type = qFromLittleEndian<quint32>(base + entry + 12);
        const quint32 szData = qFromLittleEndian<quint32>(base + entry + 16);
        const quint32 ptrRaw = qFromLittleEndian<quint32>(base + entry + 24);
        if (type != 2u || szData < 24 || qint64(ptrRaw) + qint64(szData) > mappedLen) continue;
        const uchar *cv = base + ptrRaw;
        if (cv[0] == 'R' && cv[1] == 'S' && cv[2] == 'D' && cv[3] == 'S') {
            const quint32 d1 = qFromLittleEndian<quint32>(cv + 4);
            const quint16 d2 = qFromLittleEndian<quint16>(cv + 8);
            const quint16 d3 = qFromLittleEndian<quint16>(cv + 10);
            QString guid = QStringLiteral("%1%2%3")
                .arg(d1, 8, 16, QLatin1Char('0'))
                .arg(d2, 4, 16, QLatin1Char('0'))
                .arg(d3, 4, 16, QLatin1Char('0'));
            for (int k = 12; k < 20; ++k) guid += QStringLiteral("%1").arg(cv[k], 2, 16, QLatin1Char('0'));
            const quint32 age = qFromLittleEndian<quint32>(cv + 20);
            const QByteArray rawPdb(reinterpret_cast<const char *>(cv + 24), int(szData - 24));
            const int nul = rawPdb.indexOf('\0');
            const QString pdbFull = QString::fromUtf8(nul >= 0 ? rawPdb.left(nul) : rawPdb);
            const int slash = std::max(pdbFull.lastIndexOf('\\'), pdbFull.lastIndexOf('/'));
            if (pdbFileName) *pdbFileName = slash >= 0 ? pdbFull.mid(slash + 1) : pdbFull;
            if (guidAgeKey) *guidAgeKey = (guid + QString::number(age, 16)).toUpper();
            return true;
        }
    }
    return false;
}

PdbResolutionPlan prepareSymbolDirs(const MemRunConfig &config,
                                    const QString &targetExePath,
                                    const QVector<AgentModuleEntry> &involvedModules)
{
    PdbResolutionPlan plan;

    // 1. 第一优先级：运行机（被监控软件所在机器）的 PDB
    if (config.mode == TargetMode::Local) {
        if (!targetExePath.trimmed().isEmpty()) {
            const QString exeDir = QFileInfo(targetExePath).absolutePath();
            addUniqueLocalDir(plan.localSymbolDirs, exeDir);
            addUniqueLocalDir(plan.localSymbolDirs, QDir(exeDir).filePath(QStringLiteral("PDB")));
        }
    } else {
        // 远程模式：绝不把慢速 UNC 喂给 DbgHelp；按需拉取涉及业务模块的 PDB 到本地 GUID+Age 隔离缓存
        const QString remoteDir = config.sharePath.trimmed();
        if (!remoteDir.isEmpty() && QFileInfo(remoteDir).isDir()) {
            QStringList searchDirs{remoteDir};
            const QString sub = QDir(remoteDir).filePath(QStringLiteral("PDB"));
            if (QFileInfo(sub).isDir()) searchDirs.append(sub);

            QHash<QString, QString> wantPdbToGuid;
            for (const auto &m : involvedModules) {
                if (isRuntimeModuleName(m.name)) continue;
                const QString pdbName = !m.pdbName.isEmpty()
                    ? m.pdbName.toLower()
                    : (QFileInfo(m.name).completeBaseName().toLower() + QStringLiteral(".pdb"));
                wantPdbToGuid.insert(pdbName, m.guidAge);
            }
            if (!config.targetName.trimmed().isEmpty()) {
                const QString mainPdb = QFileInfo(config.targetName).completeBaseName().toLower() + QStringLiteral(".pdb");
                if (!wantPdbToGuid.contains(mainPdb)) wantPdbToGuid.insert(mainPdb, QString());
            }

            QSet<QString> cachedDirs;
            for (const QString &rd : searchDirs) {
                QDir dir(rd);
                const QStringList allPdbs = dir.entryList({QStringLiteral("*.pdb")}, QDir::Files);
                for (const QString &pdbFile : allPdbs) {
                    const QString low = pdbFile.toLower();
                    // 严格按需拉取：仅缓存当前堆栈实际涉及的业务模块与目标主程序 PDB，杜绝整目录无关大 PDB 挤占 SMB 带宽
                    if (!wantPdbToGuid.isEmpty() && !wantPdbToGuid.contains(low)) continue;
                    QString guidAge = wantPdbToGuid.value(low);
                    if (guidAge.isEmpty()) {
                        const QString base = QFileInfo(pdbFile).completeBaseName();
                        for (const QString &ext : {QStringLiteral(".exe"), QStringLiteral(".dll")}) {
                            const QString peer = dir.filePath(base + ext);
                            if (QFileInfo::exists(peer) && readPePdbIdentity(peer, nullptr, &guidAge)) break;
                        }
                    }
                    const QString cached = cacheSingleRemotePdb(dir.filePath(pdbFile), guidAge);
                    if (!cached.isEmpty()) {
                        plan.cachedRemotePdbs.append(cached);
                        cachedDirs.insert(QFileInfo(cached).absolutePath());
                    }
                }
            }
            for (const QString &cd : cachedDirs) addUniqueLocalDir(plan.localSymbolDirs, cd);
            if (plan.cachedRemotePdbs.isEmpty()) {
                plan.warnings.append(QStringLiteral("远端共享目录未发现匹配业务 PDB，已回退尝试自定义目录及本机 Release 目录。"));
            }
        }
    }

    // 2. 第二优先级：用户自定义本地符号目录
    for (const QString &part : config.customSymbolDirs.split(';', QString::SkipEmptyParts)) {
        addUniqueLocalDir(plan.localSymbolDirs, part, &plan.warnings);
    }

    // 3. 第三优先级：本机 ReleaseDir 兜底
    if (!config.localReleaseDir.trimmed().isEmpty()) {
        addUniqueLocalDir(plan.localSymbolDirs, config.localReleaseDir, &plan.warnings);
        addUniqueLocalDir(plan.localSymbolDirs, QDir(config.localReleaseDir).filePath(QStringLiteral("PDB")), &plan.warnings);
    }

    return plan;
}

int archiveRemotePdbsForHost(const QString &sharePath, const QString &runId, QStringList *archivedFiles)
{
    Q_UNUSED(runId);
    int count = 0;
    const QString remoteDir = sharePath.trimmed();
    if (remoteDir.isEmpty() || !QFileInfo(remoteDir).isDir()) return 0;
    QStringList dirs{remoteDir};
    const QString sub = QDir(remoteDir).filePath(QStringLiteral("PDB"));
    if (QFileInfo(sub).isDir()) dirs.append(sub);

    for (const QString &rd : dirs) {
        QDir d(rd);
        for (const QString &pdb : d.entryList({QStringLiteral("*.pdb")}, QDir::Files)) {
            QString guidAge;
            const QString base = QFileInfo(pdb).completeBaseName();
            for (const QString &ext : {QStringLiteral(".exe"), QStringLiteral(".dll")}) {
                const QString peer = d.filePath(base + ext);
                if (QFileInfo::exists(peer) && readPePdbIdentity(peer, nullptr, &guidAge)) break;
            }
            const QString cached = cacheSingleRemotePdb(d.filePath(pdb), guidAge);
            if (!cached.isEmpty()) {
                ++count;
                if (archivedFiles) archivedFiles->append(cached);
            }
        }
    }
    return count;
}

bool symbolizeLiveProfileBlocking(LiveAllocProfile &profile,
                                  const MemRunConfig &config,
                                  const QStringList &overrideSymbolDirs)
{
    if (!profile.valid) return false;

    // 找出调用栈中实际涉及的模块索引，避免无意义加载上百个系统 DLL
    QSet<int> usedModIndices;
    QVector<AgentModuleEntry> involvedMods;
    for (const auto &st : profile.stacks) {
        for (const auto &rf : st.rawFrames) {
            if (rf.moduleIndex >= 0 && rf.moduleIndex < profile.modules.size() && !usedModIndices.contains(rf.moduleIndex)) {
                usedModIndices.insert(rf.moduleIndex);
                involvedMods.append(profile.modules[rf.moduleIndex]);
            }
        }
    }

    QStringList symDirs;
    QStringList warnings;
    if (!overrideSymbolDirs.isEmpty()) {
        for (const QString &d : overrideSymbolDirs) addUniqueLocalDir(symDirs, d, &warnings);
    } else {
        const PdbResolutionPlan plan = prepareSymbolDirs(config, config.targetPath, involvedMods);
        symDirs = plan.localSymbolDirs;
        warnings = plan.warnings;
    }

    int resolvedBizFrames = 0;
    int missingBizFrames = 0;

#ifdef Q_OS_WIN
    QMutexLocker locker(&g_dbgHelpMutex);
    auto &api = dbgHelpApi();
    if (!api.ensureLoaded()) {
        profile.symbolsResolved = false;
        profile.symbolStatus = QStringLiteral("未找到 dbghelp.dll，按模块偏移展示");
        return false;
    }

    // 跨快照持久帧符号缓存（受 g_dbgHelpMutex 保护）：同一模块版本+PDB 下的已解析 RVA 无需每 3 秒重复加载大 PDB
    static QHash<QString, ResolvedFrame> s_persistentFrameCache;
    if (s_persistentFrameCache.size() > 32768) {
        s_persistentFrameCache.clear();
    }

    struct ModSymPlan
    {
        QString loadTarget;
        QString cacheIdentity;
        bool hasExactPdb = false;
        quint64 modSize = 0x10000ULL;
    };
    QHash<int, ModSymPlan> modPlans;

    for (int mi : usedModIndices) {
        AgentModuleEntry &m = profile.modules[mi];
        m.usedInStacks = true;
        ModSymPlan mp;
        mp.modSize = std::max<quint64>(m.size, 0x10000ULL);

        // 严格按 RSDS GUID+Age 匹配精确 PDB；若无匹配 PDB，在本地/本机同体积 ReleaseDir 回退 PE 导出表（≤4KB 防假符号）
        const QString wantPdb = !m.pdbName.isEmpty()
            ? m.pdbName
            : (QFileInfo(m.name).completeBaseName() + QStringLiteral(".pdb"));
        const PdbLookupResult lookup = lookupPdbInDirs(symDirs, wantPdb, m.guidAge, &warnings);
        m.pdbMatchStatus = lookup.status;
        if (lookup.status == QStringLiteral("matched")) {
            m.resolvedPdbPath = lookup.matchedPath;
            m.resolvedPdbMtime = QFileInfo(lookup.matchedPath).lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
            m.resolvedPdbGuidAge = lookup.resolvedGuidAge;
            m.pdbMatchDetail = QStringLiteral("RSDS GUID+Age 严格匹配");
        } else if (lookup.status == QStringLiteral("mismatch")) {
            m.resolvedPdbPath = lookup.mismatchPath;
            m.resolvedPdbMtime = QFileInfo(lookup.mismatchPath).lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
            m.resolvedPdbGuidAge = lookup.mismatchActualGa;
            m.pdbMatchDetail = QStringLiteral("版本不匹配已拒绝（期望 %1，实际 %2）").arg(m.guidAge, lookup.mismatchActualGa);
        } else if (lookup.status == QStringLiteral("no_rsds")) {
            m.pdbMatchDetail = QStringLiteral("模块未包含 RSDS 调试信息（未生成 PDB 或闭源库）");
        } else {
            m.pdbMatchDetail = QStringLiteral("未找到匹配 PDB（回退导出表 ≤4KB 或模块+偏移）");
        }

        if (!lookup.matchedPath.isEmpty()) {
            mp.loadTarget = lookup.matchedPath;
            mp.hasExactPdb = true;
        } else if (config.mode == TargetMode::Local && !m.fullPath.isEmpty() && !isUncPath(m.fullPath) && QFileInfo(m.fullPath).isFile()) {
            mp.loadTarget = QDir::toNativeSeparators(m.fullPath);
        } else if (!config.localReleaseDir.trimmed().isEmpty() && !m.name.isEmpty()) {
            const QString localPeer = QDir(config.localReleaseDir).filePath(m.name);
            const QFileInfo pfi(localPeer);
            if (!isUncPath(localPeer) && pfi.isFile() && (m.fileSize == 0 || quint64(pfi.size()) == m.fileSize)) {
                mp.loadTarget = QDir::toNativeSeparators(pfi.absoluteFilePath());
            }
        }
        mp.cacheIdentity = QStringLiteral("%1|%2|%3|%4")
                               .arg(m.name.toLower(), m.guidAge, mp.loadTarget,
                                    mp.hasExactPdb ? m.resolvedPdbMtime : QStringLiteral("pe"));
        modPlans.insert(mi, mp);
    }

    // 检查是否存在尚未命中持久缓存的模块帧；若全部命中缓存则跳过 SymInitializeW / SymLoadModuleExW 磁盘开销
    QSet<int> modsNeedingDbgHelp;
    for (const AllocStackRecord &st : profile.stacks) {
        for (const RawFrameRef &rf : st.rawFrames) {
            if (rf.moduleIndex < 0 || rf.moduleIndex >= profile.modules.size()) continue;
            const ModSymPlan mp = modPlans.value(rf.moduleIndex);
            if (mp.loadTarget.isEmpty()) continue;
            const QString pKey = mp.cacheIdentity + QLatin1Char(':') + QString::number(rf.rvaOrAddr, 16);
            if (!s_persistentFrameCache.contains(pKey)) {
                modsNeedingDbgHelp.insert(rf.moduleIndex);
            }
        }
    }

    HANDLE hSym = nullptr;
    bool symSessionOpen = false;
    QHash<int, quint64> loadedBaseByMod;
    QSet<int> loadedPdbMods;
    for (auto it = modPlans.cbegin(); it != modPlans.cend(); ++it) {
        if (it.value().hasExactPdb) loadedPdbMods.insert(it.key());
    }

    if (!modsNeedingDbgHelp.isEmpty()) {
        static quintptr s_sessionCounter = 0x52525300u;
        hSym = reinterpret_cast<HANDLE>(++s_sessionCounter);
        api.pSymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS);
        const QString symPathStr = symDirs.join(';');
        if (!api.pSymInitializeW(hSym,
                                 symPathStr.isEmpty() ? nullptr : reinterpret_cast<const wchar_t *>(symPathStr.utf16()),
                                 FALSE)) {
            profile.symbolsResolved = false;
            profile.symbolStatus = QStringLiteral("DbgHelp 符号引擎初始化失败");
            return false;
        }
        symSessionOpen = true;

        quint64 nextVirtualBase = 0x0000000140000000ULL;
        for (int mi : modsNeedingDbgHelp) {
            const AgentModuleEntry &m = profile.modules[mi];
            const ModSymPlan &mp = modPlans[mi];
            const quint64 vBase = nextVirtualBase;
            nextVirtualBase = ((vBase + mp.modSize + 0xFFFFFULL) & ~0xFFFFFULL);
            const DWORD64 actualBase = api.pSymLoadModuleExW(
                hSym, nullptr,
                reinterpret_cast<const wchar_t *>(mp.loadTarget.utf16()),
                reinterpret_cast<const wchar_t *>(m.name.utf16()),
                vBase, static_cast<DWORD>(std::min<quint64>(mp.modSize, 0x7FFFFFFFULL)),
                nullptr, 0);
            if (actualBase != 0) {
                loadedBaseByMod.insert(mi, actualBase);
            }
        }
    }

    for (AllocStackRecord &st : profile.stacks) {
        st.frames.clear();
        st.ownerFrameIndex = -1;
        st.ownerModule.clear();
        st.ownerFunction.clear();
        st.ownerSourceFile.clear();
        st.ownerSourceLine = 0;
        st.ownerHasSymbol = false;
        st.callerModule.clear();
        st.callerFunction.clear();
        st.callerSourceFile.clear();
        st.callerSourceLine = 0;

        for (int fi = 0; fi < st.rawFrames.size(); ++fi) {
            const RawFrameRef &rf = st.rawFrames[fi];
            ResolvedFrame resolved;
            if (rf.moduleIndex >= 0 && rf.moduleIndex < profile.modules.size()) {
                const ModSymPlan mp = modPlans.value(rf.moduleIndex);
                const QString pKey = mp.cacheIdentity + QLatin1Char(':') + QString::number(rf.rvaOrAddr, 16);
                auto cit = s_persistentFrameCache.constFind(pKey);
                if (cit != s_persistentFrameCache.constEnd()) {
                    resolved = cit.value();
                } else {
                    resolved.rva = rf.rvaOrAddr;
                    resolved.moduleName = profile.modules[rf.moduleIndex].name;
                    resolved.isRuntime = isRuntimeModuleName(resolved.moduleName);
                    if (loadedBaseByMod.contains(rf.moduleIndex)) {
                        const bool hasExactPdb = mp.hasExactPdb;
                        const DWORD64 addr = loadedBaseByMod.value(rf.moduleIndex) + rf.rvaOrAddr;
                        alignas(SYMBOL_INFOW) char symBuf[sizeof(SYMBOL_INFOW) + 512 * sizeof(wchar_t)]{};
                        auto *sym = reinterpret_cast<SYMBOL_INFOW *>(symBuf);
                        sym->SizeOfStruct = sizeof(SYMBOL_INFOW);
                        sym->MaxNameLen = 511;
                        DWORD64 disp = 0;
                        if (api.pSymFromAddrW(hSym, addr, &disp, sym) && sym->NameLen > 0) {
                            const QString rawSym = QString::fromWCharArray(sym->Name, int(sym->NameLen));
                            // 无 PDB 时仅信任距离 PE 导出表 <= 4KB 的邻近函数，过滤 `string' / 远距离误吸附假符号
                            const bool bogusString = (rawSym == QStringLiteral("`string'") || rawSym.startsWith(QStringLiteral("??_C@")));
                            const bool acceptSym = hasExactPdb ? !bogusString : (!bogusString && disp <= 0x1000ULL);
                            if (acceptSym) {
                                resolved.functionName = (!hasExactPdb && disp > 0)
                                    ? QStringLiteral("%1+0x%2").arg(rawSym, QString::number(disp, 16).toUpper())
                                    : rawSym;
                                resolved.hasSymbol = true;
                                if (hasExactPdb) {
                                    IMAGEHLP_LINEW64 lineInfo{};
                                    lineInfo.SizeOfStruct = sizeof(IMAGEHLP_LINEW64);
                                    DWORD lineDisp = 0;
                                    if (api.pSymGetLineFromAddrW64(hSym, addr, &lineDisp, &lineInfo) && lineInfo.FileName) {
                                        resolved.sourceFile = QString::fromWCharArray(lineInfo.FileName);
                                        resolved.sourceLine = int(lineInfo.LineNumber);
                                    }
                                }
                            }
                        }
                    }
                    if (!resolved.hasSymbol) {
                        resolved.functionName = QStringLiteral("%1+0x%2").arg(resolved.moduleName, QString::number(rf.rvaOrAddr, 16).toUpper());
                    }
                    if (!mp.loadTarget.isEmpty()) {
                        s_persistentFrameCache.insert(pKey, resolved);
                    }
                }
            } else {
                resolved.rva = rf.rvaOrAddr;
                resolved.moduleName = QStringLiteral("[未知模块]");
                resolved.functionName = QStringLiteral("0x%1").arg(QString::number(rf.rvaOrAddr, 16).toUpper());
            }

            if (!resolved.isRuntime && resolved.moduleName != QStringLiteral("[未知模块]")) {
                if (resolved.hasSymbol) ++resolvedBizFrames;
                else ++missingBizFrames;
            }
            st.frames.append(resolved);

            // RrsMemAgent(ETW StackWalk) 与 RrsMemHook64(RtlCaptureStackBackTrace) 帧序均为 Leaf(分配点) -> Root(线程入口)
            // 因此第一个非运行时且非 CRT 入口的业务帧，就是最贴近实际泄漏分配点的代码函数！
            const bool isCrt = resolved.hasSymbol && isCrtEntryFunction(resolved.functionName);
            if (st.ownerFrameIndex < 0) {
                st.ownerFrameIndex = fi;
            } else {
                const ResolvedFrame &curOwner = st.frames[st.ownerFrameIndex];
                const bool curOwnerWeak = curOwner.isRuntime || (curOwner.hasSymbol && isCrtEntryFunction(curOwner.functionName));
                if (curOwnerWeak && !resolved.isRuntime && !isCrt) {
                    st.ownerFrameIndex = fi;
                }
            }
        }

        if (st.ownerFrameIndex >= 0 && st.ownerFrameIndex < st.frames.size()) {
            const ResolvedFrame &own = st.frames[st.ownerFrameIndex];
            st.ownerModule = own.moduleName;
            st.ownerFunction = own.functionName;
            st.ownerSourceFile = own.sourceFile;
            st.ownerSourceLine = own.sourceLine;
            st.ownerHasSymbol = own.hasSymbol;
            // 无符号第三方库帧（如 ThirdParty.dll+0x...）时，向上找最近的业务调用方源码行用于摘要表直显
            if (st.ownerSourceLine <= 0) {
                for (int fi = st.ownerFrameIndex + 1; fi < st.frames.size(); ++fi) {
                    const ResolvedFrame &cf = st.frames[fi];
                    if (!cf.isRuntime && cf.sourceLine > 0 && !cf.sourceFile.isEmpty()) {
                        st.callerModule = cf.moduleName;
                        st.callerFunction = cf.functionName;
                        st.callerSourceFile = cf.sourceFile;
                        st.callerSourceLine = cf.sourceLine;
                        break;
                    }
                }
            }
        }
    }

    if (symSessionOpen) {
        api.pSymCleanup(hSym);
    }
    profile.symbolsResolved = (resolvedBizFrames > 0);
    profile.hasMissingSymbols = (missingBizFrames > 0);
    if (profile.symbolsResolved) {
        profile.symbolStatus = QStringLiteral("原生 DbgHelp 已加载 %1 个业务 PDB").arg(loadedPdbMods.size());
    } else if (!symDirs.isEmpty()) {
        profile.symbolStatus = QStringLiteral("未命中匹配 PDB（按模块+偏移展示，可更换本地 PDB 重解析）");
    } else {
        profile.symbolStatus = QStringLiteral("未配置本地 PDB 目录（按模块+偏移展示）");
    }
    profile.symbolWarning = warnings.join(QStringLiteral(" "));
#endif

    rebuildFunctionSummaries(profile);
    return true;
}

NativeSymbolizerRunner::NativeSymbolizerRunner(QObject *parent)
    : QObject(parent)
{
}

void NativeSymbolizerRunner::symbolizeAsync(const LiveAllocProfile &profile,
                                            const MemRunConfig &config,
                                            const QStringList &overrideSymbolDirs)
{
    QPointer<NativeSymbolizerRunner> self(this);
    auto *worker = QThread::create([self, profile, config, overrideSymbolDirs]() {
        if (!self) return;
        LiveAllocProfile copy = profile;
        symbolizeLiveProfileBlocking(copy, config, overrideSymbolDirs);
        if (!self) return;
        QMetaObject::invokeMethod(self.data(), [self, copy]() {
            if (self) emit self->symbolizeFinished(copy);
        }, Qt::QueuedConnection);
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

} // namespace MemMon
