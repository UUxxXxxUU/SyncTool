#include "resourceusagedialog.h"

#include "networkresources.h"
#include "processresources.h"
#include "roundedwindow.h"

#include <QTime>
#include <QDialogButtonBox>
#include <QEvent>
#include <QHideEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QProgressBar>
#include <QScrollArea>
#include <QShowEvent>
#include <QSizePolicy>
#include <QTimer>
#include <QVBoxLayout>
#include <array>
#include <cmath>

namespace
{
constexpr int kSampleIntervalMs = 1000;
constexpr qint64 kVisibleHistoryMs = 60000;
// A coarse timer may fire up to five percent early.
constexpr int kHistoryCapacity = int(kVisibleHistoryMs / (kSampleIntervalMs * 95 / 100)) + 2;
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

private:
    std::array<HistoryPoint, kHistoryCapacity> m_points;
    int m_next = 0;
    int m_size = 0;
};

class ResourceGraph final : public QWidget
{
public:
    enum class Metric { Cpu, WorkingSet, Network, Http };

    ResourceGraph(const ResourceHistory &history, Metric metric, QWidget *parent)
        : QWidget(parent)
        , m_history(history)
        , m_metric(metric)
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
            setAccessibleName(QStringLiteral("最近 60 秒 CPU 使用率"));
        } else if (metric == Metric::WorkingSet) {
            setObjectName("resourceMemoryGraph");
            setAccessibleName(QStringLiteral("最近 60 秒内存工作集"));
        } else if (metric == Metric::Http) {
            setObjectName("resourceHttpGraph");
            setAccessibleName(QStringLiteral("最近 60 秒程序内 HTTP 收发速率"));
        } else {
            setObjectName("resourceNetworkGraph");
            setAccessibleName(QStringLiteral("最近 60 秒相关网卡的总收发速率"));
        }
    }

    void refresh()
    {
        if (m_mouseInside)
            updateHover(m_mousePosition);
        update();
    }

    void setReferenceRate(double bytesPerSecond)
    {
        m_referenceRate = bytesPerSecond;
    }

    void clearHover()
    {
        m_mouseInside = false;
        updateHover(QPoint(-1, -1));
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        const QFontMetrics metrics(font());
        const int labelHeight = metrics.height();
        const int yDivisions = qBound(2, (height() - 2 * labelHeight) / (labelHeight + 2), 5);
        const double maximum = axisMaximum(yDivisions);
        const double unit = axisUnit(maximum);
        const QString topLabel = axisLabel(maximum, unit);
        const QRectF plot = QRectF(rect()).adjusted(2, labelHeight / 2.0,
                                                   -metrics.horizontalAdvance(topLabel) - 12, -labelHeight - 8);
        if (m_mouseInside && m_plot != plot) {
            QTimer::singleShot(0, this, [this]() {
                if (m_mouseInside && updateHover(m_mousePosition))
                    update();
            });
        }
        m_plot = plot;
        if (m_plot.width() <= 0 || m_plot.height() <= 0)
            return;

        QPainter painter(this);
        painter.fillRect(m_plot, QColor("#f8fbff"));
        const int xDivisions = m_plot.width() >= 6 * (metrics.horizontalAdvance(QStringLiteral("60 秒前")) + 8)
            ? 6 : 3;
        for (int i = 0; i <= xDivisions; ++i) {
            const double x = m_plot.left() + m_plot.width() * i / xDivisions;
            if (i > 0 && i < xDivisions) {
                painter.setPen(QColor("#e0e8f2"));
                painter.drawLine(QPointF(x, m_plot.top()), QPointF(x, m_plot.bottom()));
            }
            const int secondsAgo = 60 - 60 * i / xDivisions;
            const QString label = secondsAgo == 0 ? QStringLiteral("现在")
                : (i == 0 ? QStringLiteral("%1 秒前").arg(secondsAgo) : QString::number(secondsAgo));
            const int width = metrics.horizontalAdvance(label);
            const double labelX = qBound(m_plot.left(), x - width / 2.0, qMax(m_plot.left(), m_plot.right() - width));
            painter.setPen(palette().color(QPalette::WindowText));
            painter.drawText(QPointF(labelX, m_plot.bottom() + metrics.ascent() + 5), label);
        }
        for (int i = 0; i <= yDivisions; ++i) {
            const double y = m_plot.bottom() - m_plot.height() * i / yDivisions;
            if (i > 0 && i < yDivisions) {
                painter.setPen(QColor("#e0e8f2"));
                painter.drawLine(QPointF(m_plot.left(), y), QPointF(m_plot.right(), y));
            }
            painter.setPen(palette().color(QPalette::WindowText));
            painter.drawText(QPointF(m_plot.right() + 7, y + (metrics.ascent() - metrics.descent()) / 2.0),
                             axisLabel(maximum * i / yDivisions, unit));
        }
        painter.setPen(QColor("#b8c9de"));
        painter.drawRect(m_plot);

        painter.setRenderHint(QPainter::Antialiasing);
        painter.setClipRect(m_plot.adjusted(-1, -1, 1, 1));
        if (m_referenceRate > 0 && m_referenceRate <= maximum) {
            const double y = m_plot.bottom() - m_plot.height() * m_referenceRate / maximum;
            painter.setPen(QPen(QColor("#91663b"), 1, Qt::DashLine));
            painter.drawLine(QPointF(m_plot.left(), y), QPointF(m_plot.right(), y));
            const double labelY = y - labelHeight >= m_plot.top() ? y - 3 : y + metrics.ascent() + 3;
            painter.drawText(QPointF(m_plot.left() + 8, labelY), QStringLiteral("当前链路"));
        }
        drawSeries(painter, maximum, 0, kAppColor);
        drawSeries(painter, maximum, 1, kCopyColor);
        const int hovered = indexAt(m_mousePosition);
        if (m_mouseInside && hovered >= 0) {
            const auto &point = m_history.at(hovered);
            const double x = pointX(point.timeMs);
            painter.setPen(QPen(QColor("#8596ac"), 1, Qt::DashLine));
            painter.drawLine(QPointF(x, m_plot.top()), QPointF(x, m_plot.bottom()));
            for (int series = 0; series < 2; ++series) {
                const double value = reading(point, series);
                if (value >= 0) {
                    painter.setPen(Qt::NoPen);
                    painter.setBrush(series == 0 ? kAppColor : kCopyColor);
                    painter.drawEllipse(QPointF(x, m_plot.bottom() - m_plot.height() * value / maximum), 3, 3);
                }
            }
        }
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        m_mousePosition = event->position().toPoint();
#else
        m_mousePosition = event->pos();
#endif
        m_mouseInside = true;
        if (updateHover(m_mousePosition))
            update();
    }

    void leaveEvent(QEvent *event) override
    {
        clearHover();
        update();
        QWidget::leaveEvent(event);
    }

private:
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

    double axisMaximum(int divisions) const
    {
        if (m_metric == Metric::Cpu)
            return 100.0;

        const double minimum = m_metric == Metric::WorkingSet ? 4.0 * kBytesPerMiB : 1024.0;
        double largest = 0;
        if (m_history.size() > 0) {
            const qint64 cutoff = m_history.at(m_history.size() - 1).timeMs - kVisibleHistoryMs;
            for (int i = m_history.size() - 1; i >= 0 && m_history.at(i).timeMs >= cutoff; --i) {
                const auto &point = m_history.at(i);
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

    double pointX(qint64 timeMs) const
    {
        const qint64 latest = m_history.at(m_history.size() - 1).timeMs;
        return m_plot.right() - m_plot.width() * double(latest - timeMs) / kVisibleHistoryMs;
    }

    void drawSeries(QPainter &painter, double maximum, int series, const QColor &color) const
    {
        QPainterPath path;
        bool connected = false;
        qint64 previousTime = 0;
        for (int i = 0; i < m_history.size(); ++i) {
            const auto &point = m_history.at(i);
            const double value = reading(point, series);
            const double x = pointX(point.timeMs);
            if (value < 0 || x < m_plot.left()) {
                connected = false;
                continue;
            }

            const QPointF position(x, m_plot.bottom() - m_plot.height() * value / maximum);
            if (connected && point.timeMs - previousTime <= 3 * kSampleIntervalMs) {
                path.lineTo(position);
            } else {
                path.moveTo(position);
                painter.setPen(QPen(color, 2.5, Qt::SolidLine, Qt::RoundCap));
                painter.drawPoint(position);
            }
            previousTime = point.timeMs;
            connected = true;
        }
        painter.setPen(QPen(color, 1.5));
        painter.drawPath(path);
    }

    int indexAt(const QPoint &position) const
    {
        if (m_history.size() == 0 || !m_plot.contains(QPointF(position)) || m_plot.width() <= 0)
            return -1;
        const qint64 latest = m_history.at(m_history.size() - 1).timeMs;
        const qint64 requested = latest - qRound64((m_plot.right() - position.x()) * kVisibleHistoryMs / m_plot.width());
        if (requested < m_history.at(0).timeMs || requested > latest)
            return -1;
        int nearest = -1;
        qint64 nearestDistance = 3 * kSampleIntervalMs / 2;
        for (int i = m_history.size() - 1; i >= 0; --i) {
            const auto &point = m_history.at(i);
            const qint64 distance = qAbs(point.timeMs - requested);
            if (distance < nearestDistance) {
                nearest = i;
                nearestDistance = distance;
            }
            if (point.timeMs <= requested)
                break;
        }
        if (nearest >= 0 && reading(m_history.at(nearest), 0) < 0 && reading(m_history.at(nearest), 1) < 0)
            return -1;
        return nearest;
    }

    bool updateHover(const QPoint &position)
    {
        const int index = indexAt(position);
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
    const Metric m_metric;
    QLabel *m_hoverLabel = nullptr;
    QRectF m_plot;
    QPoint m_mousePosition;
    double m_referenceRate = 0;
    qint64 m_hoveredTime = -1;
    bool m_mouseInside = false;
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
        resize(680, 690);

        auto *outerLayout = new QVBoxLayout(this);
        auto *scroll = new QScrollArea(this);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        outerLayout->addWidget(scroll, 1);
        auto *body = new QWidget(scroll);
        auto *layout = new QVBoxLayout(body);
        layout->setContentsMargins(0, 0, 4, 0);
        layout->setSpacing(6);
        scroll->setWidget(body);
        addSectionTitle(layout, QStringLiteral("CPU 使用率"));
        m_cpuSummary = new QLabel(body);
        m_cpuSummary->setObjectName("resourceCpuSummary");
        m_cpuSummary->setWordWrap(true);
        m_cpuSummary->setToolTip(QStringLiteral("按整机逻辑处理器容量归一化的区间平均使用率。"));
        layout->addWidget(m_cpuSummary);
        m_cpuGraph = new ResourceGraph(m_history, ResourceGraph::Metric::Cpu, body);
        layout->addWidget(m_cpuGraph, 1);

        addSectionTitle(layout, QStringLiteral("内存工作集"));
        m_memorySummary = new QLabel(body);
        m_memorySummary->setObjectName("resourceMemorySummary");
        m_memorySummary->setWordWrap(true);
        m_memorySummary->setToolTip(QStringLiteral("工作集表示当前驻留在物理内存中的页面，包含共享页面。"
                                                   "复制进程工作集为运行中各复制进程的工作集之和。"));
        layout->addWidget(m_memorySummary);
        m_memoryGraph = new ResourceGraph(m_history, ResourceGraph::Metric::WorkingSet, body);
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
        m_httpGraph = new ResourceGraph(m_history, ResourceGraph::Metric::Http, body);
        layout->addWidget(m_httpGraph, 1);

        addSectionTitle(layout, QStringLiteral("本机相关网卡的总收发速率"));
        m_networkSummary = new QLabel(body);
        m_networkSummary->setObjectName("resourceNetworkSummary");
        m_networkSummary->setWordWrap(true);
        m_networkSummary->setTextFormat(Qt::PlainText);
        m_networkSummary->setToolTip(QStringLiteral("收发速率包含其他程序在这些网卡上的流量。链路速率由 Windows 报告，可作为当前网口的参考值。"));
        layout->addWidget(m_networkSummary);
        m_networkGraph = new ResourceGraph(m_history, ResourceGraph::Metric::Network, body);
        layout->addWidget(m_networkGraph, 1);
        layout->addWidget(new QLabel(QStringLiteral(
            "<span style='color:#225ec4'>● 接收</span>"
            "&nbsp;&nbsp;&nbsp;<span style='color:#087b69'>● 发送</span>")
            .replace("#225ec4", dark ? "#89baff" : "#225ec4").replace("#087b69", dark ? "#5edfc6" : "#087b69"), body));

        addSectionTitle(layout, QStringLiteral("远端链路诊断（SMB）"));
        m_remoteSummary = new QLabel(body);
        m_remoteSummary->setObjectName("resourceRemoteSummary");
        m_remoteSummary->setWordWrap(true);
        m_remoteSummary->setTextFormat(Qt::PlainText);
        m_remoteSummary->setTextInteractionFlags(Qt::TextSelectableByMouse);
        layout->addWidget(m_remoteSummary);
        m_linkUsage = new QProgressBar(body);
        m_linkUsage->setObjectName("resourceLinkUsage");
        m_linkUsage->setRange(0, 1000);
        m_linkUsage->setTextVisible(false);
        m_linkUsage->hide();
        layout->addWidget(m_linkUsage);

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

    void updateSamplingState()
    {
        if (!isVisible() || isMinimized()) {
            stopSampling();
            return;
        }
        if (m_timer.isActive())
            return;

        m_history.clear();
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
        m_remoteSummary->setText(network.remoteDetails.join(QLatin1Char('\n')));
        m_linkUsage->setVisible(network.estimatedUtilization >= 0);
        if (network.estimatedUtilization >= 0)
            m_linkUsage->setValue(qRound(network.estimatedUtilization * 10));
        m_cpuGraph->refresh();
        m_memoryGraph->refresh();
        m_httpGraph->refresh();
        m_networkGraph->setReferenceRate(network.referenceBytesPerSecond());
        m_networkGraph->refresh();
    }

    std::shared_ptr<ProcessResourceMonitor> m_monitor;
    QTimer m_timer;
    QElapsedTimer m_elapsed;
    std::shared_ptr<NetworkResourceMonitor> m_networkMonitor;
    ResourceHistory m_history;
    QLabel *m_cpuSummary = nullptr;
    QLabel *m_memorySummary = nullptr;
    ResourceGraph *m_cpuGraph = nullptr;
    ResourceGraph *m_memoryGraph = nullptr;
    QLabel *m_httpSummary = nullptr;
    ResourceGraph *m_httpGraph = nullptr;
    QLabel *m_networkSummary = nullptr;
    QLabel *m_remoteSummary = nullptr;
    QProgressBar *m_linkUsage = nullptr;
    ResourceGraph *m_networkGraph = nullptr;
};
}

QDialog *createResourceUsageDialog(const std::shared_ptr<ProcessResourceMonitor> &monitor, QWidget *parent,
                                   const std::shared_ptr<NetworkResourceMonitor> &network)
{
    return monitor ? new ResourceUsageDialog(monitor, parent, network) : nullptr;
}
