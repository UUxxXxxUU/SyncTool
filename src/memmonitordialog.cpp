#pragma execution_character_set("utf-8")
#include "memmonitordialog.h"
#include "processpickerdialog.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QMetaObject>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSettings>
#include <QShowEvent>
#include <QSpinBox>
#include <QSplitter>
#include <QTabWidget>
#include <QTableWidget>
#include <QTextBrowser>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace MemMon {

namespace {

QString serverFromSharePath(QString sharePath)
{
    sharePath = sharePath.trimmed();
    sharePath.replace('/', '\\');
    if (!sharePath.startsWith(QStringLiteral("\\\\"))) return {};
    const QString rest = sharePath.mid(2);
    const int slash = rest.indexOf('\\');
    return (slash > 0 ? rest.left(slash) : rest).trimmed();
}

QFrame *makeKpiCard(const QString &title, const QString &toolTip, const QString &objName,
                    QLabel **valOut, QLabel **subOut, QWidget *parent)
{
    auto *card = new QFrame(parent);
    card->setObjectName(objName);
    card->setFrameShape(QFrame::StyledPanel);
    const QString tObj = objName + QStringLiteral("Title");
    const QString vObj = objName + QStringLiteral("Val");
    const QString sObj = objName + QStringLiteral("Sub");
    card->setStyleSheet(QStringLiteral(
        "QFrame#%1{background:#F8FAFC;border:1px solid #E2E8F0;border-radius:6px;}").arg(objName));
    card->setToolTip(toolTip);
    auto *lay = new QVBoxLayout(card);
    lay->setContentsMargins(10, 8, 10, 8);
    lay->setSpacing(2);
    auto *t = new QLabel(title, card);
    t->setObjectName(tObj);
    t->setStyleSheet(QStringLiteral("QLabel#%1{border:none;background:transparent;color:#64748B;font-size:11.5px;}").arg(tObj));
    t->setToolTip(toolTip);
    auto *v = new QLabel(QStringLiteral("—"), card);
    v->setObjectName(vObj);
    v->setStyleSheet(QStringLiteral("QLabel#%1{border:none;background:transparent;color:#0F172A;font-size:16px;font-weight:700;}").arg(vObj));
    v->setToolTip(toolTip);
    auto *s = new QLabel(QStringLiteral("待采样"), card);
    s->setObjectName(sObj);
    s->setStyleSheet(QStringLiteral("QLabel#%1{border:none;background:transparent;color:#64748B;font-size:11px;}").arg(sObj));
    s->setToolTip(toolTip);
    lay->addWidget(t);
    lay->addWidget(v);
    lay->addWidget(s);
    if (valOut) *valOut = v;
    if (subOut) *subOut = s;
    return card;
}

constexpr int kOnboardingTourVersion = 2;
const QString kOnboardingSettingKey = QStringLiteral("memMon/onboardingSeenVersion");

struct TourStep
{
    QString title;
    QString body;
    QVector<QWidget *> targets;
};

// 窗内聚光灯分步新手引导遮罩（纯 Qt 绘制，零第三方依赖，支持缩放自适应与键盘操作）。
class SpotlightTourOverlay : public QWidget
{
public:
    SpotlightTourOverlay(QWidget *parent, QVector<TourStep> steps, std::function<void()> onDone)
        : QWidget(parent)
        , m_steps(std::move(steps))
        , m_onDone(std::move(onDone))
    {
        setObjectName(QStringLiteral("memMonSpotlightTour"));
        setAttribute(Qt::WA_StyledBackground, false);
        setFocusPolicy(Qt::StrongFocus);

        m_card = new QFrame(this);
        m_card->setObjectName(QStringLiteral("memMonTourCard"));
        m_card->setFixedWidth(372);
        m_card->setStyleSheet(QStringLiteral(
            "QFrame#memMonTourCard{background:#FFFFFF;border:1px solid #93C5FD;border-radius:10px;}"
            "QFrame#memMonTourCard QLabel{border:none;background:transparent;}"));

        auto *lay = new QVBoxLayout(m_card);
        lay->setContentsMargins(16, 14, 16, 14);
        lay->setSpacing(8);

        auto *hdr = new QHBoxLayout;
        m_badgeLabel = new QLabel(m_card);
        m_badgeLabel->setStyleSheet(QStringLiteral(
            "background:#EFF6FF;color:#1D4ED8;font-size:11px;font-weight:700;padding:2px 8px;border-radius:9px;"));
        m_titleLabel = new QLabel(m_card);
        m_titleLabel->setStyleSheet(QStringLiteral("color:#0F172A;font-size:14px;font-weight:700;"));
        hdr->addWidget(m_badgeLabel);
        hdr->addWidget(m_titleLabel, 1);
        lay->addLayout(hdr);

        m_bodyLabel = new QLabel(m_card);
        m_bodyLabel->setWordWrap(true);
        m_bodyLabel->setStyleSheet(QStringLiteral("color:#334155;font-size:12.5px;line-height:1.5;"));
        lay->addWidget(m_bodyLabel);

        auto *btnRow = new QHBoxLayout;
        btnRow->setSpacing(6);
        m_skipBtn = new QPushButton(QStringLiteral("跳过引导"), m_card);
        m_skipBtn->setObjectName(QStringLiteral("memMonTourSkipButton"));
        m_prevBtn = new QPushButton(QStringLiteral("上一步"), m_card);
        m_prevBtn->setObjectName(QStringLiteral("memMonTourPrevButton"));
        m_nextBtn = new QPushButton(QStringLiteral("下一步"), m_card);
        m_nextBtn->setObjectName(QStringLiteral("memMonTourNextButton"));
        m_nextBtn->setStyleSheet(QStringLiteral(
            "QPushButton{background:#2563EB;color:#FFFFFF;border:1px solid #1D4ED8;border-radius:5px;padding:4px 14px;font-weight:600;}"
            "QPushButton:hover{background:#1D4ED8;}"));
        btnRow->addWidget(m_skipBtn);
        btnRow->addStretch(1);
        btnRow->addWidget(m_prevBtn);
        btnRow->addWidget(m_nextBtn);
        lay->addLayout(btnRow);

        connect(m_skipBtn, &QPushButton::clicked, this, [this]() { finishTour(); });
        connect(m_prevBtn, &QPushButton::clicked, this, [this]() {
            if (m_index > 0) setStep(m_index - 1);
        });
        connect(m_nextBtn, &QPushButton::clicked, this, [this]() {
            if (m_index + 1 < m_steps.size()) setStep(m_index + 1);
            else finishTour();
        });

        if (parent) {
            parent->installEventFilter(this);
            setGeometry(parent->rect());
        }
        setStep(0);
    }

    ~SpotlightTourOverlay() override
    {
        if (parentWidget()) parentWidget()->removeEventFilter(this);
    }

    int currentStep() const { return m_index; }
    int stepCount() const { return m_steps.size(); }

    void setStep(int idx)
    {
        if (m_steps.isEmpty()) return;
        m_index = std::clamp(idx, 0, m_steps.size() - 1);
        const TourStep &st = m_steps[m_index];
        m_badgeLabel->setText(QStringLiteral("第 %1 / %2 步").arg(m_index + 1).arg(m_steps.size()));
        m_titleLabel->setText(st.title);
        m_bodyLabel->setText(st.body);
        m_prevBtn->setVisible(m_index > 0);
        m_nextBtn->setText(m_index + 1 == m_steps.size() ? QStringLiteral("开始使用") : QStringLiteral("下一步"));
        reposition();
        update();
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (watched == parentWidget() && (event->type() == QEvent::Resize || event->type() == QEvent::LayoutRequest)) {
            setGeometry(parentWidget()->rect());
            reposition();
            update();
        }
        return QWidget::eventFilter(watched, event);
    }

    void keyPressEvent(QKeyEvent *event) override
    {
        if (event->key() == Qt::Key_Escape) {
            finishTour();
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter || event->key() == Qt::Key_Right) {
            if (m_index + 1 < m_steps.size()) setStep(m_index + 1);
            else finishTour();
            return;
        }
        if (event->key() == Qt::Key_Left && m_index > 0) {
            setStep(m_index - 1);
            return;
        }
        QWidget::keyPressEvent(event);
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        event->accept();
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        QPainterPath full;
        full.addRoundedRect(rect(), 10, 10);
        if (!m_spotRects.isEmpty()) {
            QPainterPath masked = full;
            for (const QRect &spot : m_spotRects) {
                QPainterPath hole;
                hole.addRoundedRect(spot, 8, 8);
                masked = masked.subtracted(hole);
            }
            p.fillPath(masked, QColor(15, 23, 42, 138));
            for (const QRect &spot : m_spotRects) {
                p.setPen(QPen(QColor(59, 130, 246, 95), 5.0));
                p.drawRoundedRect(spot.adjusted(-1, -1, 1, 1), 9, 9);
                p.setPen(QPen(QColor(0x25, 0x63, 0xEB), 2.0));
                p.drawRoundedRect(spot, 8, 8);
            }
        } else {
            p.fillPath(full, QColor(15, 23, 42, 138));
        }
    }

private:
    void finishTour()
    {
        hide();
        if (m_onDone) m_onDone();
    }

    static bool shouldMergeSpotRects(const QRect &a, const QRect &b)
    {
        const int vOverlap = std::min(a.bottom(), b.bottom()) - std::max(a.top(), b.top());
        const int hGap = std::max(b.left() - a.right(), a.left() - b.right());
        if (vOverlap > 0 && hGap <= 28) return true;
        const int hOverlap = std::min(a.right(), b.right()) - std::max(a.left(), b.left());
        const int vGap = std::max(b.top() - a.bottom(), a.top() - b.bottom());
        const int minW = std::max(1, std::min(a.width(), b.width()));
        return (hOverlap * 2 >= minW && vGap <= 24);
    }

    void reposition()
    {
        m_spotRects.clear();
        m_spotBounds = QRect();
        if (m_index >= 0 && m_index < m_steps.size() && parentWidget()) {
            QVector<QRect> groups;
            for (QWidget *w : m_steps[m_index].targets) {
                if (!w || !w->isVisible()) continue;
                const QPoint tl = w->mapTo(parentWidget(), QPoint(0, 0));
                const QRect r(tl, w->size());
                bool merged = false;
                for (QRect &g : groups) {
                    if (shouldMergeSpotRects(g, r)) {
                        g = g.united(r);
                        merged = true;
                        break;
                    }
                }
                if (!merged) groups.append(r);
            }
            const QRect clampBounds = rect().adjusted(6, 6, -6, -6);
            for (QRect g : groups) {
                g = g.adjusted(-6, -5, 6, 5).intersected(clampBounds);
                if (g.isValid()) {
                    m_spotRects.append(g);
                    m_spotBounds = m_spotBounds.isValid() ? m_spotBounds.united(g) : g;
                }
            }
        }

        m_card->adjustSize();
        const int cw = m_card->width();
        const int ch = m_card->height();
        int x = (width() - cw) / 2;
        int y = (height() - ch) / 2;
        if (m_spotBounds.isValid()) {
            x = std::clamp(m_spotBounds.left(), 16, std::max(16, width() - cw - 16));
            if (m_spotBounds.bottom() + 14 + ch <= height() - 14) {
                y = m_spotBounds.bottom() + 14;
            } else if (m_spotBounds.top() - 14 - ch >= 36) {
                y = m_spotBounds.top() - 14 - ch;
            } else {
                x = std::clamp(width() - cw - 24, 16, std::max(16, width() - cw - 16));
                y = std::clamp(m_spotBounds.top() + 16, 42, std::max(42, height() - ch - 16));
            }
        }
        m_card->move(x, y);
    }

    QVector<TourStep> m_steps;
    std::function<void()> m_onDone;
    int m_index = 0;
    QVector<QRect> m_spotRects;
    QRect m_spotBounds;
    QFrame *m_card = nullptr;
    QLabel *m_badgeLabel = nullptr;
    QLabel *m_titleLabel = nullptr;
    QLabel *m_bodyLabel = nullptr;
    QPushButton *m_skipBtn = nullptr;
    QPushButton *m_prevBtn = nullptr;
    QPushButton *m_nextBtn = nullptr;
};

} // namespace

// ===== MemTrendChartWidget =====

MemTrendChartWidget::MemTrendChartWidget(QWidget *parent)
    : QWidget(parent)
{
    setMinimumHeight(210);
    setMouseTracking(true);
}

void MemTrendChartWidget::setData(const QVector<MemSample> &samples, const QVector<MemTimelineMarker> &markers)
{
    m_samples = samples;
    m_markers = markers;
    if (m_hoverIndex >= m_samples.size()) m_hoverIndex = -1;
    update();
}

void MemTrendChartWidget::appendSample(const MemSample &sample)
{
    m_samples.append(sample);
    update();
}

void MemTrendChartWidget::setMarkers(const QVector<MemTimelineMarker> &markers)
{
    m_markers = markers;
    update();
}

void MemTrendChartWidget::setZeroBaseline(bool zeroBase)
{
    if (m_zeroBaseline != zeroBase) {
        m_zeroBaseline = zeroBase;
        update();
    }
}

void MemTrendChartWidget::setHostCpuCores(int cores)
{
    if (m_hostCpuCores != cores) {
        m_hostCpuCores = cores;
        update();
    }
}

void MemTrendChartWidget::clearData()
{
    m_samples.clear();
    m_markers.clear();
    m_hoverIndex = -1;
    update();
}

void MemTrendChartWidget::mouseMoveEvent(QMouseEvent *event)
{
    if (m_samples.size() < 2) return;
    const int padL = 64, padR = 64;
    const int w = std::max(1, width() - padL - padR);
    const double ratio = std::clamp(double(event->x() - padL) / double(w), 0.0, 1.0);
    const double t0 = m_samples.first().elapsedSec;
    const double t1 = std::max(t0 + 1.0, m_samples.last().elapsedSec);
    const double targetT = t0 + ratio * (t1 - t0);
    auto it = std::lower_bound(m_samples.cbegin(), m_samples.cend(), targetT,
                               [](const MemSample &s, double t) { return s.elapsedSec < t; });
    int best = 0;
    if (it == m_samples.cend()) {
        best = m_samples.size() - 1;
    } else {
        best = int(it - m_samples.cbegin());
        if (best > 0 && std::abs(m_samples[best - 1].elapsedSec - targetT) < std::abs(m_samples[best].elapsedSec - targetT)) {
            --best;
        }
    }
    if (best != m_hoverIndex) {
        m_hoverIndex = best;
        update();
    }
}

void MemTrendChartWidget::leaveEvent(QEvent *)
{
    if (m_hoverIndex != -1) {
        m_hoverIndex = -1;
        update();
    }
}

void MemTrendChartWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.fillRect(rect(), Qt::white);
    p.setPen(QColor(0xE2, 0xE8, 0xF0));
    p.drawRoundedRect(rect().adjusted(0, 0, -1, -1), 6, 6);

    if (m_samples.size() < 2) {
        p.setPen(QColor(0x64, 0x74, 0x8B));
        p.drawText(rect(), Qt::AlignCenter, QStringLiteral("开始监控后将在此实时绘制自适应内存与资源趋势曲线…"));
        return;
    }

    const int padL = 64, padR = 64, padT = 24, padB = 22;
    const int totalH = height() - padT - padB;
    const int h1 = int(totalH * 0.64);
    const int gap = 16;
    const int y1Top = padT;
    const int y1Bot = y1Top + h1;
    const int y2Top = y1Bot + gap;
    const int y2Bot = height() - padB;
    const int plotW = std::max(10, width() - padL - padR);

    const double t0 = m_samples.first().elapsedSec;
    const double t1 = std::max(t0 + 1.0, m_samples.last().elapsedSec);

    double privMin = m_samples.first().privateMB, privMax = m_samples.first().privateMB;
    double wsMin = m_samples.first().wsMB, wsMax = m_samples.first().wsMB;
    double maxRes = 10.0;
    bool hasCpu = false;
    double cpuMax = 0.0;
    for (const auto &s : m_samples) {
        privMin = std::min(privMin, s.privateMB);
        privMax = std::max(privMax, s.privateMB);
        wsMin = std::min(wsMin, s.wsMB);
        wsMax = std::max(wsMax, s.wsMB);
        if (s.handles > 0) maxRes = std::max(maxRes, double(s.handles));
        if (s.gdi > 0) maxRes = std::max(maxRes, double(s.gdi));
        if (s.user > 0) maxRes = std::max(maxRes, double(s.user));
        if (s.threads > 0) maxRes = std::max(maxRes, double(s.threads));
        const double nc = normalizeCpuPercent(s.cpuPercent, m_hostCpuCores);
        if (nc >= 0.0) {
            hasCpu = true;
            cpuMax = std::max(cpuMax, nc);
        }
    }
    const double cpuAxisMax = hasCpu
        ? (m_hostCpuCores > 0
               ? std::clamp(std::ceil(std::max(10.0, cpuMax * 1.15) / 10.0) * 10.0, 20.0, 100.0)
               : std::max(20.0, std::ceil(cpuMax * 1.15 / 10.0) * 10.0))
        : 100.0;

    double pLo = 0.0, pHi = std::max(10.0, privMax * 1.12);
    double wLo = 0.0, wHi = std::max(10.0, wsMax * 1.12);
    if (!m_zeroBaseline) {
        const double pSpan = std::max(4.0, privMax - privMin);
        pLo = std::max(0.0, privMin - pSpan * 0.12);
        pHi = privMax + pSpan * 0.12;
        const double wSpan = std::max(4.0, wsMax - wsMin);
        wLo = std::max(0.0, wsMin - wSpan * 0.12);
        wHi = wsMax + wSpan * 0.12;
    } else {
        const double bothMax = std::max(pHi, wHi);
        pHi = wHi = bothMax;
    }
    maxRes *= 1.15;

    auto mapX = [&](double t) { return padL + (t - t0) / (t1 - t0) * plotW; };
    auto mapY1 = [&](double v, double lo, double hi) {
        const double r = (v - lo) / std::max(1e-6, hi - lo);
        return y1Top + (1.0 - std::clamp(r, 0.0, 1.0)) * (y1Bot - y1Top);
    };
    auto mapY2 = [&](double v) {
        return y2Top + (1.0 - std::clamp(v / std::max(1.0, maxRes), 0.0, 1.0)) * std::max(10, y2Bot - y2Top);
    };

    QFont smallFont = font();
    smallFont.setPointSizeF(8.5);
    p.setFont(smallFont);

    // 上图网格 & 双 Y 轴刻度（左红 Private，右蓝 WS）
    for (int g = 0; g <= 3; ++g) {
        const double y = y1Top + (y1Bot - y1Top) * g / 3.0;
        const double pv = pHi - (pHi - pLo) * g / 3.0;
        const double wv = wHi - (wHi - wLo) * g / 3.0;
        p.setPen(QColor(0xF1, 0xF5, 0xF9));
        p.drawLine(QPointF(padL, y), QPointF(width() - padR, y));
        p.setPen(QColor(0xDC, 0x26, 0x26));
        p.drawText(QRectF(2, y - 7, padL - 6, 14), Qt::AlignRight | Qt::AlignVCenter, QStringLiteral("%1M").arg(pv, 0, 'f', 1));
        p.setPen(QColor(0x25, 0x63, 0xEB));
        p.drawText(QRectF(width() - padR + 4, y - 7, padR - 6, 14), Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("%1M").arg(wv, 0, 'f', 1));
    }

    // 垂直事件标记
    for (const auto &m : m_markers) {
        if (m.elapsedSec < t0 || m.elapsedSec > t1) continue;
        const double x = mapX(m.elapsedSec);
        QPen mp(QColor(0xF5, 0x9E, 0x0B), 1.2, Qt::DashLine);
        p.setPen(mp);
        p.drawLine(QPointF(x, y1Top), QPointF(x, y2Bot));
    }

    auto drawCurve = [&](const QColor &col, double widthPx, std::function<double(const MemSample &)> getter,
                         std::function<double(double)> yMap) {
        QPainterPath path;
        bool started = false;
        const int step = std::max(1, m_samples.size() / 600);
        for (int i = 0; i < m_samples.size(); i += step) {
            const double val = getter(m_samples[i]);
            if (val < 0.0) { started = false; continue; }
            const QPointF pt(mapX(m_samples[i].elapsedSec), yMap(val));
            if (!started) { path.moveTo(pt); started = true; }
            else path.lineTo(pt);
        }
        if (m_samples.size() > 1) {
            const double val = getter(m_samples.last());
            if (val >= 0.0) {
                const QPointF pt(mapX(m_samples.last().elapsedSec), yMap(val));
                if (!started) path.moveTo(pt); else path.lineTo(pt);
            }
        }
        p.setPen(QPen(col, widthPx));
        p.drawPath(path);
    };

    drawCurve(QColor(0xDC, 0x26, 0x26), 2.1, [](const MemSample &s) { return s.privateMB; },
              [&](double v) { return mapY1(v, pLo, pHi); });
    drawCurve(QColor(0x25, 0x63, 0xEB), 1.4, [](const MemSample &s) { return s.wsMB; },
              [&](double v) { return mapY1(v, wLo, wHi); });

    // 下图：句柄/GDI/USER/线程（左轴）+ CPU 占用率（右轴）
    for (int g = 0; g <= 2; ++g) {
        const double y = y2Top + (y2Bot - y2Top) * g / 2.0;
        const double rv = maxRes * (1.0 - g / 2.0);
        p.setPen(QColor(0xF1, 0xF5, 0xF9));
        p.drawLine(QPointF(padL, y), QPointF(width() - padR, y));
        p.setPen(QColor(0x64, 0x74, 0x8B));
        p.drawText(QRectF(2, y - 7, padL - 6, 14), Qt::AlignRight | Qt::AlignVCenter, QString::number(int(rv)));
        if (hasCpu) {
            const double cv = cpuAxisMax * (1.0 - g / 2.0);
            p.setPen(QColor(0xE1, 0x1D, 0x48));
            p.drawText(QRectF(width() - padR + 4, y - 7, padR - 6, 14), Qt::AlignLeft | Qt::AlignVCenter,
                       QStringLiteral("%1%").arg(cv, 0, 'f', 0));
        }
    }
    drawCurve(QColor(0x16, 0xA3, 0x4A), 1.6, [](const MemSample &s) { return double(s.handles); }, mapY2);
    drawCurve(QColor(0x93, 0x33, 0xEA), 1.4, [](const MemSample &s) { return double(s.gdi); }, mapY2);
    drawCurve(QColor(0x08, 0x91, 0xB2), 1.4, [](const MemSample &s) { return double(s.user); }, mapY2);
    drawCurve(QColor(0xEA, 0x58, 0x0C), 1.4, [](const MemSample &s) { return double(s.threads); }, mapY2);
    if (hasCpu) {
        auto mapY2Cpu = [&](double v) {
            return y2Top + (1.0 - std::clamp(v / std::max(1.0, cpuAxisMax), 0.0, 1.0)) * std::max(10, y2Bot - y2Top);
        };
        drawCurve(QColor(0xE1, 0x1D, 0x48), 1.5,
                  [this](const MemSample &s) { return normalizeCpuPercent(s.cpuPercent, m_hostCpuCores); },
                  mapY2Cpu);
    }

    // 图例与起止时间
    p.setPen(QColor(0xDC, 0x26, 0x26));
    p.drawText(padL, 16, QStringLiteral("■ 私有内存 Private（%1~%2 MB）").arg(privMin, 0, 'f', 1).arg(privMax, 0, 'f', 1));
    p.setPen(QColor(0x25, 0x63, 0xEB));
    p.drawText(padL + 235, 16, QStringLiteral("■ 物理内存 WS（右轴）"));
    p.setPen(QColor(0x16, 0xA3, 0x4A));
    p.drawText(padL, y2Top - 3, QStringLiteral("■ 句柄"));
    p.setPen(QColor(0x93, 0x33, 0xEA));
    p.drawText(padL + 55, y2Top - 3, QStringLiteral("■ GDI"));
    p.setPen(QColor(0x08, 0x91, 0xB2));
    p.drawText(padL + 108, y2Top - 3, QStringLiteral("■ USER"));
    p.setPen(QColor(0xEA, 0x58, 0x0C));
    p.drawText(padL + 168, y2Top - 3, QStringLiteral("■ 线程"));
    if (hasCpu) {
        p.setPen(QColor(0xE1, 0x1D, 0x48));
        p.drawText(padL + 225, y2Top - 3, QStringLiteral("■ CPU%（右轴）"));
    }

    p.setPen(QColor(0x64, 0x74, 0x8B));
    p.drawText(padL, height() - 5, m_samples.first().timestampText);
    p.drawText(QRect(padL, height() - 18, plotW, 16), Qt::AlignRight | Qt::AlignBottom, m_samples.last().timestampText);

    // 悬停读数十字线
    if (m_hoverIndex >= 0 && m_hoverIndex < m_samples.size()) {
        const MemSample &s = m_samples[m_hoverIndex];
        const double hx = mapX(s.elapsedSec);
        p.setPen(QPen(QColor(0x94, 0xA3, 0xB8), 1.0, Qt::DotLine));
        p.drawLine(QPointF(hx, y1Top), QPointF(hx, y2Bot));
        const double normCpu = normalizeCpuPercent(s.cpuPercent, m_hostCpuCores);
        const QString tip = QStringLiteral("%1 | Private %2 MB | WS %3 MB | CPU %4 | 句柄 %5 | 线程 %6 | GDI %7 | USER %8")
            .arg(s.timestampText).arg(s.privateMB, 0, 'f', 2).arg(s.wsMB, 0, 'f', 2)
            .arg(normCpu >= 0.0 ? QStringLiteral("%1%").arg(normCpu, 0, 'f', 1) : QStringLiteral("N/A"))
            .arg(s.handles >= 0 ? QString::number(s.handles) : QStringLiteral("N/A"))
            .arg(s.threads >= 0 ? QString::number(s.threads) : QStringLiteral("N/A"))
            .arg(s.gdi >= 0 ? QString::number(s.gdi) : QStringLiteral("N/A"))
            .arg(s.user >= 0 ? QString::number(s.user) : QStringLiteral("N/A"));
        const int tw = p.fontMetrics().horizontalAdvance(tip) + 14;
        int tx = int(hx) + 8;
        if (tx + tw > width() - 10) tx = int(hx) - tw - 8;
        p.fillRect(QRect(tx, y1Top + 4, tw, 20), QColor(15, 23, 42, 225));
        p.setPen(Qt::white);
        p.drawText(QRect(tx + 7, y1Top + 4, tw - 14, 20), Qt::AlignVCenter | Qt::AlignLeft, tip);
    }
}

// ===== MemMonitorDialog =====

MemMonitorDialog::MemMonitorDialog(QWidget *parent)
    : RoundedDialog(parent)
    , m_client(new MemAgentClient(this))
    , m_symbolizer(new NativeSymbolizerRunner(this))
{
    setWindowTitle(QStringLiteral("内存泄漏监控与分析"));
    resize(1060, 740);
    setupUi();

    connect(m_client, &MemAgentClient::processListReady, this, [this](const QVector<TargetProcessInfo> &procs) {
        m_pickProcessBtn->setEnabled(true);
        m_pickProcessBtn->setText(QStringLiteral("选择进程…"));
        if (procs.isEmpty()) {
            RoundedMessageBox::information(this, QStringLiteral("进程列表"), QStringLiteral("未枚举到可用目标进程。"));
            return;
        }
        ProcessPickerDialog dlg(procs, m_targetCombo->currentIndex() <= 0, m_processEdit->text().trimmed(), this);
        if (dlg.exec() == QDialog::Accepted) {
            m_selectedProcess = dlg.selectedProcess();
            m_waitForStartSelected = dlg.waitForStartSelected();
            if (m_waitForStartSelected || m_selectedProcess.pid == 0) {
                m_processEdit->setText(m_selectedProcess.name);
                appendLogLine(QStringLiteral("已设定等待目标进程启动：%1").arg(m_selectedProcess.name));
            } else {
                m_processEdit->setText(m_selectedProcess.displayLabel());
                appendLogLine(QStringLiteral("已选定目标进程：%1（路径：%2）").arg(m_selectedProcess.displayLabel(), m_selectedProcess.imagePath));
            }
        }
    });
    connect(m_client, &MemAgentClient::processListFailed, this, [this](const QString &err, const RemoteTroubleshoot::Context &ctx) {
        m_pickProcessBtn->setEnabled(true);
        m_pickProcessBtn->setText(QStringLiteral("选择进程…"));
        m_lastTroubleshoot = ctx;
        m_troubleshootBtn->setVisible(true);
        m_statusLabel->setText(QStringLiteral("枚举进程失败：%1").arg(err));
        appendLogLine(QStringLiteral("枚举进程失败：%1").arg(err));
    });
    connect(m_client, &MemAgentClient::remoteSessionDetected, this,
            [this](const QString &rid, const QString &proc, quint32 pid, double sec, const QString &remoteUnc) {
        if (isMonitoringActive()) return;
        m_detectedRemoteRunId = rid;
        m_detectedRemoteProcName = proc;
        m_detectedRemotePid = pid;
        m_detectedRemoteUnc = remoteUnc;
        if (m_reconnectRemoteBtn) m_reconnectRemoteBtn->setVisible(!remoteUnc.isEmpty());
        if (m_stopRemoteBtn) m_stopRemoteBtn->setVisible(true);
        m_statusLabel->setText(QStringLiteral("检测到远端正在运行的会话：%1 (PID %2，已运行 %3) · 可直接点右侧「接管该会话」或「停止远端会话」")
                                   .arg(proc).arg(pid).arg(formatDurationHms(sec)));
    });
    connect(m_client, &MemAgentClient::sampleReceived, this, [this](const MemSample &s) {
        m_samples.append(s);
        if (m_cycleActive && s.privateMB > m_cyclePeakMB) m_cyclePeakMB = s.privateMB;
        if (m_samples.size() <= 600 || (m_samples.size() % 4 == 0)) {
            m_verdict = analyzeSamples(m_samples, m_activeConfig.warmupMinutes, m_activeConfig.minSteadyHours,
                                       m_activeConfig.sampleIntervalSec, true);
        }
        m_chart->appendSample(s);
        updateKpiCards();
        updateElapsedLabel();
        if (m_samples.size() == 1 && !m_generatingReport) updateControlStates();
        if (m_samples.size() % 4 == 1) refreshAnalysisTab();
    });
    connect(m_client, &MemAgentClient::layer1Received, this, [this](const Layer1Snapshot &snap, bool isBaseline) {
        if (isBaseline || !m_layer1Base.ok) m_layer1Base = snap;
        m_layer1Latest = snap;
        m_layer1History.append(snap);
        m_layer1Diff = compareLayer1Snapshots(m_layer1Base, m_layer1Latest);
        refreshAnalysisTab();
        appendLogLine(QStringLiteral("已采集 Layer 1：Private %1 MB（小块 %2 / 大块≥1M %3），总线程 %4")
                          .arg(snap.privateTotalMB, 0, 'f', 1)
                          .arg(snap.privateSmallMB, 0, 'f', 1)
                          .arg(snap.privateLargeMB, 0, 'f', 1)
                          .arg(snap.totalThreads));
    });
    connect(m_client, &MemAgentClient::liveStacksRawReady, this, [this](const LiveAllocProfile &raw) {
        if (m_symbolizing) {
            m_hasPendingRawProfile = true;
            m_pendingRawProfile = raw;
            return;
        }
        m_symbolizing = true;
        MemRunConfig cfg = m_activeConfig;
        if (!m_client->activeProcessPath().isEmpty()) cfg.targetPath = m_client->activeProcessPath();
        m_symbolizer->symbolizeAsync(raw, cfg);
    });
    connect(m_symbolizer, &NativeSymbolizerRunner::symbolizeFinished, this, [this](const LiveAllocProfile &resolved) {
        m_symbolizing = false;
        m_liveProfile = resolved;
        if (m_liveProfile.valid && !m_liveProfile.topFunctions.isEmpty()) {
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            if (m_lastFuncCheckpointMs == 0 || (nowMs - m_lastFuncCheckpointMs) >= m_checkpointIntervalMs) {
                m_lastFuncCheckpointMs = nowMs;
                recordFunctionCheckpointRound(m_funcCheckpoints, m_liveProfile);
                ++m_checkpointRoundCount;
                // 全程自适应降采样压缩：每满 24 轮将旧历史隔点折半压缩并把采样步长翻倍（上限 1h），
                // 确保 12~24h 长测后半段闲置也不会冲掉前半段业务活跃期的持续增长轨迹。
                if (m_checkpointRoundCount >= 24) {
                    compactFunctionCheckpoints(m_funcCheckpoints, 14);
                    m_checkpointRoundCount = 12;
                    m_checkpointIntervalMs = std::min<qint64>(m_checkpointIntervalMs * 2, 3600000LL);
                }
            }
            annotateSustainedGrowth(m_liveProfile, m_funcCheckpoints);
        }
        updateKpiCards();
        refreshLiveStacksTab();
        refreshAnalysisTab();
        if (m_hasPendingRawProfile) {
            m_hasPendingRawProfile = false;
            m_symbolizing = true;
            MemRunConfig cfg = m_activeConfig;
            if (!m_client->activeProcessPath().isEmpty()) cfg.targetPath = m_client->activeProcessPath();
            m_symbolizer->symbolizeAsync(m_pendingRawProfile, cfg);
        }
    });
    connect(m_client, &MemAgentClient::statusChanged, this, [this](const QString &, const QString &detail, const QString &, const QString &engMsg) {
        m_statusLabel->setText(engMsg.isEmpty() ? detail : QStringLiteral("%1　|　%2").arg(detail, engMsg));
    });
    connect(m_client, &MemAgentClient::logMessage, this, &MemMonitorDialog::appendLogLine);
    connect(m_client, &MemAgentClient::remoteErrorOccurred, this, [this](const QString &err, const RemoteTroubleshoot::Context &ctx) {
        m_lastTroubleshoot = ctx;
        m_troubleshootBtn->setVisible(true);
        m_statusLabel->setText(err);
        appendLogLine(QStringLiteral("远端错误：%1").arg(err));
    });
    connect(m_client, &MemAgentClient::monitoringStopped, this, [this](const QString &reason) {
        if (m_elapsedTimer) m_elapsedTimer->stop();
        if (!m_samples.isEmpty()) {
            m_finalElapsedSec = std::max(m_finalElapsedSec, m_samples.last().elapsedSec);
        } else if (m_monitorStartedUtc.isValid()) {
            m_finalElapsedSec = std::max(0.0, double(m_monitorStartedUtc.msecsTo(QDateTime::currentDateTimeUtc())) / 1000.0);
        }
        appendLogLine(QStringLiteral("监控已结束：%1").arg(reason));

        // 远端启动失败且尚未采集到任何有效数据时，不生成空白无效报告污染历史记录
        if (m_samples.isEmpty() && !m_layer1Latest.ok && !m_liveProfile.valid
            && reason.contains(QStringLiteral("失败"))) {
            if (!m_runDir.isEmpty() && QFileInfo(m_runDir).isDir()) {
                QDir(m_runDir).removeRecursively();
            }
            m_runDir.clear();
            m_latestReportHtml.clear();
            updateElapsedLabel();
            updateControlStates();
            m_statusLabel->setText(QStringLiteral("监控未能启动（%1），请点击右侧「查看处理方案…」排查。").arg(reason));
            emit activeMonitorStateChanged();
            return;
        }

        // 若远端网络中断导致未拉回 samples.csv，使用内存中的已采样本兜底落盘，确保报告原始证据链接完整
        if (!m_runDir.isEmpty() && !m_samples.isEmpty()) {
            const QString localCsv = QDir(m_runDir).filePath(QStringLiteral("samples.csv"));
            if (!QFileInfo(localCsv).isFile() || QFileInfo(localCsv).size() <= 0) {
                QFile cf(localCsv);
                if (cf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                    cf.write((csvHeaderLine() + QLatin1Char('\n')).toUtf8());
                    for (const auto &s : m_samples) {
                        cf.write((formatSampleCsvLine(s) + QLatin1Char('\n')).toUtf8());
                    }
                    cf.close();
                }
            }
        }
        m_verdict = analyzeSamples(m_samples, m_activeConfig.warmupMinutes, m_activeConfig.minSteadyHours,
                                   m_activeConfig.sampleIntervalSec, false);
        updateKpiCards();
        updateElapsedLabel();
        refreshAnalysisTab();
        refreshLiveStacksTab();
        saveCurrentManifest(true);
        generateHtmlReport(false, false);
        updateControlStates();
        // 停止后自动切到「结果分析」或「实时泄漏函数」页签，让用户一眼看到结论与报告按钮
        m_tabs->setCurrentIndex(m_liveProfile.valid && !m_liveProfile.topFunctions.isEmpty() ? 1 : 0);
        m_statusLabel->setText(QStringLiteral("监控已结束（%1）· 正在后台生成离线 HTML 报告，请稍候…").arg(reason));
        emit activeMonitorStateChanged();
    });

    m_elapsedTimer = new QTimer(this);
    m_elapsedTimer->setInterval(1000);
    connect(m_elapsedTimer, &QTimer::timeout, this, &MemMonitorDialog::updateElapsedLabel);
}

MemMonitorDialog::~MemMonitorDialog()
{
    if (m_elapsedTimer) m_elapsedTimer->stop();
    if (m_symbolizer) m_symbolizer->disconnect(this);
    if (m_client) {
        m_client->disconnect(this);
        if (m_client->isRunning()) {
            m_client->stopMonitoring(QStringLiteral("监控窗口销毁"));
        }
    }
}

void MemMonitorDialog::setupUi()
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(14, 10, 14, 12);
    root->setSpacing(8);

    // Row 1: 监控目标 + 历史/新手引导/帮助（清爽主操作行）
    auto *row1 = new QHBoxLayout;
    row1->addWidget(new QLabel(QStringLiteral("监控目标："), this));
    m_targetCombo = new QComboBox(this);
    m_targetCombo->setMinimumWidth(260);
    m_targetCombo->setToolTip(QStringLiteral(
        "选择要检查哪台电脑上的软件：\n"
        "• 本机（当前电脑）：直接在本机运行排查，适合测试工程师在机台本地或开发机自测；\n"
        "• 远端主机：从主界面主机列表直接连接远程机台采集，无需提前开启 VS 远程调试器。"));
    row1->addWidget(m_targetCombo, 1);
    m_historyBtn = new QPushButton(QStringLiteral("历史记录…"), this);
    m_historyBtn->setToolTip(QStringLiteral(
        "打开历史报告管理器：可切换任意本地或共享目录，按进程、风险等级或关键词筛选，\n"
        "双击直接打开 HTML 报告，按住 Ctrl 选 2 条可一键对比前后复测结果，也支持导入离线诊断包。"));
    m_tourBtn = new QPushButton(QStringLiteral("新手引导"), this);
    m_tourBtn->setObjectName(QStringLiteral("memMonTourButton"));
    m_tourBtn->setToolTip(QStringLiteral("逐步高亮演示 5 步快速上手流程，零基础也能立刻学会。"));
    m_helpBtn = new QPushButton(QStringLiteral("使用帮助"), this);
    m_helpBtn->setToolTip(QStringLiteral("打开内存泄漏监控使用帮助：包含 3 种模式选择建议、快速上手步骤与 PDB 符号优先级说明。"));
    row1->addWidget(m_historyBtn);
    row1->addWidget(m_tourBtn);
    row1->addWidget(m_helpBtn);
    root->addLayout(row1);

    // Row 2: 被测进程 + 准星/选择 + 一键开始 + 高级设置折叠开关
    auto *row2 = new QHBoxLayout;
    row2->addWidget(new QLabel(QStringLiteral("被测进程："), this));
    m_processEdit = new QLineEdit(this);
    m_processEdit->setPlaceholderText(QStringLiteral("点右侧「选择进程…」挑选，或直接输入软件名（如 MyApp.exe）"));
    m_processEdit->setToolTip(QStringLiteral(
        "填或选要监控的程序名称（例如 MyApp.exe）。\n"
        "如果目标软件还没启动，也可以直接手输入程序名再点「开始监控」，等它启动后会自动接入。"));
    row2->addWidget(m_processEdit, 1);
    m_crosshairBtn = new WindowCrosshairButton(this);
    row2->addWidget(m_crosshairBtn);
    m_pickProcessBtn = new QPushButton(QStringLiteral("选择进程…"), this);
    m_pickProcessBtn->setToolTip(QStringLiteral("列出目标电脑上正在运行的全部软件，支持按名字、窗口标题搜索挑选。"));
    row2->addWidget(m_pickProcessBtn);
    m_startStopBtn = new QPushButton(QStringLiteral("▶ 开始监控"), this);
    m_startStopBtn->setObjectName(QStringLiteral("memMonStartStopBtn"));
    m_startStopBtn->setMinimumWidth(116);
    m_startStopBtn->setToolTip(QStringLiteral("开始记录内存曲线与泄漏函数；再次点击可随时停止并自动生成可转发的离线 HTML 报告。"));
    row2->addWidget(m_startStopBtn);
    m_advancedToggleBtn = new QPushButton(QStringLiteral("▸ 高级设置"), this);
    m_advancedToggleBtn->setObjectName(QStringLiteral("memMonAdvancedToggle"));
    m_advancedToggleBtn->setCheckable(true);
    m_advancedToggleBtn->setChecked(false);
    m_advancedToggleBtn->setToolTip(QStringLiteral("日常排查用默认配置即可；需要切换定位模式、调采样频率、填 PDB 目录或用共享通道时再点此展开。"));
    row2->addWidget(m_advancedToggleBtn);
    root->addLayout(row2);

    // Collapsible Advanced Panel（默认收起，保持主界面简洁）
    auto *advFrame = new QFrame(this);
    advFrame->setObjectName(QStringLiteral("memMonAdvancedPanel"));
    advFrame->setFrameShape(QFrame::StyledPanel);
    auto *advLay = new QVBoxLayout(advFrame);
    advLay->setContentsMargins(10, 7, 10, 7);
    advLay->setSpacing(6);

    auto *advRow1 = new QHBoxLayout;
    advRow1->addWidget(new QLabel(QStringLiteral("定位模式："), advFrame));
    m_engineCombo = new QComboBox(advFrame);
    m_engineCombo->addItem(QStringLiteral("精准定位（64KB 泊松无偏采样 · 推荐）"), 101);
    m_engineCombo->addItem(QStringLiteral("精准全量（0 丢包 · 极小泄漏复现）"), 100);
    m_engineCombo->addItem(QStringLiteral("零侵入只读（仅曲线与内存构成 · 不注入）"), int(StackEngineMode::None));
    m_engineCombo->setItemData(0, QStringLiteral("默认推荐（Chrome 同款 64KB 泊松无偏采样）：同时精准覆盖小块堆与大块内存，11.5h 重载实测 0 丢包、极低开销，本机免管理员提权，停止自动还原。"), Qt::ToolTipRole);
    m_engineCombo->setItemData(1, QStringLiteral("记录每一笔内存申请与释放（0 丢包），适合几分钟内复现极细小泄漏；高频重负载长测建议用默认 64KB 泊松采样。"), Qt::ToolTipRole);
    m_engineCombo->setItemData(2, QStringLiteral("完全不注入目标进程，只记录内存/显存/句柄曲线与 Layer 1 大小块演进，适合 32 位软件或严禁注入的产线挂机。"), Qt::ToolTipRole);
    m_engineCombo->setToolTip(QStringLiteral(
        "决定用哪种方式抓「是谁把内存漏掉的」：\n"
        "• 精准定位（64KB 泊松无偏采样 · 推荐）：同时覆盖小块堆与大块内存，低开销不指错人，本机免提权；\n"
        "• 精准全量（0 丢包）：短时复现极小泄漏专用；\n"
        "• 零侵入只读：不注入进程，仅记录趋势曲线与 Layer 1 内存构成。"));
    m_engineCombo->setMinimumWidth(260);
    advRow1->addWidget(m_engineCombo);

    advRow1->addWidget(new QLabel(QStringLiteral("采样(秒)："), advFrame));
    m_intervalSpin = new QSpinBox(advFrame);
    m_intervalSpin->setRange(1, 300);
    m_intervalSpin->setValue(5);
    m_intervalSpin->setMinimumWidth(82);
    m_intervalSpin->setToolTip(QStringLiteral(
        "每隔多少秒记录一次内存和资源数值：\n"
        "• 默认 5 秒：适合绝大多数排查；\n"
        "• 1~2 秒：适合几分钟就能复现的快泄漏；\n"
        "• 15~30 秒：适合通宵 24 小时挂机老化。"));
    advRow1->addWidget(m_intervalSpin);

    advRow1->addWidget(new QLabel(QStringLiteral("时长："), advFrame));
    m_durationCombo = new QComboBox(advFrame);
    m_durationCombo->addItem(QStringLiteral("1 小时"), 1);
    m_durationCombo->addItem(QStringLiteral("4 小时"), 4);
    m_durationCombo->addItem(QStringLiteral("24 小时"), 24);
    m_durationCombo->addItem(QStringLiteral("不限时长"), 0);
    m_durationCombo->setCurrentIndex(2);
    m_durationCombo->setToolTip(QStringLiteral("监控到设定时间会自动停止并生成离线报告；选「不限时长」则会一直监控到你手动点停止。"));
    advRow1->addWidget(m_durationCombo);

    m_sharePortableCheck = new QCheckBox(QStringLiteral("共享便携通道"), advFrame);
    m_sharePortableCheck->setToolTip(QStringLiteral(
        "如果远端电脑的防火墙拦住了远程任务连接，可以勾选此项：\n"
        "程序会把极简探针放到共享文件夹的 .rrs-memmon 目录里，在远端电脑双击里面的启动脚本即可实时回传数据。"));
    advRow1->addWidget(m_sharePortableCheck);
    advRow1->addStretch(1);
    advLay->addLayout(advRow1);

    auto *advRow2 = new QHBoxLayout;
    advRow2->addWidget(new QLabel(QStringLiteral("附加 PDB："), advFrame));
    m_customPdbEdit = new QLineEdit(advFrame);
    m_customPdbEdit->setPlaceholderText(QStringLiteral("默认留空即可：自动优先使用运行机同版本 PDB，其次本机 Release 目录"));
    m_customPdbEdit->setToolTip(QStringLiteral(
        "PDB 是编译软件时生成的「代码说明书」，用来把冷冰冰的内存地址翻译成你能看懂的函数名和源码行号。\n"
        "默认留空就会自动优先找运行机上的同版本 PDB，只有找不到或版本不匹配时才需要手动填路径（多目录用分号 ; 分隔）。"));
    advRow2->addWidget(m_customPdbEdit, 1);
    m_browsePdbBtn = new QPushButton(QStringLiteral("浏览…"), advFrame);
    m_browsePdbBtn->setToolTip(QStringLiteral("从本机选择一个存放 .pdb 符号文件的文件夹追加到搜索列表。"));
    advRow2->addWidget(m_browsePdbBtn);
    m_autoBaselineCheck = new QCheckBox(QStringLiteral("2 分钟自动设基准"), advFrame);
    m_autoBaselineCheck->setObjectName(QStringLiteral("memMonAutoBaselineCheck"));
    m_autoBaselineCheck->setChecked(true);
    m_autoBaselineCheck->setToolTip(QStringLiteral(
        "默认推荐开启（免人工守候）：\n"
        "监控稳定运行满 2 分钟后，自动把之前的一次性起步缓存归零记为对比基准，\n"
        "后续榜单与报告只聚焦真正持续新涨出来的泄漏；若你提前手动点过「设为对比基准」，则不会重复覆盖。"));
    advRow2->addWidget(m_autoBaselineCheck);
    advLay->addLayout(advRow2);

    m_advancedPanel = advFrame;
    m_advancedPanel->setVisible(false);
    root->addWidget(m_advancedPanel);

    // Row 3: 状态摘要与按阶段动态显现的快捷按钮（空闲时不摆一排灰色禁用按钮）
    auto *row4 = new QHBoxLayout;
    m_riskBadge = new QLabel(QStringLiteral("等待开始"), this);
    m_riskBadge->setObjectName(QStringLiteral("memMonRiskBadge"));
    m_riskBadge->setStyleSheet(QStringLiteral("QLabel#memMonRiskBadge{background:#64748B;color:#fff;font-weight:700;padding:3px 10px;border-radius:10px;}"));
    m_riskBadge->setToolTip(QStringLiteral(
        "自动诊断结论徽章（颜色代表风险高低）：\n"
        "• 灰色：等待开始或刚起步数据还少；\n"
        "• 绿色：内存基本平稳，未见明显泄漏；\n"
        "• 黄色：有轻微上涨或待观察，建议多跑一会儿；\n"
        "• 橙色：疑似内存泄漏（最低谷值持续抬高）；\n"
        "• 红色：高度确认存在内存泄漏，请直接看下方泄漏函数榜。"));
    row4->addWidget(m_riskBadge);
    m_elapsedLabel = new QLabel(this);
    m_elapsedLabel->setObjectName(QStringLiteral("memMonElapsedBadge"));
    m_elapsedLabel->setStyleSheet(QStringLiteral(
        "QLabel#memMonElapsedBadge{background:#EFF6FF;color:#1E40AF;border:1px solid #BFDBFE;font-weight:600;padding:2px 9px;border-radius:10px;}"));
    m_elapsedLabel->setToolTip(QStringLiteral("当前本次监控已连续记录的时长与样本条数（每秒自动刷新）。"));
    m_elapsedLabel->setVisible(false);
    row4->addWidget(m_elapsedLabel);
    m_statusLabel = new QLabel(this);
    m_statusLabel->setObjectName(QStringLiteral("memMonStatusLabel"));
    m_statusLabel->setStyleSheet(QStringLiteral("QLabel#memMonStatusLabel{color:#334155;}"));
    row4->addWidget(m_statusLabel, 1);
    m_reconnectRemoteBtn = new QPushButton(QStringLiteral("接管该会话"), this);
    m_reconnectRemoteBtn->setToolTip(QStringLiteral("不中断远端正在运行的监控探针，直接接入实时拉取其已采集的曲线与泄漏堆栈。"));
    m_reconnectRemoteBtn->setVisible(false);
    row4->addWidget(m_reconnectRemoteBtn);
    m_stopRemoteBtn = new QPushButton(QStringLiteral("停止远端会话"), this);
    m_stopRemoteBtn->setToolTip(QStringLiteral("通知远端正在运行的监控探针安全卸载并停止后台计划任务。"));
    m_stopRemoteBtn->setVisible(false);
    row4->addWidget(m_stopRemoteBtn);
    m_troubleshootBtn = new QPushButton(QStringLiteral("查看处理方案…"), this);
    m_troubleshootBtn->setToolTip(QStringLiteral("针对刚才遇到的具体报错，查看一步步图文排查与一键复制修复命令。"));
    m_troubleshootBtn->setVisible(false);
    row4->addWidget(m_troubleshootBtn);
    m_applyEngineBtn = new QPushButton(QStringLiteral("应用新引擎"), this);
    m_applyEngineBtn->setToolTip(QStringLiteral("无需停止当前监控，立即把定位模式热切换成「高级设置」里新选的引擎。"));
    m_baselineBtn = new QPushButton(QStringLiteral("设为对比基准"), this);
    m_baselineBtn->setToolTip(QStringLiteral(
        "非常实用的快速定位技巧：\n"
        "先让软件稳定运行，点一下这里把「之前已占用的内存」归零记为基准；\n"
        "接下来去操作几遍疑似漏内存的按钮，下方榜单就只会按「刚才新涨出来的内存」排第一名。"));
    m_interimReportBtn = new QPushButton(QStringLiteral("生成阶段报告"), this);
    m_interimReportBtn->setObjectName(QStringLiteral("memMonInterimReportBtn"));
    m_interimReportBtn->setToolTip(QStringLiteral(
        "不中断当前监控（不卸载探针、不重置基准），立即按截至目前的曲线与堆栈生成并打开一份阶段 HTML 报告；\n"
        "后台生成报告期间，相关操作按钮会暂时冻结防止重复点击。"));
    m_openReportBtn = new QPushButton(QStringLiteral("打开最新报告"), this);
    m_openReportBtn->setToolTip(QStringLiteral("用浏览器打开本次生成的离线 HTML 报告，单文件离线保存，可直接分享查看。"));
    m_openDirBtn = new QPushButton(QStringLiteral("打开目录"), this);
    m_openDirBtn->setToolTip(QStringLiteral("在资源管理器中打开本次监控保存的原始 CSV、堆栈 JSON 与 HTML 报告文件夹。"));
    m_exportBundleBtn = new QPushButton(QStringLiteral("导出诊断包"), this);
    m_exportBundleBtn->setToolTip(QStringLiteral("把本次监控的报告和原始数据打包成 1 个 .zip 发给研发；研发拿到后可在自己电脑上导入并配 PDB 重新定位源码行。"));
    row4->addWidget(m_applyEngineBtn);
    row4->addWidget(m_baselineBtn);
    row4->addWidget(m_interimReportBtn);
    row4->addWidget(m_openReportBtn);
    row4->addWidget(m_openDirBtn);
    row4->addWidget(m_exportBundleBtn);
    root->addLayout(row4);

    // Row 5: 5 个 KPI 卡片（每个卡片均带初学者通俗悬停说明）
    auto *kpiRow = new QHBoxLayout;
    kpiRow->setSpacing(8);
    kpiRow->addWidget(makeKpiCard(
        QStringLiteral("私有内存 Private"),
        QStringLiteral("软件「自己独占」的内存大小，是判断内存泄漏最核心的指标。\n"
                       "• 正常现象：干活时升高，干完活会降回原来水平；\n"
                       "• 泄漏信号：跑着跑着一直往上爬，业务停下来也降不回去。"),
        QStringLiteral("kpiCardPrivate"),
        &m_kpiPrivVal, &m_kpiPrivSub, this), 1);
    kpiRow->addWidget(makeKpiCard(
        QStringLiteral("稳态增速"),
        QStringLiteral("去掉软件刚启动时的正常预热波动后，估算平均每小时多占多少内存（MB/h）。\n"
                       "• 接近 0：基本稳定，没明显泄漏；\n"
                       "• 持续为正且 R² 越接近 1.00：说明涨势越规律，越像真实泄漏。"),
        QStringLiteral("kpiCardSlope"),
        &m_kpiSlopeVal, &m_kpiSlopeSub, this), 1);
    kpiRow->addWidget(makeKpiCard(
        QStringLiteral("物理内存 WS"),
        QStringLiteral("软件当前真正占在「内存条（RAM）」里的大小，相当于任务管理器里常见的内存占用。\n"
                       "它容易受系统回收或窗口最小化影响忽高忽低，判断是否泄漏请以左侧「私有内存 Private」为准。"),
        QStringLiteral("kpiCardWs"),
        &m_kpiWsVal, &m_kpiWsSub, this), 1);
    kpiRow->addWidget(makeKpiCard(
        QStringLiteral("CPU 占用率"),
        QStringLiteral("被测进程当前的处理器占用百分比（已按主机核数归一化，与 Windows 任务管理器 0~100% 口径一致）。\n"
                       "• 干活时升高属正常现象；\n"
                       "• 如果 CPU 已回落到 0% 空闲状态但左侧私有内存降不回去，就是实打实的内存泄漏。"),
        QStringLiteral("kpiCardCpu"),
        &m_kpiCpuVal, &m_kpiCpuSub, this), 1);
    kpiRow->addWidget(makeKpiCard(
        QStringLiteral("句柄 / 线程 / GDI / USER"),
        QStringLiteral("软件向 Windows 借用的系统资源数量，任何一项只增不减都是资源泄漏：\n"
                       "• 句柄：文件、事件、内核对象等「通行证」，漏多了会拖慢甚至卡死；\n"
                       "• 线程：后台干活的「工人」数量，只涨不落说明有线程漏了没退出；\n"
                       "• GDI：界面画笔/画刷/位图等绘图对象，超过上限会导致界面花屏或白屏；\n"
                       "• USER：窗口、菜单、图标等桌面控件对象，超过上限会导致弹不出新窗口；\n"
                       "• 下方 GPU 显存：软件占用的显卡专用/共享显存大小。"),
        QStringLiteral("kpiCardResources"),
        &m_kpiResVal, &m_kpiResSub, this), 1);
    kpiRow->addWidget(makeKpiCard(
        QStringLiteral("实时未释放堆栈"),
        QStringLiteral("堆栈引擎当前抓到的「已申请但还没归还」的内存总量与块数。\n"
                       "点过「设为对比基准」后，大数字会变成「设基准之后新涨出来的净增内存」，方便一眼看出刚才的操作漏了多少。"),
        QStringLiteral("kpiCardLiveStack"),
        &m_kpiStackVal, &m_kpiStackSub, this), 1);
    root->addLayout(kpiRow);

    // Row 6: 自适应趋势图 + 从 0 起算勾选
    auto *chartHdr = new QHBoxLayout;
    auto *chartTitle = new QLabel(QStringLiteral("实时趋势曲线（默认自适应贴合范围放大显示爬坡趋势，悬停查看精确数值）"), this);
    chartTitle->setObjectName(QStringLiteral("memMonChartTitle"));
    chartTitle->setStyleSheet(QStringLiteral("QLabel#memMonChartTitle{color:#334155;font-weight:600;}"));
    chartHdr->addWidget(chartTitle);
    chartHdr->addStretch(1);
    m_zeroBaseCheck = new QCheckBox(QStringLiteral("Y 轴从 0 起算"), this);
    m_zeroBaseCheck->setToolTip(QStringLiteral(
        "• 不勾选（默认）：纵轴自动贴合实际波动范围（例如 2880~2990 MB），方便一眼看出缓慢爬坡；\n"
        "• 勾选后：纵轴从 0 MB 画起，方便感受增长量占总内存的比例。"));
    chartHdr->addWidget(m_zeroBaseCheck);
    root->addLayout(chartHdr);

    m_chart = new MemTrendChartWidget(this);
    m_chart->setToolTip(QStringLiteral(
        "上半图：红色是私有内存 Private（判断泄漏主力），蓝色是物理内存 WS；\n"
        "下半图：句柄、线程、GDI 资源走势。\n"
        "把鼠标移到曲线上可查看任意时间点的精确数值，竖直虚线代表设基准、进程重启或同步事件。"));
    root->addWidget(m_chart);

    // Row 7: 4 个页签
    m_tabs = new QTabWidget(this);

    // Tab 1: 结果分析
    m_analysisBrowser = new QTextBrowser(this);
    m_analysisBrowser->setOpenExternalLinks(false);
    m_tabs->addTab(m_analysisBrowser, QStringLiteral("结果分析与虚拟内存构成"));
    m_tabs->setTabToolTip(0, QStringLiteral("自动总结有没有泄漏、内存是普通小块堆还是大块图像缓存、哪些模块建了最多线程，以及每 10 分钟最低谷值是否越抬越高。"));

    // Tab 2: 实时泄漏函数与调用栈
    auto *stackPage = new QWidget(this);
    auto *stackLay = new QVBoxLayout(stackPage);
    stackLay->setContentsMargins(6, 6, 6, 6);
    auto *stTop = new QHBoxLayout;
    m_stackSummaryLabel = new QLabel(QStringLiteral("开启「精准定位（64KB 泊松采样）」或「精准全量」后，每 3 秒自动刷新未释放泄漏函数榜与源码行号。"), stackPage);
    m_stackSummaryLabel->setObjectName(QStringLiteral("memMonStackSummary"));
    m_stackSummaryLabel->setStyleSheet(QStringLiteral("QLabel#memMonStackSummary{color:#334155;}"));
    m_stackSummaryLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_stackSummaryLabel->setMinimumWidth(0);
    stTop->addWidget(m_stackSummaryLabel, 1);
    m_reparsePdbBtn = new QPushButton(QStringLiteral("更换本地 PDB 重解析…"), stackPage);
    m_reparsePdbBtn->setToolTip(QStringLiteral("如果下表只看到「模块+0x偏移」看不到函数名，点这里指向对应版本的 .pdb 文件夹即可 1 秒重新翻译出函数名与代码行号。"));
    m_copyStackBtn = new QPushButton(QStringLiteral("复制调用栈"), stackPage);
    m_copyStackBtn->setToolTip(QStringLiteral("一键复制下方完整调用栈文本，方便直接贴给研发同事或写进 Bug 单。"));
    stTop->addWidget(m_reparsePdbBtn);
    stTop->addWidget(m_copyStackBtn);
    stackLay->addLayout(stTop);

    auto *splitter = new QSplitter(Qt::Vertical, stackPage);
    m_funcTable = new QTableWidget(0, 7, splitter);
    m_funcTable->setHorizontalHeaderLabels({
        QStringLiteral("业务归属函数"), QStringLiteral("模块"), QStringLiteral("分配类型"),
        QStringLiteral("相对基准净增"), QStringLiteral("当前未释放"), QStringLiteral("未释放块数"), QStringLiteral("源码位置")
    });
    const QStringList funcHeaderTips = {
        QStringLiteral("最可能漏内存的业务函数名（已自动跳过系统底层库，直指你的业务代码）。"),
        QStringLiteral("这个函数属于哪个 .exe 或 .dll 文件。"),
        QStringLiteral("内存是通过哪种方式申请的：\n"
                       "• CRT（C/C++ 堆）：常规 new / malloc / std::vector 等运行库堆内存（业务泄漏最常见）；\n"
                       "• Heap（系统堆）：直接调 Windows HeapAlloc 的系统或第三方库原生堆；\n"
                       "• VirtualAlloc（大块内存）：直接向系统要的大块虚拟内存（大图、点云、相机/驱动缓存）；\n"
                       "• CoTaskMem（COM 堆）：Windows COM 组件分配的内存（对话框、DirectShow/WIC 等）。"),
        QStringLiteral("点过「设为对比基准」之后，这个函数新涨出来且还没释放的净增内存（重点看这一列！）。"),
        QStringLiteral("从启动捕获以来，这个函数累计申请且至今还没归还的总内存大小。"),
        QStringLiteral("至今还没释放的内存块数量；块数不断线性上涨说明每次调用都忘了释放。"),
        QStringLiteral("对应的源代码文件名和行号（需匹配同版本 PDB）；双击该行可尝试直接打开本机源码。")
    };
    for (int col = 0; col < funcHeaderTips.size(); ++col) {
        if (auto *hi = m_funcTable->horizontalHeaderItem(col)) hi->setToolTip(funcHeaderTips[col]);
    }
    m_funcTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_funcTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_funcTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_funcTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    m_funcTable->horizontalHeader()->setStretchLastSection(true);
    m_funcTable->setColumnWidth(0, 320);
    m_funcTable->setColumnWidth(1, 165);
    m_funcTable->setColumnWidth(2, 165);
    m_funcTable->setColumnWidth(3, 105);
    m_funcTable->setColumnWidth(4, 100);
    m_funcTable->setColumnWidth(5, 82);
    m_funcTable->setColumnWidth(6, 160);

    m_stackDetailEdit = new QPlainTextEdit(splitter);
    m_stackDetailEdit->setReadOnly(true);
    m_stackDetailEdit->setFont(QFont(QStringLiteral("Consolas"), 9));
    m_stackDetailEdit->setPlaceholderText(QStringLiteral("点击上方函数行查看完整调用栈（→ 标注业务归属帧，双击行尝试打开本地源码）…"));
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);
    stackLay->addWidget(splitter, 1);
    m_tabs->addTab(stackPage, QStringLiteral("实时泄漏函数与调用栈"));
    m_tabs->setTabToolTip(1, QStringLiteral("直接列出「哪些函数申请的内存一直没释放」排行榜，点击任意一行可在下方查看完整调用路径和源码行号。"));

    // Tab 3: 业务循环分析
    auto *cycPage = new QWidget(this);
    auto *cycLay = new QVBoxLayout(cycPage);
    cycLay->setContentsMargins(6, 6, 6, 6);
    auto *cycBar = new QHBoxLayout;
    cycBar->addWidget(new QLabel(QStringLiteral("业务动作名："), cycPage));
    m_cycleNameEdit = new QLineEdit(QStringLiteral("业务循环复测"), cycPage);
    m_cycleNameEdit->setToolTip(QStringLiteral("给这组重复测试起个名字，例如「打开关闭窗口」「重复执行一次核心任务」，最终会写进离线报告。"));
    cycBar->addWidget(m_cycleNameEdit, 1);
    cycBar->addWidget(new QLabel(QStringLiteral("泄漏阈值(MB/轮)："), cycPage));
    m_cycleLimitSpin = new QDoubleSpinBox(cycPage);
    m_cycleLimitSpin->setRange(0.01, 500.0);
    m_cycleLimitSpin->setDecimals(2);
    m_cycleLimitSpin->setValue(0.20);
    m_cycleLimitSpin->setMinimumWidth(104);
    m_cycleLimitSpin->setToolTip(QStringLiteral("平均每做 1 轮业务动作净涨超过这个值（MB），就会判定为「存在业务循环泄漏」。"));
    cycBar->addWidget(m_cycleLimitSpin);
    m_cycleStartBtn = new QPushButton(QStringLiteral("开始循环组"), cycPage);
    m_cycleStartBtn->setToolTip(QStringLiteral("记下做动作前的内存作为第 0 轮基准，并同步重置右侧堆栈对比基准。"));
    m_cycleRecordBtn = new QPushButton(QStringLiteral("记录本轮"), cycPage);
    m_cycleRecordBtn->setToolTip(QStringLiteral("每在被测软件里完整做完 1 次动作并回到空闲态后点一下，自动记录本轮净增与峰值。"));
    m_cycleEndBtn = new QPushButton(QStringLiteral("结束循环组"), cycPage);
    m_cycleEndBtn->setToolTip(QStringLiteral("结束本组重复测试并给出最终循环泄漏判定。"));
    cycBar->addWidget(m_cycleStartBtn);
    cycBar->addWidget(m_cycleRecordBtn);
    cycBar->addWidget(m_cycleEndBtn);
    cycLay->addLayout(cycBar);

    m_cycleVerdictLabel = new QLabel(QStringLiteral("提示：点「开始循环组」记基准，每做完 1 轮业务点「记录本轮」，连跑 5 轮自动判定是否循环泄漏。"), cycPage);
    cycLay->addWidget(m_cycleVerdictLabel);

    m_cycleTable = new QTableWidget(0, 7, cycPage);
    m_cycleTable->setHorizontalHeaderLabels({
        QStringLiteral("轮次"), QStringLiteral("时间"), QStringLiteral("轮末私有内存"),
        QStringLiteral("轮内峰值"), QStringLiteral("本轮变化"), QStringLiteral("累计变化"), QStringLiteral("句柄 / 线程 / GDI / USER")
    });
    const QStringList cycHeaderTips = {
        QStringLiteral("第 0 轮是开始前的基准，第 1、2、3… 轮是你重复执行业务动作的次数。"),
        QStringLiteral("记录这一轮数据时的时间戳。"),
        QStringLiteral("做完本轮动作、程序回到安静状态后的私有内存（重点看它是不是每一轮都越涨越高）。"),
        QStringLiteral("做这一轮动作过程中瞬间冲到的最高内存（干完活能回落就不算泄漏）。"),
        QStringLiteral("相比上一轮多占了多少内存；如果连着好几轮都是正数，高度怀疑该动作存在泄漏。"),
        QStringLiteral("从第 0 轮基准到现在总共净涨了多少内存。"),
        QStringLiteral("本轮结束时的句柄、线程、GDI 与 USER 窗口对象数。")
    };
    for (int col = 0; col < cycHeaderTips.size(); ++col) {
        if (auto *hi = m_cycleTable->horizontalHeaderItem(col)) hi->setToolTip(cycHeaderTips[col]);
    }
    m_cycleTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    m_cycleTable->horizontalHeader()->setStretchLastSection(true);
    m_cycleTable->setColumnWidth(0, 66);
    m_cycleTable->setColumnWidth(1, 146);
    m_cycleTable->setColumnWidth(2, 118);
    m_cycleTable->setColumnWidth(3, 110);
    m_cycleTable->setColumnWidth(4, 104);
    m_cycleTable->setColumnWidth(5, 104);
    m_cycleTable->setColumnWidth(6, 210);
    m_cycleTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    cycLay->addWidget(m_cycleTable, 1);
    m_tabs->addTab(cycPage, QStringLiteral("业务循环分析"));
    m_tabs->setTabToolTip(2, QStringLiteral("适合人工验证「某个按钮/动作做一次是不是就漏一次」：做一轮点一次「记录本轮」，连跑 5 轮自动下结论。"));

    // Tab 4: 运行日志
    m_logEdit = new QPlainTextEdit(this);
    m_logEdit->setReadOnly(true);
    m_logEdit->setMaximumBlockCount(5000);
    m_logEdit->setFont(QFont(QStringLiteral("Consolas"), 9));
    m_tabs->addTab(m_logEdit, QStringLiteral("运行日志"));
    m_tabs->setTabToolTip(3, QStringLiteral("记录探针启动、PDB 符号加载、报告生成和报错细节的流水日志，遇到问题可复制发给研发。"));

    root->addWidget(m_tabs, 1);

    // 信号连接
    connect(m_targetCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MemMonitorDialog::onTargetChanged);
    connect(m_sharePortableCheck, &QCheckBox::toggled, this, &MemMonitorDialog::onTargetChanged);
    connect(m_pickProcessBtn, &QPushButton::clicked, this, &MemMonitorDialog::onPickProcessClicked);
    connect(m_crosshairBtn, &WindowCrosshairButton::processPicked, this, [this](const TargetProcessInfo &info) {
        m_selectedProcess = info;
        m_waitForStartSelected = false;
        m_processEdit->setText(info.displayLabel());
        appendLogLine(QStringLiteral("准星拾取目标进程：%1（%2）").arg(info.displayLabel(), info.imagePath));
    });
    connect(m_crosshairBtn, &WindowCrosshairButton::pickFailed, this, [this](const QString &msg) {
        m_statusLabel->setText(msg);
    });
    connect(m_browsePdbBtn, &QPushButton::clicked, this, [this]() {
        const QString d = QFileDialog::getExistingDirectory(this, QStringLiteral("选择附加本地 PDB 目录"), m_localReleaseDir);
        if (!d.isEmpty()) {
            const QString cur = m_customPdbEdit->text().trimmed();
            m_customPdbEdit->setText(cur.isEmpty() ? d : (cur + QLatin1Char(';') + d));
        }
    });
    connect(m_startStopBtn, &QPushButton::clicked, this, &MemMonitorDialog::onStartOrStopClicked);
    connect(m_advancedToggleBtn, &QPushButton::toggled, this, [this](bool on) {
        m_advancedPanel->setVisible(on);
        m_advancedToggleBtn->setText(on ? QStringLiteral("▾ 收起设置") : QStringLiteral("▸ 高级设置"));
        updateControlStates();
    });
    connect(m_engineCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateIdleSummaryText();
        updateControlStates();
    });
    connect(m_intervalSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, [this]() { updateIdleSummaryText(); });
    connect(m_durationCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { updateIdleSummaryText(); });
    connect(m_applyEngineBtn, &QPushButton::clicked, this, &MemMonitorDialog::onApplyStackEngineClicked);
    connect(m_baselineBtn, &QPushButton::clicked, this, &MemMonitorDialog::onSetBaselineClicked);
    connect(m_reparsePdbBtn, &QPushButton::clicked, this, &MemMonitorDialog::onReparseWithCustomPdb);
    connect(m_interimReportBtn, &QPushButton::clicked, this, &MemMonitorDialog::onInterimReportClicked);
    connect(m_openReportBtn, &QPushButton::clicked, this, &MemMonitorDialog::onOpenLatestReport);
    connect(m_openDirBtn, &QPushButton::clicked, this, &MemMonitorDialog::onOpenRunDir);
    connect(m_exportBundleBtn, &QPushButton::clicked, this, &MemMonitorDialog::onExportBundleClicked);
    connect(m_historyBtn, &QPushButton::clicked, this, &MemMonitorDialog::onShowHistoryDialog);
    connect(m_tourBtn, &QPushButton::clicked, this, &MemMonitorDialog::startOnboardingTour);
    connect(m_helpBtn, &QPushButton::clicked, this, [this]() { showHelpDialog(this); });
    connect(m_troubleshootBtn, &QPushButton::clicked, this, [this]() {
        RemoteTroubleshoot::show(m_lastTroubleshoot, this);
    });
    connect(m_reconnectRemoteBtn, &QPushButton::clicked, this, [this]() {
        if (isMonitoringActive() || m_detectedRemoteUnc.isEmpty()) return;
        MemRunConfig cfg = buildCurrentRunConfig();
        cfg.mode = TargetMode::RemoteScheduledTask;
        cfg.targetName = m_detectedRemoteProcName;
        cfg.initialPid = m_detectedRemotePid;
        m_processEdit->setText(m_detectedRemoteProcName);
        m_samples.clear();
        m_markers.clear();
        m_verdict = {};
        m_layer1Base = {};
        m_layer1Latest = {};
        m_layer1Diff = {};
        m_layer1History.clear();
        m_liveProfile = {};
        m_funcCheckpoints.clear();
        m_lastFuncCheckpointMs = 0;
        m_checkpointIntervalMs = 20000;
        m_checkpointRoundCount = 0;
        m_cycleGroups.clear();
        m_cycleActive = false;
        m_latestReportHtml.clear();
        m_reconnectRemoteBtn->setVisible(false);
        m_stopRemoteBtn->setVisible(false);
        m_troubleshootBtn->setVisible(false);
        m_chart->clearData();
        m_funcTable->setRowCount(0);
        m_stackDetailEdit->clear();
        m_cycleTable->setRowCount(0);
        m_logEdit->clear();

        m_activeConfig = cfg;
        m_runId = m_detectedRemoteRunId;
        m_runDir = QDir(dataRootDirectory()).filePath(cfg.hostId + QLatin1Char('/') + m_runId);
        QString err;
        if (!m_client->attachToRemoteSession(cfg, m_runId, m_detectedRemoteUnc, m_runDir, &err)) {
            RoundedMessageBox::warning(this, QStringLiteral("接管失败"), err);
            return;
        }
        m_monitorStartedUtc = QDateTime::currentDateTimeUtc();
        m_finalElapsedSec = 0.0;
        m_baselineSetInRun = true; // 既有会话保持远端已有基准，不重复自动清零
        if (m_elapsedTimer) m_elapsedTimer->start();
        updateElapsedLabel();
        saveCurrentManifest(false);
        updateControlStates();
        emit activeMonitorStateChanged();
    });
    connect(m_stopRemoteBtn, &QPushButton::clicked, this, [this]() {
        if (isMonitoringActive()) return;
        m_stopRemoteBtn->setEnabled(false);
        m_reconnectRemoteBtn->setVisible(false);
        m_statusLabel->setText(QStringLiteral("正在通知远端监控会话安全停止并卸载…"));
        MemRunConfig cfg = buildCurrentRunConfig();
        cfg.mode = TargetMode::RemoteScheduledTask;
        m_client->stopRemoteSession(cfg, [this](bool ok, const QString &msg) {
            m_stopRemoteBtn->setEnabled(true);
            m_stopRemoteBtn->setVisible(false);
            m_detectedRemoteRunId.clear();
            m_detectedRemoteUnc.clear();
            m_statusLabel->setText(ok ? QStringLiteral("远端旧监控会话已安全停止，可随时开始新监控。") : msg);
            appendLogLine(ok ? QStringLiteral("远端旧监控会话已安全停止。") : msg);
        });
    });
    connect(m_zeroBaseCheck, &QCheckBox::toggled, m_chart, &MemTrendChartWidget::setZeroBaseline);
    connect(m_funcTable, &QTableWidget::currentCellChanged, this, [this](int, int, int, int) { refreshSelectedStackDetail(); });
    connect(m_funcTable, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
        if (row >= 0 && row < m_liveProfile.topFunctions.size()) {
            const auto &fn = m_liveProfile.topFunctions[row];
            if (!fn.sourceFile.isEmpty() && fn.sourceLine > 0) {
                openLocalSourceLine(fn.sourceFile, fn.sourceLine);
            } else if (!fn.callerSourceFile.isEmpty() && fn.callerSourceLine > 0) {
                openLocalSourceLine(fn.callerSourceFile, fn.callerSourceLine);
            }
        }
    });
    connect(m_copyStackBtn, &QPushButton::clicked, this, [this]() {
        QApplication::clipboard()->setText(m_stackDetailEdit->toPlainText());
        m_statusLabel->setText(QStringLiteral("已复制选中函数的完整调用栈到剪贴板。"));
    });
    connect(m_cycleStartBtn, &QPushButton::clicked, this, &MemMonitorDialog::onStartCycleGroup);
    connect(m_cycleRecordBtn, &QPushButton::clicked, this, &MemMonitorDialog::onRecordCycleRound);
    connect(m_cycleEndBtn, &QPushButton::clicked, this, &MemMonitorDialog::onEndCycleGroup);

    updateIdleSummaryText();
    refreshAnalysisTab();
    updateControlStates();
}

void MemMonitorDialog::setHosts(const QVector<HostEntry> &hosts, const QString &localReleaseDir, int selectHostIndex)
{
    m_hosts = hosts;
    m_localReleaseDir = localReleaseDir;
    // 监控进行中再次打开窗口时保持当前监控目标与界面状态完全延续，不重置下拉框与选定进程
    if (isMonitoringActive()) {
        return;
    }

    const QSignalBlocker block(m_targetCombo);
    m_targetCombo->clear();
    m_targetCombo->addItem(QStringLiteral("本机（当前电脑 · 零配置直连）"), QStringLiteral("__local__"));
    for (int i = 0; i < m_hosts.size(); ++i) {
        const auto &h = m_hosts[i];
        m_targetCombo->addItem(QStringLiteral("远端：%1 — %2").arg(h.name, h.sharePath), h.id);
    }
    if (selectHostIndex >= 0 && selectHostIndex < m_hosts.size()) {
        m_targetCombo->setCurrentIndex(selectHostIndex + 1);
    } else {
        m_targetCombo->setCurrentIndex(0);
    }
    onTargetChanged();
}

void MemMonitorDialog::setSyncBusyChecker(const std::function<bool(const QString &, const QString &)> &checker)
{
    if (m_client) m_client->setSyncBusyChecker(checker);
}

bool MemMonitorDialog::isMonitoringActive() const
{
    return m_client && m_client->isRunning();
}

QVector<ActiveMonitorInfo> MemMonitorDialog::activeMonitors() const
{
    if (!isMonitoringActive()) return {};
    ActiveMonitorInfo info;
    info.hostId = m_activeConfig.hostId;
    info.hostName = m_activeConfig.hostName;
    info.server = m_activeConfig.server;
    info.sharePath = m_activeConfig.sharePath;
    info.processName = m_activeConfig.targetName;
    info.processPath = m_client->activeProcessPath().isEmpty() ? m_activeConfig.targetPath : m_client->activeProcessPath();
    info.elapsedHours = m_samples.isEmpty() ? 0.0 : m_samples.last().elapsedSec / 3600.0;
    info.isLocal = (m_activeConfig.mode == TargetMode::Local);
    return {info};
}

void MemMonitorDialog::recordExternalMarker(const QString &hostId, const QString &server, const QString &kind, const QString &label)
{
    if (!isMonitoringActive()) return;
    const bool match = (m_activeConfig.hostId == hostId)
        || (!server.isEmpty() && m_activeConfig.server.compare(server, Qt::CaseInsensitive) == 0);
    if (!match) return;
    const double el = m_samples.isEmpty() ? 0.0 : m_samples.last().elapsedSec;
    m_markers.append({el, QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")), kind, label});
    m_chart->setMarkers(m_markers);
    appendLogLine(QStringLiteral("[%1] %2").arg(kind, label));
}

int MemMonitorDialog::archiveRemotePdbsForMonitor(const QString &hostId, const QString &server)
{
    if (!isMonitoringActive()) return 0;
    const bool match = (m_activeConfig.hostId == hostId)
        || (!server.isEmpty() && m_activeConfig.server.compare(server, Qt::CaseInsensitive) == 0);
    if (!match || m_activeConfig.sharePath.isEmpty()) return 0;
    QStringList archived;
    const int n = archiveRemotePdbsForHost(m_activeConfig.sharePath, m_runId, &archived);
    if (n > 0) appendLogLine(QStringLiteral("同步前已归档 %1 个远端运行中 PDB 到本地隔离缓存。").arg(n));
    return n;
}

void MemMonitorDialog::stopMonitoringForHost(const QString &hostId, const QString &server, const QString &reason)
{
    if (!isMonitoringActive()) return;
    const bool match = (m_activeConfig.hostId == hostId)
        || (!server.isEmpty() && m_activeConfig.server.compare(server, Qt::CaseInsensitive) == 0);
    if (match) m_client->stopMonitoring(reason);
}

void MemMonitorDialog::stopActiveMonitoring(const QString &reason)
{
    if (isMonitoringActive()) {
        m_client->stopMonitoring(reason);
    }
}

bool MemMonitorDialog::startMonitoringForAttachedProcess(int selectHostIndex,
                                                         const QString &processName,
                                                         quint32 pid,
                                                         const QString &processPath,
                                                         StackEngineMode engine,
                                                         quint64 hookSampleBytes,
                                                         QString *error)
{
    if (selectHostIndex < 0 || selectHostIndex >= m_hosts.size()) {
        if (error) *error = QStringLiteral("指定的远端主机索引无效。");
        return false;
    }
    const HostEntry &host = m_hosts.at(selectHostIndex);
    const QString srv = serverFromSharePath(host.sharePath);

    if (isMonitoringActive()) {
        const bool sameHost = (m_activeConfig.hostId == host.id)
            || (!srv.isEmpty() && m_activeConfig.server.compare(srv, Qt::CaseInsensitive) == 0);
        if (sameHost) {
            recordExternalMarker(host.id, srv, QStringLiteral("Debug"),
                                 QStringLiteral("VS 远程调试已附加：%1 (PID %2)").arg(processName).arg(pid));
            return true;
        }
        if (error) {
            *error = QStringLiteral("当前正在监控其他目标（%1），请先停止后再联动启动 %2。")
                         .arg(m_activeConfig.hostName, host.name);
        }
        return false;
    }

    // 锁定目标主机、强制走计划任务直启（复位共享便携勾选）、设置引擎与被附加进程
    if (m_sharePortableCheck) {
        const QSignalBlocker sb(m_sharePortableCheck);
        m_sharePortableCheck->setChecked(false);
    }
    m_targetCombo->setCurrentIndex(selectHostIndex + 1);
    const int targetEngCode = (engine == StackEngineMode::DevPrecisionHook)
        ? (hookSampleBytes > 0 ? 101 : 100)
        : int(engine);
    const int engIdx = m_engineCombo->findData(targetEngCode);
    if (engIdx >= 0) m_engineCombo->setCurrentIndex(engIdx);

    m_selectedProcess = {};
    m_selectedProcess.pid = pid;
    m_selectedProcess.name = processName.trimmed();
    m_selectedProcess.imagePath = processPath.trimmed();
    m_selectedProcess.arch = QStringLiteral("x64");
    m_waitForStartSelected = (pid == 0);
    m_processEdit->setText(m_selectedProcess.pid > 0 ? m_selectedProcess.displayLabel() : m_selectedProcess.name);

    MemRunConfig cfg = buildCurrentRunConfig();
    if (cfg.targetName.trimmed().isEmpty()) {
        if (error) *error = QStringLiteral("未获取到被附加的远端进程名称。");
        return false;
    }

    m_samples.clear();
    m_markers.clear();
    m_verdict = {};
    m_layer1Base = {};
    m_layer1Latest = {};
    m_layer1Diff = {};
    m_layer1History.clear();
    m_liveProfile = {};
    m_funcCheckpoints.clear();
    m_lastFuncCheckpointMs = 0;
    m_checkpointIntervalMs = 20000;
    m_checkpointRoundCount = 0;
    m_cycleGroups.clear();
    m_cycleActive = false;
    m_latestReportHtml.clear();
    m_troubleshootBtn->setVisible(false);
    if (m_reconnectRemoteBtn) m_reconnectRemoteBtn->setVisible(false);
    if (m_stopRemoteBtn) m_stopRemoteBtn->setVisible(false);
    m_chart->clearData();
    m_funcTable->setRowCount(0);
    m_stackDetailEdit->clear();
    m_cycleTable->setRowCount(0);
    m_logEdit->clear();

    m_activeConfig = cfg;
    m_runId = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"))
        + QLatin1Char('_') + QUuid::createUuid().toString(QUuid::Id128).left(6);
    m_runDir = QDir(dataRootDirectory()).filePath(cfg.hostId + QLatin1Char('/') + m_runId);

    QString startErr;
    if (!m_client->startMonitoring(cfg, m_runId, m_runDir, &startErr)) {
        if (error) *error = startErr;
        return false;
    }
    m_monitorStartedUtc = QDateTime::currentDateTimeUtc();
    m_finalElapsedSec = 0.0;
    m_baselineSetInRun = false;
    if (m_elapsedTimer) m_elapsedTimer->start();
    m_markers.append({0.0, QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                      QStringLiteral("Debug"),
                      QStringLiteral("VS 远程调试已附加并联动启动：%1 (PID %2)").arg(cfg.targetName).arg(cfg.initialPid)});
    appendLogLine(QStringLiteral("已与 VS 远程调试联动启动监控：%1（PID %2，主机 %3）")
                      .arg(cfg.targetName).arg(cfg.initialPid).arg(cfg.hostName));
    updateElapsedLabel();
    saveCurrentManifest(false);
    updateControlStates();
    emit activeMonitorStateChanged();
    return true;
}

void MemMonitorDialog::showHelpDialog(QWidget *parent)
{
    QFile f(QStringLiteral(":/memmon-help.html"));
    if (!f.open(QIODevice::ReadOnly)) {
        RoundedMessageBox::warning(parent, QStringLiteral("帮助"), QStringLiteral("无法加载内存泄漏监控帮助文档。"));
        return;
    }
    RoundedDialog dlg(parent);
    dlg.setWindowTitle(QStringLiteral("内存泄漏监控使用帮助"));
    dlg.resize(780, 620);
    auto *lay = new QVBoxLayout(&dlg);
    auto *browser = new QTextBrowser(&dlg);
    browser->setHtml(QString::fromUtf8(f.readAll()));
    lay->addWidget(browser, 1);
    auto *btnRow = new QHBoxLayout;
    btnRow->addStretch(1);
    auto *closeBtn = new QPushButton(QStringLiteral("关闭"), &dlg);
    connect(closeBtn, &QPushButton::clicked, &dlg, &QDialog::accept);
    btnRow->addWidget(closeBtn);
    lay->addLayout(btnRow);
    dlg.exec();
}

int MemMonitorDialog::onboardingTourVersion()
{
    return kOnboardingTourVersion;
}

bool MemMonitorDialog::isOnboardingTourVisible() const
{
    return m_tourOverlay && m_tourOverlay->isVisible();
}

void MemMonitorDialog::startOnboardingTour()
{
    if (m_tourOverlay) {
        m_tourOverlay->deleteLater();
        m_tourOverlay = nullptr;
    }

    QVector<TourStep> steps;
    steps.append({
        QStringLiteral("选择要监控哪台电脑"),
        QStringLiteral("默认监控「本机（当前电脑）」，也可直接切换主界面已配置的远端机台，无需提前开启 VS 远程调试器；在主界面右键机台还可一键「快速附加并监控内存」。"),
        {m_targetCombo}
    });
    steps.append({
        QStringLiteral("选择要排查的软件"),
        QStringLiteral("点「选择进程…」从进程列表挑选目标软件；监控本机时，也可直接按住「⊕ 拖到目标窗口」移到目标软件窗口松开。"),
        {m_processEdit, m_crosshairBtn, m_pickProcessBtn}
    });
    steps.append({
        QStringLiteral("一键开始监控"),
        QStringLiteral("默认已配好「64KB 泊松无偏精准定位 + 5 秒采样 + 满 2 分钟自动设基准」，直接点击即可免提权开始，停止时自动安全还原。"),
        {m_startStopBtn}
    });
    steps.append({
        QStringLiteral("看趋势曲线与定位到函数"),
        QStringLiteral("上方状态栏会实时显示已监控时长，趋势图会自动放大波动区；怀疑泄漏时切到「实时泄漏函数与调用栈」即可看到具体函数和源码行号，停止后自动生成离线 HTML 报告。"),
        {m_chart, m_tabs}
    });
    steps.append({
        QStringLiteral("历史报告与高级设置按需使用"),
        QStringLiteral("点顶部「历史记录…」可切换任意本地/共享目录筛选打开历史报告，或按住 Ctrl 选 2 条对比前后复测结果；需要切零侵入只读模式、改采样间隔或指定 PDB 时再点「▸ 高级设置」。"),
        {m_historyBtn, m_advancedToggleBtn}
    });

    auto *overlay = new SpotlightTourOverlay(this, std::move(steps), [this]() {
        QSettings().setValue(kOnboardingSettingKey, kOnboardingTourVersion);
        if (m_tourOverlay) {
            m_tourOverlay->deleteLater();
            m_tourOverlay = nullptr;
        }
    });
    m_tourOverlay = overlay;
    overlay->show();
    overlay->raise();
    overlay->setFocus();
}

void MemMonitorDialog::showEvent(QShowEvent *event)
{
    RoundedDialog::showEvent(event);
    if (!m_onboardingChecked) {
        m_onboardingChecked = true;
        if (!isMonitoringActive() && QSettings().value(kOnboardingSettingKey, 0).toInt() < kOnboardingTourVersion) {
            QTimer::singleShot(120, this, [this]() {
                if (isVisible() && !isMonitoringActive() && !isOnboardingTourVisible()) {
                    startOnboardingTour();
                }
            });
        }
    }
}

void MemMonitorDialog::closeEvent(QCloseEvent *event)
{
    // 监控或后台生成报告期间关闭窗口仅隐藏到后台继续运行，不中断采样；重新打开即可延续原状态。
    // 如需结束监控，请点击窗口内「■ 停止并出报告」，或退出主程序时由主窗口自动安全收尾。
    if (isMonitoringActive() || m_generatingReport) {
        hide();
        event->ignore();
        if (isMonitoringActive()) {
            emit hiddenWhileRunning();
        }
        return;
    }
    RoundedDialog::closeEvent(event);
}

MemRunConfig MemMonitorDialog::buildCurrentRunConfig() const
{
    MemRunConfig cfg;
    const int idx = m_targetCombo->currentIndex();
    if (idx <= 0) {
        cfg.mode = TargetMode::Local;
        cfg.hostId = QStringLiteral("__local__");
        cfg.hostName = QStringLiteral("本机（当前电脑）");
    } else {
        const HostEntry &h = m_hosts[idx - 1];
        cfg.mode = m_sharePortableCheck->isChecked() ? TargetMode::RemoteShare : TargetMode::RemoteScheduledTask;
        cfg.hostId = h.id;
        cfg.hostName = h.name;
        cfg.sharePath = h.sharePath;
        cfg.server = serverFromSharePath(h.sharePath);
        cfg.username = h.username;
        cfg.password = h.password;
    }
    cfg.localReleaseDir = m_localReleaseDir;
    cfg.customSymbolDirs = m_customPdbEdit->text().trimmed();
    cfg.sampleIntervalSec = m_intervalSpin->value();
    cfg.durationHours = m_durationCombo->currentData().toInt();
    cfg.autoBaselineSec = (m_autoBaselineCheck && m_autoBaselineCheck->isChecked()) ? 120 : 0;

    const int engCode = m_engineCombo->currentData().toInt();
    if (engCode == 100) {
        cfg.stackEngine = StackEngineMode::DevPrecisionHook;
        cfg.hookSampleBytes = 0; // 全量 0 丢包
    } else if (engCode == 101) {
        cfg.stackEngine = StackEngineMode::DevPrecisionHook;
        cfg.hookSampleBytes = 65536; // 64 KB 泊松采样
    } else {
        cfg.stackEngine = static_cast<StackEngineMode>(engCode);
        cfg.hookSampleBytes = 0;
    }

    const QString typed = m_processEdit->text().trimmed();
    if (m_selectedProcess.pid > 0 && !m_waitForStartSelected && typed == m_selectedProcess.displayLabel()) {
        cfg.targetName = m_selectedProcess.name;
        cfg.targetPath = m_selectedProcess.imagePath;
        cfg.initialPid = m_selectedProcess.pid;
        cfg.initialStartTicks = m_selectedProcess.startTimeUtcTicks;
        cfg.targetArch = m_selectedProcess.arch.isEmpty() ? QStringLiteral("x64") : m_selectedProcess.arch;
    } else if (m_waitForStartSelected && !m_selectedProcess.name.isEmpty() && typed == m_selectedProcess.name) {
        cfg.targetName = m_selectedProcess.name;
        cfg.initialPid = 0;
        cfg.waitForStart = true;
    } else {
        cfg.targetName = typed;
        cfg.initialPid = 0;
    }
    return cfg;
}

void MemMonitorDialog::onTargetChanged()
{
    const bool isLocal = (m_targetCombo->currentIndex() <= 0);
    m_crosshairBtn->setVisible(isLocal);
    m_sharePortableCheck->setVisible(!isLocal);
    m_troubleshootBtn->setVisible(false);
    if (m_reconnectRemoteBtn) m_reconnectRemoteBtn->setVisible(false);
    if (m_stopRemoteBtn) m_stopRemoteBtn->setVisible(false);
    m_detectedRemoteRunId.clear();
    m_detectedRemoteUnc.clear();
    m_selectedProcess = {};
    m_waitForStartSelected = false;
    if (!isLocal && !m_sharePortableCheck->isChecked() && !isMonitoringActive()) {
        m_client->probeRemoteSession(buildCurrentRunConfig());
    }
}

void MemMonitorDialog::onPickProcessClicked()
{
    m_troubleshootBtn->setVisible(false);
    m_pickProcessBtn->setEnabled(false);
    m_pickProcessBtn->setText(QStringLiteral("枚举中…"));
    m_client->requestProcessList(buildCurrentRunConfig());
}

void MemMonitorDialog::onStartOrStopClicked()
{
    if (m_generatingReport) return;
    if (isMonitoringActive()) {
        m_client->stopMonitoring(QStringLiteral("用户手动停止"));
        return;
    }

    MemRunConfig cfg = buildCurrentRunConfig();
    if (cfg.targetName.trimmed().isEmpty()) {
        RoundedMessageBox::warning(this, QStringLiteral("提示"), QStringLiteral("请先选择被测进程或输入进程名（如 MyApp.exe）。"));
        return;
    }
    bool autoDowngradedX86 = false;
    if (cfg.stackEngine == StackEngineMode::DevPrecisionHook
        && cfg.targetArch.compare(QStringLiteral("x86"), Qt::CaseInsensitive) == 0) {
        cfg.stackEngine = StackEngineMode::None;
        cfg.hookSampleBytes = 0;
        autoDowngradedX86 = true;
    }

    m_samples.clear();
    m_markers.clear();
    m_verdict = {};
    m_layer1Base = {};
    m_layer1Latest = {};
    m_layer1Diff = {};
    m_layer1History.clear();
    m_liveProfile = {};
    m_funcCheckpoints.clear();
    m_lastFuncCheckpointMs = 0;
    m_checkpointIntervalMs = 20000;
    m_checkpointRoundCount = 0;
    m_cycleGroups.clear();
    m_cycleActive = false;
    m_latestReportHtml.clear();
    m_troubleshootBtn->setVisible(false);
    if (m_reconnectRemoteBtn) m_reconnectRemoteBtn->setVisible(false);
    if (m_stopRemoteBtn) m_stopRemoteBtn->setVisible(false);
    m_chart->clearData();
    m_funcTable->setRowCount(0);
    m_stackDetailEdit->clear();
    m_cycleTable->setRowCount(0);
    m_logEdit->clear();
    if (autoDowngradedX86) {
        appendLogLine(QStringLiteral("提示：目标进程为 32 位（x86），已自动降级为「零侵入只读」趋势与 Layer 1 监控。"));
    }

    m_activeConfig = cfg;
    m_runId = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"))
        + QLatin1Char('_') + QUuid::createUuid().toString(QUuid::Id128).left(6);
    m_runDir = QDir(dataRootDirectory()).filePath(
        (cfg.mode == TargetMode::Local ? QStringLiteral("local") : cfg.hostId) + QLatin1Char('/') + m_runId);

    QString err;
    if (!m_client->startMonitoring(cfg, m_runId, m_runDir, &err)) {
        RoundedMessageBox::warning(this, QStringLiteral("启动监控失败"), err);
        return;
    }
    m_monitorStartedUtc = QDateTime::currentDateTimeUtc();
    m_finalElapsedSec = 0.0;
    m_baselineSetInRun = false;
    m_pendingFinalReport = false;
    m_pendingFinalOpenAfter = false;
    if (m_elapsedTimer) m_elapsedTimer->start();
    updateElapsedLabel();
    saveCurrentManifest(false);
    updateControlStates();
    emit activeMonitorStateChanged();
}

void MemMonitorDialog::onApplyStackEngineClicked()
{
    if (!isMonitoringActive()) return;
    const int engCode = m_engineCombo->currentData().toInt();
    if (engCode == 100 || engCode == 101) {
        const quint64 sb = (engCode == 100) ? 0ULL : 65536ULL;
        m_activeConfig.stackEngine = StackEngineMode::DevPrecisionHook;
        m_activeConfig.hookSampleBytes = sb;
        m_client->sendStartHook(sb);
    } else {
        m_activeConfig.stackEngine = StackEngineMode::None;
        m_activeConfig.hookSampleBytes = 0ULL;
        m_client->sendStopStackEngine();
    }
    m_funcCheckpoints.clear();
    m_lastFuncCheckpointMs = 0;
    m_checkpointIntervalMs = 20000;
    m_checkpointRoundCount = 0;
    m_baselineSetInRun = false;
    m_markers.append({m_samples.isEmpty() ? 0.0 : m_samples.last().elapsedSec,
                      QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                      QStringLiteral("Engine"), QStringLiteral("切换堆栈引擎：%1").arg(m_engineCombo->currentText())});
    m_chart->setMarkers(m_markers);
    updateControlStates();
}

void MemMonitorDialog::onSetBaselineClicked()
{
    if (!isMonitoringActive()) return;
    m_baselineSetInRun = true;
    m_funcCheckpoints.clear();
    m_lastFuncCheckpointMs = 0;
    m_checkpointIntervalMs = 20000;
    m_checkpointRoundCount = 0;
    m_client->sendSetBaseline();
    m_markers.append({m_samples.isEmpty() ? 0.0 : m_samples.last().elapsedSec,
                      QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                      QStringLiteral("Baseline"), QStringLiteral("设置 pprof 对比基准")});
    m_chart->setMarkers(m_markers);
}

void MemMonitorDialog::onReparseWithCustomPdb()
{
    if (!m_liveProfile.valid) {
        RoundedMessageBox::information(this, QStringLiteral("提示"), QStringLiteral("当前尚无堆栈快照数据可供重解析。"));
        return;
    }
    const QString pdbDir = QFileDialog::getExistingDirectory(this, QStringLiteral("选择同版本本地 PDB 目录"), m_localReleaseDir);
    if (pdbDir.isEmpty()) return;
    LiveAllocProfile copy = m_liveProfile;
    symbolizeLiveProfileBlocking(copy, m_activeConfig, {pdbDir});
    annotateSustainedGrowth(copy, m_funcCheckpoints);
    m_liveProfile = copy;
    refreshLiveStacksTab();
    refreshAnalysisTab();
    appendLogLine(QStringLiteral("已使用指定 PDB 目录重解析完成：%1（%2）").arg(pdbDir, m_liveProfile.symbolStatus));
}

void MemMonitorDialog::onInterimReportClicked()
{
    if (!isMonitoringActive() || m_generatingReport) return;
    generateHtmlReport(true, true);
}

void MemMonitorDialog::onOpenLatestReport()
{
    if (!m_latestReportHtml.isEmpty() && QFileInfo::exists(m_latestReportHtml)) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(m_latestReportHtml));
    }
}

void MemMonitorDialog::onOpenRunDir()
{
    if (!m_runDir.isEmpty() && QFileInfo(m_runDir).isDir()) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(m_runDir));
    }
}

void MemMonitorDialog::onExportBundleClicked()
{
    if (m_runDir.isEmpty() || !QFileInfo(m_runDir).isDir()) {
        RoundedMessageBox::information(this, QStringLiteral("提示"), QStringLiteral("请先开始或完成一次监控后再导出诊断包。"));
        return;
    }
    const QString defZip = QDir::homePath() + QStringLiteral("/MemLeakBundle_%1.zip").arg(m_runId);
    const QString outZip = QFileDialog::getSaveFileName(this, QStringLiteral("导出离线诊断包"), defZip, QStringLiteral("ZIP 诊断包 (*.zip)"));
    if (outZip.isEmpty()) return;
    QString err;
    if (exportDiagnosticBundleZip(m_runDir, outZip, &err)) {
        RoundedMessageBox::information(this, QStringLiteral("导出成功"), QStringLiteral("诊断包已导出至：\n%1").arg(QDir::toNativeSeparators(outZip)));
    } else {
        RoundedMessageBox::warning(this, QStringLiteral("导出失败"), err);
    }
}

void MemMonitorDialog::onShowHistoryDialog()
{
    RoundedDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("历史报告、筛选浏览、前后对比与离线导入"));
    dlg.resize(1080, 620);
    auto *lay = new QVBoxLayout(&dlg);
    lay->setSpacing(8);

    // 顶部筛选与目录切换栏（支持切任意本地/共享目录、按目标/风险/关键词筛选）
    auto *filterRow = new QHBoxLayout;
    auto *browseDirBtn = new QPushButton(QStringLiteral("选择目录…"), &dlg);
    browseDirBtn->setToolTip(QStringLiteral("切换到任意本地或网络共享报告目录（支持直接识别独立 HTML 报告与历史场次）。"));
    auto *defaultDirBtn = new QPushButton(QStringLiteral("默认目录"), &dlg);
    defaultDirBtn->setToolTip(QStringLiteral("切回本工具默认历史数据根目录。"));
    auto *refreshBtn = new QPushButton(QStringLiteral("刷新"), &dlg);
    auto *procFilterCombo = new QComboBox(&dlg);
    procFilterCombo->setMinimumWidth(150);
    procFilterCombo->setToolTip(QStringLiteral("按被测程序名筛选历史记录。"));
    auto *riskFilterCombo = new QComboBox(&dlg);
    riskFilterCombo->addItem(QStringLiteral("全部风险"), 99);
    riskFilterCombo->addItem(QStringLiteral("高风险"), 3);
    riskFilterCombo->addItem(QStringLiteral("疑似泄漏"), 2);
    riskFilterCombo->addItem(QStringLiteral("需观察 / 轻微"), 1);
    riskFilterCombo->addItem(QStringLiteral("无明显增长"), 0);
    riskFilterCombo->addItem(QStringLiteral("暂不评级 / 独立报告"), -1);
    riskFilterCombo->setMinimumWidth(135);
    auto *searchEdit = new QLineEdit(&dlg);
    searchEdit->setPlaceholderText(QStringLiteral("搜索进程、版本、主机或结论关键词…"));
    searchEdit->setClearButtonEnabled(true);

    filterRow->addWidget(browseDirBtn);
    filterRow->addWidget(defaultDirBtn);
    filterRow->addWidget(refreshBtn);
    filterRow->addWidget(procFilterCombo);
    filterRow->addWidget(riskFilterCombo);
    filterRow->addWidget(searchEdit, 1);
    lay->addLayout(filterRow);

    auto *statusLbl = new QLabel(&dlg);
    statusLbl->setObjectName(QStringLiteral("memMonHistoryStatus"));
    statusLbl->setStyleSheet(QStringLiteral("QLabel#memMonHistoryStatus{color:#475569;font-size:12px;}"));
    lay->addWidget(statusLbl);

    auto *table = new QTableWidget(0, 8, &dlg);
    table->setHorizontalHeaderLabels({
        QStringLiteral("开始时间"), QStringLiteral("目标进程 / 版本"), QStringLiteral("监控时长"),
        QStringLiteral("稳态增速"), QStringLiteral("内存变化"), QStringLiteral("引擎"),
        QStringLiteral("判定结论"), QStringLiteral("状态")
    });
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setAlternatingRowColors(true);
    table->verticalHeader()->hide();
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    table->horizontalHeader()->setStretchLastSection(true);
    table->setColumnWidth(0, 146);
    table->setColumnWidth(1, 185);
    table->setColumnWidth(2, 82);
    table->setColumnWidth(3, 94);
    table->setColumnWidth(4, 92);
    table->setColumnWidth(5, 68);
    table->setColumnWidth(6, 220);
    table->setColumnWidth(7, 74);
    lay->addWidget(table, 1);

    auto *btnRow = new QHBoxLayout;
    auto *openBtn = new QPushButton(QStringLiteral("打开 HTML 报告"), &dlg);
    openBtn->setDefault(true);
    openBtn->setToolTip(QStringLiteral("用默认浏览器打开选中记录的离线 HTML 报告（也可直接双击行或按回车键）。"));
    auto *dirBtn = new QPushButton(QStringLiteral("打开目录"), &dlg);
    dirBtn->setToolTip(QStringLiteral("打开选中记录所在目录；未选中时打开当前浏览根目录。"));
    auto *exportZipBtn = new QPushButton(QStringLiteral("导出诊断包 ZIP…"), &dlg);
    exportZipBtn->setToolTip(QStringLiteral("将选中记录的 HTML 报告、CSV、Layer 1 与堆栈打包为 ZIP 发给研发。"));
    auto *compareBtn = new QPushButton(QStringLiteral("对比两次结果…"), &dlg);
    compareBtn->setToolTip(QStringLiteral("按住 Ctrl 选中 2 条历史记录，前后对比增速、DLL 版本变更及模块净增变化。"));
    auto *reparseBtn = new QPushButton(QStringLiteral("更换 PDB 重解析…"), &dlg);
    reparseBtn->setToolTip(QStringLiteral("使用本地同版本 PDB 重新翻译所选记录的 live_stacks.json。"));
    auto *importBtn = new QPushButton(QStringLiteral("导入离线包…"), &dlg);
    auto *closeBtn = new QPushButton(QStringLiteral("关闭"), &dlg);
    btnRow->addWidget(openBtn);
    btnRow->addWidget(dirBtn);
    btnRow->addWidget(exportZipBtn);
    btnRow->addWidget(compareBtn);
    btnRow->addWidget(reparseBtn);
    btnRow->addWidget(importBtn);
    btnRow->addStretch(1);
    btnRow->addWidget(closeBtn);
    lay->addLayout(btnRow);

    QString currentRoot = dataRootDirectory();
    QVector<MemRunManifest> allItems;
    QVector<int> visibleIdx;

    auto itemDirOf = [&](const MemRunManifest &m) -> QString {
        const QString ref = !m.finalReportHtml.isEmpty() ? m.finalReportHtml
            : (!m.csvFile.isEmpty() ? m.csvFile : m.liveStacksFile);
        return ref.isEmpty() ? QString() : QFileInfo(ref).absolutePath();
    };

    auto updateButtons = [&]() {
        const auto selRows = table->selectionModel() ? table->selectionModel()->selectedRows() : QModelIndexList{};
        const int cur = table->currentRow();
        const MemRunManifest *curItem = (cur >= 0 && cur < visibleIdx.size()) ? &allItems[visibleIdx[cur]] : nullptr;
        const bool canOpenOrBuild = curItem && (
            (!curItem->finalReportHtml.isEmpty() && QFileInfo::exists(curItem->finalReportHtml))
            || (!curItem->liveStacksFile.isEmpty() && QFileInfo::exists(curItem->liveStacksFile))
            || (!curItem->csvFile.isEmpty() && QFileInfo::exists(curItem->csvFile)));
        openBtn->setEnabled(canOpenOrBuild);
        exportZipBtn->setEnabled(curItem && !itemDirOf(*curItem).isEmpty());
        reparseBtn->setEnabled(curItem && !curItem->liveStacksFile.isEmpty() && QFileInfo::exists(curItem->liveStacksFile));
        compareBtn->setEnabled(selRows.size() == 2);
        defaultDirBtn->setVisible(QDir::cleanPath(currentRoot).compare(QDir::cleanPath(dataRootDirectory()), Qt::CaseInsensitive) != 0);
        statusLbl->setText(QStringLiteral("当前目录：%1　|　显示 %2 / %3 条　|　已选 %4 条（双击或回车打开报告 · Ctrl 选 2 条可对比复测）")
                               .arg(QDir::toNativeSeparators(currentRoot))
                               .arg(visibleIdx.size()).arg(allItems.size()).arg(selRows.size()));
    };

    auto applyFilter = [&]() {
        visibleIdx.clear();
        const QString wantProc = procFilterCombo->currentData().toString();
        const int wantRisk = riskFilterCombo->currentData().toInt();
        const QString kw = searchEdit->text().trimmed().toLower();
        for (int i = 0; i < allItems.size(); ++i) {
            const auto &m = allItems[i];
            if (!wantProc.isEmpty() && m.processName.compare(wantProc, Qt::CaseInsensitive) != 0) continue;
            if (wantRisk != 99 && m.riskLevel != wantRisk) continue;
            if (!kw.isEmpty()) {
                const QString hay = (m.startedAt + QLatin1Char(' ') + m.processName + QLatin1Char(' ')
                                     + m.processVersion + QLatin1Char(' ') + m.hostName + QLatin1Char(' ')
                                     + m.verdictTitle + QLatin1Char(' ') + m.stackEngine + QLatin1Char(' ')
                                     + m.runId).toLower();
                if (!hay.contains(kw)) continue;
            }
            visibleIdx.append(i);
        }

        table->setRowCount(visibleIdx.size());
        for (int row = 0; row < visibleIdx.size(); ++row) {
            const auto &m = allItems[visibleIdx[row]];
            const QString procDisp = m.processVersion.isEmpty()
                ? m.processName
                : QStringLiteral("%1 (%2)").arg(m.processName, m.processVersion);
            const QString durDisp = m.durationHours > 0.0
                ? formatDurationHms(m.durationHours * 3600.0)
                : QStringLiteral("—");
            const QString slopeDisp = (m.sampleCount >= 2 || std::abs(m.privSlopeMBh) > 1e-6)
                ? QStringLiteral("%1%2 MB/h").arg(m.privSlopeMBh >= 0.0 ? QStringLiteral("+") : QString()).arg(m.privSlopeMBh, 0, 'f', 1)
                : QStringLiteral("—");
            const QString deltaDisp = (m.sampleCount >= 2 || std::abs(m.privDeltaMB) > 1e-6)
                ? QStringLiteral("%1%2 MB").arg(m.privDeltaMB >= 0.0 ? QStringLiteral("+") : QString()).arg(m.privDeltaMB, 0, 'f', 1)
                : QStringLiteral("—");

            auto *t0 = new QTableWidgetItem(m.startedAt);
            auto *t1 = new QTableWidgetItem(procDisp);
            if (!m.hostName.isEmpty()) t1->setToolTip(QStringLiteral("主机：%1\n路径：%2").arg(m.hostName, m.processPath));
            auto *t2 = new QTableWidgetItem(durDisp);
            t2->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            auto *t3 = new QTableWidgetItem(slopeDisp);
            t3->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            auto *t4 = new QTableWidgetItem(deltaDisp);
            t4->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            auto *t5 = new QTableWidgetItem(m.stackEngine.isEmpty() ? QStringLiteral("—") : m.stackEngine);
            t5->setTextAlignment(Qt::AlignCenter);
            auto *t6 = new QTableWidgetItem(m.verdictTitle);
            if (m.riskLevel >= 2) {
                t6->setForeground(QColor(m.riskLevel >= 3 ? QStringLiteral("#B91C1C") : QStringLiteral("#B45309")));
                QFont bf = t6->font();
                bf.setBold(true);
                t6->setFont(bf);
            } else if (m.riskLevel == 1) {
                t6->setForeground(QColor(QStringLiteral("#A16207")));
            } else if (m.riskLevel == 0) {
                t6->setForeground(QColor(QStringLiteral("#15803D")));
            }
            const bool hasHtml = !m.finalReportHtml.isEmpty() && QFileInfo::exists(m.finalReportHtml);
            auto *t7 = new QTableWidgetItem(hasHtml ? QStringLiteral("有报告") : (m.completed ? QStringLiteral("已完成") : QStringLiteral("原始数据")));
            t7->setTextAlignment(Qt::AlignCenter);

            table->setItem(row, 0, t0);
            table->setItem(row, 1, t1);
            table->setItem(row, 2, t2);
            table->setItem(row, 3, t3);
            table->setItem(row, 4, t4);
            table->setItem(row, 5, t5);
            table->setItem(row, 6, t6);
            table->setItem(row, 7, t7);
        }
        if (!visibleIdx.isEmpty()) table->selectRow(0);
        updateButtons();
    };

    auto reload = [&]() {
        allItems = scanHistoryRuns(currentRoot);
        const QString prevProc = procFilterCombo->currentData().toString();
        QStringList procs;
        QSet<QString> seen;
        for (const auto &m : allItems) {
            const QString key = m.processName.toLower();
            if (!m.processName.isEmpty() && !seen.contains(key)) {
                seen.insert(key);
                procs.append(m.processName);
            }
        }
        procs.sort(Qt::CaseInsensitive);
        const QSignalBlocker blk(procFilterCombo);
        procFilterCombo->clear();
        procFilterCombo->addItem(QStringLiteral("全部目标"), QString());
        for (const QString &p : procs) procFilterCombo->addItem(p, p);
        const int restoreIdx = procFilterCombo->findData(prevProc);
        procFilterCombo->setCurrentIndex(restoreIdx >= 0 ? restoreIdx : 0);
        applyFilter();
    };

    auto rebuildReportForHistoryItem = [&](const MemRunManifest &item, const QStringList &overridePdbDirs,
                                           LiveAllocProfile *outResolved, QString *outHtmlPath) -> bool {
        const QString runDir = itemDirOf(item);
        if (runDir.isEmpty()) return false;

        MemRunConfig itemCfg;
        itemCfg.mode = (item.targetMode == QStringLiteral("Local")) ? TargetMode::Local
            : (item.targetMode == QStringLiteral("RemoteShare") ? TargetMode::RemoteShare : TargetMode::RemoteScheduledTask);
        itemCfg.hostId = item.hostId;
        itemCfg.hostName = item.hostName.isEmpty() ? QStringLiteral("历史归档") : item.hostName;
        itemCfg.server = item.server;
        itemCfg.sharePath = item.sharePath;
        itemCfg.localReleaseDir = m_localReleaseDir;
        itemCfg.targetName = item.processName;
        itemCfg.targetPath = item.processPath;
        itemCfg.targetArch = item.arch.isEmpty() ? QStringLiteral("x64") : item.arch;

        ReportContext rctx;
        rctx.runId = item.runId;
        rctx.toolVersion = QCoreApplication::applicationVersion();
        rctx.hostSystemSummary = item.hostSystemSummary;
        rctx.config = itemCfg;

        const QString csvPath = !item.csvFile.isEmpty() && QFileInfo::exists(item.csvFile)
            ? item.csvFile : QDir(runDir).filePath(QStringLiteral("samples.csv"));
        if (QFileInfo::exists(csvPath)) {
            rctx.samples = loadSamplesFromCsv(csvPath);
            rctx.verdict = analyzeSamples(rctx.samples);
        } else {
            rctx.verdict.level = item.riskLevel;
            rctx.verdict.title = item.verdictTitle.isEmpty() ? QStringLiteral("离线堆栈快照分析") : item.verdictTitle;
            rctx.verdict.reason = QStringLiteral("由历史或离线导入快照生成符号化报告。");
        }

        const QString l1Path = !item.layer1File.isEmpty() && QFileInfo::exists(item.layer1File)
            ? item.layer1File : QDir(runDir).filePath(QStringLiteral("layer1.jsonl"));
        QFile lf(l1Path);
        if (lf.open(QIODevice::ReadOnly)) {
            for (const QByteArray &ln : lf.readAll().split('\n')) {
                const QByteArray tr = stripUtf8Bom(ln).trimmed();
                if (tr.isEmpty()) continue;
                const QJsonDocument d = QJsonDocument::fromJson(tr);
                if (d.isObject()) {
                    const Layer1Snapshot sn = layer1FromJson(d.object());
                    if (sn.ok) {
                        if (!rctx.layer1Base.ok) rctx.layer1Base = sn;
                        rctx.layer1Latest = sn;
                        rctx.layer1History.append(sn);
                    }
                }
            }
            if (rctx.layer1Base.ok && rctx.layer1Latest.ok) {
                rctx.layer1Diff = compareLayer1Snapshots(rctx.layer1Base, rctx.layer1Latest);
            }
        }

        if (!item.liveStacksFile.isEmpty() && QFileInfo::exists(item.liveStacksFile)) {
            QFile sf(item.liveStacksFile);
            if (sf.open(QIODevice::ReadOnly)) {
                rctx.liveProfile = parseLiveStacksJson(sf.readAll());
                if (rctx.liveProfile.valid) {
                    symbolizeLiveProfileBlocking(rctx.liveProfile, itemCfg, overridePdbDirs);
                }
            }
        }
        if (outResolved) *outResolved = rctx.liveProfile;

        const QString safeProc = QFileInfo(item.processName.isEmpty() ? QStringLiteral("OfflineRun") : item.processName).completeBaseName();
        const QString htmlTarget = (!item.finalReportHtml.isEmpty() && QFileInfo(item.finalReportHtml).absolutePath() == QFileInfo(runDir).absoluteFilePath())
            ? item.finalReportHtml
            : QDir(runDir).filePath(QStringLiteral("MemoryReport_%1_%2.html").arg(safeProc, item.runId));
        if (!writeHtmlReport(htmlTarget, rctx, nullptr)) return false;

        MemRunManifest updated = item;
        updated.finalReportHtml = QFileInfo(htmlTarget).fileName();
        if (QFileInfo::exists(csvPath)) updated.csvFile = QFileInfo(csvPath).fileName();
        if (QFileInfo::exists(l1Path)) updated.layer1File = QFileInfo(l1Path).fileName();
        if (!item.liveStacksFile.isEmpty() && QFileInfo::exists(item.liveStacksFile)) {
            updated.liveStacksFile = QFileInfo(item.liveStacksFile).fileName();
        }
        if (!rctx.samples.isEmpty()) {
            updated.sampleCount = rctx.samples.size();
            updated.riskLevel = rctx.verdict.level;
            updated.verdictTitle = rctx.verdict.title;
            updated.durationHours = rctx.samples.last().elapsedSec / 3600.0;
            if (rctx.samples.size() >= 2) {
                updated.privDeltaMB = rctx.samples.last().privateMB - rctx.samples.first().privateMB;
            }
        }
        if (rctx.liveProfile.valid && !rctx.liveProfile.topFunctions.isEmpty()) {
            const auto &top = rctx.liveProfile.topFunctions.first();
            updated.topSuspectSummary = QStringLiteral("%1!%2 (%3)").arg(top.module, top.function, formatSignedBytes(top.deltaBytes));
            updated.stackCount = rctx.liveProfile.stacks.size();
            if (updated.stackEngine.isEmpty()) updated.stackEngine = rctx.liveProfile.engine;
            for (const auto &me : rctx.liveProfile.modules) {
                if (!updated.processName.isEmpty() && me.name.compare(updated.processName, Qt::CaseInsensitive) == 0) {
                    updated.processVersion = formatModuleVersionBrief(me);
                    break;
                }
            }
        }
        updated.completed = true;
        saveRunManifest(runDir, updated);
        if (outHtmlPath) *outHtmlPath = htmlTarget;
        return true;
    };

    auto openSelectedReport = [&]() {
        const int r = table->currentRow();
        if (r < 0 || r >= visibleIdx.size()) return;
        const auto &item = allItems[visibleIdx[r]];
        if (!item.finalReportHtml.isEmpty() && QFileInfo::exists(item.finalReportHtml)) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(item.finalReportHtml));
            return;
        }
        // 对异常中断留存 CSV 或离线导入单文件 live_stacks.json 的记录，自动补生成 HTML 报告并打开
        QString builtHtml;
        if (rebuildReportForHistoryItem(item, {}, nullptr, &builtHtml) && QFileInfo::exists(builtHtml)) {
            reload();
            QDesktopServices::openUrl(QUrl::fromLocalFile(builtHtml));
            return;
        }
        const QString dir = itemDirOf(item);
        if (!dir.isEmpty()) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
        } else {
            RoundedMessageBox::information(&dlg, QStringLiteral("提示"), QStringLiteral("该条记录未包含可打开的 HTML 报告。"));
        }
    };

    reload();

    connect(browseDirBtn, &QPushButton::clicked, &dlg, [&]() {
        const QString chosen = QFileDialog::getExistingDirectory(&dlg, QStringLiteral("选择历史报告或监控数据目录"), currentRoot);
        if (!chosen.isEmpty()) {
            currentRoot = chosen;
            reload();
        }
    });
    connect(defaultDirBtn, &QPushButton::clicked, &dlg, [&]() {
        currentRoot = dataRootDirectory();
        reload();
    });
    connect(refreshBtn, &QPushButton::clicked, &dlg, [&]() { reload(); });
    connect(procFilterCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), &dlg, [&](int) { applyFilter(); });
    connect(riskFilterCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), &dlg, [&](int) { applyFilter(); });
    connect(searchEdit, &QLineEdit::textChanged, &dlg, [&](const QString &) { applyFilter(); });
    connect(table, &QTableWidget::itemSelectionChanged, &dlg, [&]() { updateButtons(); });
    connect(table, &QTableWidget::cellDoubleClicked, &dlg, [&](int, int) { openSelectedReport(); });
    connect(openBtn, &QPushButton::clicked, &dlg, [&]() { openSelectedReport(); });

    connect(dirBtn, &QPushButton::clicked, &dlg, [&]() {
        const int r = table->currentRow();
        if (r >= 0 && r < visibleIdx.size()) {
            const QString dir = itemDirOf(allItems[visibleIdx[r]]);
            if (!dir.isEmpty()) {
                QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
                return;
            }
        }
        if (QFileInfo(currentRoot).isDir()) QDesktopServices::openUrl(QUrl::fromLocalFile(currentRoot));
    });

    connect(exportZipBtn, &QPushButton::clicked, &dlg, [&]() {
        const int r = table->currentRow();
        if (r < 0 || r >= visibleIdx.size()) return;
        const auto &item = allItems[visibleIdx[r]];
        const QString runDir = itemDirOf(item);
        if (runDir.isEmpty()) return;
        const QString defZip = QDir::homePath() + QStringLiteral("/MemLeakBundle_%1.zip").arg(item.runId);
        const QString outZip = QFileDialog::getSaveFileName(&dlg, QStringLiteral("导出离线诊断包"), defZip, QStringLiteral("ZIP 诊断包 (*.zip)"));
        if (outZip.isEmpty()) return;
        QString err;
        if (exportDiagnosticBundleZip(runDir, outZip, &err)) {
            RoundedMessageBox::information(&dlg, QStringLiteral("导出成功"), QStringLiteral("诊断包已导出至：\n%1").arg(QDir::toNativeSeparators(outZip)));
        } else {
            RoundedMessageBox::warning(&dlg, QStringLiteral("导出失败"), err);
        }
    });

    connect(compareBtn, &QPushButton::clicked, &dlg, [&]() {
        const auto selRows = table->selectionModel() ? table->selectionModel()->selectedRows() : QModelIndexList{};
        if (selRows.size() != 2) {
            RoundedMessageBox::information(&dlg, QStringLiteral("请选择 2 条记录"),
                QStringLiteral("请按住 Ctrl 键选中正好 2 条历史监控记录（例如更新 DLL 前、后各 1 条），再点击「对比两次结果…」。"));
            return;
        }
        const int r1 = selRows[0].row(), r2 = selRows[1].row();
        if (r1 < 0 || r1 >= visibleIdx.size() || r2 < 0 || r2 >= visibleIdx.size()) return;
        const MemRunManifest &a = allItems[visibleIdx[r1]];
        const MemRunManifest &b = allItems[visibleIdx[r2]];
        const MemRunManifest &older = (a.startedAt <= b.startedAt) ? a : b;
        const MemRunManifest &newer = (a.startedAt <= b.startedAt) ? b : a;

        RoundedDialog cmpDlg(&dlg);
        cmpDlg.setWindowTitle(QStringLiteral("前后两次监控复测对比"));
        cmpDlg.resize(860, 600);
        auto *clay = new QVBoxLayout(&cmpDlg);
        auto *browser = new QTextBrowser(&cmpDlg);
        browser->setHtml(buildRunComparisonHtml(older, newer));
        clay->addWidget(browser, 1);
        auto *cRow = new QHBoxLayout;
        cRow->addStretch(1);
        auto *cClose = new QPushButton(QStringLiteral("关闭"), &cmpDlg);
        connect(cClose, &QPushButton::clicked, &cmpDlg, &QDialog::accept);
        cRow->addWidget(cClose);
        clay->addLayout(cRow);
        cmpDlg.exec();
    });

    connect(importBtn, &QPushButton::clicked, &dlg, [&]() {
        const QString src = QFileDialog::getOpenFileName(&dlg, QStringLiteral("选择离线诊断包或堆栈 JSON"), QString(),
                                                         QStringLiteral("诊断包或堆栈 (*.zip *.json)"));
        if (src.isEmpty()) return;
        QString importedDir, err;
        MemRunManifest man;
        if (importOfflineBundle(src, &importedDir, &man, &err)) {
            currentRoot = dataRootDirectory();
            reload();
            RoundedMessageBox::information(&dlg, QStringLiteral("导入成功"), QStringLiteral("已导入到：\n%1").arg(QDir::toNativeSeparators(importedDir)));
        } else {
            RoundedMessageBox::warning(&dlg, QStringLiteral("导入失败"), err);
        }
    });

    connect(reparseBtn, &QPushButton::clicked, &dlg, [&]() {
        const int r = table->currentRow();
        if (r < 0 || r >= visibleIdx.size()) return;
        const auto &item = allItems[visibleIdx[r]];
        if (item.liveStacksFile.isEmpty() || !QFileInfo::exists(item.liveStacksFile)) {
            RoundedMessageBox::information(&dlg, QStringLiteral("提示"), QStringLiteral("所选记录未包含可重解析的 live_stacks.json。"));
            return;
        }
        const QString pdbDir = QFileDialog::getExistingDirectory(&dlg, QStringLiteral("选择匹配版本的本地 PDB 目录"), m_localReleaseDir);
        if (pdbDir.isEmpty()) return;
        LiveAllocProfile prof;
        QString updatedHtml;
        if (!rebuildReportForHistoryItem(item, {pdbDir}, &prof, &updatedHtml)) {
            RoundedMessageBox::warning(&dlg, QStringLiteral("重解析失败"), QStringLiteral("无法重解析或更新该历史记录报告（请确认目录具有写权限）。"));
            return;
        }
        appendLogLine(QStringLiteral("历史记录 [%1] 已使用新 PDB 重解析并更新离线报告：%2")
                          .arg(item.runId, QDir::toNativeSeparators(updatedHtml)));
        // 仅在当前未进行实时监控时同步填入主窗口堆栈页签，绝不污染正在运行的实时会话！
        if (!isMonitoringActive() && prof.valid) {
            m_liveProfile = prof;
            refreshLiveStacksTab();
            m_tabs->setCurrentIndex(1);
        }
        reload();
        if (!updatedHtml.isEmpty() && QFileInfo::exists(updatedHtml)) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(updatedHtml));
        }
    });
    connect(closeBtn, &QPushButton::clicked, &dlg, &QDialog::accept);
    dlg.exec();
}

void MemMonitorDialog::onStartCycleGroup()
{
    if (!isMonitoringActive() || m_samples.isEmpty()) {
        RoundedMessageBox::information(this, QStringLiteral("提示"), QStringLiteral("请先启动监控并收到至少 1 条采样后再开始业务循环组。"));
        return;
    }
    CycleGroup g;
    g.id = m_cycleGroups.size() + 1;
    g.name = m_cycleNameEdit->text().trimmed().isEmpty() ? QStringLiteral("业务循环") : m_cycleNameEdit->text().trimmed();
    g.pid = m_client->activePid();
    g.limitMB = m_cycleLimitSpin->value();
    g.startedText = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    g.points.append(createCyclePoint({}, m_samples.mid(std::max(0, m_samples.size() - 3)), m_samples.last().privateMB));
    m_cycleGroups.append(g);
    m_cycleActive = true;
    m_cyclePeakMB = m_samples.last().privateMB;
    m_baselineSetInRun = true;
    m_funcCheckpoints.clear();
    m_lastFuncCheckpointMs = 0;
    m_checkpointIntervalMs = 20000;
    m_checkpointRoundCount = 0;
    m_client->sendSetBaseline(); // 顺带设为 pprof 对比基准，方便直接看循环新漏的函数！
    refreshCycleTable();
    updateControlStates();
}

void MemMonitorDialog::onRecordCycleRound()
{
    if (!m_cycleActive || m_cycleGroups.isEmpty() || m_samples.isEmpty()) return;
    auto &g = m_cycleGroups.last();
    const CyclePoint pt = createCyclePoint(g.points, m_samples.mid(std::max(0, m_samples.size() - 3)), m_cyclePeakMB);
    g.points.append(pt);
    m_cyclePeakMB = m_samples.last().privateMB;
    m_markers.append({m_samples.last().elapsedSec, m_samples.last().timestampText,
                      QStringLiteral("Cycle"), QStringLiteral("循环 #%1 (%2 MB)").arg(pt.number).arg(pt.deltaMB, 0, 'f', 2)});
    m_chart->setMarkers(m_markers);
    refreshCycleTable();
}

void MemMonitorDialog::onEndCycleGroup()
{
    if (!m_cycleActive || m_cycleGroups.isEmpty()) return;
    m_cycleGroups.last().endReason = QStringLiteral("手动结束");
    m_cycleActive = false;
    refreshCycleTable();
    updateControlStates();
}

void MemMonitorDialog::updateElapsedLabel()
{
    if (!m_elapsedLabel) return;
    const bool running = isMonitoringActive();
    if (!running && m_samples.isEmpty() && m_finalElapsedSec <= 0.0) {
        m_elapsedLabel->setVisible(false);
        return;
    }
    double sec = m_finalElapsedSec;
    if (running) {
        const double wallSec = m_monitorStartedUtc.isValid()
            ? std::max(0.0, double(m_monitorStartedUtc.msecsTo(QDateTime::currentDateTimeUtc())) / 1000.0)
            : 0.0;
        const double sampleSec = m_samples.isEmpty() ? 0.0 : m_samples.last().elapsedSec;
        sec = std::max(wallSec, sampleSec);
        const QString capText = (m_activeConfig.durationHours > 0)
            ? QStringLiteral(" / %1h").arg(m_activeConfig.durationHours)
            : QString();
        m_elapsedLabel->setText(QStringLiteral("已监控 %1%2 · %3 样本")
                                    .arg(formatDurationHms(sec), capText)
                                    .arg(m_samples.size()));

        // 免人工守候：监控稳定满 autoBaselineSec（默认 120s）且未手动设过基准时，自动打一次对比基准滤除起步缓存
        if (!m_baselineSetInRun
            && m_activeConfig.autoBaselineSec > 0
            && m_activeConfig.stackEngine != StackEngineMode::None
            && !m_samples.isEmpty()
            && sec >= double(m_activeConfig.autoBaselineSec)) {
            m_baselineSetInRun = true;
            m_funcCheckpoints.clear();
            m_lastFuncCheckpointMs = 0;
            m_checkpointIntervalMs = 20000;
            m_checkpointRoundCount = 0;
            m_client->sendSetBaseline();
            m_markers.append({m_samples.last().elapsedSec,
                              QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                              QStringLiteral("AutoBaseline"),
                              QStringLiteral("监控满 %1 秒自动设为对比基准（已滤除起步缓存）").arg(m_activeConfig.autoBaselineSec)});
            m_chart->setMarkers(m_markers);
            appendLogLine(QStringLiteral("监控已稳定满 %1 秒，已自动设为对比基准（滤除起步一次性缓存，无需手动操作）。")
                              .arg(m_activeConfig.autoBaselineSec));
        }
    } else {
        m_elapsedLabel->setText(QStringLiteral("本次共监控 %1 · %2 样本")
                                    .arg(formatDurationHms(sec))
                                    .arg(m_samples.size()));
    }
    m_elapsedLabel->setVisible(true);
}

void MemMonitorDialog::updateIdleSummaryText()
{
    if (isMonitoringActive() || !m_samples.isEmpty()) return;
    QString engShort = QStringLiteral("精准定位 64KB 泊松采样");
    const int code = m_engineCombo->currentData().toInt();
    if (code == 100) engShort = QStringLiteral("精准全量 0 丢包");
    else if (code == int(StackEngineMode::None)) engShort = QStringLiteral("零侵入只读");
    const QString dur = m_durationCombo->currentText();
    m_statusLabel->setText(QStringLiteral("就绪：选好电脑和被测软件后点「开始监控」（当前：%1 · 每 %2 秒 · %3）")
                               .arg(engShort).arg(m_intervalSpin->value()).arg(dur));
}

void MemMonitorDialog::updateControlStates()
{
    const bool running = isMonitoringActive();
    m_targetCombo->setEnabled(!running);
    m_sharePortableCheck->setEnabled(!running);
    m_processEdit->setEnabled(!running);
    m_crosshairBtn->setEnabled(!running);
    m_pickProcessBtn->setEnabled(!running);
    m_intervalSpin->setEnabled(!running);
    m_durationCombo->setEnabled(!running);
    if (m_autoBaselineCheck) m_autoBaselineCheck->setEnabled(!running);
    const bool busyReport = m_generatingReport;
    m_startStopBtn->setEnabled(!busyReport);
    m_startStopBtn->setText(running
        ? QStringLiteral("■ 停止并出报告")
        : (busyReport ? QStringLiteral("生成报告中…") : QStringLiteral("▶ 开始监控")));
    m_startStopBtn->setStyleSheet(running
        ? QStringLiteral("QPushButton#memMonStartStopBtn{background:#DC2626;color:#FFFFFF;border:1px solid #B91C1C;border-radius:5px;padding:4px 12px;font-weight:600;}"
                         "QPushButton#memMonStartStopBtn:hover{background:#B91C1C;}"
                         "QPushButton#memMonStartStopBtn:disabled{background:#94A3B8;border-color:#94A3B8;color:#F8FAFC;}")
        : QStringLiteral("QPushButton#memMonStartStopBtn{background:#2563EB;color:#FFFFFF;border:1px solid #1D4ED8;border-radius:5px;padding:4px 12px;font-weight:600;}"
                         "QPushButton#memMonStartStopBtn:hover{background:#1D4ED8;}"
                         "QPushButton#memMonStartStopBtn:disabled{background:#94A3B8;border-color:#94A3B8;color:#F8FAFC;}"));

    const bool hasReport = !m_latestReportHtml.isEmpty() && QFileInfo::exists(m_latestReportHtml);
    const bool hasDir = !m_runDir.isEmpty() && QFileInfo(m_runDir).isDir();
    const bool hasInterimData = !m_samples.isEmpty() || m_liveProfile.valid || m_layer1Latest.ok;

    bool engineChanged = false;
    if (running) {
        const MemRunConfig cur = buildCurrentRunConfig();
        engineChanged = (cur.stackEngine != m_activeConfig.stackEngine)
                        || (cur.stackEngine == StackEngineMode::DevPrecisionHook && cur.hookSampleBytes != m_activeConfig.hookSampleBytes);
    }
    m_applyEngineBtn->setVisible(running && (engineChanged || m_advancedPanel->isVisible()));
    m_applyEngineBtn->setEnabled(running && !busyReport);
    m_baselineBtn->setVisible(running);
    m_baselineBtn->setEnabled(running && !busyReport);
    if (m_interimReportBtn) {
        m_interimReportBtn->setVisible(running);
        m_interimReportBtn->setEnabled(running && !busyReport && hasInterimData);
        m_interimReportBtn->setText(busyReport ? QStringLiteral("生成报告中…") : QStringLiteral("生成阶段报告"));
    }
    m_openReportBtn->setVisible(hasReport);
    m_openReportBtn->setEnabled(hasReport && !busyReport);
    m_openDirBtn->setVisible(hasDir && !running);
    m_openDirBtn->setEnabled(hasDir);
    m_exportBundleBtn->setVisible(hasDir && !running);
    m_exportBundleBtn->setEnabled(hasDir && !busyReport);
    if (m_reparsePdbBtn) m_reparsePdbBtn->setEnabled(!busyReport);

    m_cycleStartBtn->setEnabled(running && !m_cycleActive);
    m_cycleRecordBtn->setEnabled(running && m_cycleActive);
    m_cycleEndBtn->setEnabled(running && m_cycleActive);
}

int MemMonitorDialog::resolvedHostCpuCores() const
{
    const int parsed = m_client ? parseHostCpuCoresFromSummary(m_client->hostSystemSummary()) : 0;
    if (parsed > 0) return parsed;
    if (m_activeConfig.mode == TargetMode::Local) {
        const int n = QThread::idealThreadCount();
        if (n > 0) return n;
    }
    return 0;
}

void MemMonitorDialog::updateKpiCards()
{
    const QString col = riskBadgeColorHex(m_verdict.level);
    m_riskBadge->setText(m_verdict.title.isEmpty() ? QStringLiteral("等待采样") : m_verdict.title);
    m_riskBadge->setStyleSheet(QStringLiteral("QLabel#memMonRiskBadge{background:%1;color:#fff;font-weight:700;padding:3px 10px;border-radius:10px;}").arg(col));
    const int cpuCores = resolvedHostCpuCores();
    if (m_chart) m_chart->setHostCpuCores(cpuCores);

    if (!m_samples.isEmpty()) {
        const auto &first = m_samples.first();
        const auto &last = m_samples.last();
        const double delta = last.privateMB - first.privateMB;
        m_kpiPrivVal->setText(QStringLiteral("%1 MB").arg(last.privateMB, 0, 'f', 2));
        m_kpiPrivSub->setText(QStringLiteral("全程 %1%2 MB").arg(delta >= 0 ? QStringLiteral("+") : QString()).arg(delta, 0, 'f', 2));

        const SegmentAnalysis *seg = (m_verdict.mainSegmentIndex >= 0 && m_verdict.mainSegmentIndex < m_verdict.segments.size())
            ? &m_verdict.segments[m_verdict.mainSegmentIndex] : nullptr;
        if (seg && seg->priv.count >= 2) {
            m_kpiSlopeVal->setText(QStringLiteral("%1%2 MB/h").arg(seg->priv.slope >= 0 ? QStringLiteral("+") : QString()).arg(seg->priv.slope, 0, 'f', 2));
            m_kpiSlopeSub->setText(QStringLiteral("R² %1 · 单调 %2%").arg(seg->priv.r2, 0, 'f', 2).arg(seg->priv.mono * 100.0, 0, 'f', 0));
        } else {
            m_kpiSlopeVal->setText(QStringLiteral("—"));
            m_kpiSlopeSub->setText(QStringLiteral("采集更多样本中"));
        }

        m_kpiWsVal->setText(QStringLiteral("%1 MB").arg(last.wsMB, 0, 'f', 2));
        const double wsDelta = last.wsMB - first.wsMB;
        m_kpiWsSub->setText(QStringLiteral("全程 %1%2 MB · PID %3")
                                .arg(wsDelta >= 0 ? QStringLiteral("+") : QString())
                                .arg(wsDelta, 0, 'f', 2)
                                .arg(last.pid));

        const CpuUsageSummary cpuSum = summarizeCpuUsage(m_samples, cpuCores);
        if (m_kpiCpuVal && m_kpiCpuSub) {
            if (cpuSum.valid) {
                m_kpiCpuVal->setText(QStringLiteral("%1%").arg(cpuSum.current, 0, 'f', 1));
                m_kpiCpuSub->setText(QStringLiteral("均值 %1% · 峰值 %2%")
                                         .arg(cpuSum.avg, 0, 'f', 1)
                                         .arg(cpuSum.max, 0, 'f', 1));
            } else {
                m_kpiCpuVal->setText(QStringLiteral("—"));
                m_kpiCpuSub->setText(QStringLiteral("等待 CPU 采样"));
            }
        }

        m_kpiResVal->setText(QStringLiteral("%1 / %2 / %3 / %4")
                                 .arg(last.handles >= 0 ? QString::number(last.handles) : QStringLiteral("—"))
                                 .arg(last.threads >= 0 ? QString::number(last.threads) : QStringLiteral("—"))
                                 .arg(last.gdi >= 0 ? QString::number(last.gdi) : QStringLiteral("—"))
                                 .arg(last.user >= 0 ? QString::number(last.user) : QStringLiteral("—")));
        const QString gpuText = (last.gpuDedicatedMB >= 0.0 || last.gpuSharedMB >= 0.0)
            ? QStringLiteral("GPU 专用 %1 / 共享 %2 MB")
                  .arg(last.gpuDedicatedMB >= 0.0 ? QString::number(last.gpuDedicatedMB, 'f', 1) : QStringLiteral("—"))
                  .arg(last.gpuSharedMB >= 0.0 ? QString::number(last.gpuSharedMB, 'f', 1) : QStringLiteral("—"))
            : QStringLiteral("GPU 显存 N/A");
        m_kpiResSub->setText(gpuText);
    }

    if (m_liveProfile.valid) {
        m_kpiStackVal->setText(formatSignedBytes(m_liveProfile.totalDeltaBytes));
        m_kpiStackSub->setText(QStringLiteral("%1 · 当前未释放 %2 (%3 块)")
                                   .arg(m_liveProfile.engine, formatBytes(m_liveProfile.totalLiveBytes))
                                   .arg(m_liveProfile.totalLiveCount));
    } else {
        m_kpiStackVal->setText(QStringLiteral("—"));
        m_kpiStackSub->setText(QStringLiteral("等待实时堆栈快照"));
    }
}

void MemMonitorDialog::refreshAnalysisTab()
{
    if (m_samples.isEmpty() && !m_layer1Latest.ok && !m_liveProfile.valid) {
        m_analysisBrowser->setHtml(QStringLiteral(
            "<style>"
            "body{font-family:'Microsoft YaHei',sans-serif;font-size:13px;color:#1F2937;margin:10px 12px;}"
            ".hdr{font-size:14px;font-weight:700;color:#0F172A;margin-bottom:10px;}"
            "table.steps{width:100%;border-collapse:separate;border-spacing:8px 0;}"
            "td.step{background:#F8FAFC;border:1px solid #E2E8F0;border-radius:8px;padding:10px 12px;vertical-align:top;width:33%;}"
            ".num{display:inline-block;background:#EFF6FF;color:#1D4ED8;font-weight:700;padding:1px 7px;border-radius:10px;font-size:12px;margin-bottom:4px;}"
            ".st{font-weight:700;color:#0F172A;margin:4px 0;}"
            ".desc{color:#475569;font-size:12px;line-height:1.55;}"
            ".tip{margin-top:10px;background:#EFF6FF;border-left:3px solid #2563EB;padding:7px 10px;color:#1E3A8A;font-size:12px;}"
            "</style>"
            "<div class='hdr'>3 步快速开始排查内存泄漏</div>"
            "<table class='steps'><tr>"
            "<td class='step'><span class='num'>第 1 步</span><div class='st'>选择监控目标</div>"
            "<div class='desc'>监控当前电脑选「本机」，排查机台直接选已保存的远端主机（无需开启 VS 远程调试器）。</div></td>"
            "<td class='step'><span class='num'>第 2 步</span><div class='st'>选择被测软件</div>"
            "<div class='desc'>点「选择进程…」从列表挑选；本机也可按住「⊕ 拖到目标窗口」移到软件窗口松开即可定位。</div></td>"
            "<td class='step'><span class='num'>第 3 步</span><div class='st'>开始监控并看结果</div>"
            "<div class='desc'>点蓝色「▶ 开始监控」，默认采用 64KB 泊松无偏精准定位且满 2 分钟自动设基准（免提权、免守候），停止后自动出离线报告。</div></td>"
            "</tr></table>"
            "<div class='tip'>提示：大部分排查直接用默认设置即可；如需切零侵入只读、全量 0 丢包或手动指定 PDB 目录，请点击上方「▸ 高级设置」。也可点顶部「历史记录…」筛选打开历史报告或对比复测结果。</div>"));
        return;
    }

    QString html = QStringLiteral("<style>body{font-family:'Microsoft YaHei',sans-serif;font-size:13px;color:#1F2937;}"
                                  "h3{color:#1D4ED8;margin:10px 0 6px;}table{border-collapse:collapse;width:100%;margin-bottom:10px;}"
                                  "th,td{border:1px solid #E2E8F0;padding:4px 8px;text-align:left;}th{background:#F1F5F9;}</style>");

    html += QStringLiteral("<h3>跨层交叉诊断</h3><ul>");
    for (const QString &line : buildCrossDiagnosis(m_verdict, m_layer1Diff, m_liveProfile.valid ? &m_liveProfile : nullptr)) {
        html += QStringLiteral("<li>%1</li>").arg(line.toHtmlEscaped());
    }
    html += QStringLiteral("</ul>");

    if (m_layer1Latest.ok) {
        html += QStringLiteral("<h3>Layer 1 虚拟内存构成（%1）</h3><table><tr><th>分类</th><th>基准 (MB)</th><th>最新 (MB)</th><th>净变化</th></tr>")
                    .arg(m_layer1Latest.timestampText.toHtmlEscaped());
        auto addRow = [&](const QString &n, double b, double c, double d) {
            html += QStringLiteral("<tr><td>%1</td><td>%2</td><td>%3</td><td><b>%4%5</b></td></tr>")
                        .arg(n.toHtmlEscaped())
                        .arg(m_layer1Base.ok ? QString::number(b, 'f', 2) : QStringLiteral("—"))
                        .arg(c, 0, 'f', 2)
                        .arg(d > 0 ? QStringLiteral("+") : QString())
                        .arg(m_layer1Diff.valid ? QString::number(d, 'f', 2) : QStringLiteral("—"));
        };
        addRow(QStringLiteral("Private Total（总私有内存）"), m_layer1Base.privateTotalMB, m_layer1Latest.privateTotalMB, m_layer1Diff.deltaPrivateTotalMB);
        addRow(QStringLiteral("Private Small（<1MB 小块堆）"), m_layer1Base.privateSmallMB, m_layer1Latest.privateSmallMB, m_layer1Diff.deltaPrivateSmallMB);
        addRow(QStringLiteral("Private Large（≥1MB 大块 / VirtualAlloc）"), m_layer1Base.privateLargeMB, m_layer1Latest.privateLargeMB, m_layer1Diff.deltaPrivateLargeMB);
        addRow(QStringLiteral("Mapped（文件映射）"), m_layer1Base.mappedMB, m_layer1Latest.mappedMB, m_layer1Diff.deltaMappedMB);
        addRow(QStringLiteral("Image（镜像）"), m_layer1Base.imageMB, m_layer1Latest.imageMB, m_layer1Diff.deltaImageMB);
        html += QStringLiteral("</table>");

        if (!m_layer1Latest.threadsByModule.isEmpty()) {
            html += QStringLiteral("<h3>线程按启动模块分布（共 %1 个线程）</h3><table><tr><th>所属模块</th><th>线程数</th></tr>").arg(m_layer1Latest.totalThreads);
            for (const auto &tm : m_layer1Latest.threadsByModule) {
                html += QStringLiteral("<tr><td>%1</td><td>%2</td></tr>").arg(tm.moduleName.toHtmlEscaped()).arg(tm.count);
            }
            html += QStringLiteral("</table>");
        }
    }

    if (!m_verdict.buckets.isEmpty()) {
        html += QStringLiteral("<h3>分时段谷值走势（每 10 分钟，重点观察最低谷值是否持续抬高）</h3>"
                               "<table><tr><th>时段</th><th>起止时间</th><th>最低谷值 (MB)</th><th>平均值 (MB)</th><th>峰值 (MB)</th></tr>");
        for (const auto &b : m_verdict.buckets) {
            html += QStringLiteral("<tr><td>#%1</td><td>%2 ~ %3</td><td><b>%4</b></td><td>%5</td><td>%6</td></tr>")
                        .arg(b.bucketIndex).arg(b.startTimeText.toHtmlEscaped(), b.endTimeText.toHtmlEscaped())
                        .arg(b.minPrivMB, 0, 'f', 1).arg(b.avgPrivMB, 0, 'f', 1).arg(b.maxPrivMB, 0, 'f', 1);
        }
        html += QStringLiteral("</table>");
    }
    m_analysisBrowser->setHtml(html);
}

void MemMonitorDialog::refreshLiveStacksTab()
{
    if (!m_liveProfile.valid) return;
    const QString engLabel = m_liveProfile.sampleBytes > 0
        ? QStringLiteral("%1（%2 KB 泊松无偏估算）").arg(m_liveProfile.engine).arg(std::max<quint64>(1, m_liveProfile.sampleBytes / 1024))
        : m_liveProfile.engine;
    int pdbMatched = 0, pdbMismatch = 0, pdbMissing = 0, pdbNoRsds = 0;
    QHash<QString, const AgentModuleEntry *> modByName;
    for (const auto &m : m_liveProfile.modules) {
        if (!m.name.isEmpty()) modByName.insert(m.name.toLower(), &m);
        if (!m.usedInStacks) continue;
        if (m.pdbMatchStatus == QStringLiteral("matched")) ++pdbMatched;
        else if (m.pdbMatchStatus == QStringLiteral("mismatch")) ++pdbMismatch;
        else if (m.pdbMatchStatus == QStringLiteral("no_rsds")) ++pdbNoRsds;
        else if (m.pdbMatchStatus == QStringLiteral("missing")) ++pdbMissing;
    }
    const QString pdbAuditShort = (pdbMatched + pdbMismatch + pdbMissing + pdbNoRsds) > 0
        ? QStringLiteral("PDB：匹配 %1 / 不匹配 %2 / 缺失 %3 / 无RSDS %4")
              .arg(pdbMatched).arg(pdbMismatch).arg(pdbMissing).arg(pdbNoRsds)
        : m_liveProfile.symbolStatus;
    const QString summaryLine = QStringLiteral(
        "引擎：%1 | 采样时间：%2 | 分配/释放：%3/%4（丢包 %5） | 相对基准净增：%6 | %7")
        .arg(engLabel, m_liveProfile.timestampText)
        .arg(m_liveProfile.totalAllocEvents).arg(m_liveProfile.totalFreeEvents).arg(m_liveProfile.lostEvents)
        .arg(formatSignedBytes(m_liveProfile.totalDeltaBytes), pdbAuditShort);
    m_stackSummaryLabel->setText(summaryLine);
    m_stackSummaryLabel->setToolTip(summaryLine);

    const int prevRow = m_funcTable->currentRow();
    const int n = std::min(50, m_liveProfile.topFunctions.size());
    m_funcTable->setRowCount(n);
    for (int i = 0; i < n; ++i) {
        const auto &fn = m_liveProfile.topFunctions[i];
        QString srcLoc = QStringLiteral("—");
        QString srcTip;
        if (fn.sourceLine > 0 && !fn.sourceFile.isEmpty()) {
            srcLoc = QStringLiteral("%1:%2").arg(QFileInfo(fn.sourceFile).fileName()).arg(fn.sourceLine);
            srcTip = QStringLiteral("%1:%2").arg(fn.sourceFile).arg(fn.sourceLine);
        } else if (fn.callerSourceLine > 0 && !fn.callerSourceFile.isEmpty()) {
            srcLoc = QStringLiteral("调用方：%1:%2").arg(QFileInfo(fn.callerSourceFile).fileName()).arg(fn.callerSourceLine);
            srcTip = QStringLiteral("上游业务调用方：%1!%2\n%3:%4")
                         .arg(fn.callerModule, fn.callerFunction, fn.callerSourceFile)
                         .arg(fn.callerSourceLine);
        }
        auto *fnItem = new QTableWidgetItem(fn.sustainedGrowth ? (QStringLiteral("[持续增长] ") + fn.function) : fn.function);
        if (fn.sustainedGrowth) {
            fnItem->setForeground(QColor(QStringLiteral("#B91C1C")));
            QFont f = fnItem->font();
            f.setBold(true);
            fnItem->setFont(f);
            fnItem->setToolTip(QStringLiteral("已在连续 %1 个检查点中检测到 %2 次单调净增（非周期波动），高度疑似真实泄漏。")
                                   .arg(fn.checkpointCount).arg(fn.risingSteps));
        }
        auto *modItem = new QTableWidgetItem(fn.module);
        if (const AgentModuleEntry *me = modByName.value(fn.module.toLower(), nullptr)) {
            modItem->setToolTip(QStringLiteral("模块：%1\n版本/时间：%2\nRSDS：%3\nPDB 状态：%4")
                                    .arg(me->name,
                                         formatModuleVersionBrief(*me),
                                         me->guidAge.isEmpty() ? QStringLiteral("无 RSDS") : me->guidAge,
                                         me->pdbMatchDetail.isEmpty() ? QStringLiteral("—") : me->pdbMatchDetail));
        }
        m_funcTable->setItem(i, 0, fnItem);
        m_funcTable->setItem(i, 1, modItem);
        auto *kindItem = new QTableWidgetItem(formatAllocKindZh(fn.kind));
        kindItem->setToolTip(formatAllocKindTip(fn.kind));
        m_funcTable->setItem(i, 2, kindItem);
        m_funcTable->setItem(i, 3, new QTableWidgetItem(formatSignedBytes(fn.deltaBytes)));
        m_funcTable->setItem(i, 4, new QTableWidgetItem(formatBytes(fn.liveBytes)));
        m_funcTable->setItem(i, 5, new QTableWidgetItem(QString::number(fn.liveCount)));
        auto *srcItem = new QTableWidgetItem(srcLoc);
        if (!srcTip.isEmpty()) srcItem->setToolTip(srcTip);
        m_funcTable->setItem(i, 6, srcItem);
    }
    if (n > 0) m_funcTable->selectRow(std::clamp(prevRow, 0, n - 1));
    refreshSelectedStackDetail();
}

void MemMonitorDialog::refreshSelectedStackDetail()
{
    const int row = m_funcTable->currentRow();
    if (row < 0 || row >= m_liveProfile.topFunctions.size()) {
        m_stackDetailEdit->clear();
        return;
    }
    const auto &fn = m_liveProfile.topFunctions[row];
    QString modMeta;
    for (const auto &me : m_liveProfile.modules) {
        if (me.name.compare(fn.module, Qt::CaseInsensitive) == 0) {
            modMeta = QStringLiteral("模块版本：%1 | PDB：%2%3\n")
                .arg(formatModuleVersionBrief(me),
                     me.pdbMatchDetail.isEmpty() ? QStringLiteral("—") : me.pdbMatchDetail,
                     me.resolvedPdbPath.isEmpty() ? QString() : QStringLiteral("（%1）").arg(me.resolvedPdbPath));
            break;
        }
    }
    QString out = QStringLiteral("函数：%1!%2 [%3]\n%4相对基准净增：%5（%6 块） | 当前未释放：%7（%8 块）\n")
        .arg(fn.module, fn.function, fn.kind, modMeta, formatSignedBytes(fn.deltaBytes))
        .arg(fn.deltaCount).arg(formatBytes(fn.liveBytes)).arg(fn.liveCount);
    if (fn.sourceLine > 0 && !fn.sourceFile.isEmpty()) {
        out += QStringLiteral("源码：%1:%2（双击函数行尝试打开本地源码）\n").arg(fn.sourceFile).arg(fn.sourceLine);
    } else if (fn.callerSourceLine > 0 && !fn.callerSourceFile.isEmpty()) {
        out += QStringLiteral("上游业务调用方：%1!%2 — %3:%4（双击函数行尝试打开本地源码）\n")
                   .arg(fn.callerModule, fn.callerFunction, fn.callerSourceFile)
                   .arg(fn.callerSourceLine);
    }
    out += QStringLiteral("------------------------------------------------------------\n");
    for (int si = 0; si < fn.stacks.size(); ++si) {
        const auto &st = fn.stacks[si];
        out += QStringLiteral("调用栈 #%1（净增 %2 / 未释放 %3 / %4 块 / 最长存活 %5s）：\n")
            .arg(si + 1).arg(formatSignedBytes(st.deltaBytes), formatBytes(st.liveBytes))
            .arg(st.liveCount).arg(st.ageSec);
        for (int fi = 0; fi < st.frames.size(); ++fi) {
            out += (fi == st.ownerFrameIndex ? QStringLiteral("  → ") : QStringLiteral("    "))
                + st.frames[fi].formatLine() + QLatin1Char('\n');
        }
        out += QLatin1Char('\n');
    }
    m_stackDetailEdit->setPlainText(out);
}

void MemMonitorDialog::refreshCycleTable()
{
    if (m_cycleGroups.isEmpty()) return;
    const auto &g = m_cycleGroups.last();
    const CycleVerdict cv = evaluateCycleGroup(g);
    m_cycleVerdictLabel->setText(QStringLiteral("%1 — %2").arg(cv.title, cv.detail));
    m_cycleTable->setRowCount(g.points.size());
    for (int i = 0; i < g.points.size(); ++i) {
        const auto &pt = g.points[i];
        m_cycleTable->setItem(i, 0, new QTableWidgetItem(pt.number == 0 ? QStringLiteral("基准") : QString::number(pt.number)));
        m_cycleTable->setItem(i, 1, new QTableWidgetItem(pt.timeText));
        m_cycleTable->setItem(i, 2, new QTableWidgetItem(QStringLiteral("%1 MB").arg(pt.privateMB, 0, 'f', 2)));
        m_cycleTable->setItem(i, 3, new QTableWidgetItem(QStringLiteral("%1 MB").arg(pt.peakMB, 0, 'f', 2)));
        m_cycleTable->setItem(i, 4, new QTableWidgetItem(pt.number == 0 ? QStringLiteral("—") : QStringLiteral("%1%2 MB").arg(pt.deltaMB >= 0 ? QStringLiteral("+") : QString()).arg(pt.deltaMB, 0, 'f', 2)));
        m_cycleTable->setItem(i, 5, new QTableWidgetItem(pt.number == 0 ? QStringLiteral("—") : QStringLiteral("%1%2 MB").arg(pt.cumulativeMB >= 0 ? QStringLiteral("+") : QString()).arg(pt.cumulativeMB, 0, 'f', 2)));
        m_cycleTable->setItem(i, 6, new QTableWidgetItem(QStringLiteral("%1 / %2 / %3 / %4")
                                                             .arg(pt.handles >= 0 ? QString::number(pt.handles) : QStringLiteral("—"))
                                                             .arg(pt.threads >= 0 ? QString::number(pt.threads) : QStringLiteral("—"))
                                                             .arg(pt.gdi >= 0 ? QString::number(pt.gdi) : QStringLiteral("—"))
                                                             .arg(pt.user >= 0 ? QString::number(pt.user) : QStringLiteral("—"))));
    }
}

void MemMonitorDialog::appendLogLine(const QString &line)
{
    m_logEdit->appendPlainText(QStringLiteral("[%1] %2")
        .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")), line));
}

void MemMonitorDialog::saveCurrentManifest(bool completed)
{
    if (m_runDir.isEmpty()) return;
    MemRunManifest m;
    m.runId = m_runId;
    m.targetMode = (m_activeConfig.mode == TargetMode::Local) ? QStringLiteral("Local")
        : (m_activeConfig.mode == TargetMode::RemoteShare ? QStringLiteral("RemoteShare") : QStringLiteral("RemoteScheduledTask"));
    m.hostId = m_activeConfig.hostId;
    m.hostName = m_activeConfig.hostName;
    m.server = m_activeConfig.server;
    m.sharePath = m_activeConfig.sharePath;
    m.processName = m_activeConfig.targetName;
    m.processPath = m_client->activeProcessPath().isEmpty() ? m_activeConfig.targetPath : m_client->activeProcessPath();
    for (const auto &me : m_liveProfile.modules) {
        if (!m.processName.isEmpty() && me.name.compare(m.processName, Qt::CaseInsensitive) == 0) {
            m.processVersion = formatModuleVersionBrief(me);
            break;
        }
    }
    m.hostSystemSummary = m_client->hostSystemSummary();
    if (m_liveProfile.valid && !m_liveProfile.topFunctions.isEmpty()) {
        const auto &top = m_liveProfile.topFunctions.first();
        m.topSuspectSummary = QStringLiteral("%1!%2 (%3)").arg(top.module, top.function, formatSignedBytes(top.deltaBytes));
    }
    m.pid = m_client->activePid();
    m.arch = m_activeConfig.targetArch;
    m.stackEngine = m_liveProfile.valid ? m_liveProfile.engine : m_client->activeStackEngine();
    m.startedAt = m_samples.isEmpty() ? QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")) : m_samples.first().timestampText;
    m.endedAt = m_samples.isEmpty() ? m.startedAt : m_samples.last().timestampText;
    m.durationHours = m_samples.isEmpty() ? (m_finalElapsedSec / 3600.0) : (m_samples.last().elapsedSec / 3600.0);
    m.riskLevel = m_verdict.level;
    m.verdictTitle = m_verdict.title;
    m.privDeltaMB = m_samples.size() >= 2 ? (m_samples.last().privateMB - m_samples.first().privateMB) : 0.0;
    if (m_verdict.mainSegmentIndex >= 0 && m_verdict.mainSegmentIndex < m_verdict.segments.size()) {
        m.privSlopeMBh = m_verdict.segments[m_verdict.mainSegmentIndex].priv.slope;
    }
    m.sampleCount = m_samples.size();
    m.stackCount = m_liveProfile.stacks.size();
    m.cycleGroupCount = m_cycleGroups.size();
    m.csvFile = QStringLiteral("samples.csv");
    m.layer1File = QStringLiteral("layer1.jsonl");
    if (QFileInfo::exists(QDir(m_runDir).filePath(QStringLiteral("live_stacks.json")))) {
        m.liveStacksFile = QStringLiteral("live_stacks.json");
    }
    if (!m_latestReportHtml.isEmpty()) m.finalReportHtml = QFileInfo(m_latestReportHtml).fileName();
    m.completed = completed;
    saveRunManifest(m_runDir, m);
}

void MemMonitorDialog::generateHtmlReport(bool openAfter, bool interim)
{
    if (m_runDir.isEmpty()) return;
    if (m_generatingReport) {
        if (!interim) {
            m_pendingFinalReport = true;
            m_pendingFinalOpenAfter = m_pendingFinalOpenAfter || openAfter;
        }
        return;
    }
    if (interim && m_samples.isEmpty() && !m_liveProfile.valid && !m_layer1Latest.ok) {
        m_statusLabel->setText(QStringLiteral("尚未收到采样数据，请稍等几秒再生成阶段报告。"));
        return;
    }
    if (interim && !m_samples.isEmpty()) {
        m_verdict = analyzeSamples(m_samples, m_activeConfig.warmupMinutes, m_activeConfig.minSteadyHours,
                                   m_activeConfig.sampleIntervalSec, true);
        updateKpiCards();
    }

    ReportContext ctx;
    ctx.runId = m_runId;
    ctx.reportKind = interim ? QStringLiteral("Interim") : QStringLiteral("Final");
    ctx.toolVersion = QCoreApplication::applicationVersion();
    ctx.hostSystemSummary = m_client->hostSystemSummary();
    ctx.config = m_activeConfig;
    if (!m_client->activeProcessPath().isEmpty()) ctx.config.targetPath = m_client->activeProcessPath();
    ctx.verdict = m_verdict;
    ctx.samples = m_samples;
    ctx.markers = m_markers;
    ctx.layer1Base = m_layer1Base;
    ctx.layer1Latest = m_layer1Latest;
    ctx.layer1Diff = m_layer1Diff;
    ctx.layer1History = m_layer1History;
    ctx.liveProfile = m_liveProfile;
    ctx.cycleGroups = m_cycleGroups;

    const QString safeProc = QFileInfo(m_activeConfig.targetName).completeBaseName();
    const QString outHtml = interim
        ? QDir(m_runDir).filePath(QStringLiteral("MemoryReport_%1_%2_interim_%3.html")
              .arg(safeProc, m_runId, QDateTime::currentDateTime().toString(QStringLiteral("HHmmss"))))
        : QDir(m_runDir).filePath(QStringLiteral("MemoryReport_%1_%2.html").arg(safeProc, m_runId));

    m_generatingReport = true;
    updateControlStates();
    appendLogLine(interim
        ? QStringLiteral("正在后台生成阶段 HTML 报告（监控不中断），请稍候…")
        : QStringLiteral("正在后台生成离线 HTML 报告，请稍候…"));

    QPointer<MemMonitorDialog> self(this);
    auto *worker = QThread::create([self, ctx = std::move(ctx), outHtml, openAfter, interim]() {
        QString err;
        const bool ok = writeHtmlReport(outHtml, ctx, &err);
        if (!self) return;
        QMetaObject::invokeMethod(self.data(), [self, ok, err, outHtml, openAfter, interim]() {
            if (!self) return;
            self->m_generatingReport = false;
            if (ok) {
                self->m_latestReportHtml = outHtml;
                if (!interim) {
                    self->saveCurrentManifest(true);
                    if (!self->isMonitoringActive()) {
                        self->m_statusLabel->setText(QStringLiteral("监控已结束 · 已生成离线 HTML 报告，可点击右侧「打开最新报告」查看。"));
                    }
                } else {
                    self->m_statusLabel->setText(QStringLiteral("已生成阶段 HTML 报告（监控仍在后台持续采集），可随时点击「打开最新报告」查看。"));
                }
                self->appendLogLine(QStringLiteral("已生成%1：%2")
                                        .arg(interim ? QStringLiteral("阶段 HTML 报告") : QStringLiteral("离线 HTML 报告"),
                                             QDir::toNativeSeparators(outHtml)));
                if (openAfter) QDesktopServices::openUrl(QUrl::fromLocalFile(outHtml));
            } else {
                self->appendLogLine(QStringLiteral("生成 HTML 报告失败：%1").arg(err));
            }
            self->updateControlStates();
            if (self->m_pendingFinalReport) {
                const bool openFinal = self->m_pendingFinalOpenAfter;
                self->m_pendingFinalReport = false;
                self->m_pendingFinalOpenAfter = false;
                self->generateHtmlReport(openFinal, false);
            }
        }, Qt::QueuedConnection);
    });
    QObject::connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void MemMonitorDialog::openLocalSourceLine(const QString &sourceFile, int line)
{
    if (!QFileInfo::exists(sourceFile)) {
        RoundedMessageBox::information(this, QStringLiteral("无法打开源码"),
            QStringLiteral("本地未找到该源码文件（可能是其他编译机的路径）：\n%1:%2").arg(sourceFile).arg(line));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(sourceFile));
}

} // namespace MemMon
