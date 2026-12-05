#pragma once

#include <QIcon>
#include <QObject>
#include <QPointer>
#include <QVector>

class QSystemTrayIcon;
class QTimer;
class QWidget;

// 在文件复制（同步中）时轮播旋转图标，并在 Windows 任务栏显示不确定进度。
class SyncActivityIndicator : public QObject
{
public:
    explicit SyncActivityIndicator(QObject *parent = nullptr);
    ~SyncActivityIndicator() override;

    void setWindow(QWidget *window);
    void setTrayIcon(QSystemTrayIcon *trayIcon);
    void setBaseIcon(const QIcon &icon);
    void setCopyingActive(bool active);
    void stop();

private:
    void rebuildFrames();
    void applyFrame();
    void setTaskbarProgress(bool active);

    QPointer<QWidget> m_window;
    QPointer<QSystemTrayIcon> m_trayIcon;
    QIcon m_baseIcon;
    QVector<QIcon> m_frames;
    QTimer *m_timer = nullptr;
    int m_frameIndex = 0;
    bool m_active = false;
};