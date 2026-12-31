#pragma execution_character_set("utf-8")
#include "memagentclient.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <algorithm>
#include <memory>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <oleacc.h>
#include <oleauto.h>
#include <psapi.h>
#include <shellapi.h>
#include <winnetwk.h>
#pragma comment(lib, "OleAut32.lib")
#pragma comment(lib, "Version.lib")
#endif

namespace MemMon {

namespace {

QVector<TargetProcessInfo> parseProcessArrayJson(const QJsonArray &arr)
{
    QVector<TargetProcessInfo> list;
    list.reserve(arr.size());
    for (const QJsonValue &v : arr) {
        const QJsonObject o = v.toObject();
        TargetProcessInfo p;
        p.pid = static_cast<quint32>(o.value(QStringLiteral("pid")).toDouble());
        p.name = o.value(QStringLiteral("name")).toString();
        p.imagePath = o.value(QStringLiteral("imagePath")).toString();
        p.arch = o.value(QStringLiteral("arch")).toString(QStringLiteral("x64"));
        p.sessionId = o.value(QStringLiteral("sessionId")).toInt(-1);
        p.windowTitle = o.value(QStringLiteral("windowTitle")).toString();
        const QJsonValue stVal = o.value(QStringLiteral("startTimeTicks"));
        p.startTimeUtcTicks = stVal.isString()
            ? stVal.toString().toLongLong()
            : static_cast<qint64>(stVal.toDouble());
        p.privateMB = o.value(QStringLiteral("privateMB")).toDouble();
        p.wsMB = o.value(QStringLiteral("wsMB")).toDouble();
        p.handles = o.value(QStringLiteral("handles")).toInt(-1);
        p.threads = o.value(QStringLiteral("threads")).toInt(-1);
        p.gdi = o.value(QStringLiteral("gdi")).toInt(-1);
        p.user = o.value(QStringLiteral("user")).toInt(-1);
        p.inShareDir = o.value(QStringLiteral("inShareDir")).toBool();
        if (p.pid > 0 && !p.name.isEmpty()) list.append(p);
    }
    std::sort(list.begin(), list.end(), [](const TargetProcessInfo &a, const TargetProcessInfo &b) {
        if (a.inShareDir != b.inShareDir) return a.inShareDir;
        if (std::abs(a.privateMB - b.privateMB) > 1.0) return a.privateMB > b.privateMB;
        return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
    return list;
}

QString stackEngineToConfigStr(StackEngineMode mode)
{
    switch (mode) {
    case StackEngineMode::ZeroIntrusionEtw: return QStringLiteral("etw");
    case StackEngineMode::DevPrecisionHook: return QStringLiteral("hook");
    default: return QStringLiteral("none");
    }
}

void ensureRemoteUncAuthenticated(const QString &uncDir,
                                  const QString &server,
                                  const QString &username,
                                  const QString &password)
{
#ifdef Q_OS_WIN
    if (uncDir.isEmpty() || QFileInfo(uncDir).isDir()) return;
    if (server.trimmed().isEmpty() || username.trimmed().isEmpty()) return;
    QString norm = QDir::toNativeSeparators(uncDir.trimmed());
    if (!norm.startsWith(QStringLiteral("\\\\"))) return;
    const int thirdSlash = norm.indexOf(QLatin1Char('\\'), 2);
    if (thirdSlash <= 2) return;
    const int fourthSlash = norm.indexOf(QLatin1Char('\\'), thirdSlash + 1);
    const QString shareRoot = (fourthSlash > thirdSlash) ? norm.left(fourthSlash) : norm;

    QString account = username.trimmed();
    if (!account.contains(QLatin1Char('\\')) && !account.contains(QLatin1Char('@'))) {
        account = server.trimmed() + QLatin1Char('\\') + account;
    } else if (account.startsWith(QStringLiteral(".\\"))) {
        account = server.trimmed() + account.mid(1);
    }

    using FnWNetAddConnection2W = DWORD (WINAPI *)(LPNETRESOURCEW, LPCWSTR, LPCWSTR, DWORD);
    static HMODULE s_hMpr = LoadLibraryW(L"mpr.dll");
    static auto s_pAdd = s_hMpr
        ? reinterpret_cast<FnWNetAddConnection2W>(GetProcAddress(s_hMpr, "WNetAddConnection2W"))
        : nullptr;
    if (!s_pAdd) return;

    std::wstring wRoot = shareRoot.toStdWString();
    std::wstring wUser = account.toStdWString();
    std::wstring wPass = password.toStdWString();
    NETRESOURCEW nr{};
    nr.dwType = RESOURCETYPE_DISK;
    nr.lpRemoteName = &wRoot[0];
    s_pAdd(&nr, wPass.c_str(), wUser.c_str(), 0);
#else
    Q_UNUSED(uncDir); Q_UNUSED(server); Q_UNUSED(username); Q_UNUSED(password);
#endif
}

} // namespace

namespace LocalNative {

QString findAgentExecutable()
{
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        QDir(appDir).filePath(QStringLiteral("RrsMemAgent.exe")),
        QDir(appDir).filePath(QStringLiteral("../Release/RrsMemAgent.exe")),
        QDir(QDir::currentPath()).filePath(QStringLiteral("RrsMemAgent.exe")),
        QDir(QDir::currentPath()).filePath(QStringLiteral(".build-poller-cache/Release/RrsMemAgent.exe"))
    };
    for (const QString &c : candidates) {
        if (QFileInfo(c).isFile()) return QDir::toNativeSeparators(QFileInfo(c).absoluteFilePath());
    }
    return {};
}

QString findHookDllPath()
{
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        QDir(appDir).filePath(QStringLiteral("RrsMemHook64.dll")),
        QDir(appDir).filePath(QStringLiteral("../Release/RrsMemHook64.dll")),
        QDir(QDir::currentPath()).filePath(QStringLiteral("RrsMemHook64.dll")),
        QDir(QDir::currentPath()).filePath(QStringLiteral(".build-poller-cache/Release/RrsMemHook64.dll"))
    };
    for (const QString &c : candidates) {
        if (QFileInfo(c).isFile()) return QDir::toNativeSeparators(QFileInfo(c).absoluteFilePath());
    }
    return {};
}

bool isCurrentProcessElevated()
{
#ifdef Q_OS_WIN
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION elev{};
    DWORD sz = sizeof(elev);
    const BOOL ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &sz);
    CloseHandle(tok);
    return ok && elev.TokenIsElevated != 0;
#else
    return false;
#endif
}

void setPreventSleep(bool enable)
{
#ifdef Q_OS_WIN
    SetThreadExecutionState(enable ? (ES_CONTINUOUS | ES_SYSTEM_REQUIRED) : ES_CONTINUOUS);
#else
    Q_UNUSED(enable);
#endif
}

QString normalizeTaskbarButtonLabel(const QString &rawLabel)
{
    QString s = rawLabel.trimmed();
    if (s.isEmpty()) return s;
    // 剥离 Windows 任务栏自动附加的窗口计数/状态后缀，例如 "Visual Studio 2022 - 1 个运行窗口" / "Chrome - 2 running windows"
    const int dashIdx = s.lastIndexOf(QStringLiteral(" - "));
    if (dashIdx > 0) {
        const QString tail = s.mid(dashIdx + 3).trimmed();
        if (tail.contains(QStringLiteral("个运行窗口"))
            || tail.contains(QStringLiteral("个正在运行的窗口"))
            || tail.contains(QStringLiteral("running window"), Qt::CaseInsensitive)
            || tail.compare(QStringLiteral("已固定"), Qt::CaseInsensitive) == 0
            || tail.compare(QStringLiteral("Pinned"), Qt::CaseInsensitive) == 0) {
            s = s.left(dashIdx).trimmed();
        }
    }
    for (const QString &suf : {QStringLiteral("（正在运行）"), QStringLiteral("(正在运行)"),
                               QStringLiteral("（已固定）"), QStringLiteral("(已固定)"),
                               QStringLiteral(" (Running)"), QStringLiteral(" (Pinned)")}) {
        if (s.endsWith(suf, Qt::CaseInsensitive)) {
            s = s.left(s.size() - suf.size()).trimmed();
        }
    }
    return s;
}

int scoreTaskbarLabelMatch(const QString &normalizedLabel,
                           const QString &windowTitle,
                           const QString &exeBaseName,
                           const QString &fileDescription,
                           const QString &productName)
{
    const QString lbl = normalizedLabel.trimmed();
    if (lbl.isEmpty()) return 0;
    const QString title = windowTitle.trimmed();
    const QString exe = exeBaseName.trimmed();
    const QString desc = fileDescription.trimmed();
    const QString prod = productName.trimmed();

    if (!title.isEmpty() && title.compare(lbl, Qt::CaseInsensitive) == 0) return 100;
    if (!exe.isEmpty() && exe.compare(lbl, Qt::CaseInsensitive) == 0) return 95;
    if (!desc.isEmpty() && desc.compare(lbl, Qt::CaseInsensitive) == 0) return 90;
    if (!prod.isEmpty() && prod.compare(lbl, Qt::CaseInsensitive) == 0) return 90;

    if (!title.isEmpty() && lbl.size() >= 2) {
        if (title.endsWith(QStringLiteral(" - ") + lbl, Qt::CaseInsensitive)
            || title.endsWith(QStringLiteral(" — ") + lbl, Qt::CaseInsensitive)) {
            return 85;
        }
        if (title.contains(lbl, Qt::CaseInsensitive)) return 78;
    }
    if (!title.isEmpty() && title.size() >= 2 && lbl.contains(title, Qt::CaseInsensitive)) return 74;
    if (!desc.isEmpty() && desc.size() >= 2 && (desc.contains(lbl, Qt::CaseInsensitive) || lbl.contains(desc, Qt::CaseInsensitive))) return 70;
    if (!prod.isEmpty() && prod.size() >= 2 && (prod.contains(lbl, Qt::CaseInsensitive) || lbl.contains(prod, Qt::CaseInsensitive))) return 68;
    if (!exe.isEmpty() && exe.size() >= 3 && lbl.size() >= 3
        && (lbl.contains(exe, Qt::CaseInsensitive) || exe.contains(lbl, Qt::CaseInsensitive))) {
        return 60;
    }
    return 0;
}

#ifdef Q_OS_WIN
namespace {

bool isTaskbarChromeName(const QString &label)
{
    static const QStringList kChrome = {
        QStringLiteral("开始"), QStringLiteral("Start"),
        QStringLiteral("搜索"), QStringLiteral("Search"), QStringLiteral("在此键入进行搜索"),
        QStringLiteral("任务视图"), QStringLiteral("Task View"),
        QStringLiteral("运行中的应用程序"), QStringLiteral("Running applications"),
        QStringLiteral("用户提示通知区域"), QStringLiteral("任务栏输入指示"),
        QStringLiteral("显示桌面"), QStringLiteral("Show desktop"),
        QStringLiteral("通知中心"), QStringLiteral("操作中心"), QStringLiteral("Notification Chevron")
    };
    if (label.isEmpty() || label.startsWith(QStringLiteral("系统时钟"))) return true;
    for (const QString &c : kChrome) {
        if (label.compare(c, Qt::CaseInsensitive) == 0) return true;
    }
    return false;
}

bool isShellOrDesktopClass(const QString &clsName)
{
    return clsName.compare(QStringLiteral("Shell_TrayWnd"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("Shell_SecondaryTrayWnd"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("TaskListThumbnailWnd"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("NotifyIconOverflowWindow"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("TopLevelWindowForOverflowXamlIsland"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("TrayNotifyWnd"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("Progman"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("WorkerW"), Qt::CaseInsensitive) == 0;
}

DWORD unwrapUwpRealPid(HWND hwnd, DWORD hostPid, DWORD excludePid)
{
    wchar_t clsBuf[128]{};
    const int clen = GetClassNameW(hwnd, clsBuf, 127);
    const QString clsName = (clen > 0) ? QString::fromWCharArray(clsBuf, clen) : QString();
    if (clsName.compare(QStringLiteral("ApplicationFrameWindow"), Qt::CaseInsensitive) != 0) {
        return hostPid;
    }
    struct UwpCtx { DWORD hostPid; DWORD excludePid; DWORD realPid; };
    UwpCtx uctx{hostPid, excludePid, 0};
    EnumChildWindows(hwnd, [](HWND child, LPARAM lp) -> BOOL {
        auto *c = reinterpret_cast<UwpCtx *>(lp);
        DWORD cpid = 0;
        GetWindowThreadProcessId(child, &cpid);
        if (cpid != 0 && cpid != c->hostPid && cpid != c->excludePid) {
            c->realPid = cpid;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&uctx));
    return (uctx.realPid != 0) ? uctx.realPid : hostPid;
}

struct PeDescCacheEntry { QString fileDesc; QString prodName; };

PeDescCacheEntry queryPeDescriptionsCached(const QString &exePath)
{
    static QHash<QString, PeDescCacheEntry> s_cache;
    const QString key = exePath.toLower();
    auto it = s_cache.constFind(key);
    if (it != s_cache.constEnd()) return it.value();
    if (s_cache.size() > 512) s_cache.clear();

    PeDescCacheEntry res;
    const std::wstring wpath = QDir::toNativeSeparators(exePath).toStdWString();
    DWORD dummy = 0;
    const DWORD verSize = GetFileVersionInfoSizeW(wpath.c_str(), &dummy);
    if (verSize > 0 && verSize < 2 * 1024 * 1024) {
        QByteArray buf(int(verSize), '\0');
        if (GetFileVersionInfoW(wpath.c_str(), 0, verSize, buf.data())) {
            struct LangCp { WORD lang; WORD cp; };
            LangCp *trans = nullptr;
            UINT transLen = 0;
            QVector<QString> prefixes;
            if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<LPVOID *>(&trans), &transLen)
                && trans && transLen >= sizeof(LangCp)) {
                const int cnt = int(transLen / sizeof(LangCp));
                for (int i = 0; i < cnt && i < 4; ++i) {
                    prefixes.append(QStringLiteral("%1%2")
                                        .arg(trans[i].lang, 4, 16, QLatin1Char('0'))
                                        .arg(trans[i].cp, 4, 16, QLatin1Char('0')));
                }
            }
            prefixes.append(QStringLiteral("080404b0"));
            prefixes.append(QStringLiteral("040904b0"));
            auto queryStr = [&](const QString &field) -> QString {
                for (const QString &pref : prefixes) {
                    const std::wstring q = (QStringLiteral("\\StringFileInfo\\") + pref + QLatin1Char('\\') + field).toStdWString();
                    LPVOID val = nullptr;
                    UINT valLen = 0;
                    if (VerQueryValueW(buf.data(), q.c_str(), &val, &valLen) && val && valLen > 0) {
                        const QString s = QString::fromWCharArray(reinterpret_cast<const wchar_t *>(val)).trimmed();
                        if (!s.isEmpty()) return s;
                    }
                }
                return {};
            };
            res.fileDesc = queryStr(QStringLiteral("FileDescription"));
            res.prodName = queryStr(QStringLiteral("ProductName"));
        }
    }
    s_cache.insert(key, res);
    return res;
}

bool fillTargetProcessInfo(DWORD targetPid, HWND titleHwnd, TargetProcessInfo *out, QString *failReason)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, targetPid);
    if (!h) h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, targetPid);
    if (!h) {
        if (failReason) {
            *failReason = QStringLiteral("目标窗口所属进程（PID %1）权限更高，无法读取进程信息（可尝试以管理员身份运行本工具）。").arg(targetPid);
        }
        return false;
    }
    TargetProcessInfo info;
    info.pid = targetPid;
    wchar_t pathBuf[MAX_PATH * 4]{};
    DWORD sz = static_cast<DWORD>(std::size(pathBuf));
    if (QueryFullProcessImageNameW(h, 0, pathBuf, &sz)) {
        info.imagePath = QString::fromWCharArray(pathBuf, int(sz));
        info.name = QFileInfo(info.imagePath).fileName();
    }
    FILETIME ftCreate{}, ftExit{}, ftK{}, ftU{};
    if (GetProcessTimes(h, &ftCreate, &ftExit, &ftK, &ftU)) {
        ULARGE_INTEGER ui{};
        ui.LowPart = ftCreate.dwLowDateTime;
        ui.HighPart = ftCreate.dwHighDateTime;
        info.startTimeUtcTicks = static_cast<qint64>(ui.QuadPart);
    }
    BOOL wow64 = FALSE;
    info.arch = (IsWow64Process(h, &wow64) && wow64) ? QStringLiteral("x86") : QStringLiteral("x64");
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc), sizeof(pmc))) {
        info.privateMB = double(pmc.PrivateUsage) / (1024.0 * 1024.0);
        info.wsMB = double(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    if (titleHwnd) {
        wchar_t titleBuf[256]{};
        const int tlen = GetWindowTextW(titleHwnd, titleBuf, 255);
        if (tlen > 0) info.windowTitle = QString::fromWCharArray(titleBuf, tlen);
    }
    CloseHandle(h);
    if (info.name.isEmpty()) {
        if (failReason) *failReason = QStringLiteral("未能读取目标窗口对应的可执行文件名。");
        return false;
    }
    *out = info;
    return true;
}

// 通过 Windows MSAA (oleacc.dll AccessibleObjectFromPoint) 读取任务栏图标名称与矩形，并反查运行中（含已最小化）应用进程。
bool resolveProcessFromTaskbarPoint(POINT pt, quint32 excludePid, TargetProcessInfo *out,
                                    QRect *outBtnPhysRect, CursorPickResult *outResult, QString *outFailReason)
{
    using FnAccFromPt = HRESULT (WINAPI *)(POINT, IAccessible **, VARIANT *);
    static HMODULE hOleAcc = LoadLibraryW(L"oleacc.dll");
    static FnAccFromPt fnAccFromPt = hOleAcc ? reinterpret_cast<FnAccFromPt>(GetProcAddress(hOleAcc, "AccessibleObjectFromPoint")) : nullptr;
    if (!fnAccFromPt) {
        if (outResult) *outResult = CursorPickResult::TaskbarSurface;
        if (outFailReason) *outFailReason = QStringLiteral("系统未提供任务栏无障碍接口，请拖到目标软件窗口上或点「选择进程…」。");
        return false;
    }

    IAccessible *pAcc = nullptr;
    VARIANT varChild;
    VariantInit(&varChild);
    const HRESULT hr = fnAccFromPt(pt, &pAcc, &varChild);
    if (FAILED(hr) || !pAcc) {
        VariantClear(&varChild);
        if (outResult) *outResult = CursorPickResult::TaskbarSurface;
        if (outFailReason) *outFailReason = QStringLiteral("准星落在了任务栏空白区，请移到具体应用图标或软件窗口上。");
        return false;
    }

    QString rawName;
    BSTR bName = nullptr;
    if (SUCCEEDED(pAcc->get_accName(varChild, &bName)) && bName) {
        rawName = QString::fromWCharArray(bName);
        SysFreeString(bName);
    }
    QRect btnRect;
    long bl = 0, bt = 0, bw = 0, bh = 0;
    if (SUCCEEDED(pAcc->accLocation(&bl, &bt, &bw, &bh, varChild)) && bw > 0 && bh > 0 && bw < 400 && bh < 200) {
        btnRect = QRect(int(bl), int(bt), int(bw), int(bh));
    }
    VariantClear(&varChild);
    pAcc->Release();

    const QString label = normalizeTaskbarButtonLabel(rawName);
    if (isTaskbarChromeName(label)) {
        if (outResult) *outResult = CursorPickResult::TaskbarSurface;
        if (outFailReason) *outFailReason = QStringLiteral("准星落在了任务栏系统/空白区域，请移到具体应用图标或软件窗口上。");
        return false;
    }

    struct MatchCtx {
        QString label;
        DWORD excludePid;
        int bestScore = 0;
        DWORD bestPid = 0;
        HWND bestHwnd = nullptr;
    } mctx{label, excludePid, 0, 0, nullptr};

    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        auto *ctx = reinterpret_cast<MatchCtx *>(lp);
        if (!IsWindowVisible(w)) return TRUE;
        const LONG_PTR exStyle = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if ((exStyle & WS_EX_TOOLWINDOW) && !(exStyle & WS_EX_APPWINDOW)) return TRUE;
        if (GetWindow(w, GW_OWNER) != nullptr && !(exStyle & WS_EX_APPWINDOW)) return TRUE;

        wchar_t clsBuf[128]{};
        const int clen = GetClassNameW(w, clsBuf, 127);
        const QString clsName = (clen > 0) ? QString::fromWCharArray(clsBuf, clen) : QString();
        if (isShellOrDesktopClass(clsName)) return TRUE;

        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == 0 || pid == ctx->excludePid) return TRUE;
        const DWORD realPid = unwrapUwpRealPid(w, pid, ctx->excludePid);
        if (realPid == 0 || realPid == ctx->excludePid) return TRUE;

        wchar_t titleBuf[256]{};
        const int tlen = GetWindowTextW(w, titleBuf, 255);
        const QString title = (tlen > 0) ? QString::fromWCharArray(titleBuf, tlen) : QString();

        QString exePath, exeBase;
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, realPid);
        if (hp) {
            wchar_t pb[MAX_PATH * 4]{};
            DWORD psz = static_cast<DWORD>(std::size(pb));
            if (QueryFullProcessImageNameW(hp, 0, pb, &psz)) {
                exePath = QString::fromWCharArray(pb, int(psz));
                exeBase = QFileInfo(exePath).completeBaseName();
            }
            CloseHandle(hp);
        }
        if (exePath.isEmpty()) return TRUE;

        const PeDescCacheEntry pe = queryPeDescriptionsCached(exePath);
        int score = scoreTaskbarLabelMatch(ctx->label, title, exeBase, pe.fileDesc, pe.prodName);
        // 文件资源管理器文件夹窗口优先匹配「文件资源管理器」任务栏按钮
        if (score == 0 && clsName.compare(QStringLiteral("CabinetWClass"), Qt::CaseInsensitive) == 0
            && (ctx->label.contains(QStringLiteral("文件资源管理器")) || ctx->label.contains(QStringLiteral("File Explorer"), Qt::CaseInsensitive))) {
            score = 92;
        }
        if (score > ctx->bestScore) {
            ctx->bestScore = score;
            ctx->bestPid = realPid;
            ctx->bestHwnd = w;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&mctx));

    if (mctx.bestScore >= 60 && mctx.bestPid != 0) {
        QString ferr;
        if (fillTargetProcessInfo(mctx.bestPid, mctx.bestHwnd, out, &ferr)) {
            if (outBtnPhysRect && btnRect.isValid()) *outBtnPhysRect = btnRect;
            if (outResult) *outResult = CursorPickResult::FoundViaTaskbar;
            if (outFailReason) outFailReason->clear();
            return true;
        }
        if (outResult) *outResult = CursorPickResult::AccessDeniedOrNone;
        if (outFailReason) *outFailReason = ferr;
        return false;
    }

    if (outResult) *outResult = CursorPickResult::TaskbarPinnedNotRunning;
    if (outFailReason) {
        *outFailReason = QStringLiteral("任务栏图标「%1」未找到对应的运行中窗口（可能尚未启动，或窗口标题与图标名称不同）。\n"
                                        "请先启动该软件或将其窗口切到前台后再拖选，也可点「选择进程…」挑选。").arg(label);
    }
    return false;
}

} // namespace
#endif

bool resolveProcessAtScreenPos(int screenX, int screenY, quint32 excludePid, TargetProcessInfo *out,
                               QRect *outWindowPhysRect,
                               CursorPickResult *outResult,
                               QString *outFailReason)
{
    auto setRes = [&](CursorPickResult r, const QString &msg) {
        if (outResult) *outResult = r;
        if (outFailReason) *outFailReason = msg;
    };
#ifdef Q_OS_WIN
    if (!out) return false;
    POINT pt{screenX, screenY};
    HWND hwnd = WindowFromPoint(pt);
    if (!hwnd) {
        setRes(CursorPickResult::AccessDeniedOrNone, QStringLiteral("未检测到光标下的有效窗口。"));
        return false;
    }
    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (root) hwnd = root;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == excludePid) {
        setRes(CursorPickResult::SelfWindow, QStringLiteral("已排除本监控工具自身窗口，请拖到目标软件窗口上。"));
        return false;
    }

    wchar_t clsBuf[128]{};
    const int clen = GetClassNameW(hwnd, clsBuf, 127);
    const QString clsName = (clen > 0) ? QString::fromWCharArray(clsBuf, clen) : QString();
    // 命中 Windows 任务栏或任务栏缩略图时，通过 MSAA 反查具体应用图标对应的运行中进程（支持已最小化应用）
    if (clsName.compare(QStringLiteral("Shell_TrayWnd"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("Shell_SecondaryTrayWnd"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("TaskListThumbnailWnd"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("NotifyIconOverflowWindow"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("TopLevelWindowForOverflowXamlIsland"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("TrayNotifyWnd"), Qt::CaseInsensitive) == 0) {
        return resolveProcessFromTaskbarPoint(pt, excludePid, out, outWindowPhysRect, outResult, outFailReason);
    }
    if (clsName.compare(QStringLiteral("Progman"), Qt::CaseInsensitive) == 0
        || clsName.compare(QStringLiteral("WorkerW"), Qt::CaseInsensitive) == 0) {
        setRes(CursorPickResult::DesktopSurface,
               QStringLiteral("准星落在了系统桌面空白区，请拖到要监控的目标软件窗口或任务栏应用图标上再松开。"));
        return false;
    }

    const DWORD targetPid = unwrapUwpRealPid(hwnd, pid, excludePid);
    if (outWindowPhysRect) {
        RECT wr{};
        bool gotRect = false;
        if (HMODULE hDwm = GetModuleHandleW(L"dwmapi.dll")) {
            using FnDwmGetAttr = HRESULT (WINAPI *)(HWND, DWORD, PVOID, DWORD);
            if (auto fn = reinterpret_cast<FnDwmGetAttr>(GetProcAddress(hDwm, "DwmGetWindowAttribute"))) {
                if (SUCCEEDED(fn(hwnd, 9, &wr, sizeof(wr))) && wr.right > wr.left && wr.bottom > wr.top) {
                    gotRect = true;
                }
            }
        }
        if (!gotRect && GetWindowRect(hwnd, &wr) && wr.right > wr.left && wr.bottom > wr.top) {
            gotRect = true;
        }
        if (gotRect) {
            *outWindowPhysRect = QRect(wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top);
        }
    }

    QString ferr;
    if (!fillTargetProcessInfo(targetPid, hwnd, out, &ferr)) {
        setRes(CursorPickResult::AccessDeniedOrNone, ferr);
        return false;
    }
    setRes(CursorPickResult::Found, QString());
    return true;
#else
    Q_UNUSED(screenX); Q_UNUSED(screenY); Q_UNUSED(excludePid); Q_UNUSED(out);
    Q_UNUSED(outWindowPhysRect);
    setRes(CursorPickResult::AccessDeniedOrNone, QStringLiteral("窗口拾取仅支持 Windows 本机模式。"));
    return false;
#endif
}

bool resolveProcessAtCursor(quint32 excludePid, TargetProcessInfo *out,
                            QRect *outWindowPhysRect,
                            CursorPickResult *outResult,
                            QString *outFailReason)
{
#ifdef Q_OS_WIN
    POINT pt{};
    if (!GetCursorPos(&pt)) {
        if (outResult) *outResult = CursorPickResult::AccessDeniedOrNone;
        return false;
    }
    return resolveProcessAtScreenPos(pt.x, pt.y, excludePid, out, outWindowPhysRect, outResult, outFailReason);
#else
    Q_UNUSED(excludePid); Q_UNUSED(out); Q_UNUSED(outWindowPhysRect);
    if (outResult) *outResult = CursorPickResult::AccessDeniedOrNone;
    if (outFailReason) *outFailReason = QStringLiteral("窗口拾取仅支持 Windows 本机模式。");
    return false;
#endif
}

QVector<TargetProcessInfo> enumerateLocalProcesses(const QString &highlightDir)
{
    const QString agentExe = findAgentExecutable();
    if (agentExe.isEmpty()) return {};
    QProcess proc;
#ifdef Q_OS_WIN
    proc.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#endif
    QStringList args{QStringLiteral("--enum-processes")};
    if (!highlightDir.trimmed().isEmpty()) {
        args << QStringLiteral("--highlight-dir") << QDir::toNativeSeparators(highlightDir);
    }
    proc.start(agentExe, args);
    if (!proc.waitForStarted(5000) || !proc.waitForFinished(15000)) {
        proc.kill();
        return {};
    }
    const QJsonDocument doc = QJsonDocument::fromJson(stripUtf8Bom(proc.readAllStandardOutput()));
    return parseProcessArrayJson(doc.object().value(QStringLiteral("processes")).toArray());
}

} // namespace LocalNative

// ===== MemAgentClient =====

MemAgentClient::MemAgentClient(QObject *parent)
    : QObject(parent)
    , m_pollTimer(new QTimer(this))
{
    m_pollTimer->setInterval(1200);
    connect(m_pollTimer, &QTimer::timeout, this, &MemAgentClient::pollAgentDirectory);
}

MemAgentClient::~MemAgentClient()
{
    if (m_running) stopMonitoring(QStringLiteral("窗口关闭"));
    for (QPointer<QProcess> &proc : m_remoteControlProcs) {
        if (!proc) continue;
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            proc->kill();
            proc->waitForFinished(1000);
        }
    }
    m_remoteControlProcs.clear();
    if (m_localAgentProc) {
        m_localAgentProc->disconnect(this);
        if (m_localAgentProc->state() != QProcess::NotRunning) {
            if (!m_localAgentProc->waitForFinished(1500)) {
                m_localAgentProc->kill();
                m_localAgentProc->waitForFinished(500);
            }
        }
    }
}

void MemAgentClient::setSyncBusyChecker(const std::function<bool(const QString &, const QString &)> &checker)
{
    m_syncBusyChecker = checker;
}

void MemAgentClient::requestProcessList(const MemRunConfig &target)
{
    m_config = target;
    if (target.mode == TargetMode::Local) {
        const QString agentExe = LocalNative::findAgentExecutable();
        if (agentExe.isEmpty()) {
            RemoteTroubleshoot::Context ctx;
            ctx.phase = QStringLiteral("本机进程枚举");
            ctx.rawMessage = QStringLiteral("未找到 RrsMemAgent.exe 原生探针。");
            emit processListFailed(ctx.rawMessage, ctx);
            return;
        }
        auto *proc = new QProcess(this);
        m_remoteControlProcs.append(proc);
#ifdef Q_OS_WIN
        proc->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
            args->flags |= CREATE_NO_WINDOW;
        });
#endif
        QStringList args{QStringLiteral("--enum-processes")};
        if (!target.localReleaseDir.trimmed().isEmpty()) {
            args << QStringLiteral("--highlight-dir") << QDir::toNativeSeparators(target.localReleaseDir);
        }
        auto *killTimer = new QTimer(proc);
        killTimer->setSingleShot(true);
        connect(killTimer, &QTimer::timeout, proc, [proc]() {
            if (proc->state() != QProcess::NotRunning) proc->kill();
        });
        connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                [this, proc, killTimer](int, QProcess::ExitStatus) {
                    killTimer->stop();
                    m_remoteControlProcs.removeAll(proc);
                    const QByteArray out = stripUtf8Bom(proc->readAllStandardOutput());
                    proc->deleteLater();
                    const QJsonDocument doc = QJsonDocument::fromJson(out);
                    if (!doc.isObject()) {
                        RemoteTroubleshoot::Context ctx;
                        ctx.phase = QStringLiteral("本机进程枚举");
                        ctx.rawMessage = QStringLiteral("本机原生探针枚举进程超时或未返回有效数据。");
                        emit processListFailed(ctx.rawMessage, ctx);
                        return;
                    }
                    emit processListReady(parseProcessArrayJson(doc.object().value(QStringLiteral("processes")).toArray()));
                });
        connect(proc, &QProcess::errorOccurred, this, [this, proc, killTimer](QProcess::ProcessError err) {
            if (err == QProcess::FailedToStart) {
                killTimer->stop();
                m_remoteControlProcs.removeAll(proc);
                RemoteTroubleshoot::Context ctx;
                ctx.phase = QStringLiteral("本机进程枚举");
                ctx.rawMessage = QStringLiteral("无法启动 RrsMemAgent.exe：%1").arg(proc->errorString());
                proc->deleteLater();
                emit processListFailed(ctx.rawMessage, ctx);
            }
        });
        killTimer->start(15000);
        proc->start(agentExe, args);
        return;
    }

    if (target.mode == TargetMode::RemoteShare) {
        RemoteTroubleshoot::Context ctx;
        ctx.server = target.server;
        ctx.phase = QStringLiteral("共享便携通道");
        ctx.rawMessage = QStringLiteral("共享便携通道不连接远端任务计划，请直接输入目标进程名（如 MyApp.exe）或勾选等待启动。");
        emit processListFailed(ctx.rawMessage, ctx);
        return;
    }

    const QString agentExe = LocalNative::findAgentExecutable();
    if (agentExe.isEmpty()) {
        RemoteTroubleshoot::Context ctx;
        ctx.server = target.server;
        ctx.phase = QStringLiteral("枚举远端进程");
        ctx.rawMessage = QStringLiteral("本地缺少 RrsMemAgent.exe 原生探针，无法下发到远端枚举。");
        emit processListFailed(ctx.rawMessage, ctx);
        return;
    }

    runRemoteControl(QStringLiteral("enum_processes"),
                     QJsonObject{{QStringLiteral("agent_exe"), agentExe}},
                     [this](bool ok, const QJsonObject &resp, const QString &err) {
                         if (!ok) {
                             const QJsonObject details = resp.value(QStringLiteral("details")).toObject();
                             const qint64 hr = static_cast<qint64>(details.value(QStringLiteral("error_code")).toDouble(0));
                             RemoteTroubleshoot::Context ctx;
                             ctx.server = m_config.server;
                             ctx.phase = QStringLiteral("枚举远端进程");
                             ctx.errorCode = RemoteTroubleshoot::formatErrorCode(hr);
                             ctx.rawMessage = err;
                             ctx.id = RemoteTroubleshoot::inferId(details.value(QStringLiteral("troubleshoot_id")).toString(), hr, err);
                             emit processListFailed(err, ctx);
                             return;
                         }
                         const auto list = parseProcessArrayJson(
                             resp.value(QStringLiteral("details")).toObject().value(QStringLiteral("processes")).toArray());
                         emit processListReady(list);
                     });
}

void MemAgentClient::probeRemoteSession(const MemRunConfig &target)
{
    if (target.mode != TargetMode::RemoteScheduledTask) return;
    if (target.server.trimmed().isEmpty() || target.username.trimmed().isEmpty()) return;
    if (!m_running) m_config = target;
    runRemoteControl(QStringLiteral("probe_session"), {},
                     [this](bool ok, const QJsonObject &resp, const QString &) {
                         if (!ok) return;
                         const QJsonObject d = resp.value(QStringLiteral("details")).toObject();
                         if (d.value(QStringLiteral("active")).toBool()) {
                             emit remoteSessionDetected(
                                 d.value(QStringLiteral("run_id")).toString(),
                                 d.value(QStringLiteral("process_name")).toString(),
                                 static_cast<quint32>(d.value(QStringLiteral("pid")).toDouble()),
                                 d.value(QStringLiteral("elapsed_sec")).toDouble(),
                                 d.value(QStringLiteral("remote_unc")).toString());
                         }
                     });
}

bool MemAgentClient::attachToRemoteSession(const MemRunConfig &target,
                                           const QString &existingRunId,
                                           const QString &remoteUnc,
                                           const QString &localRunDir,
                                           QString *error)
{
    if (m_running) {
        if (error) *error = QStringLiteral("当前已有正在运行的监控任务。");
        return false;
    }
    if (existingRunId.trimmed().isEmpty() || remoteUnc.trimmed().isEmpty()) {
        if (error) *error = QStringLiteral("远端会话路径无效，无法接管。");
        return false;
    }
    m_config = target;
    m_runId = existingRunId.trimmed();
    m_runDir = localRunDir;
    m_agentWorkDir = remoteUnc.trimmed();
    m_hostSystemSummary.clear();
    m_activePid = target.initialPid;
    m_activeProcessPath = target.targetPath;
    m_activeStackEngine = QStringLiteral("none");
    m_csvOffset = 0;
    m_layer1Offset = 0;
    m_hasLayer1Baseline = false;
    m_lastStacksMtime = QDateTime();
    m_lastStacksSize = -1;
    m_lastStatusKey.clear();
    m_stopEmitted = false;
    m_pollInFlight = false;
    m_consecutivePollFailures = 0;
    QDir().mkpath(localRunDir);

    m_running = true;
    emit logMessage(QStringLiteral("已接管远端运行中的监控会话：%1（数据目录：%2）").arg(m_runId, m_agentWorkDir));
    m_pollTimer->start();
    pollAgentDirectory();
    return true;
}

void MemAgentClient::stopRemoteSession(const MemRunConfig &target,
                                       const std::function<void(bool, const QString &)> &done)
{
    if (!m_running) m_config = target;
    runRemoteControl(QStringLiteral("stop_session"), {},
                     [done](bool ok, const QJsonObject &resp, const QString &err) {
                         if (done) {
                             done(ok, ok ? resp.value(QStringLiteral("message")).toString() : err);
                         }
                     });
}

bool MemAgentClient::deployPortableSharePackage(const MemRunConfig &target, QString *outDir, QString *error)
{
    if (target.sharePath.trimmed().isEmpty()) {
        if (error) *error = QStringLiteral("目标主机未配置共享目录。");
        return false;
    }
    const QString agentExe = LocalNative::findAgentExecutable();
    if (agentExe.isEmpty()) {
        if (error) *error = QStringLiteral("本地缺少 RrsMemAgent.exe 原生探针。");
        return false;
    }
    const QString destDir = QDir(target.sharePath).filePath(QStringLiteral(".rrs-memmon"));
    if (!QDir().mkpath(destDir)) {
        if (error) *error = QStringLiteral("无法在共享目录创建 .rrs-memmon 目录：%1").arg(destDir);
        return false;
    }
    const QString dstAgent = QDir(destDir).filePath(QStringLiteral("RrsMemAgent.exe"));
    QFile::remove(dstAgent);
    if (!QFile::copy(agentExe, dstAgent)) {
        if (error) *error = QStringLiteral("无法复制 RrsMemAgent.exe 到共享目录。");
        return false;
    }
    const QString hookDll = LocalNative::findHookDllPath();
    if (!hookDll.isEmpty()) {
        const QString dstHook = QDir(destDir).filePath(QStringLiteral("RrsMemHook64.dll"));
        QFile::remove(dstHook);
        QFile::copy(hookDll, dstHook);
    }

    const QByteArray batBytes =
        "@echo off\r\n"
        "cd /d \"%~dp0\"\r\n"
        "\"%~dp0RrsMemAgent.exe\" --run --workdir \"%~dp0active\"\r\n"
        "if errorlevel 1 pause\r\n";
    QFile bat(QDir(destDir).filePath(QStringLiteral("启动原生便携探针.bat")));
    if (bat.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        bat.write(batBytes);
        bat.close();
    }
    if (outDir) *outDir = QDir::toNativeSeparators(destDir);
    return true;
}

bool MemAgentClient::launchLocalAgent(const QString &workDir, bool requireElevation, QString *error)
{
    const QString agentExe = LocalNative::findAgentExecutable();
    if (agentExe.isEmpty()) {
        if (error) *error = QStringLiteral("未找到本机原生探针 RrsMemAgent.exe。");
        return false;
    }

#ifdef Q_OS_WIN
    if (requireElevation && !LocalNative::isCurrentProcessElevated()) {
        const QString args = QStringLiteral("--run --workdir \"%1\"").arg(QDir::toNativeSeparators(workDir));
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"runas";
        const std::wstring wExe = agentExe.toStdWString();
        const std::wstring wArgs = args.toStdWString();
        const std::wstring wDir = QFileInfo(agentExe).absolutePath().toStdWString();
        sei.lpFile = wExe.c_str();
        sei.lpParameters = wArgs.c_str();
        sei.lpDirectory = wDir.c_str();
        sei.nShow = SW_HIDE;
        if (!ShellExecuteExW(&sei)) {
            if (error) *error = QStringLiteral("用户取消了管理员 UAC 提权，或无法提权启动原生探针。");
            return false;
        }
        if (sei.hProcess) CloseHandle(sei.hProcess);
        return true;
    }
#endif

    auto *proc = new QProcess(this);
    m_localAgentProc = proc;
    proc->setProcessChannelMode(QProcess::MergedChannels);
#ifdef Q_OS_WIN
    proc->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#endif
    proc->start(agentExe, {QStringLiteral("--run"), QStringLiteral("--workdir"), QDir::toNativeSeparators(workDir)});
    if (!proc->waitForStarted(8000)) {
        if (error) *error = QStringLiteral("无法启动本机原生探针：%1").arg(proc->errorString());
        proc->deleteLater();
        return false;
    }
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, [proc]() {
        proc->deleteLater();
    });
    return true;
}

bool MemAgentClient::startMonitoring(const MemRunConfig &config, const QString &runId, const QString &runDir, QString *error)
{
    if (m_running) {
        if (error) *error = QStringLiteral("当前已有正在运行的监控任务。");
        return false;
    }
    m_config = config;
    m_runId = runId;
    m_hostSystemSummary.clear();
    m_runDir = runDir;
    m_activePid = config.initialPid;
    m_activeProcessPath = config.targetPath;
    m_activeStackEngine = QStringLiteral("none");
    m_csvOffset = 0;
    m_layer1Offset = 0;
    m_hasLayer1Baseline = false;
    m_lastStacksMtime = QDateTime();
    m_lastStacksSize = -1;
    m_lastStatusKey.clear();
    m_stopEmitted = false;
    m_pollInFlight = false;
    m_consecutivePollFailures = 0;
    QDir().mkpath(runDir);
    QDir().mkpath(QDir(runDir).filePath(QStringLiteral("commands")));

    QJsonObject cfgObj;
    cfgObj.insert(QStringLiteral("run_id"), runId);
    cfgObj.insert(QStringLiteral("target_name"), config.targetName);
    cfgObj.insert(QStringLiteral("target_path"), config.targetPath);
    cfgObj.insert(QStringLiteral("initial_pid"), qint64(config.initialPid));
    // 使用十进制字符串传输 64 位 FILETIME ticks，杜绝 Qt5 JSON double 53 位精度舍入导致多实例 PID 首轮失配
    cfgObj.insert(QStringLiteral("initial_start_ticks"), QString::number(config.initialStartTicks));
    cfgObj.insert(QStringLiteral("sample_interval_sec"), std::max(1, config.sampleIntervalSec));
    cfgObj.insert(QStringLiteral("duration_hours"), std::max(0, config.durationHours));
    cfgObj.insert(QStringLiteral("layer1_interval_sec"), std::max(15, config.layer1IntervalSec));
    cfgObj.insert(QStringLiteral("stack_engine"), stackEngineToConfigStr(config.stackEngine));
    cfgObj.insert(QStringLiteral("hook_sample_bytes"), qint64(config.hookSampleBytes));

    if (config.mode == TargetMode::Local) {
        m_agentWorkDir = runDir;
        QFile cf(QDir(runDir).filePath(QStringLiteral("config.json")));
        if (!cf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            if (error) *error = QStringLiteral("无法写入本机探针配置文件。");
            return false;
        }
        cf.write(QJsonDocument(cfgObj).toJson(QJsonDocument::Compact));
        cf.close();

        const bool needAdmin = (config.stackEngine == StackEngineMode::ZeroIntrusionEtw);
        if (!launchLocalAgent(runDir, needAdmin, error)) return false;

        m_running = true;
        LocalNative::setPreventSleep(true);
        emit logMessage(QStringLiteral("本机原生探针 RrsMemAgent.exe 已启动（引擎：%1）。")
                            .arg(stackEngineToConfigStr(config.stackEngine).toUpper()));
        m_pollTimer->start();
        return true;
    }

    if (config.mode == TargetMode::RemoteShare) {
        QString portableDir;
        if (!deployPortableSharePackage(config, &portableDir, error)) return false;
        m_agentWorkDir = QDir(portableDir).filePath(QStringLiteral("active"));
        QDir().mkpath(m_agentWorkDir);
        QDir().mkpath(QDir(m_agentWorkDir).filePath(QStringLiteral("commands")));
        QFile cf(QDir(m_agentWorkDir).filePath(QStringLiteral("config.json")));
        if (!cf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            if (error) *error = QStringLiteral("无法写入共享便携配置 config.json。");
            return false;
        }
        cf.write(QJsonDocument(cfgObj).toJson(QJsonDocument::Compact));
        cf.close();

        m_running = true;
        emit logMessage(QStringLiteral("共享便携探针包已就绪：%1（请在远端机台双击「启动原生便携探针.bat」开始采集，无需管理员权限）。").arg(portableDir));
        m_pollTimer->start();
        return true;
    }

    // RemoteScheduledTask: stage RrsMemAgent.exe + RrsMemHook64.dll via memmon-remote.ps1
    const QString agentExe = LocalNative::findAgentExecutable();
    if (agentExe.isEmpty()) {
        if (error) *error = QStringLiteral("本地缺少 RrsMemAgent.exe 原生探针。");
        return false;
    }
    QJsonObject extra = cfgObj;
    extra.insert(QStringLiteral("agent_exe"), agentExe);
    extra.insert(QStringLiteral("hook_dll"), LocalNative::findHookDllPath());

    m_running = true;
    emit logMessage(QStringLiteral("正在向 %1 下发并启动原生探针 RrsMemAgent.exe（~325 KB）…").arg(config.server));
    runRemoteControl(QStringLiteral("start_session"), extra,
                     [this](bool ok, const QJsonObject &resp, const QString &err) {
                         if (!m_running) return;
                         if (!ok) {
                             m_running = false;
                             const QJsonObject details = resp.value(QStringLiteral("details")).toObject();
                             const qint64 hr = static_cast<qint64>(details.value(QStringLiteral("error_code")).toDouble(0));
                             RemoteTroubleshoot::Context ctx;
                             ctx.server = m_config.server;
                             ctx.phase = QStringLiteral("启动远端原生探针");
                             ctx.errorCode = RemoteTroubleshoot::formatErrorCode(hr);
                             ctx.rawMessage = err;
                             ctx.id = RemoteTroubleshoot::inferId(details.value(QStringLiteral("troubleshoot_id")).toString(), hr, err);
                             emit remoteErrorOccurred(err, ctx);
                             if (!m_stopEmitted) {
                                 m_stopEmitted = true;
                                 emit monitoringStopped(QStringLiteral("远端启动失败"));
                             }
                             return;
                         }
                         m_agentWorkDir = resp.value(QStringLiteral("details")).toObject().value(QStringLiteral("remote_unc")).toString();
                         emit logMessage(QStringLiteral("远端原生探针已启动，数据目录：%1").arg(m_agentWorkDir));
                         m_pollTimer->start();
                     });
    return true;
}

void MemAgentClient::stopMonitoring(const QString &reason)
{
    if (!m_running) return;
    m_running = false;
    m_pollTimer->stop();
    LocalNative::setPreventSleep(false);

    if (!m_agentWorkDir.isEmpty()) {
        ensureRemoteUncAuthenticated(m_agentWorkDir, m_config.server, m_config.username, m_config.password);
        writeCommandJson(QJsonObject{
            {QStringLiteral("command"), QStringLiteral("stop_run")},
            {QStringLiteral("reason"), reason}
        });
        // 等待探针完成最终 Layer 1 与堆栈快照落盘（本机普通进程直接等 QProcess，UAC 提权及远端轮询 status.json stopped 标志）
        if (m_localAgentProc) {
            m_localAgentProc->waitForFinished(2200);
        } else {
            const QString stPath = QDir(m_agentWorkDir).filePath(QStringLiteral("status.json"));
            for (int i = 0; i < 28; ++i) {
                QFile stf(stPath);
                if (stf.open(QIODevice::ReadOnly)) {
                    const QJsonObject st = QJsonDocument::fromJson(stripUtf8Bom(stf.readAll())).object();
                    if (st.value(QStringLiteral("stopped")).toBool()) break;
                }
                QThread::msleep(80);
            }
        }
        pollAgentDirectorySync();
        archiveRemoteArtifacts();
    }

    if (!m_stopEmitted) {
        m_stopEmitted = true;
        emit monitoringStopped(reason);
    }
}

void MemAgentClient::sendStartEtw()
{
    if (!m_running) return;
    writeCommandJson(QJsonObject{{QStringLiteral("command"), QStringLiteral("start_etw")}});
    emit logMessage(QStringLiteral("已下发指令：启动零侵入实时双源 ETW（VirtualAlloc + Heap）。"));
}

void MemAgentClient::sendStartHook(quint64 sampleBytes)
{
    if (!m_running) return;
    writeCommandJson(QJsonObject{
        {QStringLiteral("command"), QStringLiteral("start_hook")},
        {QStringLiteral("sample_bytes"), qint64(sampleBytes)}
    });
    emit logMessage(sampleBytes == 0
                        ? QStringLiteral("已下发指令：启用研发精准 Hook 模式（全量 0 丢包）。")
                        : QStringLiteral("已下发指令：启用研发精准 Hook 模式（泊松采样 %1 KB）。").arg(sampleBytes / 1024));
}

void MemAgentClient::sendStopStackEngine()
{
    if (!m_running) return;
    writeCommandJson(QJsonObject{{QStringLiteral("command"), QStringLiteral("stop_stack")}});
    emit logMessage(QStringLiteral("已下发指令：停止堆栈追踪并安全卸载（如已启用 Hook）。"));
}

void MemAgentClient::sendSetBaseline()
{
    if (!m_running) return;
    writeCommandJson(QJsonObject{{QStringLiteral("command"), QStringLiteral("set_baseline")}});
    emit logMessage(QStringLiteral("已下发指令：将当前未释放分配设为 pprof 对比基准。"));
}

void MemAgentClient::sendCaptureLayer1()
{
    if (!m_running) return;
    writeCommandJson(QJsonObject{{QStringLiteral("command"), QStringLiteral("capture_layer1")}});
}

void MemAgentClient::writeCommandJson(const QJsonObject &cmdObj)
{
    if (m_agentWorkDir.isEmpty()) return;
    const QString cmdDir = QDir(m_agentWorkDir).filePath(QStringLiteral("commands"));
    QDir().mkpath(cmdDir);
    const QString fn = QStringLiteral("%1_%2.json")
        .arg(QDateTime::currentMSecsSinceEpoch())
        .arg(QUuid::createUuid().toString(QUuid::Id128).left(6));
    QFile f(QDir(cmdDir).filePath(fn));
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        f.write(QJsonDocument(cmdObj).toJson(QJsonDocument::Compact));
        f.close();
    }
}

void MemAgentClient::pollAgentDirectory()
{
    if (m_agentWorkDir.isEmpty()) return;
    // 远端同步拷贝高带宽期间主动让路，绝不抢占 SMB 吞吐
    if (m_config.mode != TargetMode::Local && m_syncBusyChecker
        && m_syncBusyChecker(m_config.hostId, m_config.server)) {
        return;
    }

    // 本机模式直接读取本地 SSD（微秒级无阻塞，确保实时与单测确定性）；
    // 远端 SMB / UNC 模式放入后台工作线程执行，防止远端断网或 SMB 超时卡死主界面！
    if (m_config.mode == TargetMode::Local) {
        pollAgentDirectorySync();
        return;
    }

    if (m_pollInFlight) return;
    m_pollInFlight = true;

    const QString workDir = m_agentWorkDir;
    const QString srv = m_config.server;
    const QString usr = m_config.username;
    const QString pwd = m_config.password;
    const qint64 csvOff = m_csvOffset;
    const qint64 l1Off = m_layer1Offset;
    const QDateTime lastStMtime = m_lastStacksMtime;
    const qint64 lastStSize = m_lastStacksSize;
    QPointer<MemAgentClient> self(this);

    auto *worker = QThread::create([self, workDir, srv, usr, pwd, csvOff, l1Off, lastStMtime, lastStSize]() {
        ensureRemoteUncAuthenticated(workDir, srv, usr, pwd);
        PollBatchResult batch;
        batch.nextCsvOffset = csvOff;
        batch.nextLayer1Offset = l1Off;
        batch.dirAccessible = QFileInfo(workDir).isDir();
        if (batch.dirAccessible) {
            QFile cf(QDir(workDir).filePath(QStringLiteral("samples.csv")));
            if (cf.open(QIODevice::ReadOnly) && cf.size() > csvOff) {
                cf.seek(csvOff);
                const QByteArray chunk = cf.readAll();
                const int lastNl = chunk.lastIndexOf('\n');
                if (lastNl >= 0) {
                    batch.nextCsvOffset = csvOff + lastNl + 1;
                    batch.csvChunk = chunk.left(lastNl + 1);
                }
            }
            QFile lf(QDir(workDir).filePath(QStringLiteral("layer1.jsonl")));
            if (lf.open(QIODevice::ReadOnly) && lf.size() > l1Off) {
                lf.seek(l1Off);
                const QByteArray chunk = lf.readAll();
                const int lastNl = chunk.lastIndexOf('\n');
                if (lastNl >= 0) {
                    batch.nextLayer1Offset = l1Off + lastNl + 1;
                    batch.layer1Chunk = chunk.left(lastNl + 1);
                }
            }
            const QFileInfo sfi(QDir(workDir).filePath(QStringLiteral("live_stacks.json")));
            if (sfi.isFile() && sfi.size() > 16
                && (sfi.lastModified() != lastStMtime || sfi.size() != lastStSize)) {
                QFile sf(sfi.absoluteFilePath());
                if (sf.open(QIODevice::ReadOnly)) {
                    batch.stacksRaw = sf.readAll();
                    batch.stacksMtime = sfi.lastModified();
                    batch.stacksSize = sfi.size();
                    batch.hasNewStacks = !batch.stacksRaw.isEmpty();
                }
            }
            QFile stf(QDir(workDir).filePath(QStringLiteral("status.json")));
            if (stf.open(QIODevice::ReadOnly)) {
                batch.statusRaw = stf.readAll();
            }
        }
        if (!self) return;
        QMetaObject::invokeMethod(self.data(), [self, workDir, batch]() {
            if (!self) return;
            self->m_pollInFlight = false;
            if (self->m_agentWorkDir == workDir) {
                self->applyPollBatch(batch);
            }
        }, Qt::QueuedConnection);
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void MemAgentClient::pollAgentDirectorySync()
{
    if (m_agentWorkDir.isEmpty()) return;
    if (m_config.mode != TargetMode::Local) {
        ensureRemoteUncAuthenticated(m_agentWorkDir, m_config.server, m_config.username, m_config.password);
    }
    PollBatchResult batch;
    batch.nextCsvOffset = m_csvOffset;
    batch.nextLayer1Offset = m_layer1Offset;
    batch.dirAccessible = QFileInfo(m_agentWorkDir).isDir();
    if (batch.dirAccessible) {
        QFile cf(QDir(m_agentWorkDir).filePath(QStringLiteral("samples.csv")));
        if (cf.open(QIODevice::ReadOnly) && cf.size() > m_csvOffset) {
            cf.seek(m_csvOffset);
            const QByteArray chunk = cf.readAll();
            const int lastNl = chunk.lastIndexOf('\n');
            if (lastNl >= 0) {
                batch.nextCsvOffset = m_csvOffset + lastNl + 1;
                batch.csvChunk = chunk.left(lastNl + 1);
            }
        }
        QFile lf(QDir(m_agentWorkDir).filePath(QStringLiteral("layer1.jsonl")));
        if (lf.open(QIODevice::ReadOnly) && lf.size() > m_layer1Offset) {
            lf.seek(m_layer1Offset);
            const QByteArray chunk = lf.readAll();
            const int lastNl = chunk.lastIndexOf('\n');
            if (lastNl >= 0) {
                batch.nextLayer1Offset = m_layer1Offset + lastNl + 1;
                batch.layer1Chunk = chunk.left(lastNl + 1);
            }
        }
        const QFileInfo sfi(QDir(m_agentWorkDir).filePath(QStringLiteral("live_stacks.json")));
        if (sfi.isFile() && sfi.size() > 16
            && (sfi.lastModified() != m_lastStacksMtime || sfi.size() != m_lastStacksSize)) {
            QFile sf(sfi.absoluteFilePath());
            if (sf.open(QIODevice::ReadOnly)) {
                batch.stacksRaw = sf.readAll();
                batch.stacksMtime = sfi.lastModified();
                batch.stacksSize = sfi.size();
                batch.hasNewStacks = !batch.stacksRaw.isEmpty();
            }
        }
        QFile stf(QDir(m_agentWorkDir).filePath(QStringLiteral("status.json")));
        if (stf.open(QIODevice::ReadOnly)) {
            batch.statusRaw = stf.readAll();
        }
    }
    applyPollBatch(batch);
}

void MemAgentClient::applyPollBatch(const PollBatchResult &batch)
{
    if (!batch.dirAccessible || (batch.csvChunk.isEmpty() && batch.statusRaw.isEmpty() && m_csvOffset == 0)) {
        ++m_consecutivePollFailures;
        if (m_running && m_config.mode != TargetMode::Local && m_consecutivePollFailures == 8) {
            const QString warn = QStringLiteral("无法读取远端采集目录（请检查网络连通性、共享权限或便携脚本是否已启动）：%1")
                                     .arg(QDir::toNativeSeparators(m_agentWorkDir));
            emit statusChanged(QStringLiteral("Warning"), warn, m_activeStackEngine, QString());
            emit logMessage(warn);
        }
        if (!batch.dirAccessible) return;
    } else {
        m_consecutivePollFailures = 0;
    }

    // 1. 增量消费 samples.csv
    if (!batch.csvChunk.isEmpty() && batch.nextCsvOffset > m_csvOffset) {
        m_csvOffset = batch.nextCsvOffset;
        for (const QByteArray &line : batch.csvChunk.split('\n')) {
            MemSample s;
            if (parseSampleCsvLine(QString::fromUtf8(line), &s)) {
                if (s.pid > 0) m_activePid = s.pid;
                emit sampleReceived(s);
            }
        }
    }

    // 2. 增量消费 layer1.jsonl
    if (!batch.layer1Chunk.isEmpty() && batch.nextLayer1Offset > m_layer1Offset) {
        m_layer1Offset = batch.nextLayer1Offset;
        for (const QByteArray &line : batch.layer1Chunk.split('\n')) {
            const QByteArray trimmed = stripUtf8Bom(line).trimmed();
            if (trimmed.isEmpty()) continue;
            const QJsonDocument doc = QJsonDocument::fromJson(trimmed);
            if (doc.isObject()) {
                const Layer1Snapshot snap = layer1FromJson(doc.object());
                if (snap.ok) {
                    const bool isBase = !m_hasLayer1Baseline;
                    m_hasLayer1Baseline = true;
                    emit layer1Received(snap, isBase);
                }
            }
        }
    }

    // 3. 消费 live_stacks.json 更新
    if (batch.hasNewStacks) {
        if (m_agentWorkDir != m_runDir && !m_runDir.isEmpty()) {
            QFile localCopy(QDir(m_runDir).filePath(QStringLiteral("live_stacks.json")));
            if (localCopy.open(QIODevice::WriteOnly | QIODevice::Truncate)) localCopy.write(batch.stacksRaw);
        }
        const LiveAllocProfile prof = parseLiveStacksJson(batch.stacksRaw);
        if (prof.valid) {
            m_lastStacksMtime = batch.stacksMtime;
            m_lastStacksSize = batch.stacksSize;
            emit liveStacksRawReady(prof);
        }
    }

    // 4. 消费 status.json
    if (!batch.statusRaw.isEmpty()) {
        const QJsonObject st = QJsonDocument::fromJson(stripUtf8Bom(batch.statusRaw)).object();
        if (!st.isEmpty()) {
            const QString state = st.value(QStringLiteral("state")).toString();
            const QString detail = st.value(QStringLiteral("detail")).toString();
            const QString eng = st.value(QStringLiteral("stack_engine")).toString(QStringLiteral("none"));
            const QString engMsg = st.value(QStringLiteral("stack_engine_msg")).toString();
            const QString img = st.value(QStringLiteral("image_path")).toString();
            if (!img.isEmpty()) m_activeProcessPath = img;
            const quint32 p = static_cast<quint32>(st.value(QStringLiteral("pid")).toDouble());
            if (p > 0) m_activePid = p;
            m_activeStackEngine = eng;
            const QString hOs = st.value(QStringLiteral("host_os")).toString();
            const double hRam = st.value(QStringLiteral("host_ram_gb")).toDouble();
            const int hCores = st.value(QStringLiteral("host_cpu_cores")).toInt();
            if (!hOs.isEmpty() || hRam > 0.0 || hCores > 0) {
                QStringList parts;
                if (!hOs.isEmpty()) parts.append(hOs);
                if (hRam > 0.0) parts.append(QStringLiteral("%1 GB RAM").arg(hRam, 0, 'f', 1));
                if (hCores > 0) parts.append(QStringLiteral("%1 核 CPU").arg(hCores));
                m_hostSystemSummary = parts.join(QStringLiteral(" · "));
            }

            const QString key = state + QLatin1Char('|') + detail + QLatin1Char('|') + eng + QLatin1Char('|') + engMsg;
            if (key != m_lastStatusKey) {
                m_lastStatusKey = key;
                emit statusChanged(state, detail, eng, engMsg);
            }
            if (m_running && st.value(QStringLiteral("stopped")).toBool()) {
                m_running = false;
                m_pollTimer->stop();
                LocalNative::setPreventSleep(false);
                archiveRemoteArtifacts();
                if (!m_stopEmitted) {
                    m_stopEmitted = true;
                    emit monitoringStopped(st.value(QStringLiteral("stop_reason")).toString(QStringLiteral("远端探针已结束")));
                }
            }
        }
    }
}

void MemAgentClient::archiveRemoteArtifacts()
{
    if (m_agentWorkDir.isEmpty() || m_runDir.isEmpty()) return;
    if (QDir::cleanPath(m_agentWorkDir).compare(QDir::cleanPath(m_runDir), Qt::CaseInsensitive) == 0) return;

    QDir().mkpath(m_runDir);
    static const char *kFiles[] = {
        "samples.csv",
        "layer1.jsonl",
        "live_stacks.json",
        "status.json"
    };
    int copied = 0;
    for (const char *name : kFiles) {
        const QString fn = QString::fromLatin1(name);
        const QString srcPath = QDir(m_agentWorkDir).filePath(fn);
        const QFileInfo sfi(srcPath);
        if (!sfi.isFile() || sfi.size() <= 0) continue;

        const QString dstPath = QDir(m_runDir).filePath(fn);
        const QFileInfo dfi(dstPath);
        if (dfi.isFile() && dfi.size() == sfi.size() && dfi.lastModified() >= sfi.lastModified()) {
            continue;
        }

        QFile src(srcPath);
        if (!src.open(QIODevice::ReadOnly)) continue;
        const QString tmpPath = dstPath + QStringLiteral(".partial");
        QFile dst(tmpPath);
        if (!dst.open(QIODevice::WriteOnly | QIODevice::Truncate)) continue;

        bool ok = true;
        char buf[65536];
        while (!src.atEnd()) {
            const qint64 n = src.read(buf, sizeof(buf));
            if (n < 0) { ok = false; break; }
            if (n > 0 && dst.write(buf, n) != n) { ok = false; break; }
        }
        dst.close();
        src.close();
        if (ok) {
            QFile::remove(dstPath);
            if (QFile::rename(tmpPath, dstPath)) {
                ++copied;
            } else {
                QFile::remove(tmpPath);
            }
        } else {
            QFile::remove(tmpPath);
        }
    }
    if (copied > 0) {
        emit logMessage(QStringLiteral("已将远端原始取证文件（%1 项）归档至本地会话目录。").arg(copied));
    }
}

void MemAgentClient::runRemoteControl(const QString &operation, const QJsonObject &extra,
                                      const std::function<void(bool, const QJsonObject &, const QString &)> &done)
{
    const QString powershell = qEnvironmentVariable("SystemRoot", QStringLiteral("C:\\Windows"))
        + QStringLiteral("\\System32\\WindowsPowerShell\\v1.0\\powershell.exe");
    QFile res(QStringLiteral(":/memmon-remote.ps1"));
    if (!res.open(QIODevice::ReadOnly)) {
        if (done) done(false, {}, QStringLiteral("缺少内置远端控制脚本资源 :/memmon-remote.ps1。"));
        return;
    }

    auto tempDir = std::make_shared<QTemporaryDir>(QDir::tempPath() + QStringLiteral("/rrs-memagent-XXXXXX"));
    if (!tempDir->isValid()) {
        if (done) done(false, {}, QStringLiteral("无法创建本地临时控制目录。"));
        return;
    }
    const QString scriptPath = tempDir->filePath(QStringLiteral("memmon-remote.ps1"));
    QByteArray scriptBytes = res.readAll();
    if (!scriptBytes.startsWith(QByteArray::fromHex("efbbbf"))) scriptBytes.prepend(QByteArray::fromHex("efbbbf"));
    QFile sf(scriptPath);
    if (!sf.open(QIODevice::WriteOnly | QIODevice::Truncate) || sf.write(scriptBytes) != scriptBytes.size()) {
        if (done) done(false, {}, QStringLiteral("无法写入临时远端控制脚本。"));
        return;
    }
    sf.close();

    QJsonObject req = extra;
    req.insert(QStringLiteral("operation"), operation);
    req.insert(QStringLiteral("server"), m_config.server);
    req.insert(QStringLiteral("share_path"), m_config.sharePath);
    req.insert(QStringLiteral("username"), m_config.username);
    req.insert(QStringLiteral("password"), m_config.password);
    const QByteArray payload = QJsonDocument(req).toJson(QJsonDocument::Compact);

    auto *proc = new QProcess(this);
    m_remoteControlProcs.append(proc);
    proc->setProcessChannelMode(QProcess::SeparateChannels);
#ifdef Q_OS_WIN
    proc->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#endif
    auto stdoutBuf = std::make_shared<QByteArray>();
    auto stderrBuf = std::make_shared<QByteArray>();

    connect(proc, &QProcess::started, this, [proc, payload]() {
        proc->write(payload);
        proc->closeWriteChannel();
    });
    connect(proc, &QProcess::readyReadStandardOutput, this, [proc, stdoutBuf]() {
        stdoutBuf->append(proc->readAllStandardOutput());
    });
    connect(proc, &QProcess::readyReadStandardError, this, [proc, stderrBuf]() {
        stderrBuf->append(proc->readAllStandardError());
    });
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc, tempDir, stdoutBuf, stderrBuf, done](int, QProcess::ExitStatus) {
                m_remoteControlProcs.removeAll(proc);
                stdoutBuf->append(proc->readAllStandardOutput());
                stderrBuf->append(proc->readAllStandardError());
                QJsonObject finalResult;
                for (const QByteArray &line : stdoutBuf->split('\n')) {
                    const QByteArray trimmed = stripUtf8Bom(line).trimmed();
                    if (!trimmed.startsWith('{')) continue;
                    const QJsonObject obj = QJsonDocument::fromJson(trimmed).object();
                    if (obj.value(QStringLiteral("type")).toString() == QStringLiteral("result")) finalResult = obj;
                }
                if (finalResult.isEmpty()) {
                    const QString errTxt = QString::fromUtf8(*stderrBuf).trimmed();
                    if (done) done(false, {}, errTxt.isEmpty() ? QStringLiteral("远端控制进程异常退出，未返回结果。") : errTxt);
                } else {
                    const bool ok = finalResult.value(QStringLiteral("success")).toBool();
                    const QString msg = finalResult.value(QStringLiteral("message")).toString();
                    if (done) done(ok, finalResult, ok ? QString() : msg);
                }
                proc->deleteLater();
            });

    proc->start(powershell, {
        QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
        QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
        QStringLiteral("-File"), QDir::toNativeSeparators(scriptPath)
    });
}

} // namespace MemMon
