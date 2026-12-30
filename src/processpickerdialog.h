#pragma once

#include "memmonitor.h"
#include "roundedwindow.h"

#include <QPushButton>
#include <QVector>

class QCheckBox;
class QLabel;
class QLineEdit;
class QTableWidget;

namespace MemMon {

// 本机模式拖动准星拾取窗口按钮（按住拖到目标应用窗口松开即可定位所属进程）。
class WindowCrosshairButton : public QPushButton
{
    Q_OBJECT

public:
    explicit WindowCrosshairButton(QWidget *parent = nullptr);

signals:
    void processPicked(const MemMon::TargetProcessInfo &process);
    void pickFailed(const QString &reason);

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    void endCapture();
    bool m_picking = false;
};

// 通用目标进程搜索与多实例选择弹窗（支持本机与远端进程列表 + 手动输入等待启动进程名）。
class ProcessPickerDialog : public RoundedDialog
{
    Q_OBJECT

public:
    explicit ProcessPickerDialog(const QVector<TargetProcessInfo> &processes,
                                 bool localMode,
                                 const QString &currentTargetName = {},
                                 QWidget *parent = nullptr);

    TargetProcessInfo selectedProcess() const { return m_selected; }
    bool waitForStartSelected() const { return m_waitForStart; }

private:
    void rebuildTable();
    void acceptSelectedRow();

    QVector<TargetProcessInfo> m_allProcesses;
    QVector<int> m_visibleIndices;
    bool m_localMode = true;
    TargetProcessInfo m_selected;
    bool m_waitForStart = false;

    QLineEdit *m_searchEdit = nullptr;
    QCheckBox *m_windowOnlyCheck = nullptr;
    QTableWidget *m_table = nullptr;
    QLineEdit *m_waitNameEdit = nullptr;
    QLabel *m_summaryLabel = nullptr;
};

} // namespace MemMon
