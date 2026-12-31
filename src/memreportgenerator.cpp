#pragma execution_character_set("utf-8")
#include "memreportgenerator.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcess>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <lm.h>
#endif

namespace MemMon {

namespace {

QString localComputerName()
{
#ifdef Q_OS_WIN
    wchar_t buf[256]{};
    DWORD sz = DWORD(std::size(buf));
    if (GetComputerNameExW(ComputerNameDnsHostname, buf, &sz) && sz > 0) {
        return QString::fromWCharArray(buf, int(sz));
    }
    sz = DWORD(std::size(buf));
    if (GetComputerNameW(buf, &sz) && sz > 0) {
        return QString::fromWCharArray(buf, int(sz));
    }
#endif
    return qEnvironmentVariable("COMPUTERNAME");
}

QString localHostSystemFallback()
{
#ifdef Q_OS_WIN
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    double ramGB = 0.0;
    if (GlobalMemoryStatusEx(&ms)) {
        ramGB = double(ms.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0);
    }
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    QStringList parts;
    if (ramGB > 0.0) parts.append(QStringLiteral("%1 GB RAM").arg(ramGB, 0, 'f', 1));
    if (si.dwNumberOfProcessors > 0) parts.append(QStringLiteral("%1 核 CPU").arg(si.dwNumberOfProcessors));
    return parts.join(QStringLiteral(" · "));
#else
    return {};
#endif
}

QString jsonEscapeJs(const QString &s)
{
    QString out;
    out.reserve(s.size() + 8);
    for (QChar ch : s) {
        switch (ch.unicode()) {
        case '\\': out += QStringLiteral("\\\\"); break;
        case '"': out += QStringLiteral("\\\""); break;
        case '\r': out += QStringLiteral("\\r"); break;
        case '\n': out += QStringLiteral("\\n"); break;
        case '<': out += QStringLiteral("\\u003C"); break;
        case '>': out += QStringLiteral("\\u003E"); break;
        default: out += ch; break;
        }
    }
    return out;
}

QVector<ShareMapping> enumerateNonAdminShares(const QString &server)
{
    QVector<ShareMapping> out;
#ifdef Q_OS_WIN
    using FnNetShareEnum = NET_API_STATUS (NET_API_FUNCTION *)(LPWSTR, DWORD, LPBYTE *, DWORD, LPDWORD, LPDWORD, LPDWORD);
    using FnNetApiBufferFree = NET_API_STATUS (NET_API_FUNCTION *)(LPVOID);
    HMODULE hNet = LoadLibraryW(L"Netapi32.dll");
    if (!hNet) return out;
    auto pEnum = reinterpret_cast<FnNetShareEnum>(GetProcAddress(hNet, "NetShareEnum"));
    auto pFree = reinterpret_cast<FnNetApiBufferFree>(GetProcAddress(hNet, "NetApiBufferFree"));
    if (pEnum && pFree) {
        std::wstring srvW;
        LPWSTR srvPtr = nullptr;
        if (!server.trimmed().isEmpty()) {
            QString s = server.trimmed();
            if (!s.startsWith(QStringLiteral("\\\\"))) s.prepend(QStringLiteral("\\\\"));
            srvW = s.toStdWString();
            srvPtr = &srvW[0];
        }
        LPBYTE rawBuf = nullptr;
        DWORD entriesRead = 0, totalEntries = 0, resume = 0;
        const NET_API_STATUS st = pEnum(srvPtr, 2, &rawBuf, MAX_PREFERRED_LENGTH, &entriesRead, &totalEntries, &resume);
        if ((st == NERR_Success || st == ERROR_MORE_DATA) && rawBuf) {
            const auto *infos = reinterpret_cast<const SHARE_INFO_2 *>(rawBuf);
            for (DWORD i = 0; i < entriesRead; ++i) {
                if (!infos[i].shi2_netname || !infos[i].shi2_path) continue;
                // 跳过管理共享/特殊共享（C$, D$, ADMIN$, IPC$, 打印机等）
                if ((infos[i].shi2_type & STYPE_SPECIAL) != 0) continue;
                if ((infos[i].shi2_type & 0x0FFFFFFFu) != STYPE_DISKTREE) continue;
                const QString name = QString::fromWCharArray(infos[i].shi2_netname).trimmed();
                const QString path = QString::fromWCharArray(infos[i].shi2_path).trimmed();
                if (name.isEmpty() || name.endsWith(QLatin1Char('$')) || path.isEmpty()) continue;
                out.append({name, path});
            }
            pFree(rawBuf);
        }
    }
    FreeLibrary(hNet);
#else
    Q_UNUSED(server);
#endif
    return out;
}

QString normalizeWinPath(QString p)
{
    p = p.trimmed();
    p.replace(QLatin1Char('/'), QLatin1Char('\\'));
    while (p.size() > 3 && p.endsWith(QLatin1Char('\\'))) p.chop(1);
    return p;
}

// 纯 UTF-8 字节流直写器，彻底规避 Qt5 QTextStream::operator<<(const char*) 的 Latin-1 双编码乱码问题。
struct Utf8StreamWriter
{
    QFile &file;
    Utf8StreamWriter &operator<<(const char *utf8)
    {
        if (utf8) file.write(utf8, qint64(std::strlen(utf8)));
        return *this;
    }
    Utf8StreamWriter &operator<<(const QString &s)
    {
        file.write(s.toUtf8());
        return *this;
    }
    Utf8StreamWriter &operator<<(const QByteArray &b)
    {
        file.write(b);
        return *this;
    }
    Utf8StreamWriter &operator<<(int v) { return *this << QByteArray::number(v); }
    Utf8StreamWriter &operator<<(quint32 v) { return *this << QByteArray::number(v); }
    Utf8StreamWriter &operator<<(qint64 v) { return *this << QByteArray::number(v); }
    Utf8StreamWriter &operator<<(quint64 v) { return *this << QByteArray::number(v); }
    void flush() { file.flush(); }
};

QString esc(const QString &s)
{
    QString out;
    out.reserve(s.size() + 16);
    for (QChar ch : s) {
        switch (ch.unicode()) {
        case '&': out += QStringLiteral("&amp;"); break;
        case '<': out += QStringLiteral("&lt;"); break;
        case '>': out += QStringLiteral("&gt;"); break;
        case '"': out += QStringLiteral("&quot;"); break;
        case '\'': out += QStringLiteral("&#39;"); break;
        default: out += ch; break;
        }
    }
    return out;
}

QString fmtDbl(double v, int prec = 2) { return QString::number(v, 'f', prec); }
QString fmtSigned(double v, int prec = 2)
{
    return (v > 0.0 ? QStringLiteral("+") : QString()) + QString::number(v, 'f', prec);
}

// 自适应 Y 轴缩放矢量 SVG 双趋势图：让 2883->2987 MB 这种高基线爬坡一目了然！
QString buildAdaptiveSvgCharts(const QVector<MemSample> &samples,
                               const QVector<MemTimelineMarker> &markers,
                               int hostCpuCores = 0)
{
    if (samples.size() < 2) {
        return QStringLiteral("<p style='color:#64748B;'>样本数不足 2 条，暂无法绘制趋势图。</p>");
    }

    QVector<MemSample> pts;
    const int step = std::max(1, samples.size() / 400);
    for (int i = 0; i < samples.size(); i += step) pts.append(samples[i]);
    if (pts.last().idx != samples.last().idx) pts.append(samples.last());

    const double tMin = pts.first().elapsedSec;
    const double tMax = std::max(tMin + 1.0, pts.last().elapsedSec);

    double privMin = pts.first().privateMB, privMax = pts.first().privateMB;
    double wsMin = pts.first().wsMB, wsMax = pts.first().wsMB;
    double maxRes = 10.0;
    bool hasCpu = false;
    double cpuMax = 0.0;
    bool hasGpu = false;
    double gpuDedMax = 0.0, gpuShrMax = 0.0;
    for (const auto &s : pts) {
        privMin = std::min(privMin, s.privateMB);
        privMax = std::max(privMax, s.privateMB);
        wsMin = std::min(wsMin, s.wsMB);
        wsMax = std::max(wsMax, s.wsMB);
        if (s.handles > 0) maxRes = std::max(maxRes, double(s.handles));
        if (s.gdi > 0) maxRes = std::max(maxRes, double(s.gdi));
        if (s.user > 0) maxRes = std::max(maxRes, double(s.user));
        if (s.threads > 0) maxRes = std::max(maxRes, double(s.threads));
        const double nc = normalizeCpuPercent(s.cpuPercent, hostCpuCores);
        if (nc >= 0.0) {
            hasCpu = true;
            cpuMax = std::max(cpuMax, nc);
        }
        if (s.gpuDedicatedMB > 0.0 || s.gpuSharedMB > 0.0) {
            hasGpu = true;
            if (s.gpuDedicatedMB > 0.0) gpuDedMax = std::max(gpuDedMax, s.gpuDedicatedMB);
            if (s.gpuSharedMB > 0.0) gpuShrMax = std::max(gpuShrMax, s.gpuSharedMB);
        }
    }

    const double cpuAxisMax = hasCpu
        ? (hostCpuCores > 0
               ? std::clamp(std::ceil(std::max(10.0, cpuMax * 1.15) / 10.0) * 10.0, 20.0, 100.0)
               : std::max(20.0, std::ceil(cpuMax * 1.15 / 10.0) * 10.0))
        : 100.0;

    // 自适应 Private 轴范围（上下留 12% 边距，最小跨度 4 MB）
    const double pSpan = std::max(4.0, privMax - privMin);
    const double pLo = std::max(0.0, privMin - pSpan * 0.12);
    const double pHi = privMax + pSpan * 0.12;

    const double wSpan = std::max(4.0, wsMax - wsMin);
    const double wLo = std::max(0.0, wsMin - wSpan * 0.12);
    const double wHi = wsMax + wSpan * 0.12;

    maxRes *= 1.15;

    const int W = 940, H1 = 230, H2 = 160, H3 = 155;
    const int padL = 74, padR = 74, padT = 28, padB = 28;
    const int plotW = W - padL - padR;
    const double gpuMax = hasGpu ? std::max(10.0, std::max(gpuDedMax, gpuShrMax) * 1.15) : 10.0;

    auto mapX = [&](double t) { return padL + (t - tMin) / (tMax - tMin) * plotW; };
    auto mapY = [&](double v, double lo, double hi, int H) {
        const double r = (v - lo) / std::max(1e-6, hi - lo);
        return padT + (1.0 - std::clamp(r, 0.0, 1.0)) * (H - padT - padB);
    };

    auto buildPoly = [&](std::function<double(const MemSample &)> getter, double lo, double hi, int H) {
        QString d;
        for (const auto &s : pts) {
            const double val = getter(s);
            if (val < 0.0) continue;
            d += QStringLiteral("%1,%2 ").arg(mapX(s.elapsedSec), 0, 'f', 1).arg(mapY(val, lo, hi, H), 0, 'f', 1);
        }
        return d.trimmed();
    };

    QString svg = QStringLiteral("<div class='chart-stage' id='rrsChartStage'>"
                                 "<div style='display:flex;align-items:center;justify-content:space-between;margin-bottom:6px;font-size:12.5px;color:#475569;'>"
                                 "<span>鼠标在任意图表上滑动可同步联动查看精确数值与事件标记</span>"
                                 "<label style='cursor:pointer;user-select:none;font-weight:600;color:#1E293B;'><input type='checkbox' id='rrsZeroBaseToggle' style='vertical-align:middle;margin-right:4px;'>Y 轴从 0 起算</label>"
                                 "</div>");
    // Chart 1: 自适应双 Y 轴（左轴 Private 红，右轴 WS 蓝）
    svg += QStringLiteral("<svg class='rrs-chart' data-chart='mem' viewBox='0 0 %1 %2' style='width:100%;max-width:%1px;background:#fff;border:1px solid #E2E8F0;border-radius:6px;margin-bottom:10px;cursor:crosshair;'>").arg(W).arg(H1);
    for (int g = 0; g <= 4; ++g) {
        const double y = padT + (H1 - padT - padB) * g / 4.0;
        const double pv = pHi - (pHi - pLo) * g / 4.0;
        const double wv = wHi - (wHi - wLo) * g / 4.0;
        svg += QStringLiteral("<line x1='%1' y1='%2' x2='%3' y2='%2' stroke='#F1F5F9' stroke-width='1'/>")
                   .arg(padL).arg(y, 0, 'f', 1).arg(W - padR);
        svg += QStringLiteral("<text class='rrs-tick-p' data-g='%4' x='%1' y='%2' font-size='10.5' fill='#DC2626' text-anchor='end'>%3M</text>")
                   .arg(padL - 6).arg(y + 4, 0, 'f', 1).arg(pv, 0, 'f', 1).arg(g);
        svg += QStringLiteral("<text class='rrs-tick-w' data-g='%4' x='%1' y='%2' font-size='10.5' fill='#2563EB' text-anchor='start'>%3M</text>")
                   .arg(W - padR + 6).arg(y + 4, 0, 'f', 1).arg(wv, 0, 'f', 1).arg(g);
    }
    for (const auto &m : markers) {
        if (m.elapsedSec < tMin || m.elapsedSec > tMax) continue;
        const double mx = mapX(m.elapsedSec);
        svg += QStringLiteral("<line x1='%1' y1='%2' x2='%1' y2='%3' stroke='#F59E0B' stroke-dasharray='4,3' stroke-width='1.2'/>")
                   .arg(mx, 0, 'f', 1).arg(padT).arg(H1 - padB);
    }
    svg += QStringLiteral("<polyline id='rrsPolyPriv' fill='none' stroke='#DC2626' stroke-width='2.2' points='%1'/>")
               .arg(buildPoly([](const MemSample &s) { return s.privateMB; }, pLo, pHi, H1));
    svg += QStringLiteral("<polyline id='rrsPolyWs' fill='none' stroke='#2563EB' stroke-width='1.5' stroke-opacity='0.8' points='%1'/>")
               .arg(buildPoly([](const MemSample &s) { return s.wsMB; }, wLo, wHi, H1));
    svg += QStringLiteral("<text x='%1' y='16' font-size='11.5' font-weight='600' fill='#DC2626'>■ 私有内存 Private（左轴自适应：%2 ~ %3 MB）</text>")
               .arg(padL).arg(privMin, 0, 'f', 1).arg(privMax, 0, 'f', 1);
    svg += QStringLiteral("<text x='%1' y='16' font-size='11.5' fill='#2563EB' text-anchor='end'>■ 物理内存 WS（右轴：%2 ~ %3 MB）</text>")
               .arg(W - padR).arg(wsMin, 0, 'f', 1).arg(wsMax, 0, 'f', 1);
    svg += QStringLiteral("<text x='%1' y='%2' font-size='10.5' fill='#64748B'>%3</text>")
               .arg(padL).arg(H1 - 7).arg(esc(pts.first().timestampText));
    svg += QStringLiteral("<text x='%1' y='%2' font-size='10.5' fill='#64748B' text-anchor='end'>%3</text>")
               .arg(W - padR).arg(H1 - 7).arg(esc(pts.last().timestampText));
    svg += QStringLiteral("<line class='rrs-vline' x1='0' y1='%1' x2='0' y2='%2' stroke='#475569' stroke-dasharray='3,3' stroke-width='1.1' visibility='hidden'/>")
               .arg(padT).arg(H1 - padB);
    svg += QStringLiteral("<circle class='rrs-dot-priv' cx='0' cy='0' r='4' fill='#DC2626' stroke='#fff' stroke-width='1.5' visibility='hidden'/>");
    svg += QStringLiteral("<circle class='rrs-dot-ws' cx='0' cy='0' r='3.5' fill='#2563EB' stroke='#fff' stroke-width='1.5' visibility='hidden'/>");
    svg += QStringLiteral("</svg>");

    // Chart 2: Handles / GDI / USER / Threads
    svg += QStringLiteral("<svg class='rrs-chart' data-chart='res' viewBox='0 0 %1 %2' style='width:100%;max-width:%1px;background:#fff;border:1px solid #E2E8F0;border-radius:6px;cursor:crosshair;%3'>")
               .arg(W).arg(H2).arg(hasGpu ? QStringLiteral("margin-bottom:10px;") : QString());
    for (int g = 0; g <= 3; ++g) {
        const double y = padT + (H2 - padT - padB) * g / 3.0;
        const double v = maxRes * (1.0 - g / 3.0);
        svg += QStringLiteral("<line x1='%1' y1='%2' x2='%3' y2='%2' stroke='#F1F5F9' stroke-width='1'/>")
                   .arg(padL).arg(y, 0, 'f', 1).arg(W - padR);
        svg += QStringLiteral("<text x='%1' y='%2' font-size='10.5' fill='#64748B' text-anchor='end'>%3</text>")
                   .arg(padL - 6).arg(y + 4, 0, 'f', 1).arg(v, 0, 'f', 0);
        if (hasCpu) {
            const double cv = cpuAxisMax * (1.0 - g / 3.0);
            svg += QStringLiteral("<text x='%1' y='%2' font-size='10.5' fill='#E11D48' text-anchor='start'>%3%</text>")
                       .arg(W - padR + 6).arg(y + 4, 0, 'f', 1).arg(cv, 0, 'f', 0);
        }
    }
    svg += QStringLiteral("<polyline fill='none' stroke='#16A34A' stroke-width='1.8' points='%1'/>")
               .arg(buildPoly([](const MemSample &s) { return double(s.handles); }, 0.0, maxRes, H2));
    svg += QStringLiteral("<polyline fill='none' stroke='#9333EA' stroke-width='1.6' points='%1'/>")
               .arg(buildPoly([](const MemSample &s) { return double(s.gdi); }, 0.0, maxRes, H2));
    svg += QStringLiteral("<polyline fill='none' stroke='#0891B2' stroke-width='1.6' points='%1'/>")
               .arg(buildPoly([](const MemSample &s) { return double(s.user); }, 0.0, maxRes, H2));
    svg += QStringLiteral("<polyline fill='none' stroke='#EA580C' stroke-width='1.6' points='%1'/>")
               .arg(buildPoly([](const MemSample &s) { return double(s.threads); }, 0.0, maxRes, H2));
    if (hasCpu) {
        svg += QStringLiteral("<polyline fill='none' stroke='#E11D48' stroke-width='1.7' stroke-dasharray='5,2' points='%1'/>")
                   .arg(buildPoly([hostCpuCores](const MemSample &s) { return normalizeCpuPercent(s.cpuPercent, hostCpuCores); }, 0.0, cpuAxisMax, H2));
    }
    svg += QStringLiteral("<text x='%1' y='16' font-size='11' fill='#16A34A'>■ 句柄数</text>").arg(padL);
    svg += QStringLiteral("<text x='%1' y='16' font-size='11' fill='#9333EA'>■ GDI 对象</text>").arg(padL + 85);
    svg += QStringLiteral("<text x='%1' y='16' font-size='11' fill='#0891B2'>■ USER 对象</text>").arg(padL + 175);
    svg += QStringLiteral("<text x='%1' y='16' font-size='11' fill='#EA580C'>■ 线程数</text>").arg(padL + 275);
    if (hasCpu) {
        svg += QStringLiteral("<text x='%1' y='16' font-size='11' font-weight='600' fill='#E11D48' text-anchor='end'>■ CPU 占用（右轴%2，峰值 %3%）</text>")
                   .arg(W - padR)
                   .arg(hostCpuCores > 0 ? QStringLiteral(" · 整机%") : QStringLiteral(" · 单核%"))
                   .arg(cpuMax, 0, 'f', 1);
    }
    svg += QStringLiteral("<line class='rrs-vline' x1='0' y1='%1' x2='0' y2='%2' stroke='#475569' stroke-dasharray='3,3' stroke-width='1.1' visibility='hidden'/>")
               .arg(padT).arg(H2 - padB);
    svg += QStringLiteral("<circle class='rrs-dot-res' cx='0' cy='0' r='3.5' fill='#16A34A' stroke='#fff' stroke-width='1.5' visibility='hidden'/>");
    if (hasCpu) {
        svg += QStringLiteral("<circle class='rrs-dot-cpu' cx='0' cy='0' r='3.5' fill='#E11D48' stroke='#fff' stroke-width='1.5' visibility='hidden'/>");
    }
    svg += QStringLiteral("</svg>");

    // Chart 3 (按需显示): GPU 专用显存 / 共享显存趋势（核显机台重点看共享显存！）
    if (hasGpu) {
        svg += QStringLiteral("<svg class='rrs-chart' data-chart='gpu' viewBox='0 0 %1 %2' style='width:100%;max-width:%1px;background:#fff;border:1px solid #E2E8F0;border-radius:6px;cursor:crosshair;'>").arg(W).arg(H3);
        for (int g = 0; g <= 3; ++g) {
            const double y = padT + (H3 - padT - padB) * g / 3.0;
            const double v = gpuMax * (1.0 - g / 3.0);
            svg += QStringLiteral("<line x1='%1' y1='%2' x2='%3' y2='%2' stroke='#F1F5F9' stroke-width='1'/>")
                       .arg(padL).arg(y, 0, 'f', 1).arg(W - padR);
            svg += QStringLiteral("<text x='%1' y='%2' font-size='10.5' fill='#64748B' text-anchor='end'>%3M</text>")
                       .arg(padL - 6).arg(y + 4, 0, 'f', 1).arg(v, 0, 'f', 1);
        }
        for (const auto &m : markers) {
            if (m.elapsedSec < tMin || m.elapsedSec > tMax) continue;
            const double mx = mapX(m.elapsedSec);
            svg += QStringLiteral("<line x1='%1' y1='%2' x2='%1' y2='%3' stroke='#F59E0B' stroke-dasharray='4,3' stroke-width='1.1'/>")
                       .arg(mx, 0, 'f', 1).arg(padT).arg(H3 - padB);
        }
        svg += QStringLiteral("<polyline fill='none' stroke='#2563EB' stroke-width='1.8' points='%1'/>")
                   .arg(buildPoly([](const MemSample &s) { return s.gpuDedicatedMB; }, 0.0, gpuMax, H3));
        svg += QStringLiteral("<polyline fill='none' stroke='#9333EA' stroke-width='1.9' points='%1'/>")
                   .arg(buildPoly([](const MemSample &s) { return s.gpuSharedMB; }, 0.0, gpuMax, H3));
        svg += QStringLiteral("<text x='%1' y='16' font-size='11' font-weight='600' fill='#2563EB'>■ GPU 专用显存（峰值 %2 MB）</text>")
                   .arg(padL).arg(gpuDedMax, 0, 'f', 1);
        svg += QStringLiteral("<text x='%1' y='16' font-size='11' font-weight='600' fill='#9333EA'>■ GPU 共享显存（峰值 %2 MB）</text>")
                   .arg(padL + 215).arg(gpuShrMax, 0, 'f', 1);
        svg += QStringLiteral("<text x='%1' y='%2' font-size='10.5' fill='#64748B'>%3</text>")
                   .arg(padL).arg(H3 - 7).arg(esc(pts.first().timestampText));
        svg += QStringLiteral("<text x='%1' y='%2' font-size='10.5' fill='#64748B' text-anchor='end'>%3</text>")
                   .arg(W - padR).arg(H3 - 7).arg(esc(pts.last().timestampText));
        svg += QStringLiteral("<line class='rrs-vline' x1='0' y1='%1' x2='0' y2='%2' stroke='#475569' stroke-dasharray='3,3' stroke-width='1.1' visibility='hidden'/>")
                   .arg(padT).arg(H3 - padB);
        svg += QStringLiteral("<circle class='rrs-dot-gpu' cx='0' cy='0' r='3.5' fill='#9333EA' stroke='#fff' stroke-width='1.5' visibility='hidden'/>");
        svg += QStringLiteral("</svg>");
    }

    svg += QStringLiteral("<div class='chart-tip' id='rrsChartTip'></div></div>\n");

    if (!markers.isEmpty()) {
        svg += QStringLiteral("<div class='marker-strip'><b>监控期间事件时间轴（黄色竖虚线）：</b>");
        for (const auto &m : markers) {
            svg += QStringLiteral("<span class='marker-pill'>%1 · [%2] %3</span>")
                       .arg(esc(m.timeText), esc(m.kind), esc(m.label));
        }
        svg += QStringLiteral("</div>\n");
    }

    // 嵌入纯离线交互脚本与抽样点/事件数组（零外部依赖；禁用 JS 时仍完整保留静态 SVG 曲线）
    const double basePriv = pts.first().privateMB;
    QString jsonPts;
    jsonPts.reserve(pts.size() * 64);
    jsonPts += QLatin1Char('[');
    for (int i = 0; i < pts.size(); ++i) {
        const auto &s = pts[i];
        if (i > 0) jsonPts += QLatin1Char(',');
        const double xn = (s.elapsedSec - tMin) / (tMax - tMin);
        const double nc = normalizeCpuPercent(s.cpuPercent, hostCpuCores);
        jsonPts += QStringLiteral("[%1,\"%2\",%3,%4,%5,%6,%7,%8,%9,%10,%11,%12]")
                       .arg(xn, 0, 'f', 5)
                       .arg(jsonEscapeJs(s.timestampText))
                       .arg(s.privateMB, 0, 'f', 2)
                       .arg(s.wsMB, 0, 'f', 2)
                       .arg(s.handles)
                       .arg(s.threads)
                       .arg(s.gdi)
                       .arg(s.user)
                       .arg(s.gpuDedicatedMB, 0, 'f', 1)
                       .arg(s.gpuSharedMB, 0, 'f', 1)
                       .arg(s.privateMB - basePriv, 0, 'f', 2)
                       .arg(nc, 0, 'f', 1);
    }
    jsonPts += QLatin1Char(']');

    QString jsonMarkers = QStringLiteral("[");
    bool firstMk = true;
    for (const auto &m : markers) {
        if (m.elapsedSec < tMin || m.elapsedSec > tMax) continue;
        if (!firstMk) jsonMarkers += QLatin1Char(',');
        firstMk = false;
        const double xn = (m.elapsedSec - tMin) / (tMax - tMin);
        jsonMarkers += QStringLiteral("[%1,\"%2\",\"%3\",\"%4\"]")
                           .arg(xn, 0, 'f', 5)
                           .arg(jsonEscapeJs(m.timeText), jsonEscapeJs(m.kind), jsonEscapeJs(m.label));
    }
    jsonMarkers += QLatin1Char(']');

    const double zeroBothMax = std::max(10.0, std::max(privMax, wsMax) * 1.12);
    svg += QStringLiteral(
        "<script>(function(){\n"
        "var P=%1,MK=%2;\n"
        "var C={W:%3,pL:%4,pR:%5,pT:%6,pB:%7,H1:%8,H2:%9,H3:%10,pLo:%11,pHi:%12,wLo:%13,wHi:%14,zHi:%15,rMax:%16,gMax:%17,hasGpu:%18,cMax:%19,hasCpu:%20};\n"
        "var zeroBase=false;\n"
        "var stage=document.getElementById('rrsChartStage'),tip=document.getElementById('rrsChartTip');\n"
        "if(!stage||!tip||!P.length)return;\n"
        "var svgs=stage.querySelectorAll('svg.rrs-chart');\n"
        "function curRange(){return zeroBase?{pLo:0,pHi:C.zHi,wLo:0,wHi:C.zHi}:{pLo:C.pLo,pHi:C.pHi,wLo:C.wLo,wHi:C.wHi};}\n"
        "function mapY(v,lo,hi,H){var r=(v-lo)/Math.max(1e-6,hi-lo);if(r<0)r=0;if(r>1)r=1;return C.pT+(1-r)*(H-C.pT-C.pB);}\n"
        "function redrawMemAxes(){\n"
        "  var rg=curRange(),pp='',pw='';\n"
        "  for(var i=0;i<P.length;i++){var x=C.pL+P[i][0]*(C.W-C.pL-C.pR);pp+=x.toFixed(1)+','+mapY(P[i][2],rg.pLo,rg.pHi,C.H1).toFixed(1)+' ';pw+=x.toFixed(1)+','+mapY(P[i][3],rg.wLo,rg.wHi,C.H1).toFixed(1)+' ';}\n"
        "  var ep=document.getElementById('rrsPolyPriv'),ew=document.getElementById('rrsPolyWs');\n"
        "  if(ep)ep.setAttribute('points',pp.trim());if(ew)ew.setAttribute('points',pw.trim());\n"
        "  var tp=stage.querySelectorAll('.rrs-tick-p'),tw=stage.querySelectorAll('.rrs-tick-w');\n"
        "  for(var g=0;g<tp.length;g++){var gi=Number(tp[g].getAttribute('data-g'));tp[g].textContent=(rg.pHi-(rg.pHi-rg.pLo)*gi/4).toFixed(1)+'M';}\n"
        "  for(var g=0;g<tw.length;g++){var gi=Number(tw[g].getAttribute('data-g'));tw[g].textContent=(rg.wHi-(rg.wHi-rg.wLo)*gi/4).toFixed(1)+'M';}\n"
        "}\n"
        "var zb=document.getElementById('rrsZeroBaseToggle');\n"
        "if(zb){zb.addEventListener('change',function(){zeroBase=!!zb.checked;redrawMemAxes();});}\n"
        "function fmtI(v){return v>=0?String(v):'N/A';}\n"
        "function fmtS(v){return (v>=0?'+':'')+v.toFixed(2);}\n"
        "function escH(s){return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/\"/g,'&quot;');}\n"
        "function findIdx(xn){var lo=0,hi=P.length-1;while(lo<hi){var m=(lo+hi)>>1;if(P[m][0]<xn)lo=m+1;else hi=m;}if(lo>0&&Math.abs(P[lo-1][0]-xn)<Math.abs(P[lo][0]-xn))lo--;return lo;}\n"
        "function hideAll(){tip.style.display='none';for(var i=0;i<svgs.length;i++){var ls=svgs[i].querySelectorAll('.rrs-vline,.rrs-dot-priv,.rrs-dot-ws,.rrs-dot-res,.rrs-dot-cpu,.rrs-dot-gpu');for(var j=0;j<ls.length;j++)ls[j].setAttribute('visibility','hidden');}}\n"
        "function showAt(idx,ev){\n"
        "  var d=P[idx],rg=curRange(),x=C.pL+d[0]*(C.W-C.pL-C.pR);\n"
        "  for(var i=0;i<svgs.length;i++){\n"
        "    var s=svgs[i],vl=s.querySelector('.rrs-vline');\n"
        "    if(vl){vl.setAttribute('x1',x.toFixed(1));vl.setAttribute('x2',x.toFixed(1));vl.setAttribute('visibility','visible');}\n"
        "    var dp=s.querySelector('.rrs-dot-priv'),dw=s.querySelector('.rrs-dot-ws'),dr=s.querySelector('.rrs-dot-res'),dc=s.querySelector('.rrs-dot-cpu'),dg=s.querySelector('.rrs-dot-gpu');\n"
        "    if(dp){dp.setAttribute('cx',x.toFixed(1));dp.setAttribute('cy',mapY(d[2],rg.pLo,rg.pHi,C.H1).toFixed(1));dp.setAttribute('visibility','visible');}\n"
        "    if(dw){dw.setAttribute('cx',x.toFixed(1));dw.setAttribute('cy',mapY(d[3],rg.wLo,rg.wHi,C.H1).toFixed(1));dw.setAttribute('visibility','visible');}\n"
        "    if(dr&&d[4]>=0){dr.setAttribute('cx',x.toFixed(1));dr.setAttribute('cy',mapY(d[4],0,C.rMax,C.H2).toFixed(1));dr.setAttribute('visibility','visible');}\n"
        "    if(dc&&d[11]>=0){dc.setAttribute('cx',x.toFixed(1));dc.setAttribute('cy',mapY(d[11],0,C.cMax,C.H2).toFixed(1));dc.setAttribute('visibility','visible');}\n"
        "    if(dg&&d[9]>=0){dg.setAttribute('cx',x.toFixed(1));dg.setAttribute('cy',mapY(d[9],0,C.gMax,C.H3).toFixed(1));dg.setAttribute('visibility','visible');}\n"
        "  }\n"
        "  var html='<div style=\"font-weight:700;margin-bottom:3px;color:#93C5FD;\">'+escH(d[1])+'</div>'\n"
        "    +'<div>私有内存 Private：<b>'+d[2].toFixed(2)+' MB</b>（相对起点 '+fmtS(d[10])+' MB）</div>'\n"
        "    +'<div>物理内存 WS：'+d[3].toFixed(2)+' MB</div>'\n"
        "    +'<div>句柄 / 线程 / GDI / USER：'+fmtI(d[4])+' / '+fmtI(d[5])+' / '+fmtI(d[6])+' / '+fmtI(d[7])+'</div>';\n"
        "  if(C.hasCpu){html+='<div>CPU 占用率：<b>'+(d[11]>=0?d[11].toFixed(1)+'%':'N/A')+'</b></div>';}\n"
        "  if(C.hasGpu){html+='<div>GPU 显存（专用 / 共享）：'+(d[8]>=0?d[8].toFixed(1):'N/A')+' / '+(d[9]>=0?d[9].toFixed(1)+' MB':'N/A')+'</div>';}\n"
        "  for(var k=0;k<MK.length;k++){if(Math.abs(MK[k][0]-d[0])<=0.02){html+='<div style=\"color:#FDE047;margin-top:2px;\">事件 ['+escH(MK[k][2])+']：'+escH(MK[k][3])+'（'+escH(MK[k][1])+'）</div>';break;}}\n"
        "  tip.innerHTML=html;tip.style.display='block';\n"
        "  var tx=ev.clientX+14,ty=ev.clientY+14;\n"
        "  if(tx+tip.offsetWidth>window.innerWidth-12)tx=ev.clientX-tip.offsetWidth-14;\n"
        "  if(ty+tip.offsetHeight>window.innerHeight-12)ty=ev.clientY-tip.offsetHeight-14;\n"
        "  tip.style.left=Math.max(8,tx)+'px';tip.style.top=Math.max(8,ty)+'px';\n"
        "}\n"
        "for(var i=0;i<svgs.length;i++){\n"
        "  svgs[i].addEventListener('mousemove',function(ev){\n"
        "    var r=this.getBoundingClientRect();if(r.width<=0)return;\n"
        "    var vx=(ev.clientX-r.left)/r.width*C.W;\n"
        "    var xn=(vx-C.pL)/(C.W-C.pL-C.pR);if(xn<0)xn=0;if(xn>1)xn=1;\n"
        "    showAt(findIdx(xn),ev);\n"
        "  });\n"
        "  svgs[i].addEventListener('mouseleave',hideAll);\n"
        "}\n"
        "})();</script>\n")
        .arg(jsonPts, jsonMarkers)
        .arg(W).arg(padL).arg(padR).arg(padT).arg(padB)
        .arg(H1).arg(H2).arg(H3)
        .arg(pLo, 0, 'f', 3).arg(pHi, 0, 'f', 3)
        .arg(wLo, 0, 'f', 3).arg(wHi, 0, 'f', 3)
        .arg(zeroBothMax, 0, 'f', 3)
        .arg(maxRes, 0, 'f', 2).arg(gpuMax, 0, 'f', 2)
        .arg(hasGpu ? QStringLiteral("true") : QStringLiteral("false"))
        .arg(cpuAxisMax, 0, 'f', 1)
        .arg(hasCpu ? QStringLiteral("true") : QStringLiteral("false"));
    return svg;
}

} // namespace

QString mapLocalPathToShareUnc(const QString &hostName,
                               const QString &localPath,
                               const QVector<ShareMapping> &shares)
{
    const QString host = hostName.trimmed();
    const QString normTarget = normalizeWinPath(localPath);
    if (host.isEmpty() || normTarget.isEmpty()) return {};
    if (normTarget.startsWith(QStringLiteral("\\\\"))) return normTarget;

    int bestLen = -1;
    QString bestUnc;
    for (const auto &sh : shares) {
        const QString sname = sh.shareName.trimmed();
        if (sname.isEmpty() || sname.endsWith(QLatin1Char('$'))) continue;
        const QString normRoot = normalizeWinPath(sh.localPath);
        if (normRoot.isEmpty()) continue;

        const bool exact = (normTarget.compare(normRoot, Qt::CaseInsensitive) == 0);
        const bool rootHasSlash = normRoot.endsWith(QLatin1Char('\\'));
        const QString prefix = rootHasSlash ? normRoot : (normRoot + QLatin1Char('\\'));
        const bool under = !exact && normTarget.startsWith(prefix, Qt::CaseInsensitive);
        if (!exact && !under) continue;

        if (normRoot.size() > bestLen) {
            bestLen = normRoot.size();
            const QString rel = exact ? QString() : normTarget.mid(prefix.size());
            bestUnc = rel.isEmpty()
                ? QStringLiteral("\\\\%1\\%2").arg(host, sname)
                : QStringLiteral("\\\\%1\\%2\\%3").arg(host, sname, rel);
        }
    }
    return bestUnc;
}

QString resolveTargetNetworkPath(const MemRunConfig &config)
{
    const QString rawPath = config.targetPath.trimmed();
    if (rawPath.startsWith(QStringLiteral("\\\\")) || rawPath.startsWith(QStringLiteral("//"))) {
        return normalizeWinPath(rawPath);
    }

    if (config.mode == TargetMode::Local) {
        const QString host = localComputerName();
        if (host.isEmpty() || rawPath.isEmpty()) return {};
        return mapLocalPathToShareUnc(host, rawPath, enumerateNonAdminShares({}));
    }

    const QString server = config.server.trimmed();
    if (!server.isEmpty() && !rawPath.isEmpty()) {
        const QString viaNet = mapLocalPathToShareUnc(server, rawPath, enumerateNonAdminShares(server));
        if (!viaNet.isEmpty()) return viaNet;
    }

    // 远端 NetShareEnum 不可达时，结合用户已配置的共享目录 sharePath 兜底拼出真实 UNC
    const QString shareDir = normalizeWinPath(config.sharePath);
    if (!shareDir.isEmpty()) {
        const QString fileName = !rawPath.isEmpty() ? QFileInfo(rawPath).fileName() : config.targetName.trimmed();
        const QString shareLeaf = QFileInfo(shareDir).fileName();
        const QString parentLeaf = !rawPath.isEmpty() ? QFileInfo(QFileInfo(rawPath).path()).fileName() : QString();
        if (!fileName.isEmpty() && (parentLeaf.isEmpty() || shareLeaf.compare(parentLeaf, Qt::CaseInsensitive) == 0)) {
            return shareDir + QLatin1Char('\\') + fileName;
        }
    }
    return {};
}

bool writeHtmlReport(const QString &outputHtmlPath, const ReportContext &ctx, QString *error)
{
    const QFileInfo outInfo(outputHtmlPath);
    QDir().mkpath(outInfo.absolutePath());
    const QString tmpPath = outputHtmlPath + QStringLiteral(".partial");

    QFile file(tmpPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (error) *error = QStringLiteral("无法写入报告临时文件：%1").arg(tmpPath);
        return false;
    }

    Utf8StreamWriter ts{file};
    const QString modeText = ctx.config.mode == TargetMode::Local
        ? QStringLiteral("本机直连（原生探针）")
        : (ctx.config.mode == TargetMode::RemoteShare ? QStringLiteral("远端共享便携探针") : QStringLiteral("远端计划任务探针"));
    const QString localHost = localComputerName();
    const QString hostDisplay = ctx.config.mode == TargetMode::Local
        ? (localHost.isEmpty() ? QStringLiteral("本机（当前电脑）") : QStringLiteral("本机（%1）").arg(localHost))
        : QStringLiteral("%1（%2）").arg(ctx.config.hostName, ctx.config.server);
    const QString networkUncPath = resolveTargetNetworkPath(ctx.config);
    const QString badgeCol = riskBadgeColorHex(ctx.verdict.level);
    const SegmentAnalysis *mainSeg = (ctx.verdict.mainSegmentIndex >= 0
        && ctx.verdict.mainSegmentIndex < ctx.verdict.segments.size())
        ? &ctx.verdict.segments[ctx.verdict.mainSegmentIndex] : nullptr;

    const bool isInterimReport = (ctx.reportKind.compare(QStringLiteral("Interim"), Qt::CaseInsensitive) == 0);
    ts << "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">\n"
       << "<title>" << (isInterimReport ? QStringLiteral("内存泄漏阶段报告 - ") : QStringLiteral("内存泄漏分析报告 - "))
       << esc(ctx.config.targetName) << "</title>\n"
       << "<style>\n"
       << "body{font-family:'Microsoft YaHei','Segoe UI',sans-serif;background:#F5F7FA;margin:0;padding:24px;color:#1F2937;font-size:14px;line-height:1.6}\n"
       << ".wrap{max-width:1060px;margin:0 auto;background:#fff;padding:28px 34px;border-radius:8px;box-shadow:0 2px 12px rgba(0,0,0,.06)}\n"
       << "h1{font-size:22px;margin:0 0 4px;color:#0F172A} .sub{color:#64748B;font-size:12.5px;margin-bottom:18px}\n"
       << "h2{font-size:15px;color:#1D4ED8;margin:24px 0 10px;padding-bottom:5px;border-bottom:2px solid #2563EB}\n"
       << "h3{font-size:14px;color:#0F172A;margin:14px 0 6px}\n"
       << ".hero{background:#F8FAFC;border-left:5px solid " << badgeCol << ";padding:16px 20px;border-radius:6px;margin:12px 0 18px}\n"
       << ".hero-title{font-size:20px;font-weight:700;color:" << badgeCol << ";margin:4px 0 6px}\n"
       << ".kpi-grid{display:flex;gap:12px;flex-wrap:wrap;margin:12px 0 16px}\n"
       << ".kpi{flex:1 1 170px;background:#F8FAFC;border:1px solid #E2E8F0;border-radius:6px;padding:10px 14px}\n"
       << ".kpi .k{font-size:12px;color:#64748B} .kpi .v{font-size:19px;font-weight:700;color:#0F172A;margin-top:4px}\n"
       << ".kpi[title], th[title], td[title]{cursor:help}\n"
       << "table{width:100%;border-collapse:collapse;font-size:13px;margin:8px 0 14px}\n"
       << "th,td{border:1px solid #E2E8F0;padding:6px 9px;text-align:left;vertical-align:top}\n"
       << "th{background:#F1F5F9;color:#1E293B;font-weight:600} td.num{text-align:right;font-variant-numeric:tabular-nums}\n"
       << ".badge{display:inline-block;padding:1px 7px;border-radius:10px;font-size:11.5px;font-weight:600;background:#E2E8F0;color:#1E293B;white-space:nowrap}\n"
       << ".badge-heap{background:#FEE2E2;color:#B91C1C} .badge-va{background:#EDE9FE;color:#6D28D9} .badge-com{background:#E0F2FE;color:#0369A1}\n"
       << ".badge-ok{background:#DCFCE7;color:#166534} .badge-warn{background:#FEF3C7;color:#B45309}\n"
       << ".ver-sub{display:block;font-size:11px;color:#64748B;font-weight:400;margin-top:2px}\n"
       << ".chart-stage{position:relative}\n"
       << ".chart-tip{position:fixed;display:none;pointer-events:none;z-index:999;background:rgba(15,23,42,.95);color:#F8FAFC;padding:8px 11px;border-radius:6px;font-size:12px;line-height:1.55;box-shadow:0 6px 18px rgba(0,0,0,.22);white-space:nowrap;font-variant-numeric:tabular-nums}\n"
       << ".marker-strip{margin-top:8px;padding:7px 10px;background:#FFFBEB;border:1px solid #FDE68A;border-radius:6px;font-size:12px;color:#92400E;line-height:1.8}\n"
       << ".marker-pill{display:inline-block;background:#FEF3C7;border:1px solid #FCD34D;border-radius:10px;padding:0 8px;margin:2px 4px 2px 0}\n"
       << ".top-bar{display:flex;align-items:flex-start;justify-content:space-between;gap:12px;flex-wrap:wrap}\n"
       << ".copy-btn{background:#2563EB;color:#fff;border:none;border-radius:6px;padding:6px 13px;font-size:12.5px;font-weight:600;cursor:pointer;white-space:nowrap}\n"
       << ".copy-btn:hover{background:#1D4ED8}\n"
       << ".filter-bar{display:flex;align-items:center;gap:10px;flex-wrap:wrap;margin:6px 0 8px;font-size:12.5px;color:#334155}\n"
       << ".filter-bar input[type='text']{padding:4px 9px;border:1px solid #CBD5E1;border-radius:5px;min-width:240px;font-size:12.5px}\n"
       << "details{margin:6px 0;border:1px solid #E2E8F0;border-radius:5px;padding:6px 10px;background:#FAFBFC}\n"
       << "summary{cursor:pointer;font-weight:600;color:#0F172A}\n"
       << "pre{background:#0F172A;color:#E2E8F0;padding:10px 12px;border-radius:4px;overflow-x:auto;font-family:Consolas,monospace;font-size:12px;line-height:1.5}\n"
       << ".owner{color:#FDE047;font-weight:700}\n"
       << "</style></head><body><div class=\"wrap\">\n";

    const QString toolVer = !ctx.toolVersion.trimmed().isEmpty()
        ? ctx.toolVersion.trimmed()
        : (QCoreApplication::applicationVersion().isEmpty() ? QStringLiteral("1.2.2") : QCoreApplication::applicationVersion());
    const double totalDurSec = ctx.samples.size() >= 2
        ? std::max(0.0, ctx.samples.last().elapsedSec - ctx.samples.first().elapsedSec)
        : 0.0;
    const QString monitorSpanText = ctx.samples.size() >= 2
        ? QStringLiteral("%1 ~ %2（共 %3%4）")
              .arg(ctx.samples.first().timestampText, ctx.samples.last().timestampText, formatDurationHms(totalDurSec),
                   (mainSeg && mainSeg->steadyHours > 0.0)
                       ? QStringLiteral("，有效稳态 %1").arg(formatDurationHms(mainSeg->steadyHours * 3600.0))
                       : QString())
        : (ctx.samples.size() == 1 ? ctx.samples.first().timestampText : QStringLiteral("—"));
    const QString hostHwText = !ctx.hostSystemSummary.trimmed().isEmpty()
        ? ctx.hostSystemSummary.trimmed()
        : (ctx.config.mode == TargetMode::Local ? localHostSystemFallback() : QString());
    const int hostCpuCores = parseHostCpuCoresFromSummary(hostHwText);
    const CpuUsageSummary cpuSum = summarizeCpuUsage(ctx.samples, hostCpuCores);

    // 预组装「一键复制核心结论」纯文本摘要
    QString mainExeVersionInfo = QStringLiteral("—");
    for (const auto &m : ctx.liveProfile.modules) {
        if (!ctx.config.targetName.isEmpty() && m.name.compare(ctx.config.targetName, Qt::CaseInsensitive) == 0) {
            const QString brief = formatModuleVersionBrief(m);
            if (!m.guidAge.isEmpty()) {
                mainExeVersionInfo = (brief == QStringLiteral("—"))
                    ? (QStringLiteral("RSDS ") + m.guidAge.left(12))
                    : QStringLiteral("%1（RSDS %2）").arg(brief, m.guidAge.left(12));
            } else {
                mainExeVersionInfo = brief;
            }
            break;
        }
    }

    QString summaryText;
    summaryText += QStringLiteral("%1%2（%3）\n")
                       .arg(isInterimReport ? QStringLiteral("【内存泄漏监控阶段报告（运行中）】") : QStringLiteral("【内存泄漏监控摘要】"),
                            ctx.config.targetName, hostDisplay);
    if (!networkUncPath.isEmpty()) summaryText += QStringLiteral("网络路径：%1\n").arg(networkUncPath);
    if (mainExeVersionInfo != QStringLiteral("—")) summaryText += QStringLiteral("主程序版本：%1\n").arg(mainExeVersionInfo);
    summaryText += QStringLiteral("监控时段：%1\n").arg(monitorSpanText);
    summaryText += QStringLiteral("风险结论：%1\n").arg(ctx.verdict.title);
    if (!ctx.samples.isEmpty()) {
        const double totalDelta = ctx.samples.last().privateMB - ctx.samples.first().privateMB;
        summaryText += QStringLiteral("私有内存：%1 MB（全程 %2 MB%3）\n")
                           .arg(fmtDbl(ctx.samples.last().privateMB), fmtSigned(totalDelta),
                                mainSeg ? QStringLiteral("，稳态增速 %1 MB/h").arg(fmtSigned(mainSeg->priv.slope)) : QString());
        if (cpuSum.valid) {
            summaryText += QStringLiteral("CPU 占用：当前 %1% · 均值 %2% · 峰值 %3%（%4）\n")
                               .arg(fmtDbl(cpuSum.current, 1), fmtDbl(cpuSum.avg, 1), fmtDbl(cpuSum.max, 1),
                                    cpuSum.normalized ? QStringLiteral("任务管理器整机口径") : QStringLiteral("单核 100% 口径"));
        }
    }
    if (ctx.liveProfile.valid && !ctx.liveProfile.topFunctions.isEmpty()) {
        const auto &top = ctx.liveProfile.topFunctions.first();
        QString loc;
        if (top.sourceLine > 0 && !top.sourceFile.isEmpty()) {
            loc = QStringLiteral(" (%1:%2)").arg(QFileInfo(top.sourceFile).fileName()).arg(top.sourceLine);
        } else if (top.callerSourceLine > 0 && !top.callerSourceFile.isEmpty()) {
            loc = QStringLiteral(" (调用方 %1:%2)").arg(QFileInfo(top.callerSourceFile).fileName()).arg(top.callerSourceLine);
        }
        summaryText += QStringLiteral("头号线索：%1!%2%3 [%4] 净增 %5（未释放 %6 块）\n")
                           .arg(top.module, top.function, loc, formatAllocKindZh(top.kind), formatSignedBytes(top.deltaBytes))
                           .arg(top.liveCount);
    }

    ts << "<div class=\"top-bar\"><div><h1>内存泄漏监控分析报告 — " << esc(ctx.config.targetName)
       << (isInterimReport ? QStringLiteral(" <span class=\"badge badge-warn\" style=\"vertical-align:middle;font-size:12px;\">阶段报告 · 监控运行中快照</span>") : QString())
       << "</h1>\n"
       << "<div class=\"sub\">生成时间：" << QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))
       << "　|　报告类型：" << (isInterimReport ? QStringLiteral("阶段快照（监控运行中）") : QStringLiteral("最终报告"))
       << "　|　工具版本：RemoteReleaseSync v" << esc(toolVer)
       << "　|　监控时长：" << (totalDurSec > 0.0 ? esc(formatDurationHms(totalDurSec)) : QStringLiteral("—"))
       << "　|　会话 ID：" << esc(ctx.runId)
       << "　|　采集模式：" << esc(modeText)
       << "　|　堆栈引擎：" << esc(ctx.liveProfile.valid ? ctx.liveProfile.engine : QStringLiteral("未启用/无数据"))
       << "</div></div>"
       << "<button type=\"button\" class=\"copy-btn\" id=\"rrsCopySummaryBtn\">一键复制核心结论</button></div>\n"
       << "<textarea id=\"rrsSummaryData\" style=\"display:none\">" << esc(summaryText) << "</textarea>\n";

    ts << "<div class=\"hero\"><div style=\"font-size:12px;color:#64748B;\">综合风险判定（自适应多窗口 + 谷值基线 + 原生双引擎定位）</div>"
       << "<div class=\"hero-title\">" << esc(ctx.verdict.title) << "</div>"
       << "<div>" << esc(ctx.verdict.reason) << "</div>";
    if (ctx.verdict.hasProjection) {
        ts << "<div style=\"margin-top:6px;color:#B91C1C;font-weight:600;\">按当前稳态增速折算，连续运行 24 小时预计增长约 "
           << fmtDbl(ctx.verdict.projection24h, 0) << " MB。</div>";
    }
    if (!ctx.verdict.alerts.isEmpty()) {
        ts << "<ul style=\"margin:8px 0 0 18px;color:#B45309;\">";
        for (const QString &a : ctx.verdict.alerts) ts << "<li>" << esc(a) << "</li>";
        ts << "</ul>";
    }
    ts << "</div>\n";

    if (!ctx.samples.isEmpty()) {
        const MemSample &first = ctx.samples.first();
        const MemSample &last = ctx.samples.last();
        const double totalDelta = last.privateMB - first.privateMB;
        const bool remoteSession0GuiRestricted = (ctx.config.mode == TargetMode::RemoteScheduledTask && last.gdi < 0 && last.user < 0);
        const QString remoteGuiNote = remoteSession0GuiRestricted
            ? QStringLiteral(" · <span title=\"远端任务计划探针运行在 Session 0，受 Windows 桌面会话隔离限制无法读取桌面进程的 GDI/USER 对象数；如需监控 GDI/USER 请在目标机本地运行或使用共享便携通道\">GDI/USER 远端 Session 0 受限</span>")
            : QString();
        ts << "<div class=\"kpi-grid\">"
           << "<div class=\"kpi\" title=\"软件自己独占的内存大小，是判断内存泄漏最核心的指标；只涨不落即高度怀疑泄漏。\"><div class=\"k\">私有内存 Private</div><div class=\"v\">" << fmtDbl(last.privateMB) << " MB</div><div class=\"k\">全程变化 " << fmtSigned(totalDelta) << " MB</div></div>"
           << "<div class=\"kpi\" title=\"剔除刚启动时的正常预热波动后，估算平均每小时多占多少内存（MB/h）；R² 越接近 1.00 说明涨势越规律。\"><div class=\"k\">稳态增速</div><div class=\"v\">" << (mainSeg ? fmtSigned(mainSeg->priv.slope) + QStringLiteral(" MB/h") : QStringLiteral("待判定")) << "</div><div class=\"k\">" << (mainSeg ? QStringLiteral("R² %1 · 单调性 %2%").arg(mainSeg->priv.r2, 0, 'f', 2).arg(mainSeg->priv.mono * 100.0, 0, 'f', 0) : QString()) << "</div></div>"
           << "<div class=\"kpi\" title=\"软件当前真正占在物理内存条（RAM）中的大小，易受系统回收影响，查泄漏以私有内存 Private 为准。\"><div class=\"k\">物理内存 WS</div><div class=\"v\">" << fmtDbl(last.wsMB) << " MB</div><div class=\"k\">全程变化 " << fmtSigned(last.wsMB - first.wsMB) << " MB</div></div>"
           << "<div class=\"kpi\" title=\"" << (cpuSum.normalized
                  ? QStringLiteral("进程 CPU 占用率（已按 %1 核归一化，与 Windows 任务管理器 0~100% 口径一致）；若 CPU 已回落空闲但内存不降，说明存在真实泄漏。").arg(hostCpuCores)
                  : QStringLiteral("进程 CPU 占用率（未获取主机核数，按单核 100% 原始口径显示）；可对照内存曲线判断是否处于高负载干活状态。"))
           << "\"><div class=\"k\">CPU 占用率</div><div class=\"v\">"
           << (cpuSum.valid ? fmtDbl(cpuSum.avg, 1) + QStringLiteral("%") : QStringLiteral("N/A"))
           << "</div><div class=\"k\">"
           << (cpuSum.valid ? QStringLiteral("当前 %1% · 峰值 %2%").arg(fmtDbl(cpuSum.current, 1), fmtDbl(cpuSum.max, 1)) : QStringLiteral("暂无 CPU 采样"))
           << "</div></div>"
           << "<div class=\"kpi\" title=\"句柄（系统对象通行证）、线程（后台干活工人）、GDI（界面绘图对象）、USER（窗口/菜单对象）及 GPU 显卡显存；任何一项持续只增不减都属于资源泄漏。\"><div class=\"k\">句柄 / 线程 / GDI / USER</div><div class=\"v\">"
           << (last.handles >= 0 ? QString::number(last.handles) : QStringLiteral("N/A")) << " / "
           << (last.threads >= 0 ? QString::number(last.threads) : QStringLiteral("N/A")) << " / "
           << (last.gdi >= 0 ? QString::number(last.gdi) : QStringLiteral("N/A")) << " / "
           << (last.user >= 0 ? QString::number(last.user) : QStringLiteral("N/A")) << "</div><div class=\"k\">GPU 显存（专用 / 共享）"
           << (last.gpuDedicatedMB >= 0.0 ? fmtDbl(last.gpuDedicatedMB, 1) : QStringLiteral("N/A")) << " / "
           << (last.gpuSharedMB >= 0.0 ? fmtDbl(last.gpuSharedMB, 1) + QStringLiteral(" MB") : QStringLiteral("N/A")) << remoteGuiNote << "</div></div>"
           << "</div>\n";
    }

    int sectionIndex = 0;
    auto nextSection = [&sectionIndex](const char *titleUtf8) -> QString {
        static const char *kCnNums[] = {"一", "二", "三", "四", "五", "六", "七", "八", "九", "十"};
        const QString num = (sectionIndex >= 0 && sectionIndex < 10)
            ? QString::fromUtf8(kCnNums[sectionIndex])
            : QString::number(sectionIndex + 1);
        ++sectionIndex;
        return num + QStringLiteral("、") + QString::fromUtf8(titleUtf8);
    };

    const QString cfgSummary = QStringLiteral("采样每 %1s · 预热 %2 分钟 · 计划时长 %3 · %4")
        .arg(ctx.config.sampleIntervalSec)
        .arg(ctx.config.warmupMinutes, 0, 'f', 0)
        .arg(ctx.config.durationHours > 0 ? QStringLiteral("%1 小时").arg(ctx.config.durationHours) : QStringLiteral("不限"))
        .arg(ctx.config.autoBaselineSec > 0
                 ? QStringLiteral("满 %1s 自动基准").arg(ctx.config.autoBaselineSec)
                 : QStringLiteral("手动基准"));

    // 测试概况与多窗口覆盖审计
    ts << "<h2>" << nextSection("测试概况与数据质量") << "</h2>\n<table>"
       << "<tr><th style='width:180px'>目标主机</th><td>" << esc(hostDisplay) << "</td><th style='width:180px'>目标进程</th><td>" << esc(ctx.config.targetName) << "（" << esc(ctx.config.targetArch) << "）</td></tr>"
       << "<tr><th>监控时段与总时长</th><td colspan='3'><b>" << esc(monitorSpanText) << "</b></td></tr>"
       << "<tr><th>可执行路径</th><td colspan='3'><code>" << esc(ctx.config.targetPath.isEmpty() ? QStringLiteral("—") : ctx.config.targetPath) << "</code></td></tr>"
       << "<tr><th title=\"根据目标主机共享目录自动换算的网络路径，可直接复制到资源管理器或符号路径使用\">网络共享路径</th><td colspan='3'>"
       << (networkUncPath.isEmpty() ? QStringLiteral("<span style='color:#64748B'>—（未映射到普通共享目录，仅本机路径）</span>")
                                    : (QStringLiteral("<code>") + esc(networkUncPath) + QStringLiteral("</code>")))
       << "</td></tr>"
       << "<tr><th title=\"目标主程序文件版本、修改/编译时间与 RSDS 构建指纹，用于更新版本后复测对照\">主程序版本 / 指纹</th><td>" << esc(mainExeVersionInfo) << "</td><th>采集配置</th><td>" << esc(cfgSummary) << "</td></tr>"
       << "<tr><th>目标机台环境</th><td colspan='3'>" << esc(hostHwText.isEmpty() ? QStringLiteral("—") : hostHwText) << "</td></tr>"
       << "<tr><th>样本总数 / 间隔</th><td>" << ctx.verdict.totalSamples << " 条（均间隔 " << fmtDbl(ctx.verdict.avgIntervalSec, 1) << "s / 最大 " << fmtDbl(ctx.verdict.maxIntervalSec, 1) << "s）</td><th>分段 / 重启 / 断档</th><td>" << ctx.verdict.segments.size() << " 段 / " << ctx.verdict.restartCount << " 次重启 / " << ctx.verdict.gapCount << " 次断档</td></tr>"
       << "</table>\n";

    if (mainSeg && !mainSeg->windows.isEmpty()) {
        ts << "<h3>多时间窗口覆盖与斜率审计（剔除前 " << fmtDbl(ctx.config.warmupMinutes, 0) << " 分钟预热）</h3>"
           << "<table><tr><th>滑动窗口</th><th>覆盖状态</th><th class='num'>实测跨度</th><th class='num'>样本数</th><th class='num'>窗口斜率 (MB/h)</th><th class='num'>R²</th><th class='num'>谷值斜率 (MB/h)</th></tr>";
        for (const auto &w : mainSeg->windows) {
            ts << "<tr><td>近 " << w.minutes << " 分钟</td>"
               << "<td>" << (w.ready ? "<span class='badge' style='background:#DCFCE7;color:#166534;'>已就绪</span>"
                                     : "<span class='badge'>数据不足</span>") << "</td>"
               << "<td class='num'>" << fmtDbl(w.spanMinutes, 1) << " min</td>"
               << "<td class='num'>" << w.count << "</td>"
               << "<td class='num'>" << (w.count >= 2 ? fmtSigned(w.trend.slope, 2) : QStringLiteral("—")) << "</td>"
               << "<td class='num'>" << (w.count >= 2 ? fmtDbl(w.trend.r2, 3) : QStringLiteral("—")) << "</td>"
               << "<td class='num'>" << (w.hasBaseline ? fmtSigned(w.baseline.slope, 2) : QStringLiteral("—")) << "</td></tr>";
        }
        ts << "</table>\n";
    }

    // 自适应趋势图
    ts << "<h2>" << nextSection("内存与资源趋势图（自适应缩放）") << "</h2>\n"
       << buildAdaptiveSvgCharts(ctx.samples, ctx.markers, hostCpuCores) << "\n";

    // 跨层交叉诊断
    ts << "<h2>" << nextSection("跨层交叉诊断与处置建议") << "</h2>\n<ul>";
    for (const QString &line : buildCrossDiagnosis(ctx.verdict, ctx.layer1Diff, ctx.liveProfile.valid ? &ctx.liveProfile : nullptr)) {
        ts << "<li>" << esc(line) << "</li>\n";
    }
    ts << "</ul>\n";

    // 原生实时堆栈定位（ETW / Hook + DbgHelp PDB）
    if (ctx.liveProfile.valid) {
        const QString engineDisp = ctx.liveProfile.sampleBytes > 0
            ? QStringLiteral("%1（%2 KB 泊松无偏统计估算）").arg(ctx.liveProfile.engine).arg(std::max<quint64>(1, ctx.liveProfile.sampleBytes / 1024))
            : ctx.liveProfile.engine;
        ts << "<h2>" << nextSection("原生实时泄漏函数与调用栈定位") << "（" << esc(engineDisp) << " + DbgHelp PDB）</h2>\n"
           << "<p>采样时间：" << esc(ctx.liveProfile.timestampText)
           << "　|　追踪分配/释放：" << ctx.liveProfile.totalAllocEvents << " / " << ctx.liveProfile.totalFreeEvents
           << "（丢包 " << ctx.liveProfile.lostEvents << "）"
           << "　|　当前未释放：<b>" << esc(formatBytes(ctx.liveProfile.totalLiveBytes)) << "</b>（" << ctx.liveProfile.totalLiveCount << " 块）"
           << "　|　基准净增：<b>" << esc(formatSignedBytes(ctx.liveProfile.totalDeltaBytes)) << "</b>"
           << "　|　符号状态：" << esc(ctx.liveProfile.symbolStatus) << "</p>\n";
        if (!ctx.liveProfile.symbolWarning.isEmpty()) {
            ts << "<p style='color:#B45309;'>符号提示：" << esc(ctx.liveProfile.symbolWarning) << "</p>\n";
        }
        if (!ctx.liveProfile.topModules.isEmpty()) {
            ts << "<h3>按模块净增汇总（模块级责任归因）</h3>"
               << "<table><tr><th title=\"按 DLL / EXE 汇总其下所有未释放调用栈的净增内存，快速定位责任模块\">所属模块</th>"
               << "<th title=\"DLL 文件版本号与编译/修改时间，方便更新 DLL 复测时前后对照\">版本 / 修改时间</th>"
               << "<th title=\"模块下是否存在多点检查持续单调上涨的函数\">趋势状态</th>"
               << "<th class='num' title=\"该模块相对基准的总净增字节\">相对基准净增</th>"
               << "<th class='num'>当前未释放</th>"
               << "<th class='num'>未释放块数</th>"
               << "<th class='num'>涉及函数数</th>"
               << "<th>头号代表函数</th></tr>";
            const int maxMod = std::min(15, ctx.liveProfile.topModules.size());
            for (int i = 0; i < maxMod; ++i) {
                const auto &ms = ctx.liveProfile.topModules[i];
                ts << "<tr><td><b>" << esc(ms.module) << "</b></td>"
                   << "<td style='font-size:12px;color:#475569;'>" << esc(ms.moduleVersion.isEmpty() ? QStringLiteral("—") : ms.moduleVersion) << "</td>"
                   << "<td>" << (ms.hasSustained ? "<span class='badge badge-heap'>持续增长</span>" : "<span class='badge'>常规/观察</span>") << "</td>"
                   << "<td class='num'><b>" << esc(formatSignedBytes(ms.deltaBytes)) << "</b></td>"
                   << "<td class='num'>" << esc(formatBytes(ms.liveBytes)) << "</td>"
                   << "<td class='num'>" << ms.liveCount << "</td>"
                   << "<td class='num'>" << ms.functionCount << "</td>"
                   << "<td><code>" << esc(ms.topFunction) << "</code></td></tr>";
            }
            ts << "</table>\n";
        }
        if (!ctx.liveProfile.topFunctions.isEmpty()) {
            const int maxFn = std::min(30, ctx.liveProfile.topFunctions.size());
            ts << "<h3>未释放泄漏函数 Top 排行（持续增长优先 · 按基准净增降序）</h3>"
               << "<div class='filter-bar'>"
               << "<input type='text' id='rrsFuncFilter' placeholder='按函数名 / 模块名 / 源码筛选（如 CoreModule）...'>"
               << "<label style='cursor:pointer;'><input type='checkbox' id='rrsOnlySustained' style='vertical-align:middle;margin-right:4px;'>仅看「持续增长」</label>"
               << "<span id='rrsFuncCount' style='color:#64748B;'>显示 " << maxFn << " / " << maxFn << " 条</span>"
               << "</div>"
               << "<table id='rrsFuncTable'><tr><th title=\"最可能漏内存的业务函数名（已自动跳过系统底层库）\">函数</th>"
               << "<th title=\"该函数所属的 .exe 或 .dll 模块及版本号/修改时间\">模块与版本</th>"
               << "<th title=\"CRT=C/C++ 运行库堆(new/malloc)；Heap=Windows 系统堆(HeapAlloc)；VirtualAlloc=大块虚拟内存(大图/点云/驱动)；CoTaskMem=COM 组件堆\">类型</th>"
               << "<th class='num' title=\"设基准之后新涨出来且未释放的净增内存（重点关注这一列）\">相对基准净增</th>"
               << "<th class='num' title=\"从启动捕获以来累计申请且至今未释放的总内存\">当前未释放</th>"
               << "<th class='num' title=\"至今尚未释放的内存块数量\">未释放块数</th>"
               << "<th title=\"对应的源代码文件名和行号（需匹配同版本 PDB）\">源码位置</th></tr>";
            for (int i = 0; i < maxFn; ++i) {
                const auto &fn = ctx.liveProfile.topFunctions[i];
                const bool isVa = (fn.kind.compare(QStringLiteral("VirtualAlloc"), Qt::CaseInsensitive) == 0);
                const bool isCom = (fn.kind.compare(QStringLiteral("CoTaskMem"), Qt::CaseInsensitive) == 0);
                const QString badgeCls = isVa ? QStringLiteral("badge badge-va")
                    : (isCom ? QStringLiteral("badge badge-com") : QStringLiteral("badge badge-heap"));
                const QString kindTip = formatAllocKindTip(fn.kind);
                QString srcLocHtml;
                if (fn.sourceLine > 0 && !fn.sourceFile.isEmpty()) {
                    srcLocHtml = esc(QStringLiteral("%1:%2").arg(QFileInfo(fn.sourceFile).fileName()).arg(fn.sourceLine));
                } else if (fn.callerSourceLine > 0 && !fn.callerSourceFile.isEmpty()) {
                    const QString tip = fn.callerFunction.isEmpty()
                        ? fn.callerSourceFile
                        : QStringLiteral("上游业务调用方：%1!%2 (%3:%4)")
                              .arg(fn.callerModule, fn.callerFunction, fn.callerSourceFile)
                              .arg(fn.callerSourceLine);
                    srcLocHtml = QStringLiteral("<span style='color:#0369A1;' title='%1'>调用方：%2:%3</span>")
                        .arg(esc(tip), esc(QFileInfo(fn.callerSourceFile).fileName()))
                        .arg(fn.callerSourceLine);
                } else {
                    srcLocHtml = QStringLiteral("—");
                }
                const QString sustainedHtml = fn.sustainedGrowth
                    ? QStringLiteral("<span class='badge badge-heap' title='连续 %1 个检查点单调净增，非瞬态波动'>持续增长</span> ")
                          .arg(fn.checkpointCount)
                    : QString();
                const QString verSub = (!fn.moduleVersion.isEmpty() && fn.moduleVersion != QStringLiteral("—"))
                    ? (QStringLiteral("<span class='ver-sub'>") + esc(fn.moduleVersion) + QStringLiteral("</span>"))
                    : QString();
                ts << "<tr class='rrs-fn-row' data-sustained='" << (fn.sustainedGrowth ? "1" : "0") << "'><td>" << sustainedHtml << "<b>" << esc(fn.function) << "</b></td><td>" << esc(fn.module) << verSub
                   << "</td><td><span class='" << badgeCls << "' title='" << esc(kindTip) << "'>" << esc(formatAllocKindZh(fn.kind)) << "</span></td>"
                   << "<td class='num'><b>" << esc(formatSignedBytes(fn.deltaBytes)) << "</b></td>"
                   << "<td class='num'>" << esc(formatBytes(fn.liveBytes)) << "</td>"
                   << "<td class='num'>" << fn.liveCount << "</td>"
                   << "<td>" << srcLocHtml << "</td></tr>";
            }
            ts << "</table>\n";
        }
        // 涉及模块版本与 PDB 符号审计表（让每次更新 DLL / 替换 PDB 都有明确对照依据）
        {
            QSet<QString> topModSet;
            for (const auto &ms : ctx.liveProfile.topModules) topModSet.insert(ms.module.toLower());
            QVector<const AgentModuleEntry *> auditMods;
            for (const auto &m : ctx.liveProfile.modules) {
                if (m.usedInStacks || topModSet.contains(m.name.toLower())) {
                    auditMods.append(&m);
                }
            }
            std::sort(auditMods.begin(), auditMods.end(), [&](const AgentModuleEntry *a, const AgentModuleEntry *b) {
                const bool aTop = topModSet.contains(a->name.toLower());
                const bool bTop = topModSet.contains(b->name.toLower());
                if (aTop != bTop) return aTop > bTop;
                const bool aMatched = (a->pdbMatchStatus == QStringLiteral("matched"));
                const bool bMatched = (b->pdbMatchStatus == QStringLiteral("matched"));
                if (aMatched != bMatched) return aMatched > bMatched;
                return a->name.compare(b->name, Qt::CaseInsensitive) < 0;
            });
            if (!auditMods.isEmpty()) {
                ts << "<h3>涉及模块版本与 PDB 符号审计（共 " << auditMods.size() << " 个模块）</h3>"
                   << "<p style='font-size:12.5px;color:#475569;margin:0 0 6px;'>说明：宏观内存趋势、虚拟内存构成与模块归因<b>不依赖 PDB</b>；函数名与源码行号还原<b>严格依赖同版本 RSDS 匹配的 PDB</b>。</p>"
                   << "<table><tr><th>模块名</th><th>DLL 版本号</th><th>编译 / 修改时间</th><th>期望 PDB 与 RSDS 指纹</th><th>PDB 符号匹配状态与来源</th></tr>";
                const int maxAud = std::min(30, auditMods.size());
                for (int i = 0; i < maxAud; ++i) {
                    const AgentModuleEntry &m = *auditMods[i];
                    const QString verDisp = m.fileVersion.isEmpty() ? QStringLiteral("—") : (QStringLiteral("v") + m.fileVersion);
                    QString timeDisp;
                    if (!m.fileMtime.isEmpty() && !m.peTimestamp.isEmpty() && m.fileMtime != m.peTimestamp) {
                        timeDisp = QStringLiteral("修改 %1<span class='ver-sub'>编译 %2</span>").arg(esc(m.fileMtime), esc(m.peTimestamp));
                    } else if (!m.fileMtime.isEmpty()) {
                        timeDisp = esc(m.fileMtime);
                    } else if (!m.peTimestamp.isEmpty()) {
                        timeDisp = QStringLiteral("编译 ") + esc(m.peTimestamp);
                    } else {
                        timeDisp = QStringLiteral("—");
                    }
                    const QString rsdsDisp = !m.guidAge.isEmpty()
                        ? QStringLiteral("<code>%1</code><span class='ver-sub'>RSDS %2</span>")
                              .arg(esc(m.pdbName.isEmpty() ? QStringLiteral("—") : m.pdbName), esc(m.guidAge))
                        : QStringLiteral("<span style='color:#64748B;'>无 RSDS</span>");

                    QString statusHtml;
                    if (m.pdbMatchStatus == QStringLiteral("matched")) {
                        statusHtml = QStringLiteral("<span class='badge badge-ok'>已严格匹配</span> %1")
                                         .arg(esc(m.pdbMatchDetail));
                        if (!m.resolvedPdbPath.isEmpty()) {
                            statusHtml += QStringLiteral("<span class='ver-sub'><code>%1</code>%2</span>")
                                              .arg(esc(m.resolvedPdbPath),
                                                   m.resolvedPdbMtime.isEmpty() ? QString() : QStringLiteral("（%1）").arg(esc(m.resolvedPdbMtime)));
                        }
                    } else if (m.pdbMatchStatus == QStringLiteral("mismatch")) {
                        statusHtml = QStringLiteral("<span class='badge badge-warn'>版本不匹配已拒绝</span> %1")
                                         .arg(esc(m.pdbMatchDetail));
                        if (!m.resolvedPdbPath.isEmpty()) {
                            statusHtml += QStringLiteral("<span class='ver-sub'>候选：<code>%1</code></span>").arg(esc(m.resolvedPdbPath));
                        }
                    } else if (m.pdbMatchStatus == QStringLiteral("no_rsds")) {
                        statusHtml = QStringLiteral("<span class='badge'>无 RSDS</span> %1").arg(esc(m.pdbMatchDetail));
                    } else if (m.pdbMatchStatus == QStringLiteral("missing")) {
                        statusHtml = QStringLiteral("<span class='badge'>缺失 PDB</span> %1").arg(esc(m.pdbMatchDetail));
                    } else {
                        statusHtml = QStringLiteral("<span class='badge'>未解析</span>");
                    }

                    ts << "<tr><td><b>" << esc(m.name) << "</b></td>"
                       << "<td>" << esc(verDisp) << "</td>"
                       << "<td style='font-size:12px;'>" << timeDisp << "</td>"
                       << "<td style='font-size:12px;'>" << rsdsDisp << "</td>"
                       << "<td style='font-size:12px;'>" << statusHtml << "</td></tr>";
                }
                ts << "</table>\n";
            }
        }
        if (!ctx.liveProfile.stacks.isEmpty()) {
            ts << "<h3>完整调用栈证据（点击展开，黄色箭头为业务归属帧）</h3>\n";
            const int maxSt = std::min(20, ctx.liveProfile.stacks.size());
            for (int i = 0; i < maxSt; ++i) {
                const auto &st = ctx.liveProfile.stacks[i];
                ts << "<details" << (i < 3 ? " open" : "") << "><summary>#" << (i + 1) << " [" << esc(st.kind) << "] "
                   << esc(st.ownerModule) << "!" << esc(st.ownerFunction)
                   << " — 净增 " << esc(formatSignedBytes(st.deltaBytes))
                   << " / 当前未释放 " << esc(formatBytes(st.liveBytes)) << "（" << st.liveCount << " 块）</summary><pre>";
                for (int fi = 0; fi < st.frames.size(); ++fi) {
                    if (fi == st.ownerFrameIndex) ts << "<span class='owner'>→ " << esc(st.frames[fi].formatLine()) << "</span>\n";
                    else ts << "  " << esc(st.frames[fi].formatLine()) << "\n";
                }
                ts << "</pre></details>\n";
            }
        }
    }

    // Layer 1 虚拟内存构成与线程模块归因
    if (ctx.layer1Latest.ok) {
        ts << "<h2>" << nextSection("Layer 1 虚拟内存构成与线程模块归因") << "</h2>\n"
           << "<table><tr><th title=\"按内存块大小和用途拆分的内存组成，帮助区分普通代码堆泄漏和大图/驱动块泄漏\">指标</th><th class='num'>基准 (MB)</th><th class='num'>最新 (MB)</th><th class='num'>净变化</th></tr>";
        auto l1Row = [&](const QString &name, double b, double c, double d) {
            ts << "<tr><td>" << esc(name) << "</td><td class='num'>" << (ctx.layer1Base.ok ? fmtDbl(b) : QStringLiteral("—"))
               << "</td><td class='num'>" << fmtDbl(c) << "</td><td class='num'>" << (ctx.layer1Diff.valid ? fmtSigned(d) : QStringLiteral("—")) << "</td></tr>";
        };
        l1Row(QStringLiteral("Private Total（总私有提交）"), ctx.layer1Base.privateTotalMB, ctx.layer1Latest.privateTotalMB, ctx.layer1Diff.deltaPrivateTotalMB);
        l1Row(QStringLiteral("Private Small（<1MB 小块堆特征）"), ctx.layer1Base.privateSmallMB, ctx.layer1Latest.privateSmallMB, ctx.layer1Diff.deltaPrivateSmallMB);
        l1Row(QStringLiteral("Private Large（≥1MB 大块 / VirtualAlloc 特征）"), ctx.layer1Base.privateLargeMB, ctx.layer1Latest.privateLargeMB, ctx.layer1Diff.deltaPrivateLargeMB);
        l1Row(QStringLiteral("Mapped（文件映射 / 共享内存）"), ctx.layer1Base.mappedMB, ctx.layer1Latest.mappedMB, ctx.layer1Diff.deltaMappedMB);
        l1Row(QStringLiteral("Image（可执行镜像）"), ctx.layer1Base.imageMB, ctx.layer1Latest.imageMB, ctx.layer1Diff.deltaImageMB);
        l1Row(QStringLiteral("Reserve（保留未提交空间）"), ctx.layer1Base.reserveMB, ctx.layer1Latest.reserveMB, ctx.layer1Diff.deltaReserveMB);
        ts << "</table>\n";

        // Layer 1 虚拟内存分时段演进记录（每轮快照对比首帧，清晰呈现小块堆/大块内存是否单调爬坡或停机不回落）
        if (ctx.layer1History.size() >= 2) {
            QVector<int> pickIdx;
            const int totalL1 = ctx.layer1History.size();
            const int maxRows = 30;
            if (totalL1 <= maxRows) {
                for (int i = 0; i < totalL1; ++i) pickIdx.append(i);
            } else {
                for (int k = 0; k < maxRows - 1; ++k) {
                    const int idx = (k * (totalL1 - 1)) / (maxRows - 1);
                    if (pickIdx.isEmpty() || pickIdx.last() != idx) pickIdx.append(idx);
                }
                if (pickIdx.isEmpty() || pickIdx.last() != totalL1 - 1) pickIdx.append(totalL1 - 1);
            }
            const Layer1Snapshot &l1First = ctx.layer1Base.ok ? ctx.layer1Base : ctx.layer1History.first();
            ts << "<h3>虚拟内存大小块演进记录（共 " << totalL1 << " 次快照"
               << (pickIdx.size() < totalL1 ? QStringLiteral("，均匀抽样展示 %1 行").arg(pickIdx.size()) : QString())
               << "）</h3>"
               << "<table><tr><th class='num'>#</th><th>时间</th><th class='num'>私有总计 Private Total (Δ)</th>"
               << "<th class='num' title=\"<1MB 小块私有内存，对应常规 C++/Qt new/malloc 堆；业务停机后仍锁死不回落即小块堆泄漏特征\">小块堆 Private Small (Δ)</th>"
               << "<th class='num' title=\"≥1MB 大块私有内存，对应 VirtualAlloc / 图像点云 / 驱动缓冲\">大块内存 Private Large (Δ)</th>"
               << "<th class='num'>文件映射 Mapped (Δ)</th><th class='num'>大块数</th><th class='num'>线程</th></tr>";
            auto fmtMbDelta = [&](double val, double baseVal, bool highlightRise) -> QString {
                const double d = val - baseVal;
                const QString dStr = fmtSigned(d, 1);
                if (highlightRise && d >= 10.0) {
                    return QStringLiteral("%1 <span style='color:#B91C1C;font-weight:600;'>(%2)</span>").arg(fmtDbl(val, 1), dStr);
                }
                return QStringLiteral("%1 <span style='color:#64748B;'>(%2)</span>").arg(fmtDbl(val, 1), dStr);
            };
            for (int r = 0; r < pickIdx.size(); ++r) {
                const Layer1Snapshot &sn = ctx.layer1History[pickIdx[r]];
                ts << "<tr><td class='num'>" << (r + 1) << "</td>"
                   << "<td>" << esc(sn.timestampText) << "</td>"
                   << "<td class='num'>" << fmtMbDelta(sn.privateTotalMB, l1First.privateTotalMB, false) << "</td>"
                   << "<td class='num'>" << fmtMbDelta(sn.privateSmallMB, l1First.privateSmallMB, true) << "</td>"
                   << "<td class='num'>" << fmtMbDelta(sn.privateLargeMB, l1First.privateLargeMB, true) << "</td>"
                   << "<td class='num'>" << fmtMbDelta(sn.mappedMB, l1First.mappedMB, false) << "</td>"
                   << "<td class='num'>" << sn.privateLargeCount << "</td>"
                   << "<td class='num'>" << sn.totalThreads << "</td></tr>";
            }
            ts << "</table>\n";
        }

        if (!ctx.layer1Latest.threadsByModule.isEmpty()) {
            QHash<QString, int> baseThByMod;
            for (const auto &tm : ctx.layer1Base.threadsByModule) {
                baseThByMod.insert(tm.moduleName.toLower(), tm.count);
            }
            struct ThRow { QString mod; int base; int latest; int delta; };
            QVector<ThRow> thRows;
            QSet<QString> seenMods;
            for (const auto &tm : ctx.layer1Latest.threadsByModule) {
                const QString k = tm.moduleName.toLower();
                seenMods.insert(k);
                const int bv = baseThByMod.value(k, 0);
                thRows.append({tm.moduleName, bv, tm.count, tm.count - bv});
            }
            for (const auto &tm : ctx.layer1Base.threadsByModule) {
                const QString k = tm.moduleName.toLower();
                if (!seenMods.contains(k)) thRows.append({tm.moduleName, tm.count, 0, -tm.count});
            }
            std::sort(thRows.begin(), thRows.end(), [](const ThRow &a, const ThRow &b) {
                if (a.delta != b.delta) return a.delta > b.delta;
                return a.latest > b.latest;
            });
            ts << "<h3>线程起始地址所属模块分布与变化（总线程 " << ctx.layer1Latest.totalThreads;
            if (ctx.layer1Diff.valid) {
                ts << "，相对基准 " << (ctx.layer1Diff.deltaTotalThreads >= 0 ? "+" : "") << ctx.layer1Diff.deltaTotalThreads;
            }
            ts << "）</h3><table><tr><th>所属模块</th><th class='num'>基准线程</th><th class='num'>最新线程</th><th class='num'>净变化</th></tr>";
            for (const auto &r : thRows) {
                ts << "<tr><td>" << esc(r.mod) << "</td><td class='num'>" << (ctx.layer1Base.ok ? QString::number(r.base) : QStringLiteral("—"))
                   << "</td><td class='num'>" << r.latest
                   << "</td><td class='num'>" << (ctx.layer1Diff.valid ? ((r.delta > 0 ? QStringLiteral("+") : QString()) + QString::number(r.delta)) : QStringLiteral("—"))
                   << "</td></tr>";
            }
            ts << "</table>\n";
        }

        if (!ctx.layer1Latest.topLargePrivate.isEmpty()) {
            ts << "<h3>私有大块区域 Top " << std::min(12, ctx.layer1Latest.topLargePrivate.size())
               << "（≥1MB，共 " << ctx.layer1Latest.privateLargeCount << " 块）</h3>"
               << "<table><tr><th>起始基址</th><th class='num'>区域大小 (MB)</th><th>页面保护属性</th></tr>";
            const int maxR = std::min(12, ctx.layer1Latest.topLargePrivate.size());
            for (int i = 0; i < maxR; ++i) {
                const auto &rg = ctx.layer1Latest.topLargePrivate[i];
                ts << "<tr><td><code>" << esc(rg.baseAddressHex) << "</code></td><td class='num'>" << fmtDbl(rg.sizeMB, 2)
                   << "</td><td>" << esc(rg.protect) << "</td></tr>";
            }
            ts << "</table>\n";
        }

        if (!ctx.layer1Latest.topMappedFiles.isEmpty()) {
            QHash<QString, double> baseMapByName;
            for (const auto &mf : ctx.layer1Base.topMappedFiles) baseMapByName.insert(mf.name.toLower(), mf.sizeMB);
            ts << "<h3>文件映射 / 共享内存 Top " << std::min(12, ctx.layer1Latest.topMappedFiles.size()) << "</h3>"
               << "<table><tr><th>映射文件 / 区域</th><th class='num'>基准 (MB)</th><th class='num'>最新 (MB)</th><th class='num'>净变化</th><th class='num'>区域数</th></tr>";
            const int maxM = std::min(12, ctx.layer1Latest.topMappedFiles.size());
            for (int i = 0; i < maxM; ++i) {
                const auto &mf = ctx.layer1Latest.topMappedFiles[i];
                const double bv = baseMapByName.value(mf.name.toLower(), 0.0);
                const double dv = mf.sizeMB - bv;
                ts << "<tr><td><code>" << esc(mf.name) << "</code></td><td class='num'>" << (ctx.layer1Base.ok ? fmtDbl(bv, 2) : QStringLiteral("—"))
                   << "</td><td class='num'>" << fmtDbl(mf.sizeMB, 2)
                   << "</td><td class='num'>" << (ctx.layer1Diff.valid ? fmtSigned(dv, 2) : QStringLiteral("—"))
                   << "</td><td class='num'>" << mf.regionCount << "</td></tr>";
            }
            ts << "</table>\n";
        }
    }

    // 业务循环分析
    if (!ctx.cycleGroups.isEmpty()) {
        ts << "<h2>" << nextSection("业务循环分析（快速复现）") << "</h2>\n";
        for (const auto &g : ctx.cycleGroups) {
            const CycleVerdict cv = evaluateCycleGroup(g);
            ts << "<h3>第 " << g.id << " 组：" << esc(g.name) << " — <span style='color:" << (cv.suspect ? "#B91C1C" : "#1D4ED8") << "'>" << esc(cv.title) << "</span></h3>"
               << "<p>" << esc(cv.detail) << "</p>"
               << "<table><tr><th>轮次</th><th>时间</th><th class='num'>轮末私有内存 (MB)</th><th class='num'>轮内峰值 (MB)</th><th class='num'>本轮变化</th><th class='num'>累计变化</th><th class='num'>句柄</th><th class='num'>线程</th><th class='num'>GDI</th></tr>";
            for (const auto &p : g.points) {
                ts << "<tr><td class='num'>" << (p.number == 0 ? QStringLiteral("基准") : QString::number(p.number))
                   << "</td><td>" << esc(p.timeText) << "</td><td class='num'>" << fmtDbl(p.privateMB, 3)
                   << "</td><td class='num'>" << fmtDbl(p.peakMB, 3)
                   << "</td><td class='num'>" << (p.number == 0 ? QStringLiteral("—") : fmtSigned(p.deltaMB, 3))
                   << "</td><td class='num'>" << (p.number == 0 ? QStringLiteral("—") : fmtSigned(p.cumulativeMB, 3))
                   << "</td><td class='num'>" << (p.handles >= 0 ? QString::number(p.handles) : QStringLiteral("—"))
                   << "</td><td class='num'>" << (p.threads >= 0 ? QString::number(p.threads) : QStringLiteral("—"))
                   << "</td><td class='num'>" << (p.gdi >= 0 ? QString::number(p.gdi) : QStringLiteral("—")) << "</tr>";
            }
            ts << "</table>\n";
        }
    }

    // 分时段谷值摘要（每 10 分钟，一目了然看出谷值抬升！）
    if (!ctx.verdict.buckets.isEmpty()) {
        ts << "<h2>" << nextSection("分时段谷值摘要（每 10 分钟）") << "</h2>\n"
           << "<table><tr><th>时段</th><th>起止时间</th><th class='num'>样本数</th><th class='num' title=\"每 10 分钟内软件回落到的最低内存值；正常波动的谷值基本持平，真实泄漏的谷值会一段比一段高\">最低谷值 (MB)</th><th class='num'>平均值 (MB)</th><th class='num'>峰值 (MB)</th><th class='num'>段内变化</th><th class='num'>平均句柄</th></tr>";
        for (const auto &b : ctx.verdict.buckets) {
            ts << "<tr><td class='num'>#" << b.bucketIndex << "</td><td>" << esc(b.startTimeText) << " ~ " << esc(b.endTimeText)
               << "</td><td class='num'>" << b.sampleCount
               << "</td><td class='num'><b>" << fmtDbl(b.minPrivMB) << "</b>"
               << "</td><td class='num'>" << fmtDbl(b.avgPrivMB)
               << "</td><td class='num'>" << fmtDbl(b.maxPrivMB)
               << "</td><td class='num'>" << fmtSigned(b.deltaPrivMB)
               << "</td><td class='num'>" << (b.avgHandles >= 0.0 ? fmtDbl(b.avgHandles, 0) : QStringLiteral("—")) << "</td></tr>";
        }
        ts << "</table>\n";
    }

    // 同目录原始证据文件相对链接（与报告同打包或本机打开时一键跳转）
    const QDir reportDir(outInfo.absolutePath());
    struct AttachEntry { const char *file; const char *desc; };
    static const AttachEntry kAttachments[] = {
        {"samples.csv", "原始时序采样 CSV（含内存、句柄、线程、GDI、USER、GPU 显存）"},
        {"layer1.jsonl", "Layer 1 虚拟内存与线程模块快照流水 JSONL"},
        {"live_stacks.json", "原生堆栈与模块 RSDS 原始快照（可导入工具更换 PDB 重解析）"},
        {"run_manifest.json", "本次会话元数据清单"}
    };
    QVector<AttachEntry> foundAtt;
    for (const auto &a : kAttachments) {
        if (QFileInfo::exists(reportDir.filePath(QString::fromLatin1(a.file)))) {
            foundAtt.append(a);
        }
    }
    if (!foundAtt.isEmpty()) {
        ts << "<h2>" << nextSection("原始证据文件") << "</h2>\n<ul>";
        for (const auto &a : foundAtt) {
            ts << "<li><a href=\"" << a.file << "\"><code>" << a.file << "</code></a> — " << a.desc << "</li>\n";
        }
        ts << "</ul>\n";
    }

    ts << "<script>(function(){\n"
       << "var btn=document.getElementById('rrsCopySummaryBtn'),ta=document.getElementById('rrsSummaryData');\n"
       << "if(btn&&ta){btn.addEventListener('click',function(){\n"
       << "  var txt=ta.value;\n"
       << "  function ok(){var old=btn.textContent;btn.textContent='已复制核心结论 ✓';setTimeout(function(){btn.textContent=old;},1800);}\n"
       << "  if(navigator.clipboard&&navigator.clipboard.writeText){navigator.clipboard.writeText(txt).then(ok).catch(function(){ta.style.display='block';ta.select();document.execCommand('copy');ta.style.display='none';ok();});}\n"
       << "  else{ta.style.display='block';ta.select();document.execCommand('copy');ta.style.display='none';ok();}\n"
       << "});}\n"
       << "var inp=document.getElementById('rrsFuncFilter'),chk=document.getElementById('rrsOnlySustained'),cnt=document.getElementById('rrsFuncCount');\n"
       << "var rows=document.querySelectorAll('#rrsFuncTable tr.rrs-fn-row');\n"
       << "function applyFilter(){\n"
       << "  if(!rows.length)return;\n"
       << "  var q=(inp?inp.value:'').trim().toLowerCase(),onlyS=chk?chk.checked:false,vis=0;\n"
       << "  for(var i=0;i<rows.length;i++){\n"
       << "    var r=rows[i],okQ=!q||r.textContent.toLowerCase().indexOf(q)>=0,okS=!onlyS||r.getAttribute('data-sustained')==='1';\n"
       << "    var show=okQ&&okS;r.style.display=show?'':'none';if(show)vis++;\n"
       << "  }\n"
       << "  if(cnt)cnt.textContent='显示 '+vis+' / '+rows.length+' 条';\n"
       << "}\n"
       << "if(inp)inp.addEventListener('input',applyFilter);\n"
       << "if(chk)chk.addEventListener('change',applyFilter);\n"
       << "})();</script>\n"
       << "</div></body></html>\n";
    ts.flush();
    file.close();

    QFile::remove(outputHtmlPath);
    if (!QFile::rename(tmpPath, outputHtmlPath)) {
        if (error) *error = QStringLiteral("无法发布 HTML 报告：%1").arg(outputHtmlPath);
        return false;
    }
    return true;
}

bool saveRunManifest(const QString &runDir, const MemRunManifest &manifest)
{
    QDir().mkpath(runDir);
    const QString target = QDir(runDir).filePath(QStringLiteral("run_manifest.json"));
    const QString tmp = target + QStringLiteral(".partial");
    QFile f(tmp);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    f.write(QJsonDocument(manifestToJson(manifest)).toJson(QJsonDocument::Indented));
    f.close();
    QFile::remove(target);
    return QFile::rename(tmp, target);
}

QVector<MemRunManifest> scanHistoryRuns(const QString &rootDir)
{
    QVector<MemRunManifest> list;
    const QString base = rootDir.isEmpty() ? dataRootDirectory() : rootDir;
    QDir root(base);
    if (!root.exists()) return list;

    QSet<QString> seenDirs;
    QSet<QString> seenHtmls;
    QDirIterator it(base, {QStringLiteral("run_manifest.json")}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString mfPath = it.next();
        const QString dirPath = QFileInfo(mfPath).absolutePath();
        seenDirs.insert(dirPath.toLower());
        QFile mf(mfPath);
        if (!mf.open(QIODevice::ReadOnly)) continue;
        const QJsonObject obj = QJsonDocument::fromJson(stripUtf8Bom(mf.readAll())).object();
        if (obj.isEmpty()) continue;
        MemRunManifest m = manifestFromJson(obj);
        if (!m.finalReportHtml.isEmpty() && !QFileInfo(m.finalReportHtml).isAbsolute()) {
            m.finalReportHtml = QDir(dirPath).filePath(m.finalReportHtml);
        }
        if (!m.finalReportHtml.isEmpty()) {
            seenHtmls.insert(QFileInfo(m.finalReportHtml).absoluteFilePath().toLower());
        }
        if (!m.liveStacksFile.isEmpty() && !QFileInfo(m.liveStacksFile).isAbsolute()) {
            m.liveStacksFile = QDir(dirPath).filePath(m.liveStacksFile);
        }
        if (!m.csvFile.isEmpty() && !QFileInfo(m.csvFile).isAbsolute()) {
            m.csvFile = QDir(dirPath).filePath(m.csvFile);
        }
        list.append(m);
    }

    // 补充扫描外部目录中未附带 run_manifest.json 的独立内存泄漏 HTML 报告（不扫入普通无关网页/文档）
    QDirIterator htmlIt(base, {QStringLiteral("MemoryReport_*.html"), QStringLiteral("*MemLeakReport*.html")}, QDir::Files, QDirIterator::Subdirectories);
    while (htmlIt.hasNext()) {
        const QString htmlPath = htmlIt.next();
        const QFileInfo fi(htmlPath);
        const QString absLow = fi.absoluteFilePath().toLower();
        if (seenHtmls.contains(absLow)) continue;
        seenHtmls.insert(absLow);
        const QString dirPath = fi.absolutePath();
        seenDirs.insert(dirPath.toLower());

        MemRunManifest m;
        m.runId = fi.completeBaseName();
        QString proc = fi.completeBaseName();
        if (proc.startsWith(QStringLiteral("MemoryReport_"), Qt::CaseInsensitive)) {
            const QString rest = proc.mid(13);
            const int us = rest.indexOf(QLatin1Char('_'));
            proc = (us > 0) ? rest.left(us) : rest;
        }
        m.processName = proc;
        m.startedAt = fi.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        m.riskLevel = -1;
        m.verdictTitle = QStringLiteral("独立 HTML 报告（%1）").arg(fi.fileName());
        m.finalReportHtml = fi.absoluteFilePath();
        const QString stacks = QDir(dirPath).filePath(QStringLiteral("live_stacks.json"));
        if (QFileInfo::exists(stacks)) m.liveStacksFile = stacks;
        const QString csv = QDir(dirPath).filePath(QStringLiteral("samples.csv"));
        if (QFileInfo::exists(csv)) m.csvFile = csv;
        m.completed = true;
        list.append(m);
    }

    // 补充扫描异常中断但留存 samples.csv 的原始场次
    QDirIterator csvIt(base, {QStringLiteral("samples.csv"), QStringLiteral("memory_*.csv")}, QDir::Files, QDirIterator::Subdirectories);
    while (csvIt.hasNext()) {
        const QString csvPath = csvIt.next();
        const QString dirPath = QFileInfo(csvPath).absolutePath();
        if (seenDirs.contains(dirPath.toLower())) continue;
        seenDirs.insert(dirPath.toLower());
        MemRunManifest m;
        m.runId = QFileInfo(dirPath).fileName();
        m.processName = QFileInfo(csvPath).completeBaseName();
        m.startedAt = QFileInfo(csvPath).lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        m.verdictTitle = QStringLiteral("原始数据（异常中断）");
        m.csvFile = csvPath;
        const QString stacks = QDir(dirPath).filePath(QStringLiteral("live_stacks.json"));
        if (QFileInfo::exists(stacks)) m.liveStacksFile = stacks;
        m.completed = false;
        list.append(m);
    }

    std::sort(list.begin(), list.end(), [](const MemRunManifest &a, const MemRunManifest &b) {
        return a.startedAt > b.startedAt;
    });
    return list;
}

bool exportDiagnosticBundleZip(const QString &runDir, const QString &outputZipPath, QString *error)
{
    if (!QFileInfo(runDir).isDir()) {
        if (error) *error = QStringLiteral("源数据目录不存在：%1").arg(runDir);
        return false;
    }
    const QString ps = qEnvironmentVariable("SystemRoot", QStringLiteral("C:\\Windows"))
        + QStringLiteral("\\System32\\WindowsPowerShell\\v1.0\\powershell.exe");
    const QString script = QStringLiteral(
        "$ErrorActionPreference='Stop';"
        "Add-Type -AssemblyName System.IO.Compression; Add-Type -AssemblyName System.IO.Compression.FileSystem;"
        "$src=$env:RRS_SRC; $dst=$env:RRS_DST;"
        "if (Test-Path -LiteralPath $dst) { Remove-Item -LiteralPath $dst -Force };"
        "[IO.Compression.ZipFile]::CreateFromDirectory($src, $dst, [IO.Compression.CompressionLevel]::Optimal, $false);");

    QProcess proc;
#ifdef Q_OS_WIN
    proc.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#endif
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("RRS_SRC"), QDir::toNativeSeparators(runDir));
    env.insert(QStringLiteral("RRS_DST"), QDir::toNativeSeparators(outputZipPath));
    proc.setProcessEnvironment(env);
    proc.start(ps, {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"), QStringLiteral("-Command"), script});
    if (!proc.waitForStarted(8000) || !proc.waitForFinished(60000) || proc.exitCode() != 0) {
        if (error) *error = QStringLiteral("打包诊断包失败：%1").arg(QString::fromUtf8(proc.readAllStandardError()).trimmed());
        return false;
    }
    return QFileInfo(outputZipPath).isFile();
}

QString buildRunComparisonHtml(const MemRunManifest &olderRun, const MemRunManifest &newerRun)
{
    auto fmtDur = [](double h) { return h > 0.0 ? formatDurationHms(h * 3600.0) : QStringLiteral("—"); };
    auto fmtSlope = [](double s) { return fmtSigned(s, 2) + QStringLiteral(" MB/h"); };

    QString html = QStringLiteral(
        "<style>"
        "body{font-family:'Microsoft YaHei',sans-serif;font-size:13px;color:#1F2937;margin:8px 10px;}"
        "h3{color:#1D4ED8;margin:14px 0 6px;border-bottom:1px solid #CBD5E1;padding-bottom:4px;}"
        "table{border-collapse:collapse;width:100%;margin-bottom:10px;font-size:12.5px;}"
        "th,td{border:1px solid #E2E8F0;padding:5px 8px;text-align:left;vertical-align:top;}"
        "th{background:#F1F5F9;font-weight:600;} td.num{text-align:right;}"
        ".up{color:#B91C1C;font-weight:600;} .down{color:#15803D;font-weight:600;} .chg{background:#FEF3C7;color:#92400E;padding:1px 6px;border-radius:8px;font-size:11px;font-weight:600;}"
        "</style>");

    const double slopeDiff = newerRun.privSlopeMBh - olderRun.privSlopeMBh;
    const double deltaDiff = newerRun.privDeltaMB - olderRun.privDeltaMB;
    const QString oldProcVer = olderRun.processVersion.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(esc(olderRun.processVersion));
    const QString newProcVer = newerRun.processVersion.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(esc(newerRun.processVersion));
    const QString verDiffHtml = (olderRun.processVersion != newerRun.processVersion
                                 && (!olderRun.processVersion.isEmpty() || !newerRun.processVersion.isEmpty()))
        ? QStringLiteral("<span class='chg'>版本已变更</span>") : QStringLiteral("一致/未知");
    const QString slopeCls = slopeDiff < -0.5 ? QStringLiteral("down") : (slopeDiff > 0.5 ? QStringLiteral("up") : QString());
    const QString deltaCls = deltaDiff < -1.0 ? QStringLiteral("down") : (deltaDiff > 1.0 ? QStringLiteral("up") : QString());
    const QString oldEngHw = (olderRun.stackEngine.isEmpty() ? QStringLiteral("—") : esc(olderRun.stackEngine))
        + (olderRun.hostSystemSummary.isEmpty() ? QString() : QStringLiteral(" · ") + esc(olderRun.hostSystemSummary));
    const QString newEngHw = (newerRun.stackEngine.isEmpty() ? QStringLiteral("—") : esc(newerRun.stackEngine))
        + (newerRun.hostSystemSummary.isEmpty() ? QString() : QStringLiteral(" · ") + esc(newerRun.hostSystemSummary));

    html += QStringLiteral("<h3>一、核心指标前后复测对照</h3><table>"
                           "<tr><th style='width:140px'>指标</th><th>较早记录（基准）</th><th>较新记录（复测）</th><th>变化</th></tr>");
    html += QStringLiteral("<tr><td>开始时间</td><td>%1</td><td>%2</td><td>—</td></tr>")
                .arg(esc(olderRun.startedAt), esc(newerRun.startedAt));
    html += QStringLiteral("<tr><td>目标进程 / 版本</td><td>%1%2</td><td>%3%4</td><td>%5</td></tr>")
                .arg(esc(olderRun.processName), oldProcVer, esc(newerRun.processName), newProcVer, verDiffHtml);
    html += QStringLiteral("<tr><td>监控时长 / 样本</td><td>%1（%2 条）</td><td>%3（%4 条）</td><td>—</td></tr>")
                .arg(esc(fmtDur(olderRun.durationHours))).arg(olderRun.sampleCount)
                .arg(esc(fmtDur(newerRun.durationHours))).arg(newerRun.sampleCount);
    html += QStringLiteral("<tr><td>稳态增速</td><td class='num'>%1</td><td class='num'>%2</td><td class='num %3'>%4</td></tr>")
                .arg(esc(fmtSlope(olderRun.privSlopeMBh)), esc(fmtSlope(newerRun.privSlopeMBh)), slopeCls, esc(fmtSlope(slopeDiff)));
    html += QStringLiteral("<tr><td>全程内存变化</td><td class='num'>%1 MB</td><td class='num'>%2 MB</td><td class='num %3'>%4 MB</td></tr>")
                .arg(esc(fmtSigned(olderRun.privDeltaMB, 2)), esc(fmtSigned(newerRun.privDeltaMB, 2)), deltaCls, esc(fmtSigned(deltaDiff, 2)));
    html += QStringLiteral("<tr><td>判定结论</td><td><b>%1</b></td><td><b>%2</b></td><td>—</td></tr>")
                .arg(esc(olderRun.verdictTitle), esc(newerRun.verdictTitle));
    html += QStringLiteral("<tr><td>堆栈引擎 / 硬件</td><td>%1</td><td>%2</td><td>—</td></tr></table>")
                .arg(oldEngHw, newEngHw);

    // 加载两份 live_stacks.json（若存在）对比 DLL 版本变更与模块净增变化（复用统一运行时模块过滤规则）
    auto loadProf = [&](const QString &path) -> LiveAllocProfile {
        if (path.isEmpty() || !QFileInfo::exists(path)) return {};
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return {};
        LiveAllocProfile p = parseLiveStacksJson(f.readAll());
        if (p.valid) {
            for (auto &st : p.stacks) {
                if (!st.ownerModule.isEmpty()) continue;
                QString fallbackMod;
                for (const auto &rf : st.rawFrames) {
                    if (rf.moduleIndex < 0 || rf.moduleIndex >= p.modules.size()) continue;
                    const QString &mn = p.modules[rf.moduleIndex].name;
                    if (fallbackMod.isEmpty()) fallbackMod = mn;
                    if (!isRuntimeModuleName(mn)) {
                        st.ownerModule = mn;
                        break;
                    }
                }
                if (st.ownerModule.isEmpty() && !fallbackMod.isEmpty()) st.ownerModule = fallbackMod;
            }
            rebuildFunctionSummaries(p);
        }
        return p;
    };
    const LiveAllocProfile profA = loadProf(olderRun.liveStacksFile);
    const LiveAllocProfile profB = loadProf(newerRun.liveStacksFile);
    if (profA.valid && profB.valid) {
        QHash<QString, const AgentModuleEntry *> mapA, mapB;
        for (const auto &m : profA.modules) if (!m.name.isEmpty()) mapA.insert(m.name.toLower(), &m);
        for (const auto &m : profB.modules) if (!m.name.isEmpty()) mapB.insert(m.name.toLower(), &m);

        struct ModDiff { QString name; QString verA; QString verB; bool changed; };
        QVector<ModDiff> changedDlls;
        for (auto it = mapB.cbegin(); it != mapB.cend(); ++it) {
            const AgentModuleEntry *mb = it.value();
            const AgentModuleEntry *ma = mapA.value(it.key(), nullptr);
            if (!ma) continue;
            const bool diff = (ma->guidAge != mb->guidAge)
                || (ma->fileVersion != mb->fileVersion)
                || (ma->fileMtime != mb->fileMtime && !ma->fileMtime.isEmpty() && !mb->fileMtime.isEmpty());
            if (diff) {
                changedDlls.append({mb->name, formatModuleVersionBrief(*ma), formatModuleVersionBrief(*mb), true});
            }
        }
        std::sort(changedDlls.begin(), changedDlls.end(), [](const ModDiff &a, const ModDiff &b) {
            return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
        });

        html += QStringLiteral("<h3>二、DLL / 模块版本变更核对</h3>");
        if (changedDlls.isEmpty()) {
            html += QStringLiteral("<p style='color:#64748B;'>两次记录中同名加载模块的版本号、修改时间与 RSDS 指纹未检测到差异。</p>");
        } else {
            html += QStringLiteral("<table><tr><th>模块名</th><th>状态</th><th>较早记录版本 / 时间</th><th>较新记录版本 / 时间</th></tr>");
            for (const auto &d : changedDlls) {
                html += QStringLiteral("<tr><td><b>%1</b></td><td><span class='chg'>已更新</span></td><td>%2</td><td>%3</td></tr>")
                            .arg(esc(d.name), esc(d.verA), esc(d.verB));
            }
            html += QStringLiteral("</table>");
        }

        // 模块净增内存前后对照（若原始 stacks 已含 ownerModule 或模块汇总）
        if (!profA.topModules.isEmpty() || !profB.topModules.isEmpty()) {
            QHash<QString, qint64> modDeltaA, modDeltaB;
            QSet<QString> allMods;
            QHash<QString, QString> displayNames;
            for (const auto &ms : profA.topModules) {
                const QString k = ms.module.toLower();
                modDeltaA.insert(k, ms.deltaBytes);
                allMods.insert(k);
                displayNames.insert(k, ms.module);
            }
            for (const auto &ms : profB.topModules) {
                const QString k = ms.module.toLower();
                modDeltaB.insert(k, ms.deltaBytes);
                allMods.insert(k);
                displayNames.insert(k, ms.module);
            }
            struct DeltaRow { QString name; qint64 a; qint64 b; qint64 diff; };
            QVector<DeltaRow> drows;
            for (const QString &k : allMods) {
                const qint64 a = modDeltaA.value(k, 0);
                const qint64 b = modDeltaB.value(k, 0);
                drows.append({displayNames.value(k, k), a, b, b - a});
            }
            std::sort(drows.begin(), drows.end(), [](const DeltaRow &x, const DeltaRow &y) {
                return std::abs(x.diff) > std::abs(y.diff);
            });
            html += QStringLiteral("<h3>三、各模块未释放净增变化对比</h3>"
                                   "<table><tr><th>模块</th><th class='num'>较早净增</th><th class='num'>较新净增</th><th class='num'>前后变化</th></tr>");
            const int lim = std::min(15, drows.size());
            for (int i = 0; i < lim; ++i) {
                const auto &r = drows[i];
                const QString cls = r.diff < 0 ? QStringLiteral("down") : (r.diff > 0 ? QStringLiteral("up") : QString());
                html += QStringLiteral("<tr><td><b>%1</b></td><td class='num'>%2</td><td class='num'>%3</td><td class='num %4'>%5</td></tr>")
                            .arg(esc(r.name), esc(formatSignedBytes(r.a)), esc(formatSignedBytes(r.b)), cls, esc(formatSignedBytes(r.diff)));
            }
            html += QStringLiteral("</table>");
        }
    } else {
        html += QStringLiteral("<p style='color:#64748B;'>提示：至少有一条记录不含 live_stacks.json，仅展示宏观内存趋势对比。</p>");
    }
    return html;
}

bool importOfflineBundle(const QString &sourcePath, QString *importedRunDir, MemRunManifest *outManifest, QString *error)
{
    const QFileInfo src(sourcePath);
    if (!src.isFile()) {
        if (error) *error = QStringLiteral("源文件不存在：%1").arg(sourcePath);
        return false;
    }
    const QString destDir = QDir(dataRootDirectory()).filePath(
        QStringLiteral("Imported/%1_%2")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")),
                 QUuid::createUuid().toString(QUuid::Id128).left(6)));
    QDir().mkpath(destDir);

    if (src.suffix().compare(QStringLiteral("zip"), Qt::CaseInsensitive) == 0) {
        const QString ps = qEnvironmentVariable("SystemRoot", QStringLiteral("C:\\Windows"))
            + QStringLiteral("\\System32\\WindowsPowerShell\\v1.0\\powershell.exe");
        QProcess proc;
#ifdef Q_OS_WIN
        proc.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
            args->flags |= CREATE_NO_WINDOW;
        });
#endif
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("RRS_SRC"), QDir::toNativeSeparators(sourcePath));
        env.insert(QStringLiteral("RRS_DST"), QDir::toNativeSeparators(destDir));
        proc.setProcessEnvironment(env);
        proc.start(ps, {
            QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
            QStringLiteral("-Command"),
            QStringLiteral(
                "$ErrorActionPreference='Stop';"
                "Add-Type -AssemblyName System.IO.Compression; Add-Type -AssemblyName System.IO.Compression.FileSystem;"
                "$root=[IO.Path]::GetFullPath($env:RRS_DST);"
                "if (-not $root.EndsWith([IO.Path]::DirectorySeparatorChar)) { $root += [IO.Path]::DirectorySeparatorChar };"
                "$za=[IO.Compression.ZipFile]::OpenRead($env:RRS_SRC);"
                "try {"
                "  foreach ($e in $za.Entries) {"
                "    $out=[IO.Path]::GetFullPath((Join-Path $root $e.FullName));"
                "    if (-not $out.StartsWith($root, [StringComparison]::OrdinalIgnoreCase)) { throw 'Invalid archive entry path.' };"
                "    if ([string]::IsNullOrEmpty($e.Name)) { [void][IO.Directory]::CreateDirectory($out) }"
                "    else { [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($out)); [IO.Compression.ZipFileExtensions]::ExtractToFile($e, $out, $true) }"
                "  }"
                "} finally { $za.Dispose() }")
        });
        if (!proc.waitForStarted(8000) || !proc.waitForFinished(60000) || proc.exitCode() != 0) {
            if (error) *error = QStringLiteral("解压诊断包失败。");
            return false;
        }
    } else {
        const QString dstFile = QDir(destDir).filePath(QStringLiteral("live_stacks.json"));
        if (!QFile::copy(sourcePath, dstFile)) {
            if (error) *error = QStringLiteral("复制离线堆栈文件失败。");
            return false;
        }
    }

    if (importedRunDir) *importedRunDir = destDir;
    const auto scanned = scanHistoryRuns(destDir);
    if (!scanned.isEmpty()) {
        if (outManifest) *outManifest = scanned.first();
        return true;
    }
    MemRunManifest m;
    m.runId = QFileInfo(destDir).fileName();
    m.processName = src.completeBaseName();
    m.startedAt = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    m.verdictTitle = QStringLiteral("离线导入堆栈");
    m.liveStacksFile = QDir(destDir).filePath(QStringLiteral("live_stacks.json"));
    saveRunManifest(destDir, m);
    if (outManifest) *outManifest = m;
    return true;
}

} // namespace MemMon
