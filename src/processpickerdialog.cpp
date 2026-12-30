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
#include <QMouseEvent>
#include <QScreen>
#include <QTableWidget>
#include <QVBoxLayout>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace MemMon {

WindowCrosshairButton::WindowCrosshairButton(QWidget *parent)
    : QPushButton(QStringLiteral("⊕ 拖到目标窗口"), parent)
{
    setToolTip(QStringLiteral("按住左键拖动到要监控的软件窗口上松开，即可自动选中该进程（按 Esc 取消）。"));
    setCursor(Qt::OpenHandCursor);
}

void WindowCrosshairButton::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        m_picking = true;
        grabMouse(Qt::CrossCursor);
        grabKeyboard();
        setText(QStringLiteral("松开以选中窗口…"));
        event->accept();
        return;
    }
    QPushButton::mousePressEvent(event);
}

void WindowCrosshairButton::mouseReleaseEvent(QMouseEvent *event)
{
    if (m_picking && event->button() == Qt::LeftButton) {
        const QPoint gp = event->globalPos();
        endCapture();
#ifdef Q_OS_WIN
        Q_UNUSED(gp);
        TargetProcessInfo info;
        const quint32 selfPid = GetCurrentProcessId();
        if (LocalNative::resolveProcessAtCursor(selfPid, &info)) {
            emit processPicked(info);
        } else {
            emit pickFailed(QStringLiteral("未拾取到有效目标窗口（已自动排除监控器自身，或目标权限更高）。"));
        }
#else
        Q_UNUSED(gp);
        emit pickFailed(QStringLiteral("窗口拾取仅支持 Windows 本机模式。"));
#endif
        event->accept();
        return;
    }
    QPushButton::mouseReleaseEvent(event);
}

void WindowCrosshairButton::keyPressEvent(QKeyEvent *event)
{
    if (m_picking && event->key() == Qt::Key_Escape) {
        endCapture();
        event->accept();
        return;
    }
    QPushButton::keyPressEvent(event);
}

void WindowCrosshairButton::endCapture()
{
    if (!m_picking) return;
    m_picking = false;
    releaseMouse();
    releaseKeyboard();
    setText(QStringLiteral("⊕ 拖到目标窗口"));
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
        QStringLiteral("正在运行的程序文件名（如 VisionFormatWork.exe）。"),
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
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(5, QHeaderView::Interactive);
    m_table->horizontalHeader()->setSectionResizeMode(6, QHeaderView::Stretch);
    m_table->setColumnWidth(5, 180);
    root->addWidget(m_table, 1);

    auto *waitRow = new QHBoxLayout;
    waitRow->addWidget(new QLabel(QStringLiteral("目标尚未启动？按进程名等待接入："), this));
    m_waitNameEdit = new QLineEdit(currentTargetName, this);
    m_waitNameEdit->setPlaceholderText(QStringLiteral("例如 VisionFormatWork.exe 或任意程序名"));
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
