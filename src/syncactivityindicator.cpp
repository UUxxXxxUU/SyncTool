#pragma execution_character_set("utf-8")
#include "syncactivityindicator.h"

#include <QApplication>
#include <QPixmap>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QTransform>
#include <QWidget>

#ifdef Q_OS_WIN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shobjidl.h>
#endif

namespace
{
constexpr int kFrameCount = 12;
constexpr int kSourceSize = 256;
constexpr int kTimerIntervalMs = 100;

QIcon iconFromPixmap(const QPixmap &source, int angleDegrees)
{
    QTransform transform;
    transform.translate(source.width() / 2.0, source.height() / 2.0);
    transform.rotate(angleDegrees);
    transform.translate(-source.width() / 2.0, -source.height() / 2.0);
    const QPixmap rotated = source.transformed(transform, Qt::SmoothTransformation);

    QIcon icon;
    for (const int size : {16, 24, 32, 48, 64, 128, 256}) {
        icon.addPixmap(rotated.scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }
    return icon;
}
}

SyncActivityIndicator::SyncActivityIndicator(QObject *parent)
    : QObject(parent)
{
    m_timer = new QTimer(this);
    m_timer->setInterval(kTimerIntervalMs);
    connect(m_timer, &QTimer::timeout, this, [this]() {
        if (m_frames.isEmpty()) {
            return;
        }
        m_frameIndex = (m_frameIndex + 1) % m_frames.size();
        applyFrame();
    });
}

SyncActivityIndicator::~SyncActivityIndicator()
{
    stop();
}

void SyncActivityIndicator::setWindow(QWidget *window)
{
    m_window = window;
}

void SyncActivityIndicator::setTrayIcon(QSystemTrayIcon *trayIcon)
{
    m_trayIcon = trayIcon;
}

void SyncActivityIndicator::setBaseIcon(const QIcon &icon)
{
    m_baseIcon = icon;
    m_frames.clear();
}

void SyncActivityIndicator::rebuildFrames()
{
    m_frames.clear();
    if (m_baseIcon.isNull()) {
        return;
    }

    const QPixmap source = m_baseIcon.pixmap(kSourceSize, kSourceSize);
    if (source.isNull()) {
        return;
    }

    for (int frame = 0; frame < kFrameCount; ++frame) {
        const int angle = frame * 360 / kFrameCount;
        m_frames.append(iconFromPixmap(source, angle));
    }
}

void SyncActivityIndicator::setCopyingActive(bool active)
{
    if (m_active == active) {
        if (m_active && m_timer != nullptr && !m_timer->isActive()) {
            m_timer->start();
        }
        return;
    }

    m_active = active;
    if (m_active) {
        if (m_frames.isEmpty()) {
            rebuildFrames();
        }
        m_frameIndex = 0;
        applyFrame();
        setTaskbarProgress(true);
        if (m_timer != nullptr) {
            m_timer->start();
        }
        return;
    }

    if (m_timer != nullptr) {
        m_timer->stop();
    }
    if (!m_baseIcon.isNull()) {
        QApplication::setWindowIcon(m_baseIcon);
        if (m_trayIcon != nullptr) {
            m_trayIcon->setIcon(m_baseIcon);
        }
    }
    setTaskbarProgress(false);
}

void SyncActivityIndicator::stop()
{
    setCopyingActive(false);
}

void SyncActivityIndicator::applyFrame()
{
    if (!m_active || m_frames.isEmpty()) {
        return;
    }

    const QIcon &frame = m_frames.at(qBound(0, m_frameIndex, m_frames.size() - 1));
    QApplication::setWindowIcon(frame);
    if (m_trayIcon != nullptr) {
        m_trayIcon->setIcon(frame);
    }
}

void SyncActivityIndicator::setTaskbarProgress(bool active)
{
#ifdef Q_OS_WIN
    if (m_window == nullptr) {
        return;
    }
    if (active && !m_window->isVisible()) {
        return;
    }

    const WId nativeId = m_window->winId();
    HWND hwnd = reinterpret_cast<HWND>(nativeId);
    if (hwnd == nullptr) {
        return;
    }

    ITaskbarList3 *taskbar = nullptr;
    const HRESULT created = CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                             IID_ITaskbarList3, reinterpret_cast<void **>(&taskbar));
    if (FAILED(created) || taskbar == nullptr) {
        return;
    }

    if (SUCCEEDED(taskbar->HrInit())) {
        taskbar->SetProgressState(hwnd, active ? TBPF_INDETERMINATE : TBPF_NOPROGRESS);
    }
    taskbar->Release();
#else
    Q_UNUSED(active);
#endif
}