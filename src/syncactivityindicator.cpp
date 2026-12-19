#pragma execution_character_set("utf-8")
#include "syncactivityindicator.h"

#include <QByteArray>
#include <QFont>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPixmap>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QTransform>
#include <QWidget>
#include <cstring>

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

#ifdef Q_OS_WIN
HICON createOverlayIconFromImage(const QImage &source)
{
    if (source.isNull() || source.width() <= 0 || source.height() <= 0) {
        return nullptr;
    }

    const QImage argb = source.convertToFormat(QImage::Format_ARGB32);
    const int width = argb.width();
    const int height = argb.height();

    BITMAPINFOHEADER header{};
    header.biSize = sizeof(BITMAPINFOHEADER);
    header.biWidth = width;
    header.biHeight = -height;
    header.biPlanes = 1;
    header.biBitCount = 32;
    header.biCompression = BI_RGB;

    void *bits = nullptr;
    HDC screenDc = GetDC(nullptr);
    HBITMAP colorBitmap = CreateDIBSection(screenDc,
                                           reinterpret_cast<const BITMAPINFO *>(&header),
                                           DIB_RGB_COLORS,
                                           &bits,
                                           nullptr,
                                           0);
    ReleaseDC(nullptr, screenDc);
    if (colorBitmap == nullptr || bits == nullptr) {
        if (colorBitmap != nullptr) {
            DeleteObject(colorBitmap);
        }
        return nullptr;
    }

    const int rowBytes = width * 4;
    auto *dest = static_cast<unsigned char *>(bits);
    for (int y = 0; y < height; ++y) {
        std::memcpy(dest + static_cast<size_t>(y) * static_cast<size_t>(rowBytes),
                    argb.constScanLine(y),
                    static_cast<size_t>(rowBytes));
    }

    const int maskStride = ((width + 15) / 16) * 2;
    QByteArray maskBits(maskStride * height, '\0');
    HBITMAP maskBitmap = CreateBitmap(width, height, 1, 1, maskBits.constData());
    if (maskBitmap == nullptr) {
        DeleteObject(colorBitmap);
        return nullptr;
    }

    ICONINFO iconInfo{};
    iconInfo.fIcon = TRUE;
    iconInfo.hbmColor = colorBitmap;
    iconInfo.hbmMask = maskBitmap;
    HICON icon = CreateIconIndirect(&iconInfo);
    DeleteObject(colorBitmap);
    DeleteObject(maskBitmap);
    return icon;
}
#endif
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
    resetTaskbarInterface();
}

void SyncActivityIndicator::setWindow(QWidget *window)
{
    if (m_window != window) {
        m_window = window;
        resetTaskbarInterface();
    }
}

void SyncActivityIndicator::setTrayIcon(QSystemTrayIcon *trayIcon)
{
    if (m_trayIcon == trayIcon) return;
    if (m_trayIcon && (m_active || m_feedbackUnread)) {
        m_trayIcon->setIcon(m_baseIcon);
        m_trayIcon->setToolTip(m_baseTrayToolTip);
    }
    m_trayIcon = trayIcon;
    m_baseTrayToolTip = trayIcon ? trayIcon->toolTip() : QString();
    m_lastTrayPercent = -2;
    refreshTrayProgress();
}

void SyncActivityIndicator::setFeedbackUnread(int unread)
{
    if (unread == m_feedbackUnread) return;
    m_feedbackUnread = unread;
    m_lastTrayPercent = -2;
    refreshTrayProgress();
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
    updateProgressState(active, m_progressPercent, m_showTaskbarProgressPercent);
}

void SyncActivityIndicator::setShowTaskbarProgressPercent(bool show)
{
    if (m_showTaskbarProgressPercent == show) {
        return;
    }
    m_showTaskbarProgressPercent = show;
    refreshTrayProgress();
    refreshTaskbarProgress();
}

bool SyncActivityIndicator::showTaskbarProgressPercent() const
{
    return m_showTaskbarProgressPercent;
}

void SyncActivityIndicator::setProgressPercent(int percent)
{
    const int clamped = qBound(0, percent, 100);
    if (m_progressPercent == clamped) {
        return;
    }
    m_progressPercent = clamped;
    if (m_active && m_showTaskbarProgressPercent) {
        refreshTrayProgress();
        refreshTaskbarProgress();
    }
}

int SyncActivityIndicator::progressPercent() const
{
    return m_progressPercent;
}

void SyncActivityIndicator::updateProgressState(bool active, int percent, bool showTaskbarPercent)
{
    m_showTaskbarProgressPercent = showTaskbarPercent;
    m_progressPercent = qBound(0, percent, 100);

    if (m_active == active) {
        if (m_active && m_timer != nullptr && !m_timer->isActive()) {
            m_timer->start();
        }
        refreshTrayProgress();
        refreshTaskbarProgress();
        return;
    }

    m_active = active;
    m_lastTrayPercent = -2;
    if (m_active) {
        if (m_frames.isEmpty()) {
            rebuildFrames();
        }
        m_frameIndex = 0;
        applyFrame();
        refreshTrayProgress();
        refreshTaskbarProgress();
        if (m_timer != nullptr) {
            m_timer->start();
        }
        return;
    }

    if (m_timer != nullptr) {
        m_timer->stop();
    }
    if (!m_baseIcon.isNull()) {
        if (m_window != nullptr) {
            m_window->setWindowIcon(m_baseIcon);
        }
        if (m_trayIcon != nullptr) {
            m_trayIcon->setIcon(m_baseIcon);
        }
    }
    refreshTrayProgress();
    refreshTaskbarProgress();
}

void SyncActivityIndicator::stop()
{
    updateProgressState(false, 0, m_showTaskbarProgressPercent);
}

SyncProgressSummary SyncActivityIndicator::aggregateProgress(const QSet<QString> &copyingHostIds,
                                                             const QHash<QString, int> &hostProgressPercents)
{
    SyncProgressSummary summary;
    if (copyingHostIds.isEmpty()) {
        return summary;
    }

    qint64 total = 0;
    for (const QString &hostId : copyingHostIds) {
        total += qBound(0, hostProgressPercents.value(hostId, 0), 100);
    }
    summary.active = true;
    summary.copyingCount = copyingHostIds.size();
    summary.averagePercent = qBound(0, qRound(static_cast<double>(total) / summary.copyingCount), 100);
    return summary;
}

QImage SyncActivityIndicator::renderTaskbarProgressBadge(int percent, int pixelSize)
{
    const int clamped = qBound(0, percent, 100);
    const int size = qBound(16, pixelSize, 64);

    QImage image(size, size, QImage::Format_ARGB32);
    image.fill(Qt::transparent);

    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);

    const qreal borderWidth = qMax(1.0, size * 0.06);
    const qreal inset = borderWidth * 0.5;
    const QRectF badgeRect(inset, inset, size - borderWidth, size - borderWidth);
    const qreal radius = qMax(2.5, size * 0.24);
    painter.setPen(QPen(QColor(255, 255, 255, 235), borderWidth));
    painter.setBrush(QColor(0x18, 0x65, 0xb3));
    painter.drawRoundedRect(badgeRect, radius, radius);

    const QString text = QStringLiteral("%1%").arg(clamped);
    QFont font(QStringLiteral("Segoe UI"));
    font.setStyleHint(QFont::SansSerif);
    font.setBold(true);
    // 按完整字形边界缩放，避免 16 像素角标中的 100% 被裁掉百分号。
    font.setPixelSize(64);
    QPainterPath glyphs;
    glyphs.addText(QPointF(), font, text);
    const QRectF bounds = glyphs.boundingRect();
    if (!bounds.isEmpty()) {
        const qreal available = size - 2 * borderWidth - 1;
        const qreal sx = available / bounds.width();
        const qreal sy = qMin(size * 0.62 / bounds.height(), sx * 1.65);
        painter.translate(size * 0.5, size * 0.5);
        painter.scale(sx, sy);
        painter.translate(-bounds.center());
        painter.fillPath(glyphs, Qt::white);
    }
    painter.end();
    return image;
}

void SyncActivityIndicator::applyFrame()
{
    if (!m_active || m_frames.isEmpty()) {
        return;
    }

    const QIcon &frame = m_frames.at(m_frameIndex);
    if (m_window != nullptr) {
        m_window->setWindowIcon(frame);
    }
    if (m_trayIcon != nullptr && !m_showTaskbarProgressPercent) {
        m_trayIcon->setIcon(frame);
    }
}

void SyncActivityIndicator::refreshTrayProgress()
{
    if (!m_trayIcon) return;
    const int percent = m_active && m_showTaskbarProgressPercent ? m_progressPercent : -1;
    if (percent == m_lastTrayPercent) return;
    m_lastTrayPercent = percent;
    if (percent < 0) {
        m_trayIcon->setToolTip(m_feedbackUnread
            ? m_baseTrayToolTip + QString(" · %1 条未读反馈").arg(m_feedbackUnread) : m_baseTrayToolTip);
        if (m_active) {
            applyFrame();
        } else if (m_feedbackUnread && !m_baseIcon.isNull()) {
            QPixmap icon = m_baseIcon.pixmap(32, 32);
            QPainter painter(&icon);
            painter.setRenderHint(QPainter::Antialiasing);
            painter.setPen(QPen(Qt::white, 2));
            painter.setBrush(QColor("#d52b42"));
            painter.drawEllipse(QRectF(18, 1, 13, 13));
            painter.end();
            m_trayIcon->setIcon(QIcon(icon));
        } else if (!m_baseIcon.isNull()) m_trayIcon->setIcon(m_baseIcon);
        return;
    }

    QIcon icon;
    for (const int size : {16, 20, 24, 32, 40, 48, 64})
        icon.addPixmap(QPixmap::fromImage(renderTaskbarProgressBadge(percent, size)));
    m_trayIcon->setIcon(icon);
    const QString progress = QStringLiteral("同步中 %1%").arg(percent);
    m_trayIcon->setToolTip(m_baseTrayToolTip.isEmpty() ? progress : m_baseTrayToolTip + " · " + progress);
}

void SyncActivityIndicator::resetTaskbarInterface()
{
#ifdef Q_OS_WIN
    if (m_taskbar != nullptr) {
        m_taskbar->Release();
        m_taskbar = nullptr;
    }
    m_lastTaskbarApplied = false;
    m_lastTaskbarHwnd = nullptr;
    m_lastAppliedPercent = -1;
#endif
}

void SyncActivityIndicator::refreshTaskbarProgress(bool force)
{
#ifdef Q_OS_WIN
    if (m_window == nullptr || !m_window->isVisible() || !m_window->testAttribute(Qt::WA_WState_Created)) {
        return;
    }

    const WId nativeId = m_window->internalWinId();
    HWND hwnd = reinterpret_cast<HWND>(nativeId);
    if (hwnd == nullptr) {
        return;
    }

    const int clampedPercent = qBound(0, m_progressPercent, 100);
    if (!force
        && m_lastTaskbarApplied
        && m_lastTaskbarHwnd == hwnd
        && m_lastAppliedActive == m_active
        && m_lastAppliedShowPercent == m_showTaskbarProgressPercent
        && (!m_active || !m_showTaskbarProgressPercent || m_lastAppliedPercent == clampedPercent)) {
        return;
    }

    if (m_taskbar == nullptr) {
        ITaskbarList3 *created = nullptr;
        const HRESULT hr = CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_ITaskbarList3, reinterpret_cast<void **>(&created));
        if (FAILED(hr) || created == nullptr) {
            return;
        }
        if (FAILED(created->HrInit())) {
            created->Release();
            return;
        }
        m_taskbar = created;
    }

    if (!m_active) {
        m_taskbar->SetProgressState(hwnd, TBPF_NOPROGRESS);
        m_taskbar->SetOverlayIcon(hwnd, nullptr, nullptr);
    } else if (!m_showTaskbarProgressPercent) {
        m_taskbar->SetProgressState(hwnd, TBPF_INDETERMINATE);
        m_taskbar->SetOverlayIcon(hwnd, nullptr, nullptr);
    } else {
        m_taskbar->SetProgressState(hwnd, TBPF_NORMAL);
        m_taskbar->SetProgressValue(hwnd, static_cast<ULONGLONG>(clampedPercent), 100ULL);
        const int smIcon = GetSystemMetrics(SM_CXSMICON);
        const int dpiIcon = qRound(16.0 * m_window->devicePixelRatioF());
        const int badgeSize = qBound(16, qMax(smIcon, dpiIcon), 64);
        const QImage badge = renderTaskbarProgressBadge(clampedPercent, badgeSize);
        if (HICON overlay = createOverlayIconFromImage(badge)) {
            const QString description = QStringLiteral("同步进度 %1%").arg(clampedPercent);
            m_taskbar->SetOverlayIcon(hwnd, overlay, reinterpret_cast<LPCWSTR>(description.utf16()));
            DestroyIcon(overlay);
        }
    }

    m_lastTaskbarApplied = true;
    m_lastTaskbarHwnd = hwnd;
    m_lastAppliedActive = m_active;
    m_lastAppliedShowPercent = m_showTaskbarProgressPercent;
    m_lastAppliedPercent = clampedPercent;
#else
    Q_UNUSED(force);
#endif
}
