#pragma execution_character_set("utf-8")
#include "processpickerdialog.h"
#include "memagentclient.h"

#include <QApplication>
#include <QCheckBox>
#include <QCursor>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <functional>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace MemMon {

namespace {

#ifdef Q_OS_WIN
// 将 Win32 物理像素矩形换算为 Qt 逻辑坐标（兼容多屏混 DPI 缩放）。
QRect physRectToQtLogical(const QRect &physRect)
{
    if (!physRect.isValid()) return {};
    POINT centerPt{physRect.center().x(), physRect.center().y()};
    HMONITOR hMon = MonitorFromPoint(centerPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) return physRect;

    QScreen *scr = QGuiApplication::screenAt(QCursor::pos());
    if (!scr) scr = QGuiApplication::primaryScreen();
    if (!scr) return physRect;

    const qreal dpr = std::max(0.5, scr->devicePixelRatio());
    const int lx = scr->geometry().left() + qRound((physRect.left() - mi.rcMonitor.left) / dpr);
    const int ly = scr->geometry().top() + qRound((physRect.top() - mi.rcMonitor.top) / dpr);
    const int lw = std::max(12, qRound(physRect.width() / dpr));
    const int lh = std::max(12, qRound(physRect.height() / dpr));
    return QRect(lx, ly, lw, lh);
}
#endif

// Spy++ 风格鼠标穿透高亮边框叠加窗（DWM 高分屏无残影）。
class TargetHighlightFrame : public QWidget
{
public:
    TargetHighlightFrame()
        : QWidget(nullptr,
                  Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                      | Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput)
    {
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_ShowWithoutActivating);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(2.0, 2.0, -2.0, -2.0);
        p.fillRect(r, QColor(37, 99, 235, 22));
        p.setPen(QPen(QColor(0x25, 0x63, 0xEB), 3.5));
        p.drawRoundedRect(r, 4.0, 4.0);
    }
};

// Spy++ 风格顶部轻量悬浮捕获条：按下准星后自动隐藏本软件全部窗口，实时预览光标下的进程并驱动高亮框。
class CrosshairCaptureBanner : public QWidget
{
public:
    using DoneCallback = std::function<void(bool committed, bool ok, const TargetProcessInfo &info, const QString &failReason)>;

    CrosshairCaptureBanner(QWidget *ownerWindow, DoneCallback onDone)
        : QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint)
        , m_focusWindow(ownerWindow)
        , m_onDone(std::move(onDone))
        , m_highlight(new TargetHighlightFrame())
        , m_pollTimer(new QTimer(this))
    {
        setAttribute(Qt::WA_TranslucentBackground);
        setFocusPolicy(Qt::StrongFocus);
        m_pollTimer->setInterval(30);
        connect(m_pollTimer, &QTimer::timeout, this, &CrosshairCaptureBanner::onPollTick);
    }

    ~CrosshairCaptureBanner() override
    {
        if (!m_finished) {
            restoreHiddenWindows();
        }
        delete m_highlight;
        m_highlight = nullptr;
    }

    void beginCapture()
    {
        m_hiddenWindows.clear();
        for (QWidget *w : QApplication::topLevelWidgets()) {
            if (!w || w == this || w == m_highlight) continue;
            if (w->isVisible()) {
                m_hiddenWindows.append(w);
            }
        }
        updateBannerText(QStringLiteral("拖动准星到目标软件窗口上松开（按 Esc 取消）"), QColor(0x60, 0xA5, 0xFA));
        positionAtScreenTop();
        show();
        raise();
        activateWindow();
        grabMouse(Qt::CrossCursor);
        grabKeyboard();

        // 先完成悬浮条捕获，再隐藏本软件所有主/子窗口，避免 Win32 丢失鼠标捕获
        for (const auto &w : m_hiddenWindows) {
            if (w) w->hide();
        }
        m_pollTimer->start();
        onPollTick();
    }

    void cancelCapture()
    {
        finishCapture(false);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0);
        p.setBrush(QColor(15, 23, 42, 235));
        p.setPen(QPen(m_accentColor, 1.5));
        p.drawRoundedRect(r, 10.0, 10.0);

        p.setBrush(m_accentColor);
        p.setPen(Qt::NoPen);
        p.drawEllipse(QPointF(16.0, height() / 2.0), 4.5, 4.5);

        p.setPen(QColor(0xF8, 0xFA, 0xFC));
        QFont f = font();
        f.setPointSizeF(9.5);
        f.setBold(true);
        p.setFont(f);
        p.drawText(rect().adjusted(28, 0, -14, 0), Qt::AlignVCenter | Qt::AlignLeft, m_text);
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        event->accept();
        updateHoverPreview();
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            event->accept();
            finishCapture(true);
            return;
        }
        QWidget::mouseReleaseEvent(event);
    }

    void keyPressEvent(QKeyEvent *event) override
    {
        if (event->key() == Qt::Key_Escape) {
            event->accept();
            finishCapture(false);
            return;
        }
        QWidget::keyPressEvent(event);
    }

private:
    void positionAtScreenTop()
    {
        QScreen *scr = QGuiApplication::screenAt(QCursor::pos());
        if (!scr && m_focusWindow) scr = QGuiApplication::screenAt(m_focusWindow->frameGeometry().center());
        if (!scr) scr = QGuiApplication::primaryScreen();
        if (!scr) return;
        const QRect avail = scr->availableGeometry();
        QFont f = font();
        f.setPointSizeF(9.5);
        f.setBold(true);
        const int w = std::clamp(QFontMetrics(f).horizontalAdvance(m_text) + 50, 320, std::min(720, avail.width() - 32));
        const int h = 36;
        setGeometry(avail.left() + (avail.width() - w) / 2, avail.top() + 12, w, h);
    }

    void updateBannerText(const QString &text, const QColor &accent)
    {
        if (m_text == text && m_accentColor == accent) return;
        m_text = text;
        m_accentColor = accent;
        positionAtScreenTop();
        update();
    }

    void updateHoverPreview()
    {
#ifdef Q_OS_WIN
        POINT curPt{};
        if (!GetCursorPos(&curPt)) return;
        if (m_hasLastPt && curPt.x == m_lastPt.x && curPt.y == m_lastPt.y) return;
        m_lastPt = curPt;
        m_hasLastPt = true;

        TargetProcessInfo info;
        QRect physRect;
        QString failReason;
        LocalNative::CursorPickResult res = LocalNative::CursorPickResult::AccessDeniedOrNone;
        const quint32 selfPid = GetCurrentProcessId();
        if (LocalNative::resolveProcessAtScreenPos(curPt.x, curPt.y, selfPid, &info, &physRect, &res, &failReason)) {
            const QString prefix = (res == LocalNative::CursorPickResult::FoundViaTaskbar)
                ? QStringLiteral("任务栏应用：")
                : QStringLiteral("当前指向：");
            const QString label = info.windowTitle.isEmpty()
                ? QStringLiteral("%1%2 (PID %3) — 松开左键选中，Esc 取消").arg(prefix, info.name).arg(info.pid)
                : QStringLiteral("%1%2 (PID %3 · %4) — 松开选中").arg(prefix, info.name).arg(info.pid).arg(info.windowTitle.left(24));
            updateBannerText(label, QColor(0x22, 0xC5, 0x5E));
            const QRect qtRect = physRectToQtLogical(physRect);
            if (qtRect.isValid() && m_highlight) {
                if (m_highlight->geometry() != qtRect) m_highlight->setGeometry(qtRect);
                if (!m_highlight->isVisible()) m_highlight->show();
                raise();
            }
        } else {
            if (m_highlight && m_highlight->isVisible()) m_highlight->hide();
            if (res == LocalNative::CursorPickResult::TaskbarPinnedNotRunning) {
                const QString firstLine = failReason.section(QLatin1Char('\n'), 0, 0);
                updateBannerText(firstLine.isEmpty() ? QStringLiteral("任务栏图标当前未运行 — 请先启动该软件") : firstLine, QColor(0xF5, 0x9E, 0x0B));
            } else if (res == LocalNative::CursorPickResult::TaskbarSurface) {
                updateBannerText(QStringLiteral("当前指向任务栏空白/系统区 — 请移到具体应用图标或软件窗口上（Esc 取消）"), QColor(0xF5, 0x9E, 0x0B));
            } else if (res == LocalNative::CursorPickResult::DesktopSurface) {
                updateBannerText(QStringLiteral("当前指向桌面空白区 — 请拖到目标软件窗口或任务栏应用图标上松开（Esc 取消）"), QColor(0x94, 0xA3, 0xB8));
            } else {
                updateBannerText(QStringLiteral("拖动准星到目标软件窗口或任务栏应用图标上松开（按 Esc 取消）"), QColor(0x60, 0xA5, 0xFA));
            }
        }
#endif
    }

    void onPollTick()
    {
        if (m_finished) return;
#ifdef Q_OS_WIN
        if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
            finishCapture(false);
            return;
        }
        if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
            finishCapture(true);
            return;
        }
#endif
        updateHoverPreview();
    }

    void restoreHiddenWindows()
    {
        for (const auto &w : m_hiddenWindows) {
            if (w) w->show();
        }
        if (m_focusWindow) {
            m_focusWindow->show();
            m_focusWindow->raise();
            m_focusWindow->activateWindow();
        }
        m_hiddenWindows.clear();
    }

    void finishCapture(bool commit)
    {
        if (m_finished) return;
        m_finished = true;
        m_pollTimer->stop();
        releaseMouse();
        releaseKeyboard();
        if (m_highlight) m_highlight->hide();
        hide();

        bool ok = false;
        TargetProcessInfo info;
        QString failReason;
        if (commit) {
#ifdef Q_OS_WIN
            const quint32 selfPid = GetCurrentProcessId();
            ok = LocalNative::resolveProcessAtCursor(selfPid, &info, nullptr, nullptr, &failReason);
            if (!ok && failReason.isEmpty()) {
                failReason = QStringLiteral("未拾取到有效目标窗口（已自动排除监控器自身，或目标权限更高）。");
            }
#else
            failReason = QStringLiteral("窗口拾取仅支持 Windows 本机模式。");
#endif
        }

        restoreHiddenWindows();
        if (m_onDone) {
            m_onDone(commit, ok, info, failReason);
        }
        deleteLater();
    }

    QPointer<QWidget> m_focusWindow;
    QVector<QPointer<QWidget>> m_hiddenWindows;
    DoneCallback m_onDone;
    TargetHighlightFrame *m_highlight = nullptr;
    QTimer *m_pollTimer = nullptr;
    QString m_text;
    QColor m_accentColor = QColor(0x60, 0xA5, 0xFA);
    bool m_finished = false;
#ifdef Q_OS_WIN
    POINT m_lastPt{0, 0};
    bool m_hasLastPt = false;
#endif
};

} // namespace

WindowCrosshairButton::WindowCrosshairButton(QWidget *parent)
    : QPushButton(QStringLiteral("⊕ 拖到目标窗口"), parent)
{
    setToolTip(QStringLiteral(
        "Spy++ 风格窗口拾取：按住左键后本软件自动隐身让开桌面，\n"
        "拖到目标软件窗口或任务栏应用图标上均会实时蓝框高亮并显示进程名与 PID，松开即可选中（按 Esc 取消）。"));
    setCursor(Qt::OpenHandCursor);
}

WindowCrosshairButton::~WindowCrosshairButton()
{
    if (auto *banner = static_cast<CrosshairCaptureBanner *>(m_captureOverlay.data())) {
        banner->cancelCapture();
    }
}

void WindowCrosshairButton::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && !m_captureOverlay) {
        setText(QStringLiteral("松开以选中窗口…"));
        QPointer<WindowCrosshairButton> self(this);
        auto *banner = new CrosshairCaptureBanner(
            window(),
            [self](bool committed, bool ok, const TargetProcessInfo &info, const QString &failReason) {
                if (!self) return;
                self->m_captureOverlay.clear();
                self->setText(QStringLiteral("⊕ 拖到目标窗口"));
                if (!committed) return;
                if (ok) {
                    emit self->processPicked(info);
                } else {
                    emit self->pickFailed(failReason);
                }
            });
        m_captureOverlay = banner;
        banner->beginCapture();
        event->accept();
        return;
    }
    QPushButton::mousePressEvent(event);
}

// ===== ProcessPickerDialog =====

ProcessPickerDialog::ProcessPickerDialog(const QVector<TargetProcessInfo> &processes,
                                         bool localMode,
                                         const QString &currentTargetName,
                                         QWidget *parent)
    : RoundedDialog(parent)
    , m_allProcesses(processes)
    , m_localMode(localMode)
{
    setObjectName(QStringLiteral("processPickerDialog"));
    setWindowTitle(localMode ? QStringLiteral("选择本机目标进程") : QStringLiteral("选择远端目标进程"));
    QSize sz(860, 560);
    if (QScreen *scr = parent ? QGuiApplication::screenAt(parent->frameGeometry().center())
                              : QGuiApplication::primaryScreen()) {
        sz = sz.boundedTo(scr->availableGeometry().size() - QSize(32, 48));
    }
    resize(sz);

    auto *root = new QVBoxLayout(this);

    auto *filterRow = new QHBoxLayout;
    m_searchEdit = new QLineEdit(this);
    m_searchEdit->setObjectName(QStringLiteral("processSearchEdit"));
    m_searchEdit->setPlaceholderText(QStringLiteral("按进程名、PID、窗口标题或程序路径实时搜索…"));
    m_searchEdit->setClearButtonEnabled(true);
    filterRow->addWidget(m_searchEdit, 1);

    m_windowOnlyCheck = new QCheckBox(QStringLiteral("仅显示有窗口应用"), this);
    m_windowOnlyCheck->setChecked(false);
    m_windowOnlyCheck->setToolTip(QStringLiteral("勾选后隐藏后台系统服务，只保留带可见界面的软件，更容易一眼找到你要测的程序。"));
    filterRow->addWidget(m_windowOnlyCheck);
    root->addLayout(filterRow);

    m_summaryLabel = new QLabel(this);
    m_summaryLabel->setProperty("role", QStringLiteral("muted"));
    root->addWidget(m_summaryLabel);

    m_table = new QTableWidget(this);
    m_table->setObjectName(QStringLiteral("processPickerTable"));
    m_table->setColumnCount(7);
    m_table->setHorizontalHeaderLabels({
        QStringLiteral("进程名"), QStringLiteral("PID"), QStringLiteral("架构"),
        QStringLiteral("私有内存 (MB)"), QStringLiteral("句柄"), QStringLiteral("窗口标题"), QStringLiteral("可执行路径")
    });
    const QStringList pickerTips = {
        QStringLiteral("正在运行的程序文件名（如 MyApp.exe）。"),
        QStringLiteral("系统分配的进程编号；同名字开了多个程序时，可用 PID 区分选哪一个。"),
        QStringLiteral("程序位数（x64 为 64 位，x86 为 32 位）；64 位程序支持完整的零侵入与精准 Hook 定位。"),
        QStringLiteral("该程序当前自己独占的内存大小，是判断内存泄漏最核心的参考指标。"),
        QStringLiteral("程序向 Windows 打开的文件、事件等系统通行证数量。"),
        QStringLiteral("程序主窗口顶部显示的标题文字，方便核对是不是你要找的界面。"),
        QStringLiteral("程序在硬盘上的完整安装路径；同一程序在不同目录各跑了一份时可凭此区分。")
    };
    for (int col = 0; col < pickerTips.size(); ++col) {
        if (auto *hi = m_table->horizontalHeaderItem(col)) hi->setToolTip(pickerTips[col]);
    }
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setAlternatingRowColors(true);
    m_table->verticalHeader()->setVisible(false);
    m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    m_table->horizontalHeader()->setStretchLastSection(true);
    m_table->setColumnWidth(0, 72);
    m_table->setColumnWidth(1, 185);
    m_table->setColumnWidth(2, 52);
    m_table->setColumnWidth(3, 96);
    m_table->setColumnWidth(4, 96);
    m_table->setColumnWidth(5, 190);
    m_table->setColumnWidth(6, 240);
    root->addWidget(m_table, 1);

    auto *waitRow = new QHBoxLayout;
    waitRow->addWidget(new QLabel(QStringLiteral("目标尚未启动？按进程名等待接入："), this));
    m_waitNameEdit = new QLineEdit(currentTargetName, this);
    m_waitNameEdit->setPlaceholderText(QStringLiteral("例如 MyApp.exe 或任意程序名"));
    m_waitNameEdit->setToolTip(QStringLiteral("如果要测的软件现在还没打开，填好程序名点右侧「等待该进程启动」，一启动就会立刻自动开始监控。"));
    waitRow->addWidget(m_waitNameEdit, 1);
    auto *waitBtn = new QPushButton(QStringLiteral("等待该进程启动"), this);
    waitBtn->setToolTip(QStringLiteral("选中等待模式：点「开始监控」后探针会在后台守候，等该软件启动瞬间立即开始采集。"));
    waitRow->addWidget(waitBtn);
    root->addLayout(waitRow);

    auto *btnRow = new QHBoxLayout;
    btnRow->addStretch(1);
    auto *okBtn = new QPushButton(QStringLiteral("选中并确认"), this);
    okBtn->setDefault(true);
    auto *cancelBtn = new QPushButton(QStringLiteral("取消"), this);
    btnRow->addWidget(okBtn);
    btnRow->addWidget(cancelBtn);
    root->addLayout(btnRow);

    connect(m_searchEdit, &QLineEdit::textChanged, this, &ProcessPickerDialog::rebuildTable);
    connect(m_windowOnlyCheck, &QCheckBox::toggled, this, &ProcessPickerDialog::rebuildTable);
    connect(m_table, &QTableWidget::cellDoubleClicked, this, [this](int, int) { acceptSelectedRow(); });
    connect(okBtn, &QPushButton::clicked, this, &ProcessPickerDialog::acceptSelectedRow);
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
    connect(waitBtn, &QPushButton::clicked, this, [this]() {
        const QString name = m_waitNameEdit->text().trimmed();
        if (name.isEmpty()) return;
        m_selected = {};
        m_selected.name = name;
        m_selected.arch = QStringLiteral("x64");
        m_waitForStart = true;
        accept();
    });

    rebuildTable();
}

void ProcessPickerDialog::rebuildTable()
{
    const QString keyword = m_searchEdit->text().trimmed().toLower();
    const bool winOnly = m_windowOnlyCheck->isChecked();
    m_visibleIndices.clear();

    for (int i = 0; i < m_allProcesses.size(); ++i) {
        const auto &p = m_allProcesses[i];
        if (winOnly && p.windowTitle.trimmed().isEmpty()) continue;
        if (!keyword.isEmpty()) {
            const bool hit = p.name.toLower().contains(keyword)
                || QString::number(p.pid).contains(keyword)
                || p.windowTitle.toLower().contains(keyword)
                || p.imagePath.toLower().contains(keyword);
            if (!hit) continue;
        }
        m_visibleIndices.append(i);
    }

    m_table->setRowCount(m_visibleIndices.size());
    for (int row = 0; row < m_visibleIndices.size(); ++row) {
        const auto &p = m_allProcesses[m_visibleIndices[row]];
        const QString displayName = p.inShareDir ? (QStringLiteral("★ ") + p.name) : p.name;
        auto *nameItem = new QTableWidgetItem(displayName);
        if (p.inShareDir) nameItem->setToolTip(QStringLiteral("位于当前同步目录内"));
        m_table->setItem(row, 0, nameItem);
        m_table->setItem(row, 1, new QTableWidgetItem(QString::number(p.pid)));
        m_table->setItem(row, 2, new QTableWidgetItem(p.arch));
        m_table->setItem(row, 3, new QTableWidgetItem(QString::number(p.privateMB, 'f', 2)));
        m_table->setItem(row, 4, new QTableWidgetItem(p.handles >= 0 ? QString::number(p.handles) : QStringLiteral("—")));
        m_table->setItem(row, 5, new QTableWidgetItem(p.windowTitle));
        m_table->setItem(row, 6, new QTableWidgetItem(p.imagePath));
    }

    m_summaryLabel->setText(QStringLiteral("共 %1 个进程，当前显示 %2 个（带 ★ 标记的进程位于当前同步目录内）。")
        .arg(m_allProcesses.size()).arg(m_visibleIndices.size()));
    if (!m_visibleIndices.isEmpty()) m_table->selectRow(0);
}

void ProcessPickerDialog::acceptSelectedRow()
{
    const int row = m_table->currentRow();
    if (row < 0 || row >= m_visibleIndices.size()) return;
    m_selected = m_allProcesses[m_visibleIndices[row]];
    m_waitForStart = false;
    accept();
}

} // namespace MemMon
