#include "resourceusagedialog.h"

#include "networkresources.h"
#include "processresources.h"
#include "roundedwindow.h"

#include <QButtonGroup>
#include <QDialogButtonBox>
#include <QEvent>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QTime>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QVector>
#include <QWheelEvent>
#include <cmath>
#include <functional>

namespace
{
constexpr int kSampleIntervalMs = 1000;
constexpr qint64 kDefaultVisibleHistoryMs = 60000;
constexpr qint64 kMaxHistoryMs = 30 * 60 * 1000;
// A coarse timer may fire up to five percent early.
constexpr int kHistoryCapacity = int(kMaxHistoryMs / (kSampleIntervalMs * 95 / 100)) + 4;
constexpr qint64 kBytesPerMiB = 1024 * 1024;
const QColor kAppColor("#225ec4");
const QColor kCopyColor("#087b69");

struct HistoryPoint
{
    qint64 timeMs = 0;
    ProcessResourceSnapshot application;
    ProcessResourceSnapshot copyProcesses;
    QTime clockTime;
    double receiveBytesPerSecond = -1;
    double sendBytesPerSecond = -1;
    double httpReceiveBytesPerSecond = -1;
    double httpSendBytesPerSecond = -1;
};

class ResourceHistory
{
public:
    ResourceHistory()
        : m_points(kHistoryCapacity)
    {
    }

    void clear()
    {
        m_next = 0;
        m_size = 0;
    }

    void append(const HistoryPoint &point)
    {
        m_points[m_next] = point;
        m_next = (m_next + 1) % kHistoryCapacity;
        m_size = qMin(m_size + 1, kHistoryCapacity);
    }

    int size() const { return m_size; }

    const HistoryPoint &at(int index) const
    {
        return m_points[(m_next + kHistoryCapacity - m_size + index) % kHistoryCapacity];
    }

    int lowerBound(qint64 timeMs) const
    {
        int low = 0;
        int high = m_size;
        while (low < high) {
            const int mid = low + (high - low) / 2;
            if (at(mid).timeMs < timeMs)
                low = mid + 1;
            else
                high = mid;
        }
        return low;
    }

private:
    QVector<HistoryPoint> m_points;
    int m_next = 0;
    int m_size = 0;
};

struct TimelineViewport
{
    qint64 windowMs = kDefaultVisibleHistoryMs; // 0 表示查看全部已记录历史
    bool followLatest = true;
    qint64 viewEndMs = 0;

    void computeRange(const ResourceHistory &history, qint64 &startMs, qint64 &endMs, qint64 &spanMs) const
    {
        if (history.size() == 0) {
            spanMs = windowMs > 0 ? windowMs : kDefaultVisibleHistoryMs;
            endMs = 0;
            startMs = -spanMs;
            return;
        }
        const qint64 earliest = history.at(0).timeMs;
        const qint64 latest = history.at(history.size() - 1).timeMs;
        const qint64 recordedSpan = qMax<qint64>(0, latest - earliest);
        spanMs = windowMs > 0 ? windowMs : qMax<qint64>(kDefaultVisibleHistoryMs, recordedSpan);
        if (followLatest || recordedSpan <= spanMs) {
            endMs = latest;
            startMs = endMs - spanMs;
        } else {
            const qint64 minEnd = earliest + spanMs;
            endMs = qBound(minEnd, viewEndMs, latest);
            startMs = endMs - spanMs;
        }
    }

    bool canScroll(const ResourceHistory &history) const
    {
        if (history.size() < 2 || windowMs <= 0)
            return false;
        const qint64 recordedSpan = history.at(history.size() - 1).timeMs - history.at(0).timeMs;
        return recordedSpan > windowMs;
    }
};

QString formatDurationText(qint64 durationMs)
{
    const qint64 totalSec = qMax<qint64>(0, durationMs / 1000);
    const qint64 minutes = totalSec / 60;
    const qint64 seconds = totalSec % 60;
    if (minutes <= 0)
        return QStringLiteral("%1 秒").arg(seconds);
    if (seconds == 0)
        return QStringLiteral("%1 分钟").arg(minutes);
    return QStringLiteral("%1 分 %2 秒").arg(minutes).arg(seconds);
}

class ResourceGraph final : public QWidget
{
public:
    enum class Metric { Cpu, WorkingSet, Network, Http };

    ResourceGraph(const ResourceHistory &history, const TimelineViewport &viewport, Metric metric,
                  std::function<void(qint64)> onPan, QWidget *parent)
        : QWidget(parent)
        , m_history(history)
        , m_viewport(viewport)
        , m_metric(metric)
        , m_onPan(std::move(onPan))
    {
        setMinimumHeight(125);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setMouseTracking(true);
        m_hoverLabel = new QLabel(this);
        m_hoverLabel->setObjectName("resourceGraphHoverValue");
        m_hoverLabel->setTextFormat(Qt::PlainText);
        m_hoverLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
        m_hoverLabel->hide();
        if (metric == Metric::Cpu) {
            setObjectName("resourceCpuGraph");
            setAccessibleName(QStringLiteral("CPU 使用率历史曲线"));
        } else if (metric == Metric::WorkingSet) {
            setObjectName("resourceMemoryGraph");
            setAccessibleName(QStringLiteral("内存工作集历史曲线"));
        } else if (metric == Metric::Http) {
            setObjectName("resourceHttpGraph");
            setAccessibleName(QStringLiteral("程序内 HTTP 收发速率历史曲线"));
        } else {
            setObjectName("resourceNetworkGraph");
            setAccessibleName(QStringLiteral("相关网卡总收发速率历史曲线"));
        }
    }

    void refresh()
    {
        if (m_mouseInside && !m_dragging)
            updateHover(m_mousePosition);
        updateCursorShape();
        update();
    }

    void setReferenceRate(double bytesPerSecond)
    {
        m_referenceRate = bytesPerSecond;
    }

    void clearHover()
    {
        m_mouseInside = false;
        m_dragging = false;
        updateHover(QPoint(-1, -1));
        unsetCursor();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        qint64 startMs = 0;
        qint64 endMs = 0;
        qint64 spanMs = kDefaultVisibleHistoryMs;
        m_viewport.computeRange(m_history, startMs, endMs, spanMs);

        const bool dark = palette().color(QPalette::Window).lightness() < 128;
        const QColor bgColor = dark ? QColor("#1e2430") : QColor("#f8fbff");
        const QColor gridColor = dark ? QColor("#2f394a") : QColor("#e0e8f2");
        const QColor borderColor = dark ? QColor("#435166") : QColor("#b8c9de");
        const QColor appColor = dark ? QColor("#89baff") : kAppColor;
        const QColor copyColor = dark ? QColor("#5edfc6") : kCopyColor;

        const QFontMetrics metrics(font());
        const int labelHeight = metrics.height();
        const int yDivisions = qBound(2, (height() - 2 * labelHeight) / (labelHeight + 2), 5);
        const double maximum = axisMaximum(yDivisions, startMs, endMs);
        const double unit = axisUnit(maximum);
        const QString topLabel = axisLabel(maximum, unit);
        const QRectF plot = QRectF(rect()).adjusted(2, labelHeight / 2.0,
                                                   -metrics.horizontalAdvance(topLabel) - 12, -labelHeight - 8);
        if (m_mouseInside && !m_dragging && m_plot != plot) {
            QTimer::singleShot(0, this, [this]() {
                if (m_mouseInside && !m_dragging && updateHover(m_mousePosition))
                    update();
            });
        }
        m_plot = plot;
        if (m_plot.width() <= 0 || m_plot.height() <= 0)
            return;

        QPainter painter(this);
        painter.fillRect(m_plot, bgColor);

        const bool useRelativeSeconds = m_viewport.followLatest && spanMs == kDefaultVisibleHistoryMs;
        const QString sampleTick = useRelativeSeconds ? QStringLiteral("60 秒前") : QStringLiteral("23:59:59");
        const int xDivisions = m_plot.width() >= 6 * (metrics.horizontalAdvance(sampleTick) + 8) ? 6 : 3;
        const bool hasHistory = m_history.size() > 0;
        const qint64 latestTimeMs = hasHistory ? m_history.at(m_history.size() - 1).timeMs : 0;
        const QTime latestClock = hasHistory ? m_history.at(m_history.size() - 1).clockTime : QTime::currentTime();

        for (int i = 0; i <= xDivisions; ++i) {
            const double x = m_plot.left() + m_plot.width() * i / xDivisions;
            if (i > 0 && i < xDivisions) {
                painter.setPen(gridColor);
                painter.drawLine(QPointF(x, m_plot.top()), QPointF(x, m_plot.bottom()));
            }
            QString label;
            if (useRelativeSeconds) {
                const int secondsAgo = 60 - 60 * i / xDivisions;
                label = secondsAgo == 0 ? QStringLiteral("现在")
                    : (i == 0 ? QStringLiteral("%1 秒前").arg(secondsAgo) : QString::number(secondsAgo));
            } else {
                const qint64 tickMs = startMs + qRound64(double(spanMs) * i / xDivisions);
                if (i == xDivisions && m_viewport.followLatest) {
                    label = QStringLiteral("现在");
                } else if (hasHistory) {
                    label = latestClock.addMSecs(int(tickMs - latestTimeMs)).toString(QStringLiteral("HH:mm:ss"));
                } else {
                    const qint64 secAgo = qMax<qint64>(0, (endMs - tickMs) / 1000);
                    label = secAgo == 0 ? QStringLiteral("现在") : formatDurationText(secAgo * 1000) + QStringLiteral("前");
                }
            }
            const int width = metrics.horizontalAdvance(label);
            const double labelX = qBound(m_plot.left(), x - width / 2.0, qMax(m_plot.left(), m_plot.right() - width));
            painter.setPen(palette().color(QPalette::WindowText));
            painter.drawText(QPointF(labelX, m_plot.bottom() + metrics.ascent() + 5), label);
        }
        for (int i = 0; i <= yDivisions; ++i) {
            const double y = m_plot.bottom() - m_plot.height() * i / yDivisions;
            if (i > 0 && i < yDivisions) {
                painter.setPen(gridColor);
                painter.drawLine(QPointF(m_plot.left(), y), QPointF(m_plot.right(), y));
            }
            painter.setPen(palette().color(QPalette::WindowText));
            painter.drawText(QPointF(m_plot.right() + 7, y + (metrics.ascent() - metrics.descent()) / 2.0),
                             axisLabel(maximum * i / yDivisions, unit));
        }
        painter.setPen(borderColor);
        painter.drawRect(m_plot);

        painter.setRenderHint(QPainter::Antialiasing);
        painter.setClipRect(m_plot.adjusted(-1, -1, 1, 1));
        if (m_referenceRate > 0 && m_referenceRate <= maximum) {
            const double y = m_plot.bottom() - m_plot.height() * m_referenceRate / maximum;
            painter.setPen(QPen(dark ? QColor("#d9a268") : QColor("#91663b"), 1, Qt::DashLine));
            painter.drawLine(QPointF(m_plot.left(), y), QPointF(m_plot.right(), y));
            const double labelY = y - labelHeight >= m_plot.top() ? y - 3 : y + metrics.ascent() + 3;
            painter.drawText(QPointF(m_plot.left() + 8, labelY), QStringLiteral("当前链路"));
        }
        drawSeries(painter, maximum, 0, appColor, startMs, endMs, spanMs);
        drawSeries(painter, maximum, 1, copyColor, startMs, endMs, spanMs);
        const int hovered = m_dragging ? -1 : indexAt(m_mousePosition, startMs, endMs, spanMs);
        if (m_mouseInside && !m_dragging && hovered >= 0) {
            const auto &point = m_history.at(hovered);
            const double x = pointX(point.timeMs, startMs, spanMs);
            painter.setPen(QPen(QColor("#8596ac"), 1, Qt::DashLine));
            painter.drawLine(QPointF(x, m_plot.top()), QPointF(x, m_plot.bottom()));
            for (int series = 0; series < 2; ++series) {
                const double value = reading(point, series);
                if (value >= 0) {
                    painter.setPen(Qt::NoPen);
                    painter.setBrush(series == 0 ? appColor : copyColor);
                    painter.drawEllipse(QPointF(x, m_plot.bottom() - m_plot.height() * value / maximum), 3, 3);
                }
            }
        }
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && m_viewport.canScroll(m_history)
            && m_plot.contains(QPointF(event->pos()))) {
            m_dragging = true;
            m_dragLastX = event->pos().x();
            m_hoverLabel->hide();
            m_hoveredTime = -1;
            setCursor(Qt::ClosedHandCursor);
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && m_dragging) {
            m_dragging = false;
            updateCursorShape();
            if (m_mouseInside) {
                updateHover(event->pos());
                update();
            }
            event->accept();
            return;
        }
        QWidget::mouseReleaseEvent(event);
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        m_mousePosition = event->position().toPoint();
#else
        m_mousePosition = event->pos();
#endif
        m_mouseInside = true;
        if (m_dragging && m_plot.width() > 0 && m_onPan) {
            const int dx = m_mousePosition.x() - m_dragLastX;
            if (dx != 0) {
                m_dragLastX = m_mousePosition.x();
                qint64 startMs = 0, endMs = 0, spanMs = kDefaultVisibleHistoryMs;
                m_viewport.computeRange(m_history, startMs, endMs, spanMs);
                const qint64 deltaMs = -qRound64(double(dx) * double(spanMs) / m_plot.width());
                if (deltaMs != 0)
                    m_onPan(deltaMs);
            }
            event->accept();
            return;
        }
        updateCursorShape();
        if (updateHover(m_mousePosition))
            update();
    }

    void wheelEvent(QWheelEvent *event) override
    {
        const QPoint delta = event->angleDelta();
        const bool horizontalIntent = event->modifiers().testFlag(Qt::ShiftModifier) || delta.x() != 0;
        if (horizontalIntent && m_viewport.canScroll(m_history) && m_onPan) {
            const int raw = delta.x() != 0 ? delta.x() : delta.y();
            if (raw != 0) {
                qint64 startMs = 0, endMs = 0, spanMs = kDefaultVisibleHistoryMs;
                m_viewport.computeRange(m_history, startMs, endMs, spanMs);
                const qint64 stepMs = qMax<qint64>(1000, spanMs / 10);
                // 滚轮向上/向左回看更早历史，向下/向右移向最新时间
                const qint64 panMs = raw > 0 ? -stepMs : stepMs;
                m_onPan(panMs);
                event->accept();
                return;
            }
        }
        event->ignore();
    }

    void leaveEvent(QEvent *event) override
    {
        clearHover();
        update();
        QWidget::leaveEvent(event);
    }

private:
    void updateCursorShape()
    {
        if (m_dragging)
            setCursor(Qt::ClosedHandCursor);
        else if (m_mouseInside && m_viewport.canScroll(m_history) && m_plot.contains(QPointF(m_mousePosition)))
            setCursor(Qt::OpenHandCursor);
        else
            unsetCursor();
    }

    bool isNetworkMetric() const { return m_metric == Metric::Network || m_metric == Metric::Http; }

    double reading(const HistoryPoint &point, int series) const
    {
        if (m_metric == Metric::Http)
            return series == 0 ? point.httpReceiveBytesPerSecond : point.httpSendBytesPerSecond;
        if (m_metric == Metric::Network)
            return series == 0 ? point.receiveBytesPerSecond : point.sendBytesPerSecond;
        const auto &snapshot = series == 0 ? point.application : point.copyProcesses;
        return m_metric == Metric::Cpu ? snapshot.cpuPercent : double(snapshot.workingSetBytes);
    }

    double axisMaximum(int divisions, qint64 startMs, qint64 endMs) const
    {
        if (m_metric == Metric::Cpu)
            return 100.0;

        const double minimum = m_metric == Metric::WorkingSet ? 4.0 * kBytesPerMiB : 1024.0;
        double largest = 0;
        if (m_history.size() > 0) {
            const int begin = m_history.lowerBound(startMs);
            for (int i = begin; i < m_history.size(); ++i) {
                const auto &point = m_history.at(i);
                if (point.timeMs > endMs)
                    break;
                largest = qMax(largest, qMax(reading(point, 0), reading(point, 1)));
            }
        }
        const double base = m_metric == Metric::WorkingSet ? kBytesPerMiB : 1024.0;
        const double target = qMax(minimum, largest * 1.08 / divisions) / base;
        const double order = std::pow(10.0, std::floor(std::log10(target)));
        const double scaled = target / order;
        const double step = scaled <= 1.0 ? 1.0 : (scaled <= 2.0 ? 2.0 : (scaled <= 5.0 ? 5.0 : 10.0));
        return step * order * base * divisions;
    }

    double axisUnit(double maximum) const
    {
        if (m_metric == Metric::Cpu)
            return 1.0;
        if (m_metric == Metric::WorkingSet || maximum >= 4 * kBytesPerMiB)
            return double(kBytesPerMiB);
        return 1024.0;
    }

    QString axisLabel(double value, double unit) const
    {
        if (m_metric == Metric::Cpu)
            return QString::number(qRound(value)) + QLatin1Char('%');
        const QString suffix = m_metric == Metric::WorkingSet ? QStringLiteral(" MiB")
            : (unit == kBytesPerMiB ? QStringLiteral(" MiB/s") : QStringLiteral(" KiB/s"));
        const double displayed = value / unit;
        return QString::number(displayed, 'g', 4) + suffix;
    }

    double pointX(qint64 timeMs, qint64 startMs, qint64 spanMs) const
    {
        return m_plot.left() + m_plot.width() * double(timeMs - startMs) / double(qMax<qint64>(1, spanMs));
    }

    void drawSeries(QPainter &painter, double maximum, int series, const QColor &color,
                    qint64 startMs, qint64 endMs, qint64 spanMs) const
    {
        if (m_history.size() == 0)
            return;
        QPainterPath path;
        bool connected = false;
        qint64 previousTime = 0;
        const int begin = qMax(0, m_history.lowerBound(startMs) - 1);
        for (int i = begin; i < m_history.size(); ++i) {
            const auto &point = m_history.at(i);
            const double value = reading(point, series);
            if (value < 0) {
                connected = false;
                if (point.timeMs > endMs)
                    break;
                continue;
            }
            const double x = pointX(point.timeMs, startMs, spanMs);
            const QPointF position(x, m_plot.bottom() - m_plot.height() * value / maximum);
            if (connected && point.timeMs - previousTime <= 3 * kSampleIntervalMs) {
                path.lineTo(position);
            } else {
                path.moveTo(position);
                if (point.timeMs >= startMs && point.timeMs <= endMs) {
                    painter.setPen(QPen(color, 2.5, Qt::SolidLine, Qt::RoundCap));
                    painter.drawPoint(position);
                }
            }
            previousTime = point.timeMs;
            connected = true;
            if (point.timeMs > endMs)
                break;
        }
        painter.setPen(QPen(color, 1.5));
        painter.drawPath(path);
    }

    int indexAt(const QPoint &position, qint64 startMs, qint64 endMs, qint64 spanMs) const
    {
        if (m_history.size() == 0 || !m_plot.contains(QPointF(position)) || m_plot.width() <= 0)
            return -1;
        const qint64 requested = startMs + qRound64((position.x() - m_plot.left()) * double(spanMs) / m_plot.width());
        if (requested < qMax(startMs, m_history.at(0).timeMs) || requested > qMin(endMs, m_history.at(m_history.size() - 1).timeMs))
            return -1;

        const qint64 maxDistance = qMax<qint64>(3 * kSampleIntervalMs / 2, spanMs / 40);
        const int lb = m_history.lowerBound(requested);
        int nearest = -1;
        qint64 nearestDistance = maxDistance;
        for (int candidate = qMax(0, lb - 1); candidate <= qMin(m_history.size() - 1, lb); ++candidate) {
            const auto &point = m_history.at(candidate);
            if (point.timeMs < startMs || point.timeMs > endMs)
                continue;
            const qint64 distance = qAbs(point.timeMs - requested);
            if (distance < nearestDistance) {
                nearest = candidate;
                nearestDistance = distance;
            }
        }
        if (nearest >= 0 && reading(m_history.at(nearest), 0) < 0 && reading(m_history.at(nearest), 1) < 0)
            return -1;
        return nearest;
    }

    bool updateHover(const QPoint &position)
    {
        qint64 startMs = 0, endMs = 0, spanMs = kDefaultVisibleHistoryMs;
        m_viewport.computeRange(m_history, startMs, endMs, spanMs);
        const int index = indexAt(position, startMs, endMs, spanMs);
        const qint64 next = index >= 0 ? m_history.at(index).timeMs : -1;
        if (next == m_hoveredTime)
            return false;
        m_hoveredTime = next;
        if (index < 0) {
            m_hoverLabel->hide();
            return true;
        }

        const auto &point = m_history.at(index);
        const auto format = [this](double value) {
            if (isNetworkMetric())
                return formatNetworkRate(value);
            if (m_metric == Metric::WorkingSet && value >= 0.0)
                return QString::number(value / kBytesPerMiB, 'f', 1) + QStringLiteral(" MiB");
            if (m_metric == Metric::WorkingSet)
                return QStringLiteral("—");
            return formatResourceCpuPercent(value);
        };
        const QString first = isNetworkMetric() ? QStringLiteral("接收") : QStringLiteral("SyncTool");
        const QString second = isNetworkMetric() ? QStringLiteral("发送") : QStringLiteral("复制进程");
        const QString text = QStringLiteral("%1\n%2  %3\n%4  %5")
            .arg(point.clockTime.toString(QStringLiteral("HH:mm:ss")), first, format(reading(point, 0)),
                 second, format(reading(point, 1)));
        m_hoverLabel->setText(text);
        m_hoverLabel->adjustSize();
        const QSize tipSize = m_hoverLabel->size();
        const QPoint offset(10, 8);
        const int preferredX = position.x() + offset.x() + tipSize.width() <= width()
            ? position.x() + offset.x() : position.x() - tipSize.width() - offset.x();
        const int preferredY = position.y() - tipSize.height() - offset.y();
        m_hoverLabel->move(qBound(0, preferredX, qMax(0, width() - tipSize.width())),
                           qBound(0, preferredY, qMax(0, height() - tipSize.height())));
        m_hoverLabel->show();
        return true;
    }

    const ResourceHistory &m_history;
    const TimelineViewport &m_viewport;
    const Metric m_metric;
    std::function<void(qint64)> m_onPan;
    QLabel *m_hoverLabel = nullptr;
    QRectF m_plot;
    QPoint m_mousePosition;
    double m_referenceRate = 0;
    qint64 m_hoveredTime = -1;
    bool m_mouseInside = false;
    bool m_dragging = false;
    int m_dragLastX = 0;
};

class ResourceUsageDialog final : public RoundedDialog
{
public:
    ResourceUsageDialog(const std::shared_ptr<ProcessResourceMonitor> &monitor, QWidget *parent,
                        const std::shared_ptr<NetworkResourceMonitor> &network)
        : RoundedDialog(parent)
        , m_monitor(monitor)
        , m_timer(this)
        , m_networkMonitor(network ? network : std::make_shared<NetworkResourceMonitor>())
    {
        setObjectName("resourceUsageDialog");
        setWindowTitle(QStringLiteral("资源占用"));
        setAttribute(Qt::WA_DeleteOnClose);
        resize(760, 740);

        auto *outerLayout = new QVBoxLayout(this);
        outerLayout->setSpacing(8);

        // 顶部固定时间轴控制栏：在任意图表位置均可一键切换跨度、拖动回看完整拷贝过程
        auto *timelineBar = new QWidget(this);
        timelineBar->setObjectName("resourceTimelineBar");
        auto *timelineLayout = new QVBoxLayout(timelineBar);
        timelineLayout->setContentsMargins(8, 6, 8, 6);
        timelineLayout->setSpacing(6);

        auto *controlsRow = new QHBoxLayout();
        controlsRow->setContentsMargins(0, 0, 0, 0);
        controlsRow->setSpacing(6);

        auto *spanCaption = new QLabel(QStringLiteral("时间窗口："), timelineBar);
        spanCaption->setProperty("role", "muted");
        controlsRow->addWidget(spanCaption);

        m_spanGroup = new QButtonGroup(this);
        m_spanGroup->setExclusive(true);
        const struct SpanOption { const char *name; const char *label; qint64 ms; } spans[] = {
            {"resourceTimelineSpan60", "1 分钟", 60 * 1000},
            {"resourceTimelineSpan300", "5 分钟", 5 * 60 * 1000},
            {"resourceTimelineSpan900", "15 分钟", 15 * 60 * 1000},
            {"resourceTimelineSpanAll", "全部", 0},
        };
        for (const auto &opt : spans) {
            auto *btn = new QToolButton(timelineBar);
            btn->setObjectName(QString::fromLatin1(opt.name));
            btn->setProperty("timelineSpan", true);
            btn->setText(QString::fromUtf8(opt.label));
            btn->setCheckable(true);
            btn->setChecked(opt.ms == kDefaultVisibleHistoryMs);
            btn->setCursor(Qt::PointingHandCursor);
            m_spanGroup->addButton(btn);
            controlsRow->addWidget(btn);
            connect(btn, &QToolButton::clicked, this, [this, ms = opt.ms]() {
                setTimelineWindowMs(ms);
            });
        }

        controlsRow->addSpacing(6);
        m_timelineRangeLabel = new QLabel(QStringLiteral("实时 · 最近 1 分钟"), timelineBar);
        m_timelineRangeLabel->setObjectName("resourceTimelineRangeLabel");
        m_timelineRangeLabel->setProperty("role", "muted");
        controlsRow->addWidget(m_timelineRangeLabel, 1);

        m_latestButton = new QPushButton(QStringLiteral("回到最新"), timelineBar);
        m_latestButton->setObjectName("resourceTimelineLatestButton");
        m_latestButton->setEnabled(false);
        m_latestButton->setToolTip(QStringLiteral("恢复自动跟随最新实时数据"));
        connect(m_latestButton, &QPushButton::clicked, this, [this]() {
            jumpToLatest();
        });
        controlsRow->addWidget(m_latestButton);
        timelineLayout->addLayout(controlsRow);

        m_timelineScrollBar = new QScrollBar(Qt::Horizontal, timelineBar);
        m_timelineScrollBar->setObjectName("resourceTimelineScrollBar");
        m_timelineScrollBar->setRange(0, 0);
        m_timelineScrollBar->setEnabled(false);
        m_timelineScrollBar->setToolTip(QStringLiteral("拖动时间轴回看历史曲线（最多保留 30 分钟；也可在图表内左键拖拽或 Shift+滚轮平移）"));
        connect(m_timelineScrollBar, &QScrollBar::valueChanged, this, [this](int value) {
            handleTimelineScroll(value);
        });
        timelineLayout->addWidget(m_timelineScrollBar);
        outerLayout->addWidget(timelineBar);

        auto *scroll = new QScrollArea(this);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        outerLayout->addWidget(scroll, 1);
        auto *body = new QWidget(scroll);
        auto *layout = new QVBoxLayout(body);
        layout->setContentsMargins(0, 0, 4, 0);
        layout->setSpacing(6);
        scroll->setWidget(body);

        auto panCallback = [this](qint64 deltaMs) { panTimelineBy(deltaMs); };

        addSectionTitle(layout, QStringLiteral("CPU 使用率"));
        m_cpuSummary = new QLabel(body);
        m_cpuSummary->setObjectName("resourceCpuSummary");
        m_cpuSummary->setWordWrap(true);
        m_cpuSummary->setToolTip(QStringLiteral("按整机逻辑处理器容量归一化的区间平均使用率。"));
        layout->addWidget(m_cpuSummary);
        m_cpuGraph = new ResourceGraph(m_history, m_viewport, ResourceGraph::Metric::Cpu, panCallback, body);
        layout->addWidget(m_cpuGraph, 1);

        addSectionTitle(layout, QStringLiteral("内存工作集"));
        m_memorySummary = new QLabel(body);
        m_memorySummary->setObjectName("resourceMemorySummary");
        m_memorySummary->setWordWrap(true);
        m_memorySummary->setToolTip(QStringLiteral("工作集与任务管理器中的内存列接近；专用提交反映进程私有内存占用。"));
        layout->addWidget(m_memorySummary);
        m_memoryGraph = new ResourceGraph(m_history, m_viewport, ResourceGraph::Metric::WorkingSet, panCallback, body);
        layout->addWidget(m_memoryGraph, 1);
        const bool dark = palette().color(QPalette::Window).lightness() < 128;
        auto *legend = new QLabel(QStringLiteral(
            "<span style='color:#225ec4'>● SyncTool</span>"
            "&nbsp;&nbsp;&nbsp;<span style='color:#087b69'>● 复制进程合计</span>")
            .replace("#225ec4", dark ? "#89baff" : "#225ec4").replace("#087b69", dark ? "#5edfc6" : "#087b69"), body);
        layout->addWidget(legend);

        addSectionTitle(layout, QStringLiteral("程序内 HTTP 收发速率"));
        m_httpSummary = new QLabel(body);
        m_httpSummary->setObjectName("resourceHttpSummary");
        m_httpSummary->setWordWrap(true);
        m_httpSummary->setTextFormat(Qt::PlainText);
        m_httpSummary->setToolTip(QStringLiteral("按程序内 HTTP 请求的上传和下载进度统计。"));
        layout->addWidget(m_httpSummary);
        m_httpGraph = new ResourceGraph(m_history, m_viewport, ResourceGraph::Metric::Http, panCallback, body);
        layout->addWidget(m_httpGraph, 1);

        addSectionTitle(layout, QStringLiteral("本机相关网卡的总收发速率"));
        m_networkSummary = new QLabel(body);
        m_networkSummary->setObjectName("resourceNetworkSummary");
        m_networkSummary->setWordWrap(true);
        m_networkSummary->setTextFormat(Qt::PlainText);
        m_networkSummary->setToolTip(QStringLiteral("收发速率包含其他程序在这些网卡上的流量。链路速率由 Windows 报告，可作为当前网口的参考值。"));
        layout->addWidget(m_networkSummary);
        m_networkGraph = new ResourceGraph(m_history, m_viewport, ResourceGraph::Metric::Network, panCallback, body);
        layout->addWidget(m_networkGraph, 1);
        layout->addWidget(new QLabel(QStringLiteral(
            "<span style='color:#225ec4'>● 接收</span>"
            "&nbsp;&nbsp;&nbsp;<span style='color:#087b69'>● 发送</span>")
            .replace("#225ec4", dark ? "#89baff" : "#225ec4").replace("#087b69", dark ? "#5edfc6" : "#087b69"), body));

        auto *buttons = new QDialogButtonBox(this);
        buttons->addButton(QStringLiteral("关闭"), QDialogButtonBox::RejectRole);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        outerLayout->addWidget(buttons);

        m_timer.setObjectName("resourceSamplingTimer");
        m_timer.setInterval(kSampleIntervalMs);
        m_timer.setTimerType(Qt::CoarseTimer);
        connect(&m_timer, &QTimer::timeout, this, &ResourceUsageDialog::takeSample);
    }

    ~ResourceUsageDialog() override
    {
        stopSampling();
    }

    void appendSampleForTest(qint64 timeMs, double sendBytesPerSecond, const QTime &clockTime)
    {
        HistoryPoint point;
        point.timeMs = timeMs;
        point.clockTime = clockTime;
        point.receiveBytesPerSecond = 0.0;
        point.sendBytesPerSecond = sendBytesPerSecond;
        point.httpReceiveBytesPerSecond = -1.0;
        point.httpSendBytesPerSecond = -1.0;
        m_history.append(point);
        syncTimelineControls();
        refreshAllGraphs();
    }

protected:
    void showEvent(QShowEvent *event) override
    {
        RoundedDialog::showEvent(event);
        updateSamplingState();
    }

    void hideEvent(QHideEvent *event) override
    {
        stopSampling();
        RoundedDialog::hideEvent(event);
    }

    void changeEvent(QEvent *event) override
    {
        RoundedDialog::changeEvent(event);
        if (event->type() == QEvent::WindowStateChange)
            updateSamplingState();
    }

private:
    void addSectionTitle(QVBoxLayout *layout, const QString &title)
    {
        auto *label = new QLabel(title, layout->parentWidget());
        QFont titleFont = label->font();
        titleFont.setBold(true);
        label->setFont(titleFont);
        layout->addWidget(label);
    }

    void setTimelineWindowMs(qint64 windowMs)
    {
        m_viewport.windowMs = windowMs;
        if (windowMs <= 0) {
            m_viewport.followLatest = true;
        } else if (!m_viewport.followLatest && m_history.size() > 0) {
            const qint64 earliest = m_history.at(0).timeMs;
            const qint64 latest = m_history.at(m_history.size() - 1).timeMs;
            if (latest - earliest <= windowMs)
                m_viewport.followLatest = true;
            else
                m_viewport.viewEndMs = qBound(earliest + windowMs, m_viewport.viewEndMs, latest);
        }
        syncTimelineControls();
        refreshAllGraphs();
    }

    void jumpToLatest()
    {
        m_viewport.followLatest = true;
        if (m_history.size() > 0)
            m_viewport.viewEndMs = m_history.at(m_history.size() - 1).timeMs;
        syncTimelineControls();
        refreshAllGraphs();
    }

    void panTimelineBy(qint64 deltaMs)
    {
        if (!m_viewport.canScroll(m_history) || deltaMs == 0)
            return;
        qint64 startMs = 0, endMs = 0, spanMs = kDefaultVisibleHistoryMs;
        m_viewport.computeRange(m_history, startMs, endMs, spanMs);
        const qint64 earliest = m_history.at(0).timeMs;
        const qint64 latest = m_history.at(m_history.size() - 1).timeMs;
        const qint64 minEnd = earliest + spanMs;
        const qint64 nextEnd = qBound(minEnd, endMs + deltaMs, latest);
        m_viewport.viewEndMs = nextEnd;
        m_viewport.followLatest = (nextEnd >= latest);
        syncTimelineControls();
        refreshAllGraphs();
    }

    void handleTimelineScroll(int value)
    {
        if (!m_viewport.canScroll(m_history))
            return;
        const qint64 earliest = m_history.at(0).timeMs;
        const qint64 latest = m_history.at(m_history.size() - 1).timeMs;
        const qint64 spanMs = m_viewport.windowMs;
        const int maxVal = m_timelineScrollBar->maximum();
        if (value >= maxVal) {
            m_viewport.followLatest = true;
            m_viewport.viewEndMs = latest;
        } else {
            m_viewport.followLatest = false;
            m_viewport.viewEndMs = qBound(earliest + spanMs, earliest + spanMs + qint64(value), latest);
        }
        updateTimelineRangeLabel();
        m_latestButton->setEnabled(!m_viewport.followLatest);
        refreshAllGraphs();
    }

    void syncTimelineControls()
    {
        const QSignalBlocker blocker(m_timelineScrollBar);
        if (m_viewport.canScroll(m_history)) {
            const qint64 earliest = m_history.at(0).timeMs;
            const qint64 latest = m_history.at(m_history.size() - 1).timeMs;
            const qint64 spanMs = m_viewport.windowMs;
            const int maxOffset = int(qMax<qint64>(0, latest - earliest - spanMs));
            m_timelineScrollBar->setEnabled(true);
            m_timelineScrollBar->setRange(0, maxOffset);
            m_timelineScrollBar->setPageStep(int(qMax<qint64>(1000, spanMs)));
            m_timelineScrollBar->setSingleStep(int(qMax<qint64>(1000, spanMs / 12)));
            if (m_viewport.followLatest) {
                m_viewport.viewEndMs = latest;
                m_timelineScrollBar->setValue(maxOffset);
            } else {
                const qint64 clampedEnd = qBound(earliest + spanMs, m_viewport.viewEndMs, latest);
                m_viewport.viewEndMs = clampedEnd;
                m_timelineScrollBar->setValue(int(clampedEnd - (earliest + spanMs)));
            }
        } else {
            m_timelineScrollBar->setEnabled(false);
            m_timelineScrollBar->setRange(0, 0);
            m_timelineScrollBar->setValue(0);
            if (m_history.size() > 0)
                m_viewport.viewEndMs = m_history.at(m_history.size() - 1).timeMs;
        }
        m_latestButton->setEnabled(!m_viewport.followLatest);
        updateTimelineRangeLabel();
    }

    void updateTimelineRangeLabel()
    {
        if (m_history.size() == 0) {
            m_timelineRangeLabel->setText(QStringLiteral("实时 · 最近 1 分钟"));
            return;
        }
        qint64 startMs = 0, endMs = 0, spanMs = kDefaultVisibleHistoryMs;
        m_viewport.computeRange(m_history, startMs, endMs, spanMs);
        const qint64 earliest = m_history.at(0).timeMs;
        const qint64 latest = m_history.at(m_history.size() - 1).timeMs;
        const QTime latestClock = m_history.at(m_history.size() - 1).clockTime;
        const qint64 recordedSpan = qMax<qint64>(0, latest - earliest);
        const QTime visibleStartClock = latestClock.addMSecs(int(qMax(startMs, earliest) - latest));
        const QTime visibleEndClock = latestClock.addMSecs(int(endMs - latest));

        if (m_viewport.followLatest) {
            const QString spanLabel = m_viewport.windowMs <= 0
                ? QStringLiteral("全部（已记录 %1）").arg(formatDurationText(recordedSpan))
                : QStringLiteral("最近 %1（已记录 %2）").arg(formatDurationText(spanMs), formatDurationText(recordedSpan));
            m_timelineRangeLabel->setText(QStringLiteral("实时 · %1").arg(spanLabel));
        } else {
            m_timelineRangeLabel->setText(QStringLiteral("回看 %1 - %2（共记录 %3）")
                .arg(visibleStartClock.toString(QStringLiteral("HH:mm:ss")),
                     visibleEndClock.toString(QStringLiteral("HH:mm:ss")),
                     formatDurationText(recordedSpan)));
        }
    }

    void refreshAllGraphs()
    {
        m_cpuGraph->refresh();
        m_memoryGraph->refresh();
        m_httpGraph->refresh();
        m_networkGraph->refresh();
    }

    void updateSamplingState()
    {
        if (!isVisible() || isMinimized()) {
            stopSampling();
            return;
        }
        if (m_timer.isActive())
            return;

        m_history.clear();
        m_viewport.followLatest = true;
        m_viewport.viewEndMs = 0;
        m_elapsed.start();
        m_monitor->start();
        m_timer.start();
        takeSample();
    }

    void stopSampling()
    {
        if (m_timer.isActive()) {
            m_timer.stop();
            m_monitor->stop();
            m_networkMonitor->reset();
            m_cpuGraph->clearHover();
            m_memoryGraph->clearHover();
            m_httpGraph->clearHover();
            m_networkGraph->clearHover();
        }
    }

    void takeSample()
    {
        const auto usage = m_monitor->sample();
        const qint64 timeMs = m_elapsed.elapsed();
        const auto network = m_networkMonitor->sample(usage.smbServers, timeMs, usage.networkInterfaces);
        m_history.append({timeMs, usage.application, usage.copyProcesses, QTime::currentTime(),
                          network.receiveBytesPerSecond, network.sendBytesPerSecond,
                          usage.httpReceiveBytesPerSecond, usage.httpSendBytesPerSecond});
        syncTimelineControls();

        m_cpuSummary->setText(QStringLiteral("SyncTool %1   ·   复制进程 %2（%3 个进行中的进程）")
            .arg(formatResourceCpuPercent(usage.application.cpuPercent),
                 formatResourceCpuPercent(usage.copyProcesses.cpuPercent))
            .arg(usage.copyProcessCount));

        m_memorySummary->setText(QStringLiteral(
            "SyncTool %1    峰值 %2    专用提交 %3\n"
            "复制进程 %4    专用提交 %5")
            .arg(formatResourceBytes(usage.application.workingSetBytes),
                 formatResourceBytes(usage.application.peakWorkingSetBytes),
                 formatResourceBytes(usage.application.privateBytes),
                 formatResourceBytes(usage.copyProcesses.workingSetBytes),
                 formatResourceBytes(usage.copyProcesses.privateBytes)));
        m_httpSummary->setText(usage.httpActivities.isEmpty() ? QStringLiteral("当前无 HTTP 请求")
            : QStringLiteral("%1\n接收 %2    发送 %3").arg(usage.httpActivities.join(QStringLiteral("、")),
                formatNetworkRate(usage.httpReceiveBytesPerSecond), formatNetworkRate(usage.httpSendBytesPerSecond)));
        QStringList networkDetails = usage.networkActivities;
        if (usage.smbServers.isEmpty() && usage.networkInterfaces.isEmpty()) {
            networkDetails.append(QStringLiteral("当前无网卡监测任务"));
        } else if (network.interfaces.isEmpty()) {
            networkDetails.append(QStringLiteral("接口未确认"));
        } else {
            QStringList links;
            for (const auto &link : network.interfaces)
                links.append(formatNetworkLink(link));
            const QString summary = QStringLiteral("%1\n接收 %2    发送 %3")
                .arg(links.join(QLatin1Char('\n')),
                     formatNetworkRate(network.receiveBytesPerSecond), formatNetworkRate(network.sendBytesPerSecond));
            networkDetails.append(network.unconfirmedServers > 0
                ? summary + QStringLiteral("    部分链路未确认") : summary);
        }
        m_networkSummary->setText(networkDetails.join(QLatin1Char('\n')));

        m_networkGraph->setReferenceRate(network.referenceBytesPerSecond());
        refreshAllGraphs();
    }

    std::shared_ptr<ProcessResourceMonitor> m_monitor;
    QTimer m_timer;
    QElapsedTimer m_elapsed;
    std::shared_ptr<NetworkResourceMonitor> m_networkMonitor;
    ResourceHistory m_history;
    TimelineViewport m_viewport;
    QButtonGroup *m_spanGroup = nullptr;
    QScrollBar *m_timelineScrollBar = nullptr;
    QLabel *m_timelineRangeLabel = nullptr;
    QPushButton *m_latestButton = nullptr;
    QLabel *m_cpuSummary = nullptr;
    QLabel *m_memorySummary = nullptr;
    ResourceGraph *m_cpuGraph = nullptr;
    ResourceGraph *m_memoryGraph = nullptr;
    QLabel *m_httpSummary = nullptr;
    ResourceGraph *m_httpGraph = nullptr;
    QLabel *m_networkSummary = nullptr;
    ResourceGraph *m_networkGraph = nullptr;
};
}

QDialog *createResourceUsageDialog(const std::shared_ptr<ProcessResourceMonitor> &monitor, QWidget *parent,
                                   const std::shared_ptr<NetworkResourceMonitor> &network)
{
    return monitor ? new ResourceUsageDialog(monitor, parent, network) : nullptr;
}

bool appendResourceDialogSampleForTest(QDialog *dialog, qint64 timeMs, double sendBytesPerSecond,
                                       const QTime &clockTime)
{
    auto *usageDialog = dynamic_cast<ResourceUsageDialog *>(dialog);
    if (!usageDialog)
        return false;
    usageDialog->appendSampleForTest(timeMs, sendBytesPerSecond, clockTime);
    return true;
}
