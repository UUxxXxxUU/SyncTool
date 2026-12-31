#pragma execution_character_set("utf-8")
#include "memmonitor.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QSet>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTextStream>
#include <algorithm>
#include <cmath>
#include <functional>

namespace MemMon {

namespace {

double roundTo(double v, int digits)
{
    const double p = std::pow(10.0, digits);
    return std::round(v * p) / p;
}

double medianOf(QVector<double> values)
{
    if (values.isEmpty()) return 0.0;
    std::sort(values.begin(), values.end());
    const int n = values.size();
    return (n % 2 == 1) ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) * 0.5;
}

QString normalizedLocalDir(QString path)
{
    path = path.trimmed();
    path.replace('/', '\\');
    while (path.endsWith('\\') && path.size() > 3) path.chop(1);
    return path.toLower();
}

QString extractServerFromUnc(const QString &sharePath)
{
    QString p = sharePath.trimmed();
    p.replace('/', '\\');
    if (!p.startsWith(QStringLiteral("\\\\"))) return {};
    const QString rest = p.mid(2);
    const int slash = rest.indexOf('\\');
    return (slash > 0 ? rest.left(slash) : rest).trimmed();
}

LinearTrend computeOptionalMetricTrend(const QVector<MemSample> &steady,
                                       const std::function<double(const MemSample &)> &getter)
{
    QVector<double> xs, ys;
    xs.reserve(steady.size());
    ys.reserve(steady.size());
    for (const auto &s : steady) {
        const double v = getter(s);
        if (v >= 0.0) {
            xs.append(s.elapsedSec / 3600.0);
            ys.append(v);
        }
    }
    return computeLinearRegression(xs, ys);
}

WindowAnalysis computeSlidingWindow(const QVector<MemSample> &steady, int minutes)
{
    WindowAnalysis w;
    w.minutes = minutes;
    if (steady.size() < 5) return w;
    const double endSec = steady.last().elapsedSec;
    const double winSec = double(minutes) * 60.0;
    const double startCut = endSec - winSec;

    QVector<double> xs, ys;
    for (const auto &s : steady) {
        if (s.elapsedSec >= startCut) {
            xs.append(s.elapsedSec / 3600.0);
            ys.append(s.privateMB);
        }
    }
    w.count = xs.size();
    if (w.count >= 2) w.spanMinutes = (xs.last() - xs.first()) * 60.0;
    w.ready = (w.count >= 5 && w.spanMinutes >= double(minutes) * 0.70);
    if (w.count >= 2) {
        w.trend = computeLinearRegression(xs, ys);
        w.hasBaseline = computeBaselineEnvelope(xs, ys, &w.baseline);
    }
    return w;
}

bool isWindowRising(const WindowAnalysis &w)
{
    return w.ready && w.trend.slope >= 2.0 && w.trend.r2 >= 0.40 && w.trend.mono >= 0.55 && w.trend.growth > 0.0;
}

bool isBaselineRising(bool hasBaseline, const LinearTrend &b)
{
    return hasBaseline && b.count >= 4 && b.slope >= 2.0 && b.r2 >= 0.70 && (b.last - b.first) >= 1.5;
}

void checkResourceAlert(QStringList &alerts, const LinearTrend &t, const QString &label, double slopeTh, double growthTh)
{
    if (t.count >= 5 && t.slope >= slopeTh && t.growth >= growthTh && t.r2 >= 0.40) {
        alerts.append(QStringLiteral("%1持续增长 %2/h（累计 +%3），疑似%1泄漏。")
                          .arg(label)
                          .arg(t.slope, 0, 'f', 1)
                          .arg(t.growth, 0, 'f', 0));
    }
}

void checkGpuAlert(QStringList &alerts, const LinearTrend &t, const QString &label)
{
    if (t.count >= 5 && t.slope >= 5.0 && t.growth >= 30.0 && t.r2 >= 0.40) {
        alerts.append(QStringLiteral("%1持续增长 %2 MB/h（累计 +%3 MB），疑似显存泄漏。")
                          .arg(label)
                          .arg(t.slope, 0, 'f', 1)
                          .arg(t.growth, 0, 'f', 1));
    }
}

} // namespace

QString TargetProcessInfo::processKey() const
{
    return QStringLiteral("%1_%2").arg(pid).arg(startTimeUtcTicks);
}

QString TargetProcessInfo::displayLabel() const
{
    QString s = QStringLiteral("%1 [PID %2]").arg(name).arg(pid);
    if (!arch.isEmpty()) s += QStringLiteral(" (%1)").arg(arch);
    return s;
}

QString ResolvedFrame::formatLine() const
{
    QString line;
    if (hasSymbol) {
        line = QStringLiteral("%1!%2 [+0x%3]")
                   .arg(moduleName, functionName, QString::number(rva, 16).toUpper());
    } else if (!moduleName.isEmpty()) {
        line = QStringLiteral("%1+0x%2").arg(moduleName, QString::number(rva, 16).toUpper());
    } else {
        line = QStringLiteral("0x%1").arg(QString::number(rva, 16).toUpper());
    }
    if (sourceLine > 0 && !sourceFile.isEmpty()) {
        line += QStringLiteral(" (%1:%2)").arg(sourceFile).arg(sourceLine);
    }
    return line;
}

QByteArray stripUtf8Bom(QByteArray raw)
{
    if (raw.startsWith(QByteArray::fromHex("efbbbf"))) raw.remove(0, 3);
    return raw;
}

LinearTrend computeLinearRegression(const QVector<double> &xsHours, const QVector<double> &ys)
{
    LinearTrend t;
    const int n = std::min(xsHours.size(), ys.size());
    t.count = n;
    if (n <= 0) return t;
    t.first = ys.first();
    t.last = ys.last();
    t.growth = t.last - t.first;
    t.minVal = t.maxVal = ys.first();
    for (int i = 0; i < n; ++i) {
        t.minVal = std::min(t.minVal, ys[i]);
        t.maxVal = std::max(t.maxVal, ys[i]);
    }
    if (n < 2) return t;

    double sumX = 0.0, sumY = 0.0;
    for (int i = 0; i < n; ++i) { sumX += xsHours[i]; sumY += ys[i]; }
    const double meanX = sumX / n;
    const double meanY = sumY / n;

    double ssXX = 0.0, ssYY = 0.0, ssXY = 0.0;
    for (int i = 0; i < n; ++i) {
        const double dx = xsHours[i] - meanX;
        const double dy = ys[i] - meanY;
        ssXX += dx * dx;
        ssYY += dy * dy;
        ssXY += dx * dy;
    }
    if (ssXX > 1e-12) {
        t.slope = ssXY / ssXX;
        t.intercept = meanY - t.slope * meanX;
        if (ssYY > 1e-12) {
            const double r = ssXY / std::sqrt(ssXX * ssYY);
            t.r2 = std::clamp(r * r, 0.0, 1.0);
        }
    }

    int up = 0, down = 0;
    for (int i = 1; i < n; ++i) {
        if (ys[i] > ys[i - 1] + 1e-6) ++up;
        else if (ys[i] < ys[i - 1] - 1e-6) ++down;
    }
    if (up + down > 0) t.mono = double(up) / double(up + down);
    return t;
}

bool computeBaselineEnvelope(const QVector<double> &xsHours, const QVector<double> &ys, LinearTrend *out)
{
    const int n = std::min(xsHours.size(), ys.size());
    if (n < 8 || !out) return false;
    const int bins = std::clamp(n / 6, 4, 24);
    QVector<double> bx, by;
    for (int b = 0; b < bins; ++b) {
        const int i0 = (b * n) / bins;
        const int i1 = ((b + 1) * n) / bins;
        if (i1 <= i0) continue;
        int minIdx = i0;
        for (int i = i0 + 1; i < i1; ++i) {
            if (ys[i] < ys[minIdx]) minIdx = i;
        }
        bx.append(xsHours[minIdx]);
        by.append(ys[minIdx]);
    }
    if (bx.size() < 4) return false;
    *out = computeLinearRegression(bx, by);
    return true;
}

MemVerdict analyzeSamples(const QVector<MemSample> &samples,
                          double warmupMinutes,
                          double minSteadyHours,
                          int sampleIntervalSec,
                          bool activeSegmentMode)
{
    MemVerdict verdict;
    verdict.totalSamples = samples.size();
    if (samples.isEmpty()) {
        verdict.level = -1;
        verdict.title = QStringLiteral("等待采样数据");
        verdict.reason = QStringLiteral("尚未收到采样样本。");
        return verdict;
    }

    // 1. 切分连续段（进程重启 / 采样断档 > max(3*interval, 180s)）
    struct RawSeg { QVector<MemSample> list; QString splitReason; };
    QVector<RawSeg> rawSegs;
    const double gapLimit = std::max(double(sampleIntervalSec) * 4.0, 180.0);
    double sumDt = 0.0;
    int dtCount = 0;
    for (int i = 0; i < samples.size(); ++i) {
        const MemSample &cur = samples[i];
        if (i == 0) {
            rawSegs.append({{cur}, QStringLiteral("初始段")});
            continue;
        }
        const MemSample &prev = samples[i - 1];
        const double dt = std::max(0.0, cur.elapsedSec - prev.elapsedSec);
        if (dt > 0.0) {
            sumDt += dt;
            ++dtCount;
            verdict.maxIntervalSec = std::max(verdict.maxIntervalSec, dt);
        }
        if (cur.processKey != prev.processKey && !cur.processKey.isEmpty() && !prev.processKey.isEmpty()) {
            ++verdict.restartCount;
            rawSegs.append({{cur}, QStringLiteral("进程重启")});
        } else if (cur.gap || dt > gapLimit) {
            ++verdict.gapCount;
            rawSegs.append({{cur}, QStringLiteral("采样断档")});
        } else {
            rawSegs.last().list.append(cur);
        }
    }
    if (dtCount > 0) verdict.avgIntervalSec = sumDt / dtCount;

    // 2. 逐段分析
    const double warmSec = std::max(0.0, warmupMinutes * 60.0);
    for (int si = 0; si < rawSegs.size(); ++si) {
        const auto &rs = rawSegs[si];
        SegmentAnalysis sa;
        sa.segmentIndex = si + 1;
        sa.pid = rs.list.first().pid;
        sa.processKey = rs.list.first().processKey;
        sa.startTimeText = rs.list.first().timestampText;
        sa.endTimeText = rs.list.last().timestampText;
        sa.splitReason = rs.splitReason;
        sa.totalSamples = rs.list.size();
        const double segStartSec = rs.list.first().elapsedSec;
        const double segEndSec = rs.list.last().elapsedSec;
        sa.totalHours = std::max(0.0, (segEndSec - segStartSec) / 3600.0);

        QVector<MemSample> steady;
        for (const auto &s : rs.list) {
            if ((s.elapsedSec - segStartSec) >= warmSec) steady.append(s);
        }
        if (steady.isEmpty()) {
            sa.inWarmup = true;
            sa.warmupRemainSec = std::max(0.0, warmSec - (segEndSec - segStartSec));
        } else {
            sa.steadyHours = std::max(0.0, (steady.last().elapsedSec - steady.first().elapsedSec) / 3600.0);
        }

        QVector<double> xs, ysPriv, ysWs;
        for (const auto &s : steady) {
            xs.append(s.elapsedSec / 3600.0);
            ysPriv.append(s.privateMB);
            ysWs.append(s.wsMB);
        }
        sa.priv = computeLinearRegression(xs, ysPriv);
        sa.ws = computeLinearRegression(xs, ysWs);
        sa.hasBaseline = computeBaselineEnvelope(xs, ysPriv, &sa.baseline);
        sa.handles = computeOptionalMetricTrend(steady, [](const MemSample &r) { return double(r.handles); });
        sa.threads = computeOptionalMetricTrend(steady, [](const MemSample &r) { return double(r.threads); });
        sa.gdi = computeOptionalMetricTrend(steady, [](const MemSample &r) { return double(r.gdi); });
        sa.user = computeOptionalMetricTrend(steady, [](const MemSample &r) { return double(r.user); });
        sa.gpuDedicated = computeOptionalMetricTrend(steady, [](const MemSample &r) { return r.gpuDedicatedMB; });
        sa.gpuShared = computeOptionalMetricTrend(steady, [](const MemSample &r) { return r.gpuSharedMB; });
        sa.cpu = computeOptionalMetricTrend(steady, [](const MemSample &r) { return r.cpuPercent; });

        sa.windows.append(computeSlidingWindow(steady, 15));
        sa.windows.append(computeSlidingWindow(steady, 60));
        sa.windows.append(computeSlidingWindow(steady, 180));

        if (sa.inWarmup || sa.priv.count < 5 || sa.steadyHours < minSteadyHours) {
            sa.level = -1;
            sa.title = sa.inWarmup
                ? QStringLiteral("预热中（剩余约 %1 分钟）").arg(std::max(1, int(std::ceil(sa.warmupRemainSec / 60.0))))
                : QStringLiteral("稳态观察中，暂不评级");
            sa.reason = QStringLiteral("当前稳态时长 %1 分钟，可随时开启实时堆栈追踪查看未释放分配。")
                .arg(sa.steadyHours * 60.0, 0, 'f', 1);
        } else {
            const WindowAnalysis &a = sa.windows[0]; // 15m
            const WindowAnalysis &b = sa.windows[1]; // 60m
            const WindowAnalysis &c = sa.windows[2]; // 180m
            const double rate = roundTo(sa.priv.slope, 6);
            const bool reliable = (sa.priv.r2 >= 0.45 && sa.priv.mono >= 0.55 && sa.priv.last > sa.priv.first);
            const bool high = (rate >= 5.0 && reliable);
            const bool floor = isBaselineRising(sa.hasBaseline, sa.baseline);
            const bool floorA = a.ready && isBaselineRising(a.hasBaseline, a.baseline);
            const bool floorB = b.ready && isBaselineRising(b.hasBaseline, b.baseline);
            const bool floorC = c.ready && isBaselineRising(c.hasBaseline, c.baseline);
            // 抑制低 R² 周期锯齿噪声误报：无谷值持续抬升时，要求稳态净增 >= 2 MB 且具备最低线性度或单调性
            const bool reliableSuspectSlope = (rate >= 2.0 && sa.priv.growth >= 2.0
                                               && (sa.priv.r2 >= 0.25 || sa.priv.mono >= 0.52));
            const bool suspect = (reliableSuspectSlope || floor);
            const bool ready = (a.ready && b.ready);
            double reference = c.ready ? std::max(sa.priv.slope, c.trend.slope) : sa.priv.slope;
            if (floor) reference = std::max(reference, sa.baseline.slope);

            const bool flat = ready && sa.steadyHours >= 1.5 && reference >= 0.5
                && std::abs(a.trend.slope) < 0.5 && std::abs(b.trend.slope) < 0.5
                && std::abs(b.trend.slope) <= reference / 4.0
                && std::abs(a.trend.growth) <= 1.0 && std::abs(b.trend.growth) <= 1.0
                && b.hasBaseline && std::abs(b.baseline.slope) < 0.5;

            const bool sustainedFloor = floor || floorC || (floorB && !c.ready) || (floorA && !b.ready && !c.ready);
            // 若近 60 分钟净增几乎全部集中在最后 15 分钟（前 45 分钟并未增长），本质是 15 分钟局部波动而非 60 分钟持续爬坡
            const bool bIndependentOfATail = (b.trend.growth > std::max(a.trend.growth * 1.20, a.trend.growth + 1.0));

            if (flat && (suspect || rate >= 0.5 || sa.priv.growth > 200.0)) {
                sa.level = 1;
                sa.title = QStringLiteral("增长趋稳，继续观察");
                sa.reason = QStringLiteral("近期窗口已趋于平稳，前期增长更像业务缓存热身。");
            } else if (isWindowRising(a) && isWindowRising(b) && bIndependentOfATail) {
                const bool sustained = (!c.ready || isWindowRising(c));
                sa.level = (high && sustained) ? 3 : 2;
                sa.title = (sa.level == 3) ? QStringLiteral("内存泄漏高风险") : QStringLiteral("疑似内存泄漏（持续增长）");
                sa.reason = QStringLiteral("近 15 分钟（+%1 MB/h）与 60 分钟（+%2 MB/h）窗口均呈持续上升（全段 %3 MB/h），建议直接查看实时泄漏调用栈。")
                    .arg(a.trend.slope, 0, 'f', 1).arg(b.trend.slope, 0, 'f', 1).arg(sa.priv.slope, 0, 'f', 1);
                if (rate >= 2.0 && reliable && sustained) {
                    sa.hasProjection = true;
                    sa.projection24h = sa.priv.slope * 24.0;
                }
            } else if (sustainedFloor) {
                sa.level = 2;
                sa.title = QStringLiteral("疑似内存泄漏（谷值基线持续抬高）");
                const LinearTrend *triggerBase = &sa.baseline;
                QString scopeLabel = QStringLiteral("全段");
                bool allowProj = true;
                if (floor) {
                    triggerBase = &sa.baseline;
                    scopeLabel = QStringLiteral("全段");
                } else if (floorC) {
                    triggerBase = &c.baseline;
                    scopeLabel = QStringLiteral("近 180 分钟");
                } else if (floorB) {
                    triggerBase = &b.baseline;
                    scopeLabel = QStringLiteral("近 60 分钟");
                } else {
                    triggerBase = &a.baseline;
                    scopeLabel = QStringLiteral("近 15 分钟");
                    allowProj = false;
                }
                sa.reason = QStringLiteral("各阶段最低谷值持续抬升（%1谷值斜率 +%2 MB/h，R² %3），回落不到初始水平。")
                    .arg(scopeLabel)
                    .arg(triggerBase->slope, 0, 'f', 1)
                    .arg(triggerBase->r2, 0, 'f', 2);
                if (allowProj && triggerBase->slope >= 2.0) {
                    sa.hasProjection = true;
                    sa.projection24h = triggerBase->slope * 24.0;
                }
            } else if (suspect) {
                const double totalGrowth = rs.list.last().privateMB - rs.list.first().privateMB;
                auto fmtSgn = [](double v) {
                    return QStringLiteral("%1%2").arg(v >= 0.0 ? QStringLiteral("+") : QString()).arg(v, 0, 'f', 1);
                };
                sa.level = 2;
                sa.title = QStringLiteral("疑似内存泄漏（稳态增速 %1 MB/h）").arg(sa.priv.slope, 0, 'f', 1);
                QString detail = QStringLiteral("稳态段私有内存回归斜率呈上升趋势（全程首末 %1 MB，剔除前 %2 分钟预热后稳态首末 %3 MB")
                    .arg(fmtSgn(totalGrowth))
                    .arg(warmupMinutes, 0, 'f', 0)
                    .arg(fmtSgn(sa.priv.growth));
                if (sa.hasBaseline) {
                    detail += QStringLiteral("，稳态谷值净变化 %1 MB").arg(fmtSgn(sa.baseline.growth));
                }
                detail += QStringLiteral("），建议查看实时堆栈或 64KB 泊松无偏 Hook 定位代码行。");
                sa.reason = detail;
                if (rate >= 5.0 && sa.priv.growth >= 20.0) {
                    sa.hasProjection = true;
                    sa.projection24h = sa.priv.slope * 24.0;
                }
            } else {
                const bool watch = isWindowRising(a) || isWindowRising(b) || isWindowRising(c) || floorA || floorB;
                sa.level = (watch || rate >= 0.5 || sa.priv.growth > 200.0) ? 1 : 0;
                sa.title = watch ? QStringLiteral("局部窗口增长")
                    : rate >= 0.5 ? QStringLiteral("轻微增长")
                    : sa.priv.growth > 200.0 ? QStringLiteral("总量异常增长")
                    : QStringLiteral("无明显增长");
                if (watch) {
                    QStringList wNotes;
                    if (isWindowRising(c)) {
                        wNotes.append(QStringLiteral("近 180 分钟 +%1 MB/h（R² %2）").arg(c.trend.slope, 0, 'f', 1).arg(c.trend.r2, 0, 'f', 2));
                    }
                    if (isWindowRising(b)) {
                        wNotes.append(QStringLiteral("近 60 分钟 +%1 MB/h（R² %2）").arg(b.trend.slope, 0, 'f', 1).arg(b.trend.r2, 0, 'f', 2));
                    } else if (floorB) {
                        wNotes.append(QStringLiteral("近 60 分钟谷值 +%1 MB/h（R² %2）").arg(b.baseline.slope, 0, 'f', 1).arg(b.baseline.r2, 0, 'f', 2));
                    }
                    if (isWindowRising(a)) {
                        wNotes.append(QStringLiteral("近 15 分钟 +%1 MB/h（R² %2）").arg(a.trend.slope, 0, 'f', 1).arg(a.trend.r2, 0, 'f', 2));
                    } else if (floorA) {
                        wNotes.append(QStringLiteral("近 15 分钟谷值 +%1 MB/h（R² %2）").arg(a.baseline.slope, 0, 'f', 1).arg(a.baseline.r2, 0, 'f', 2));
                    }
                    sa.reason = QStringLiteral("%1出现阶段性抬升，但更长周期（%2）整体平稳，建议结合业务活跃时段或实时泄漏堆栈核对。")
                        .arg(wNotes.join(QStringLiteral("、")),
                             c.ready ? QStringLiteral("近 180 分钟 %1%2 MB/h").arg(c.trend.slope >= 0 ? QStringLiteral("+") : QString()).arg(c.trend.slope, 0, 'f', 2)
                                     : QStringLiteral("全段 %1%2 MB/h").arg(sa.priv.slope >= 0 ? QStringLiteral("+") : QString()).arg(sa.priv.slope, 0, 'f', 2));
                } else {
                    sa.reason = QStringLiteral("稳态私有内存走势平稳，可继续观察或结合业务循环复测确认。");
                }
            }

            checkResourceAlert(sa.alerts, sa.handles, QStringLiteral("句柄"), 50.0, 100.0);
            checkResourceAlert(sa.alerts, sa.threads, QStringLiteral("线程"), 2.0, 4.0);
            checkResourceAlert(sa.alerts, sa.gdi, QStringLiteral("GDI 对象"), 20.0, 40.0);
            checkResourceAlert(sa.alerts, sa.user, QStringLiteral("USER 对象"), 20.0, 40.0);
            checkGpuAlert(sa.alerts, sa.gpuDedicated, QStringLiteral("GPU 专用显存"));
            checkGpuAlert(sa.alerts, sa.gpuShared, QStringLiteral("GPU 共享显存"));
        }
        verdict.segments.append(sa);
    }

    int chosen = verdict.segments.size() - 1;
    if (!activeSegmentMode && verdict.segments.size() > 1) {
        for (int i = verdict.segments.size() - 2; i >= 0; --i) {
            const auto &cand = verdict.segments[i];
            const auto &best = verdict.segments[chosen];
            const double ch = cand.level < 0 ? 0.0 : cand.steadyHours;
            const double bh = best.level < 0 ? 0.0 : best.steadyHours;
            if (cand.level > best.level || (cand.level == best.level && ch > bh)) chosen = i;
        }
    }
    verdict.mainSegmentIndex = chosen;
    const SegmentAnalysis &m = verdict.segments[chosen];
    verdict.ok = true;
    verdict.level = m.level;
    verdict.title = m.title;
    verdict.reason = m.reason;
    verdict.steadyHours = m.steadyHours;
    verdict.hasProjection = m.hasProjection;
    verdict.projection24h = m.projection24h;
    verdict.alerts = m.alerts;

    // 3. 分时段摘要（每 10 分钟一桶，含谷值 minPrivMB，更直观看出谷值爬坡！）
    const double bucketSec = 600.0;
    const double tStart = samples.first().elapsedSec;
    QMap<int, QVector<MemSample>> bmap;
    for (const auto &s : samples) {
        const int bi = std::max(0, int((s.elapsedSec - tStart) / bucketSec));
        bmap[bi].append(s);
    }
    for (auto it = bmap.cbegin(); it != bmap.cend(); ++it) {
        const auto &v = it.value();
        BucketSummary bs;
        bs.bucketIndex = it.key() + 1;
        bs.startTimeText = v.first().timestampText;
        bs.endTimeText = v.last().timestampText;
        bs.sampleCount = v.size();
        bs.minPrivMB = bs.maxPrivMB = v.first().privateMB;
        double sumP = 0.0, sumW = 0.0, sumH = 0.0;
        int cntH = 0;
        for (const auto &s : v) {
            bs.minPrivMB = std::min(bs.minPrivMB, s.privateMB);
            bs.maxPrivMB = std::max(bs.maxPrivMB, s.privateMB);
            sumP += s.privateMB;
            sumW += s.wsMB;
            if (s.handles >= 0) { sumH += s.handles; ++cntH; }
        }
        bs.avgPrivMB = sumP / v.size();
        bs.avgWsMB = sumW / v.size();
        bs.deltaPrivMB = v.last().privateMB - v.first().privateMB;
        if (cntH > 0) bs.avgHandles = sumH / cntH;
        verdict.buckets.append(bs);
    }
    return verdict;
}

CyclePoint createCyclePoint(const QVector<CyclePoint> &history,
                            const QVector<MemSample> &trailingThree,
                            double peakMB)
{
    CyclePoint pt;
    pt.number = history.size();
    if (trailingThree.isEmpty()) return pt;
    QVector<double> ps, ws;
    for (const auto &s : trailingThree) { ps.append(s.privateMB); ws.append(s.wsMB); }
    const MemSample &last = trailingThree.last();
    pt.timeText = last.timestampText;
    pt.elapsedSec = last.elapsedSec;
    pt.privateMB = medianOf(ps);
    pt.wsMB = medianOf(ws);
    pt.peakMB = std::max(peakMB, pt.privateMB);
    pt.handles = last.handles;
    pt.threads = last.threads;
    pt.gdi = last.gdi;
    pt.user = last.user;
    if (!history.isEmpty()) {
        const CyclePoint &prev = history.last();
        const CyclePoint &base = history.first();
        pt.deltaMB = pt.privateMB - prev.privateMB;
        pt.cumulativeMB = pt.privateMB - base.privateMB;
        if (pt.handles >= 0 && prev.handles >= 0) pt.handleDelta = pt.handles - prev.handles;
        if (pt.threads >= 0 && prev.threads >= 0) pt.threadDelta = pt.threads - prev.threads;
        if (pt.gdi >= 0 && prev.gdi >= 0) pt.gdiDelta = pt.gdi - prev.gdi;
        if (pt.user >= 0 && prev.user >= 0) pt.userDelta = pt.user - prev.user;
    }
    return pt;
}

CycleVerdict evaluateCycleGroup(const CycleGroup &group)
{
    CycleVerdict v;
    const int n = group.points.size();
    if (n < 6) {
        v.title = QStringLiteral("循环轮次不足（%1/5 轮）").arg(std::max(0, n - 1));
        v.detail = QStringLiteral("至少完成 5 轮业务循环后才会输出循环泄漏结论。");
        return v;
    }
    QVector<double> xs, ys;
    int rises = 0, tailRises = 0;
    const int rounds = n - 1;
    v.intervals = rounds;
    for (int i = 0; i < n; ++i) {
        xs.append(double(i));
        ys.append(group.points[i].privateMB);
        if (i > 0 && group.points[i].deltaMB > group.limitMB * 0.5) {
            ++rises;
            if (i > rounds - 3) ++tailRises;
        }
    }
    const LinearTrend tr = computeLinearRegression(xs, ys);
    v.slopePerCycle = tr.slope;
    v.r2 = tr.r2;
    v.rises = rises;
    v.tailRises = tailRises;

    // 剔除首轮热身，检查后段是否持续上升（过滤单轮缓存预热）
    QVector<double> tailXs, tailYs;
    for (int i = 1; i < n; ++i) { tailXs.append(double(i)); tailYs.append(group.points[i].privateMB); }
    const LinearTrend tailTr = computeLinearRegression(tailXs, tailYs);

    const bool steadyLeak = (tailTr.slope >= group.limitMB && tailTr.r2 >= 0.55 && tailRises >= 2 && rises >= std::max(3, rounds / 2));
    v.suspect = steadyLeak;
    if (steadyLeak) {
        v.title = QStringLiteral("疑似循环泄漏（每轮 +%1 MB）").arg(tailTr.slope, 0, 'f', 2);
        v.detail = QStringLiteral("剔除首轮热身后每轮净增 %1 MB（R²=%2，上升 %3/%4 轮），建议开启精准 Hook 或 ETW 设为基准再跑 3 轮直接抓代码行。")
            .arg(tailTr.slope, 0, 'f', 2).arg(tailTr.r2, 0, 'f', 2).arg(rises).arg(rounds);
    } else {
        v.title = QStringLiteral("未见持续循环泄漏");
        v.detail = QStringLiteral("首轮后每轮斜率 %1 MB/轮（R²=%2，上升 %3/%4 轮），波动更像缓存复用或偶发抖动。")
            .arg(tailTr.slope, 0, 'f', 2).arg(tailTr.r2, 0, 'f', 2).arg(rises).arg(rounds);
    }

    auto checkCycleRes = [&](const QString &name, std::function<int(const CyclePoint &)> getter, int perRoundTh) {
        int pos = 0, tot = 0;
        for (int i = 1; i < n; ++i) {
            const int d = getter(group.points[i]);
            if (d >= perRoundTh) ++pos;
            tot += d;
        }
        if (pos >= std::max(3, rounds - 1) && tot >= perRoundTh * 3) {
            v.resourceAlerts.append(QStringLiteral("%1每轮持续增加（累计 +%2）").arg(name).arg(tot));
        }
    };
    checkCycleRes(QStringLiteral("句柄"), [](const CyclePoint &p) { return p.handleDelta; }, 2);
    checkCycleRes(QStringLiteral("线程"), [](const CyclePoint &p) { return p.threadDelta; }, 1);
    checkCycleRes(QStringLiteral("GDI 对象"), [](const CyclePoint &p) { return p.gdiDelta; }, 2);
    checkCycleRes(QStringLiteral("USER 对象"), [](const CyclePoint &p) { return p.userDelta; }, 2);
    return v;
}

Layer1Diff compareLayer1Snapshots(const Layer1Snapshot &base, const Layer1Snapshot &current)
{
    Layer1Diff d;
    if (!base.ok || !current.ok) return d;
    d.valid = true;
    d.baseTimeText = base.timestampText;
    d.currentTimeText = current.timestampText;
    d.deltaPrivateTotalMB = current.privateTotalMB - base.privateTotalMB;
    d.deltaPrivateSmallMB = current.privateSmallMB - base.privateSmallMB;
    d.deltaPrivateLargeMB = current.privateLargeMB - base.privateLargeMB;
    d.deltaPrivateLargeCount = current.privateLargeCount - base.privateLargeCount;
    d.deltaMappedMB = current.mappedMB - base.mappedMB;
    d.deltaImageMB = current.imageMB - base.imageMB;
    d.deltaReserveMB = current.reserveMB - base.reserveMB;
    d.deltaTotalThreads = current.totalThreads - base.totalThreads;

    QHash<QString, int> baseTh;
    QHash<QString, QString> baseThDisplay;
    for (const auto &tm : base.threadsByModule) {
        const QString k = tm.moduleName.toLower();
        baseTh.insert(k, tm.count);
        baseThDisplay.insert(k, tm.moduleName);
    }
    QSet<QString> seenTh;
    for (const auto &tm : current.threadsByModule) {
        const QString k = tm.moduleName.toLower();
        seenTh.insert(k);
        const int delta = tm.count - baseTh.value(k, 0);
        if (delta != 0) d.threadModuleDeltas.append({tm.moduleName, delta});
    }
    for (auto it = baseTh.cbegin(); it != baseTh.cend(); ++it) {
        if (!seenTh.contains(it.key()) && it.value() > 0) {
            d.threadModuleDeltas.append({baseThDisplay.value(it.key()), -it.value()});
        }
    }
    std::sort(d.threadModuleDeltas.begin(), d.threadModuleDeltas.end(),
              [](const ThreadModuleCount &a, const ThreadModuleCount &b) { return a.count > b.count; });

    QHash<QString, double> baseMap;
    QHash<QString, QString> baseMapDisplay;
    for (const auto &mf : base.topMappedFiles) {
        const QString k = mf.name.toLower();
        baseMap.insert(k, mf.sizeMB);
        baseMapDisplay.insert(k, mf.name);
    }
    QSet<QString> seenMap;
    for (const auto &mf : current.topMappedFiles) {
        const QString k = mf.name.toLower();
        seenMap.insert(k);
        const double delta = mf.sizeMB - baseMap.value(k, 0.0);
        if (std::abs(delta) >= 1.0) d.mappedFileDeltas.append({mf.name, delta, mf.regionCount});
    }
    for (auto it = baseMap.cbegin(); it != baseMap.cend(); ++it) {
        if (!seenMap.contains(it.key()) && it.value() >= 1.0) {
            d.mappedFileDeltas.append({baseMapDisplay.value(it.key()), -it.value(), 0});
        }
    }
    std::sort(d.mappedFileDeltas.begin(), d.mappedFileDeltas.end(),
              [](const NamedSizeInfo &a, const NamedSizeInfo &b) { return a.sizeMB > b.sizeMB; });
    return d;
}

QStringList buildCrossDiagnosis(const MemVerdict &verdict,
                                const Layer1Diff &l1Diff,
                                const LiveAllocProfile *liveProfile)
{
    QStringList out;
    if (liveProfile && liveProfile->valid && !liveProfile->topFunctions.isEmpty()) {
        const auto &top = liveProfile->topFunctions.first();
        const qint64 metric = top.deltaBytes > 0 ? top.deltaBytes : top.liveBytes;
        QString loc;
        if (top.sourceLine > 0 && !top.sourceFile.isEmpty()) {
            loc = QStringLiteral("（%1:%2）").arg(QFileInfo(top.sourceFile).fileName()).arg(top.sourceLine);
        } else if (top.callerSourceLine > 0 && !top.callerSourceFile.isEmpty()) {
            loc = QStringLiteral("（调用方 %1:%2）").arg(QFileInfo(top.callerSourceFile).fileName()).arg(top.callerSourceLine);
        }
        const QString trendTag = top.sustainedGrowth
            ? QStringLiteral("（多点持续增长·高嫌疑）")
            : (top.checkpointCount < 3
                   ? QStringLiteral("（初步线索·尚待多点持续增长确认）")
                   : QStringLiteral("（波动/缓存特征·建议结合趋势复核）"));
        const QString leadTitle = top.sustainedGrowth
            ? QStringLiteral("【%1 头号定位线索】")
            : QStringLiteral("【%1 初步定位线索】");
        out.append((leadTitle + QStringLiteral("%2!%3%4 [%5]%6 净增 %7（未释放 %8 块）。"))
                       .arg(liveProfile->engine, top.module, top.function, loc, formatAllocKindZh(top.kind), trendTag,
                            formatSignedBytes(metric), QString::number(top.deltaCount > 0 ? top.deltaCount : top.liveCount)));
    }
    if (l1Diff.valid) {
        if (l1Diff.deltaPrivateLargeMB >= 10.0 && l1Diff.deltaPrivateLargeMB > l1Diff.deltaPrivateSmallMB * 1.5) {
            out.append(QStringLiteral("【虚拟内存特征】私有大块（≥1MB）净增 +%1 MB（+%2 块），明显高于小块堆变化，高度指向 VirtualAlloc / 图像点云缓存 / 驱动大块分配未释放。")
                           .arg(l1Diff.deltaPrivateLargeMB, 0, 'f', 1).arg(l1Diff.deltaPrivateLargeCount));
        } else if (l1Diff.deltaPrivateSmallMB >= 10.0) {
            out.append(QStringLiteral("【虚拟内存特征】私有小块（<1MB）净增 +%1 MB，符合常规 C++/Qt NT 堆（new / malloc / QObject）泄漏特征。")
                           .arg(l1Diff.deltaPrivateSmallMB, 0, 'f', 1));
        }
        if (l1Diff.deltaPrivateSmallMB >= 5.0
            && liveProfile && liveProfile->valid
            && liveProfile->engine.compare(QStringLiteral("ETW"), Qt::CaseInsensitive) == 0) {
            bool hasHeapStacks = false;
            for (const auto &st : liveProfile->stacks) {
                if (st.kind.compare(QStringLiteral("Heap"), Qt::CaseInsensitive) == 0
                    || st.kind.compare(QStringLiteral("CRT"), Qt::CaseInsensitive) == 0) {
                    hasHeapStacks = true;
                    break;
                }
            }
            if (!hasHeapStacks) {
                out.append(QStringLiteral("【ETW 小块堆盲区提示】Layer 1 显示私有小块堆净增 +%1 MB，但当前零侵入 ETW 未捕获到小块 Heap 调用栈（Windows 默认不对已运行进程发送细粒度小块堆事件）。"
                                          "如需精准定位到具体代码函数与源码行号，请在「高级设置」中热切换为「研发低开销 Hook（64KB 泊松无偏采样）」并点击「设为对比基准」。")
                               .arg(l1Diff.deltaPrivateSmallMB, 0, 'f', 1));
            }
        }
        if (l1Diff.deltaMappedMB >= 20.0) {
            out.append(QStringLiteral("【映射内存特征】Mapped 映射内存净增 +%1 MB，请检查文件映射（CreateFileMapping）或共享内存是否未关闭。")
                           .arg(l1Diff.deltaMappedMB, 0, 'f', 1));
        }
        if (l1Diff.deltaTotalThreads >= 4 && !l1Diff.threadModuleDeltas.isEmpty()) {
            const auto &tm = l1Diff.threadModuleDeltas.first();
            if (tm.count > 0) {
                out.append(QStringLiteral("【线程泄漏归因】进程线程净增 +%1，主要来源模块为 %2（+%3 线程），请检查线程退出条件与句柄释放。")
                               .arg(l1Diff.deltaTotalThreads).arg(tm.moduleName).arg(tm.count));
            }
        }
    }
    for (const QString &a : verdict.alerts) {
        out.append(QStringLiteral("【资源告警】") + a);
    }
    if (out.isEmpty()) {
        out.append(QStringLiteral("当前未检测到显著异常泄漏线索；如需快速验证某业务功能，可使用「设为对比基准」并重复执行 3~5 次操作。"));
    }
    return out;
}

bool isRuntimeModuleName(const QString &name)
{
    const QString m = name.trimmed().toLower();
    return m.isEmpty()
        || m == QStringLiteral("ntdll.dll") || m == QStringLiteral("kernelbase.dll")
        || m == QStringLiteral("kernel32.dll") || m == QStringLiteral("user32.dll")
        || m == QStringLiteral("gdi32.dll") || m == QStringLiteral("gdi32full.dll")
        || m == QStringLiteral("combase.dll") || m == QStringLiteral("ole32.dll")
        || m == QStringLiteral("oleaut32.dll") || m == QStringLiteral("win32u.dll")
        || m == QStringLiteral("rpcrt4.dll") || m == QStringLiteral("sechost.dll")
        || m == QStringLiteral("advapi32.dll") || m == QStringLiteral("rrsmemhook64.dll")
        || m == QStringLiteral("dxcore.dll") || m == QStringLiteral("dxgi.dll")
        || m == QStringLiteral("opengl32.dll") || m == QStringLiteral("d3d11.dll")
        || m == QStringLiteral("qwindows.dll")
        || m.startsWith(QStringLiteral("ig9icd")) || m.startsWith(QStringLiteral("ig11icd"))
        || m.startsWith(QStringLiteral("nvoglv")) || m.startsWith(QStringLiteral("atio6axx"))
        || m.startsWith(QStringLiteral("ucrtbase")) || m.startsWith(QStringLiteral("msvcr"))
        || m.startsWith(QStringLiteral("msvcp")) || m.startsWith(QStringLiteral("vcruntime"))
        || m.startsWith(QStringLiteral("qt5")) || m.startsWith(QStringLiteral("qt6"));
}

LiveAllocProfile parseLiveStacksJson(const QByteArray &jsonBytes, QString *error)
{
    LiveAllocProfile p;
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(stripUtf8Bom(jsonBytes), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error) *error = QStringLiteral("无法解析 live_stacks.json：%1").arg(pe.errorString());
        return p;
    }
    const QJsonObject root = doc.object();
    p.valid = true;
    p.engine = root.value(QStringLiteral("engine")).toString(QStringLiteral("ETW"));
    p.pid = static_cast<quint32>(root.value(QStringLiteral("pid")).toDouble());
    p.timestampText = root.value(QStringLiteral("time")).toString();
    p.sampleBytes = static_cast<quint64>(root.value(QStringLiteral("sample_bytes")).toDouble());
    p.totalAllocEvents = static_cast<quint64>(root.value(QStringLiteral("total_alloc_events")).toDouble());
    p.totalFreeEvents = static_cast<quint64>(root.value(QStringLiteral("total_free_events")).toDouble());
    p.lostEvents = static_cast<quint64>(root.value(QStringLiteral("lost_events")).toDouble());
    p.totalLiveBytes = static_cast<qint64>(root.value(QStringLiteral("total_live_bytes")).toDouble());
    p.totalLiveCount = static_cast<qint64>(root.value(QStringLiteral("total_live_count")).toDouble());
    p.totalDeltaBytes = static_cast<qint64>(root.value(QStringLiteral("total_delta_bytes")).toDouble());
    p.totalDeltaCount = static_cast<qint64>(root.value(QStringLiteral("total_delta_count")).toDouble());

    for (const QJsonValue &mv : root.value(QStringLiteral("modules")).toArray()) {
        const QJsonObject mo = mv.toObject();
        AgentModuleEntry m;
        m.name = mo.value(QStringLiteral("name")).toString();
        m.fullPath = mo.value(QStringLiteral("path")).toString();
        m.baseAddress = static_cast<quint64>(mo.value(QStringLiteral("base")).toDouble());
        m.size = static_cast<quint64>(mo.value(QStringLiteral("size")).toDouble());
        m.pdbName = mo.value(QStringLiteral("pdb")).toString();
        m.guidAge = mo.value(QStringLiteral("guid_age")).toString();
        m.fileVersion = mo.value(QStringLiteral("file_version")).toString();
        m.peTimestamp = mo.value(QStringLiteral("pe_timestamp")).toString();
        m.fileMtime = mo.value(QStringLiteral("file_mtime")).toString();
        m.fileSize = static_cast<quint64>(mo.value(QStringLiteral("file_size")).toDouble());
        p.modules.append(m);
    }

    for (const QJsonValue &sv : root.value(QStringLiteral("stacks")).toArray()) {
        const QJsonObject so = sv.toObject();
        AllocStackRecord st;
        st.kind = so.value(QStringLiteral("kind")).toString(QStringLiteral("Heap"));
        st.liveBytes = static_cast<qint64>(so.value(QStringLiteral("live_bytes")).toDouble());
        st.liveCount = static_cast<qint64>(so.value(QStringLiteral("live_count")).toDouble());
        st.deltaBytes = static_cast<qint64>(so.value(QStringLiteral("delta_bytes")).toDouble());
        st.deltaCount = static_cast<qint64>(so.value(QStringLiteral("delta_count")).toDouble());
        st.ageSec = static_cast<qint64>(so.value(QStringLiteral("age_sec")).toDouble());
        for (const QJsonValue &fv : so.value(QStringLiteral("frames")).toArray()) {
            const QJsonArray fa = fv.toArray();
            if (fa.size() >= 2) {
                st.rawFrames.append({fa[0].toInt(-1), static_cast<quint64>(fa[1].toDouble())});
            }
        }
        p.stacks.append(st);
    }
    rebuildFunctionSummaries(p);
    return p;
}

QString formatModuleVersionBrief(const AgentModuleEntry &mod)
{
    QStringList parts;
    if (!mod.fileVersion.isEmpty()) parts.append(QStringLiteral("v") + mod.fileVersion);
    const QString timeStr = !mod.fileMtime.isEmpty() ? mod.fileMtime : mod.peTimestamp;
    if (!timeStr.isEmpty()) parts.append(timeStr.left(16));
    if (parts.isEmpty() && !mod.guidAge.isEmpty()) {
        parts.append(QStringLiteral("RSDS ") + mod.guidAge.left(8));
    }
    return parts.isEmpty() ? QStringLiteral("—") : parts.join(QStringLiteral(" · "));
}

QString allocFunctionHistoryKey(const AllocFunctionSummary &fn)
{
    return fn.module.toLower() + QLatin1Char('!') + fn.function + QLatin1Char('|') + fn.kind;
}

static void sortFunctionsAndRebuildModules(LiveAllocProfile &profile)
{
    QHash<QString, QString> modVerMap;
    for (const auto &m : profile.modules) {
        if (!m.name.isEmpty()) modVerMap.insert(m.name.toLower(), formatModuleVersionBrief(m));
    }
    for (auto &fn : profile.topFunctions) {
        fn.moduleVersion = modVerMap.value(fn.module.toLower(), QStringLiteral("—"));
    }

    std::sort(profile.topFunctions.begin(), profile.topFunctions.end(),
              [](const AllocFunctionSummary &a, const AllocFunctionSummary &b) {
                  if (a.sustainedGrowth != b.sustainedGrowth) return a.sustainedGrowth > b.sustainedGrowth;
                  if (a.deltaBytes != b.deltaBytes) return a.deltaBytes > b.deltaBytes;
                  return a.liveBytes > b.liveBytes;
              });

    profile.topModules.clear();
    QHash<QString, int> modIdx;
    for (const auto &fn : profile.topFunctions) {
        const QString key = fn.module.toLower();
        int pos = modIdx.value(key, -1);
        if (pos < 0) {
            pos = profile.topModules.size();
            modIdx.insert(key, pos);
            AllocModuleSummary ms;
            ms.module = fn.module;
            ms.moduleVersion = modVerMap.value(key, QStringLiteral("—"));
            ms.topFunction = fn.function;
            profile.topModules.append(ms);
        }
        auto &ms = profile.topModules[pos];
        ms.liveBytes += fn.liveBytes;
        // 仅汇总正向未释放净增，避免基准前启动缓存释放（负 delta）在 Top-80 截断边界进出时掩盖同模块真实泄漏函数
        if (fn.deltaBytes > 0) ms.deltaBytes += fn.deltaBytes;
        ms.liveCount += fn.liveCount;
        if (fn.deltaCount > 0) ms.deltaCount += fn.deltaCount;
        ms.functionCount += 1;
        ms.hasSustained = ms.hasSustained || fn.sustainedGrowth;
    }
    std::sort(profile.topModules.begin(), profile.topModules.end(),
              [](const AllocModuleSummary &a, const AllocModuleSummary &b) {
                  if (a.hasSustained != b.hasSustained) return a.hasSustained > b.hasSustained;
                  if (a.deltaBytes != b.deltaBytes) return a.deltaBytes > b.deltaBytes;
                  return a.liveBytes > b.liveBytes;
              });
}

void rebuildFunctionSummaries(LiveAllocProfile &profile)
{
    profile.topFunctions.clear();
    QHash<QString, int> idxByKey;
    for (const auto &st : profile.stacks) {
        const QString mod = st.ownerModule.isEmpty() ? QStringLiteral("[未知模块]") : st.ownerModule;
        const QString fn = st.ownerFunction.isEmpty() ? QStringLiteral("[未知函数]") : st.ownerFunction;
        const QString key = mod.toLower() + QLatin1Char('!') + fn + QLatin1Char('|') + st.kind;
        int pos = idxByKey.value(key, -1);
        if (pos < 0) {
            pos = profile.topFunctions.size();
            idxByKey.insert(key, pos);
            AllocFunctionSummary agg;
            agg.module = mod;
            agg.function = fn;
            agg.kind = st.kind;
            agg.sourceFile = st.ownerSourceFile;
            agg.sourceLine = st.ownerSourceLine;
            agg.hasSymbol = st.ownerHasSymbol;
            profile.topFunctions.append(agg);
        }
        auto &agg = profile.topFunctions[pos];
        agg.liveBytes += st.liveBytes;
        agg.liveCount += st.liveCount;
        agg.deltaBytes += st.deltaBytes;
        agg.deltaCount += st.deltaCount;
        agg.maxAgeSec = std::max(agg.maxAgeSec, st.ageSec);
        if (agg.sourceLine <= 0 && st.ownerSourceLine > 0) {
            agg.sourceFile = st.ownerSourceFile;
            agg.sourceLine = st.ownerSourceLine;
        }
        if (agg.sourceLine <= 0 && agg.callerSourceLine <= 0) {
            if (st.callerSourceLine > 0 && !st.callerSourceFile.isEmpty()) {
                agg.callerModule = st.callerModule;
                agg.callerFunction = st.callerFunction;
                agg.callerSourceFile = st.callerSourceFile;
                agg.callerSourceLine = st.callerSourceLine;
            } else if (!st.frames.isEmpty()) {
                const int startFi = std::max(0, st.ownerFrameIndex + 1);
                for (int fi = startFi; fi < st.frames.size(); ++fi) {
                    const auto &cf = st.frames[fi];
                    if (!cf.isRuntime && cf.sourceLine > 0 && !cf.sourceFile.isEmpty()) {
                        agg.callerModule = cf.moduleName;
                        agg.callerFunction = cf.functionName;
                        agg.callerSourceFile = cf.sourceFile;
                        agg.callerSourceLine = cf.sourceLine;
                        break;
                    }
                }
            }
        }
        if (agg.stacks.size() < 8) agg.stacks.append(st);
    }
    sortFunctionsAndRebuildModules(profile);
}

void recordFunctionCheckpointRound(QHash<QString, QVector<qint64>> &history, const LiveAllocProfile &profile)
{
    QHash<QString, qint64> present;
    present.reserve(profile.topFunctions.size());
    for (const auto &fn : profile.topFunctions) {
        present.insert(allocFunctionHistoryKey(fn), fn.deltaBytes);
    }
    // 对此前出现过但本轮已释放跌出 Top-80 快照的函数显式补 0，防止瞬态往复缓存伪装成单调持续增长
    for (auto it = history.begin(); it != history.end(); ++it) {
        if (!present.contains(it.key())) {
            it.value().append(0);
        }
    }
    for (auto it = present.cbegin(); it != present.cend(); ++it) {
        history[it.key()].append(it.value());
    }
}

void compactFunctionCheckpoints(QHash<QString, QVector<qint64>> &history, int compactThreshold)
{
    const int minKeep = std::max(4, compactThreshold);
    for (auto it = history.begin(); it != history.end(); ++it) {
        QVector<qint64> &vec = it.value();
        if (vec.size() < minKeep) continue;
        QVector<qint64> next;
        next.reserve(vec.size() / 2 + 2);
        for (int i = 0; i < vec.size(); i += 2) {
            next.append(vec[i]);
        }
        if ((vec.size() - 1) % 2 != 0) {
            next.append(vec.last());
        }
        vec = std::move(next);
    }
}

void annotateSustainedGrowth(LiveAllocProfile &profile, const QHash<QString, QVector<qint64>> &history)
{
    for (auto &fn : profile.topFunctions) {
        const QVector<qint64> pts = history.value(allocFunctionHistoryKey(fn));
        fn.checkpointCount = pts.size();
        fn.risingSteps = 0;
        fn.sustainedGrowth = false;
        if (pts.size() < 3) continue;

        const int intervals = pts.size() - 1;
        int nonDec = 0;
        int strictRise = 0;
        qint64 runningPeak = pts.first();
        bool hadMajorDrop = false;
        for (int i = 1; i < pts.size(); ++i) {
            if (pts[i] >= pts[i - 1]) ++nonDec;
            if (pts[i] > pts[i - 1]) ++strictRise;
            if (runningPeak >= 65536 && pts[i] < runningPeak / 2) {
                hadMajorDrop = true;
            }
            if (pts[i] > runningPeak) runningPeak = pts[i];
        }
        fn.risingSteps = strictRise;

        const bool netPositive = (pts.last() > pts.first()) && (pts.last() > 0);
        const bool mostlyMonotonic = (double(nonDec) / double(intervals) >= 0.70) && (strictRise >= 2);
        const bool holdsNearPeak = (runningPeak > 0) && (double(pts.last()) >= double(runningPeak) * 0.70);
        fn.sustainedGrowth = netPositive && mostlyMonotonic && holdsNearPeak && !hadMajorDrop;
    }
    sortFunctionsAndRebuildModules(profile);
}

QString csvHeaderLine()
{
    return QStringLiteral("idx,ts,elapsed_s,pid,process_key,priv_mb,ws_mb,handles,threads,gdi,user,cpu_pct,gpu_ded_mb,gpu_shr_mb,gap,batch");
}

QString formatSampleCsvLine(const MemSample &s)
{
    auto optInt = [](int v) { return v < 0 ? QString() : QString::number(v); };
    auto optDbl = [](double v, int p) { return v < 0.0 ? QString() : QString::number(v, 'f', p); };
    return QStringLiteral("%1,%2,%3,%4,%5,%6,%7,%8,%9,%10,%11,%12,%13,%14,%15,%16")
        .arg(s.idx).arg(s.timestampText).arg(s.elapsedSec, 0, 'f', 1).arg(s.pid).arg(s.processKey)
        .arg(s.privateMB, 0, 'f', 2).arg(s.wsMB, 0, 'f', 2)
        .arg(optInt(s.handles), optInt(s.threads), optInt(s.gdi), optInt(s.user),
             optDbl(s.cpuPercent, 1), optDbl(s.gpuDedicatedMB, 2), optDbl(s.gpuSharedMB, 2))
        .arg(s.gap ? 1 : 0).arg(s.batch);
}

bool parseSampleCsvLine(const QString &line, MemSample *out)
{
    if (!out) return false;
    const QString t = line.trimmed();
    if (t.isEmpty() || t.startsWith(QStringLiteral("idx,"))) return false;
    const QStringList cols = t.split(',');
    if (cols.size() < 12) return false;
    bool ok = false;
    MemSample s;
    s.idx = cols[0].toInt(&ok);
    if (!ok) return false;
    s.timestampText = cols[1].trimmed();
    const QDateTime dt = QDateTime::fromString(s.timestampText, QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    if (dt.isValid()) s.timestampUtcMs = dt.toMSecsSinceEpoch();
    s.elapsedSec = cols[2].toDouble();
    s.pid = cols[3].toUInt();
    s.processKey = cols[4].trimmed();
    s.privateMB = cols[5].toDouble();
    s.wsMB = cols[6].toDouble();
    auto parseOptInt = [&](int c) { return (c < cols.size() && !cols[c].trimmed().isEmpty()) ? cols[c].toInt() : -1; };
    auto parseOptDbl = [&](int c) { return (c < cols.size() && !cols[c].trimmed().isEmpty()) ? cols[c].toDouble() : -1.0; };
    s.handles = parseOptInt(7);
    s.threads = parseOptInt(8);
    s.gdi = parseOptInt(9);
    s.user = parseOptInt(10);
    s.cpuPercent = parseOptDbl(11);
    s.gpuDedicatedMB = parseOptDbl(12);
    s.gpuSharedMB = parseOptDbl(13);
    s.gap = (cols.size() > 14 && cols[14].toInt() != 0);
    s.batch = (cols.size() > 15) ? cols[15].toInt() : 0;
    *out = s;
    return true;
}

QVector<MemSample> loadSamplesFromCsv(const QString &csvPath)
{
    QVector<MemSample> out;
    QFile f(csvPath);
    if (!f.open(QIODevice::ReadOnly)) return out;
    const QByteArray raw = stripUtf8Bom(f.readAll());
    for (const QByteArray &lineBytes : raw.split('\n')) {
        MemSample s;
        if (parseSampleCsvLine(QString::fromUtf8(lineBytes), &s)) out.append(s);
    }
    return out;
}

Layer1Snapshot layer1FromJson(const QJsonObject &obj)
{
    Layer1Snapshot s;
    s.ok = obj.value(QStringLiteral("ok")).toBool();
    s.error = obj.value(QStringLiteral("error")).toString();
    s.timestampText = obj.value(QStringLiteral("ts")).toString();
    s.pid = static_cast<quint32>(obj.value(QStringLiteral("pid")).toDouble());
    s.privateTotalMB = obj.value(QStringLiteral("privateTotalMB")).toDouble();
    s.privateSmallMB = obj.value(QStringLiteral("privateSmallMB")).toDouble();
    s.privateLargeMB = obj.value(QStringLiteral("privateLargeMB")).toDouble();
    s.privateLargeCount = obj.value(QStringLiteral("privateLargeCount")).toInt();
    s.mappedMB = obj.value(QStringLiteral("mappedMB")).toDouble();
    s.imageMB = obj.value(QStringLiteral("imageMB")).toDouble();
    s.reserveMB = obj.value(QStringLiteral("reserveMB")).toDouble();
    s.moduleCount = obj.value(QStringLiteral("moduleCount")).toInt();
    s.totalThreads = obj.value(QStringLiteral("totalThreads")).toInt();
    for (const auto &v : obj.value(QStringLiteral("threadsByModule")).toArray()) {
        const auto o = v.toObject();
        s.threadsByModule.append({o.value(QStringLiteral("module")).toString(), o.value(QStringLiteral("count")).toInt()});
    }
    for (const auto &v : obj.value(QStringLiteral("topLargePrivate")).toArray()) {
        const auto o = v.toObject();
        s.topLargePrivate.append({o.value(QStringLiteral("base")).toString(), o.value(QStringLiteral("sizeMB")).toDouble(), o.value(QStringLiteral("protect")).toString()});
    }
    for (const auto &v : obj.value(QStringLiteral("topMappedFiles")).toArray()) {
        const auto o = v.toObject();
        s.topMappedFiles.append({o.value(QStringLiteral("name")).toString(), o.value(QStringLiteral("sizeMB")).toDouble(), o.value(QStringLiteral("regions")).toInt()});
    }
    return s;
}

QJsonObject layer1ToJson(const Layer1Snapshot &s)
{
    QJsonObject o;
    o.insert(QStringLiteral("ok"), s.ok);
    o.insert(QStringLiteral("ts"), s.timestampText);
    o.insert(QStringLiteral("pid"), qint64(s.pid));
    o.insert(QStringLiteral("privateTotalMB"), s.privateTotalMB);
    o.insert(QStringLiteral("privateSmallMB"), s.privateSmallMB);
    o.insert(QStringLiteral("privateLargeMB"), s.privateLargeMB);
    o.insert(QStringLiteral("privateLargeCount"), s.privateLargeCount);
    o.insert(QStringLiteral("mappedMB"), s.mappedMB);
    o.insert(QStringLiteral("imageMB"), s.imageMB);
    o.insert(QStringLiteral("reserveMB"), s.reserveMB);
    o.insert(QStringLiteral("moduleCount"), s.moduleCount);
    o.insert(QStringLiteral("totalThreads"), s.totalThreads);
    QJsonArray thArr;
    for (const auto &tm : s.threadsByModule) {
        thArr.append(QJsonObject{{QStringLiteral("module"), tm.moduleName}, {QStringLiteral("count"), tm.count}});
    }
    o.insert(QStringLiteral("threadsByModule"), thArr);
    return o;
}

QJsonObject manifestToJson(const MemRunManifest &m)
{
    QJsonObject o;
    o.insert(QStringLiteral("run_id"), m.runId);
    o.insert(QStringLiteral("target_mode"), m.targetMode);
    o.insert(QStringLiteral("host_id"), m.hostId);
    o.insert(QStringLiteral("host_name"), m.hostName);
    o.insert(QStringLiteral("server"), m.server);
    o.insert(QStringLiteral("share_path"), m.sharePath);
    o.insert(QStringLiteral("process_name"), m.processName);
    o.insert(QStringLiteral("process_path"), m.processPath);
    o.insert(QStringLiteral("process_version"), m.processVersion);
    o.insert(QStringLiteral("host_system_summary"), m.hostSystemSummary);
    o.insert(QStringLiteral("top_suspect_summary"), m.topSuspectSummary);
    o.insert(QStringLiteral("pid"), qint64(m.pid));
    o.insert(QStringLiteral("arch"), m.arch);
    o.insert(QStringLiteral("stack_engine"), m.stackEngine);
    o.insert(QStringLiteral("started_at"), m.startedAt);
    o.insert(QStringLiteral("ended_at"), m.endedAt);
    o.insert(QStringLiteral("duration_hours"), m.durationHours);
    o.insert(QStringLiteral("risk_level"), m.riskLevel);
    o.insert(QStringLiteral("verdict_title"), m.verdictTitle);
    o.insert(QStringLiteral("priv_delta_mb"), m.privDeltaMB);
    o.insert(QStringLiteral("priv_slope_mbh"), m.privSlopeMBh);
    o.insert(QStringLiteral("sample_count"), m.sampleCount);
    o.insert(QStringLiteral("stack_count"), m.stackCount);
    o.insert(QStringLiteral("cycle_group_count"), m.cycleGroupCount);
    o.insert(QStringLiteral("csv_file"), m.csvFile);
    o.insert(QStringLiteral("layer1_file"), m.layer1File);
    o.insert(QStringLiteral("live_stacks_file"), m.liveStacksFile);
    o.insert(QStringLiteral("final_report_html"), m.finalReportHtml);
    o.insert(QStringLiteral("completed"), m.completed);
    return o;
}

MemRunManifest manifestFromJson(const QJsonObject &o)
{
    MemRunManifest m;
    m.runId = o.value(QStringLiteral("run_id")).toString();
    m.targetMode = o.value(QStringLiteral("target_mode")).toString();
    m.hostId = o.value(QStringLiteral("host_id")).toString();
    m.hostName = o.value(QStringLiteral("host_name")).toString();
    m.server = o.value(QStringLiteral("server")).toString();
    m.sharePath = o.value(QStringLiteral("share_path")).toString();
    m.processName = o.value(QStringLiteral("process_name")).toString();
    m.processPath = o.value(QStringLiteral("process_path")).toString();
    m.processVersion = o.value(QStringLiteral("process_version")).toString();
    m.hostSystemSummary = o.value(QStringLiteral("host_system_summary")).toString();
    m.topSuspectSummary = o.value(QStringLiteral("top_suspect_summary")).toString();
    m.pid = static_cast<quint32>(o.value(QStringLiteral("pid")).toDouble());
    m.arch = o.value(QStringLiteral("arch")).toString();
    m.stackEngine = o.value(QStringLiteral("stack_engine")).toString();
    m.startedAt = o.value(QStringLiteral("started_at")).toString();
    m.endedAt = o.value(QStringLiteral("ended_at")).toString();
    m.durationHours = o.value(QStringLiteral("duration_hours")).toDouble();
    m.riskLevel = o.value(QStringLiteral("risk_level")).toInt(-1);
    m.verdictTitle = o.value(QStringLiteral("verdict_title")).toString();
    m.privDeltaMB = o.value(QStringLiteral("priv_delta_mb")).toDouble();
    m.privSlopeMBh = o.value(QStringLiteral("priv_slope_mbh")).toDouble();
    m.sampleCount = o.value(QStringLiteral("sample_count")).toInt();
    m.stackCount = o.value(QStringLiteral("stack_count")).toInt();
    m.cycleGroupCount = o.value(QStringLiteral("cycle_group_count")).toInt();
    m.csvFile = o.value(QStringLiteral("csv_file")).toString();
    m.layer1File = o.value(QStringLiteral("layer1_file")).toString();
    m.liveStacksFile = o.value(QStringLiteral("live_stacks_file")).toString();
    m.finalReportHtml = o.value(QStringLiteral("final_report_html")).toString();
    m.completed = o.value(QStringLiteral("completed")).toBool();
    return m;
}

QString formatBytes(qint64 bytes)
{
    const double absB = std::abs(double(bytes));
    if (absB >= 1024.0 * 1024.0 * 1024.0) return QStringLiteral("%1 GB").arg(double(bytes) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 2);
    if (absB >= 1024.0 * 1024.0) return QStringLiteral("%1 MB").arg(double(bytes) / (1024.0 * 1024.0), 0, 'f', 2);
    if (absB >= 1024.0) return QStringLiteral("%1 KB").arg(double(bytes) / 1024.0, 0, 'f', 1);
    return QStringLiteral("%1 B").arg(bytes);
}

QString formatSignedBytes(qint64 bytes)
{
    const QString s = formatBytes(std::abs(bytes));
    if (bytes > 0) return QLatin1Char('+') + s;
    if (bytes < 0) return QLatin1Char('-') + s;
    return s;
}

QString formatDurationHms(double seconds)
{
    const qint64 tot = std::max<qint64>(0, qint64(std::llround(seconds)));
    const qint64 h = tot / 3600;
    const qint64 m = (tot % 3600) / 60;
    const qint64 s = tot % 60;
    return QStringLiteral("%1:%2:%3").arg(h, 2, 10, QLatin1Char('0')).arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'));
}

QString riskBadgeColorHex(int level)
{
    switch (level) {
    case 3: return QStringLiteral("#DC2626");
    case 2: return QStringLiteral("#EA580C");
    case 1: return QStringLiteral("#D97706");
    case 0: return QStringLiteral("#16A34A");
    default: return QStringLiteral("#64748B");
    }
}

QString dataRootDirectory()
{
    const QString base = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    const QString dir = QDir(base.isEmpty() ? QDir::tempPath() : base).filePath(QStringLiteral("MemMonitor"));
    QDir().mkpath(dir);
    return dir;
}

ReconnectResult resolveReconnectTarget(const QVector<TargetProcessInfo> &processes,
                                       const QString &expectedName,
                                       const QString &expectedPath,
                                       const QSet<quint32> &excludePids)
{
    ReconnectResult res;
    const QString wantName = expectedName.trimmed().toLower();
    const QString wantPath = normalizedLocalDir(expectedPath);
    if (wantName.isEmpty()) return res;

    QVector<TargetProcessInfo> nameHits, pathHits;
    for (const auto &p : processes) {
        if (excludePids.contains(p.pid)) continue;
        if (p.name.trimmed().toLower() != wantName) continue;
        nameHits.append(p);
        if (!wantPath.isEmpty() && normalizedLocalDir(p.imagePath) == wantPath) pathHits.append(p);
    }
    if (pathHits.size() == 1) {
        res.decision = ReconnectDecision::UniqueMatch;
        res.matched = pathHits.first();
        return res;
    }
    if (nameHits.size() == 1) {
        res.decision = ReconnectDecision::UniqueMatch;
        res.matched = nameHits.first();
        return res;
    }
    if (nameHits.size() > 1) {
        res.decision = ReconnectDecision::Ambiguous;
        res.candidates = nameHits;
    }
    return res;
}

QVector<ActiveMonitorInfo> findSyncConflictingMonitors(const QVector<ActiveMonitorInfo> &activeMonitors,
                                                       const QVector<HostEntry> &targetHosts,
                                                       const QString &localReleaseDir)
{
    QVector<ActiveMonitorInfo> conflicts;
    const QString normRel = normalizedLocalDir(localReleaseDir);
    const QString localComputer = qEnvironmentVariable("COMPUTERNAME", QSysInfo::machineHostName()).trimmed();
    for (const auto &m : activeMonitors) {
        bool hit = false;
        if (m.isLocal) {
            const QString procDir = !m.processPath.isEmpty()
                ? normalizedLocalDir(QFileInfo(m.processPath).absolutePath())
                : QString();
            if (!procDir.isEmpty()) {
                for (const auto &h : targetHosts) {
                    const QString hSrv = extractServerFromUnc(h.sharePath);
                    if (hSrv.isEmpty()) {
                        // 同步写入目标本身就是本机物理/映射目录：仅当被监控进程位于该目标目录内才冲突
                        const QString targetDir = normalizedLocalDir(h.sharePath);
                        if (!targetDir.isEmpty()
                            && (procDir == targetDir || procDir.startsWith(targetDir + QLatin1Char('\\')))) {
                            hit = true;
                            break;
                        }
                    } else if (hSrv == QStringLiteral("127.0.0.1")
                               || hSrv.compare(QStringLiteral("localhost"), Qt::CaseInsensitive) == 0
                               || hSrv == QStringLiteral(".")
                               || (!localComputer.isEmpty() && hSrv.compare(localComputer, Qt::CaseInsensitive) == 0)) {
                        // 回环 UNC 指向当前本机共享：若被监控进程位于本地发布目录内，可能就是同一共享物理目录
                        if (!normRel.isEmpty()
                            && (procDir == normRel || procDir.startsWith(normRel + QLatin1Char('\\')))) {
                            hit = true;
                            break;
                        }
                    }
                    // 向其他远端主机（如 \\OTHER-HOST\share）单向外发同步仅读取本机文件，不会覆盖本机被监控进程，不构成冲突
                }
            }
        } else {
            for (const auto &h : targetHosts) {
                if (!m.hostId.isEmpty() && m.hostId == h.id) { hit = true; break; }
                const QString hSrv = extractServerFromUnc(h.sharePath);
                if (!m.server.isEmpty() && !hSrv.isEmpty() && m.server.compare(hSrv, Qt::CaseInsensitive) == 0) {
                    hit = true;
                    break;
                }
            }
        }
        if (hit) conflicts.append(m);
    }
    return conflicts;
}

double normalizeCpuPercent(double rawCpuPercent, int hostCpuCores)
{
    if (rawCpuPercent < 0.0) return -1.0;
    if (hostCpuCores > 0) {
        return std::clamp(rawCpuPercent / double(hostCpuCores), 0.0, 100.0);
    }
    return rawCpuPercent;
}

int parseHostCpuCoresFromSummary(const QString &hostSystemSummary)
{
    const int idx = hostSystemSummary.indexOf(QStringLiteral("核 CPU"));
    if (idx <= 0) return 0;
    int end = idx - 1;
    while (end >= 0 && hostSystemSummary[end].isSpace()) --end;
    int start = end;
    while (start >= 0 && hostSystemSummary[start].isDigit()) --start;
    if (start == end) return 0;
    bool ok = false;
    const int cores = hostSystemSummary.mid(start + 1, end - start).toInt(&ok);
    return (ok && cores > 0) ? cores : 0;
}

CpuUsageSummary summarizeCpuUsage(const QVector<MemSample> &samples, int hostCpuCores)
{
    CpuUsageSummary out;
    out.normalized = (hostCpuCores > 0);
    double sum = 0.0;
    for (const auto &s : samples) {
        const double v = normalizeCpuPercent(s.cpuPercent, hostCpuCores);
        if (v < 0.0) continue;
        if (!out.valid) {
            out.valid = true;
            out.max = v;
        } else if (v > out.max) {
            out.max = v;
        }
        out.current = v;
        sum += v;
        ++out.sampleCount;
    }
    if (out.sampleCount > 0) {
        out.avg = sum / double(out.sampleCount);
    }
    return out;
}

QString formatAllocKindZh(const QString &kind)
{
    if (kind.compare(QStringLiteral("CRT"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("CRT（C/C++ 堆）");
    }
    if (kind.compare(QStringLiteral("Heap"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("Heap（系统堆）");
    }
    if (kind.compare(QStringLiteral("VirtualAlloc"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("VirtualAlloc（大块内存）");
    }
    if (kind.compare(QStringLiteral("CoTaskMem"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("CoTaskMem（COM 堆）");
    }
    if (kind.compare(QStringLiteral("Other"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("Other（其他）");
    }
    return kind;
}

QString formatAllocKindTip(const QString &kind)
{
    if (kind.compare(QStringLiteral("CRT"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("CRT（C/C++ 运行库堆）：代码里常规 new、malloc、calloc、std::vector 等分配的堆内存，业务泄漏最常见。");
    }
    if (kind.compare(QStringLiteral("Heap"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("Heap（Windows 系统堆）：直接调用 HeapAlloc / HeapReAlloc 分配的原生堆内存（常见于系统 DLL 或第三方 SDK）。");
    }
    if (kind.compare(QStringLiteral("VirtualAlloc"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("VirtualAlloc（大块虚拟内存）：直接向系统申请的大块内存（常见于大图、点云、相机或驱动缓冲）。");
    }
    if (kind.compare(QStringLiteral("CoTaskMem"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("CoTaskMem（COM 堆内存）：通过 Windows COM 接口 CoTaskMemAlloc 申请的内存（常见于文件对话框、DirectShow/WIC 图像组件）。");
    }
    return QStringLiteral("其他原生内存分配方式。");
}

} // namespace MemMon
