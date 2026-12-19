#pragma once

#include <QHash>
#include <QIcon>
#include <QImage>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QVector>

class QSystemTrayIcon;
class QTimer;
class QWidget;

#ifdef Q_OS_WIN
struct ITaskbarList3;
#endif

// 多主机并发同步时的聚合进度快照。
struct SyncProgressSummary
{
    bool active = false;
    int copyingCount = 0;
    int averagePercent = 0;

    bool operator==(const SyncProgressSummary &other) const
    {
        return active == other.active
            && copyingCount == other.copyingCount
            && averagePercent == other.averagePercent;
    }
    bool operator!=(const SyncProgressSummary &other) const { return !(*this == other); }
};

// 在文件复制（同步中）时轮播旋转图标，并在 Windows 任务栏显示不确定或百分比进度与角标。
class SyncActivityIndicator : public QObject
{
public:
    explicit SyncActivityIndicator(QObject *parent = nullptr);
    ~SyncActivityIndicator() override;

    void setWindow(QWidget *window);
    void setTrayIcon(QSystemTrayIcon *trayIcon);
    void setFeedbackUnread(int unread);
    void setBaseIcon(const QIcon &icon);
    void setCopyingActive(bool active);
    void setShowTaskbarProgressPercent(bool show);
    bool showTaskbarProgressPercent() const;
    void setProgressPercent(int percent);
    int progressPercent() const;
    void updateProgressState(bool active, int percent, bool showTaskbarPercent);
    void refreshTaskbarProgress(bool force = false);
    void resetTaskbarInterface();
    void stop();

    // 计算当前正在同步主机的平均进度百分比（四舍五入，单机进度裁剪到 0..100）。
    static SyncProgressSummary aggregateProgress(const QSet<QString> &copyingHostIds,
                                                 const QHash<QString, int> &hostProgressPercents);
    // 生成用于 Windows 任务栏覆盖角标的高对比度百分比徽章图像。
    static QImage renderTaskbarProgressBadge(int percent, int pixelSize = 32);

private:
    void rebuildFrames();
    void applyFrame();
    void refreshTrayProgress();

    QPointer<QWidget> m_window;
    QPointer<QSystemTrayIcon> m_trayIcon;
    QString m_baseTrayToolTip;
    int m_lastTrayPercent = -1;
    int m_feedbackUnread = 0;
    QIcon m_baseIcon;
    QVector<QIcon> m_frames;
    QTimer *m_timer = nullptr;
    int m_frameIndex = 0;
    bool m_active = false;
    bool m_showTaskbarProgressPercent = false;
    int m_progressPercent = 0;
#ifdef Q_OS_WIN
    ITaskbarList3 *m_taskbar = nullptr;
    void *m_lastTaskbarHwnd = nullptr;
    bool m_lastTaskbarApplied = false;
    bool m_lastAppliedActive = false;
    bool m_lastAppliedShowPercent = false;
    int m_lastAppliedPercent = -1;
#endif
};
