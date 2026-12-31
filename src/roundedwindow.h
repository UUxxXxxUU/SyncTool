#pragma once

#include <QCloseEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMessageBox>
#include <QMoveEvent>
#include <QPushButton>
#include <QVBoxLayout>
#include <QPainter>
#include <QResizeEvent>
#include <QShowEvent>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QVector>
#include <QtMath>

#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#endif

#include "../third_party/qt-frameless-window/FramelessWindow.hpp"

template <typename T>
class RoundedWindow : public FramelessWindow<T>
{
    using Base = FramelessWindow<T>;

public:
    explicit RoundedWindow(QWidget *parent = nullptr)
        : Base(true, parent)
    {
        this->setProperty("roundedWindow", true);
        this->setAutoFillBackground(false);
        this->setMouseTracking(true);
        this->setUseSystemMove(false);
        this->setResizeRegionPadding(5);

        m_titleBar = new QWidget(this);
        m_titleBar->setObjectName("roundedTitleBar");
        m_titleBar->setMouseTracking(true);
        m_titleBar->installEventFilter(this);
        auto *layout = new QHBoxLayout(m_titleBar);
        layout->setContentsMargins(6, 0, 0, 0);
        layout->setSpacing(6);
        m_icon = new QLabel(m_titleBar);
        m_icon->setFixedSize(18, 18);
        m_icon->setAttribute(Qt::WA_TransparentForMouseEvents);
        m_title = new QLabel(m_titleBar);
        m_title->setTextFormat(Qt::PlainText);
        m_title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        m_title->setAttribute(Qt::WA_TransparentForMouseEvents);
        layout->addWidget(m_icon);
        layout->addWidget(m_title, 1);
        m_minimize = createTitleBarButton(layout, QStyle::SP_TitleBarMinButton, QString::fromUtf8("最小化"));
        m_maximize = createTitleBarButton(layout, QStyle::SP_TitleBarMaxButton, QString::fromUtf8("最大化"));
        m_close = createTitleBarButton(layout, QStyle::SP_TitleBarCloseButton, QString::fromUtf8("关闭"));
        m_close->setObjectName("roundedCloseButton");
        this->setTitlebar({m_titleBar});
        QObject::connect(m_minimize, &QToolButton::clicked, this, [this]() { this->showMinimized(); });
        QObject::connect(m_maximize, &QToolButton::clicked, this, [this]() {
            if (this->isMaximized()) this->showNormal();
            else this->showMaximized();
        });
        QObject::connect(m_close, &QToolButton::clicked, this, [this]() { this->close(); });
    }

protected:
#ifdef Q_OS_WIN
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    bool nativeEvent(const QByteArray &eventType, void *message, qintptr *result) override
#else
    bool nativeEvent(const QByteArray &eventType, void *message, long *result) override
#endif
    {
        if (!message || !result || !this->isWindow() || this->isFullScreen()
            || !this->windowFlags().testFlag(Qt::WindowMaximizeButtonHint)
            || this->minimumSize() == this->maximumSize()) {
            return Base::nativeEvent(eventType, message, result);
        }
        const auto *msg = static_cast<const MSG *>(message);
        if (msg->message == WM_DISPLAYCHANGE) {
            QTimer::singleShot(0, this, [this]() {
                if (!this->isVisible() || this->isMinimized()) return;
                if (this->isMaximized()) scheduleWindowBounds();
                else clampTitleBarIntoWorkArea();
            });
            return Base::nativeEvent(eventType, message, result);
        }
        if (msg->message != WM_GETMINMAXINFO || !msg->hwnd || !msg->lParam) {
            return Base::nativeEvent(eventType, message, result);
        }
        const HMONITOR monitor = MonitorFromWindow(msg->hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info = {};
        info.cbSize = sizeof(info);
        const qreal scale = this->devicePixelRatioF();
        if (!monitor || !GetMonitorInfo(monitor, &info) || !qIsFinite(scale) || scale <= 0
            || info.rcWork.right <= info.rcWork.left || info.rcWork.bottom <= info.rcWork.top) {
            return Base::nativeEvent(eventType, message, result);
        }

        auto *limits = reinterpret_cast<MINMAXINFO *>(msg->lParam);
        const auto nativeLength = [scale](int logical) {
            return static_cast<LONG>(qCeil(qMin(qreal(logical) * scale, qreal(MAXLONG))));
        };
        // Handling this message bypasses Qt's size hints, so retain widget constraints here.
        limits->ptMinTrackSize.x = qMax(limits->ptMinTrackSize.x, nativeLength(this->minimumWidth()));
        limits->ptMinTrackSize.y = qMax(limits->ptMinTrackSize.y, nativeLength(this->minimumHeight()));
        limits->ptMaxTrackSize.x = this->maximumWidth() < QWIDGETSIZE_MAX
            ? qMax(limits->ptMinTrackSize.x, nativeLength(this->maximumWidth()))
            : qMax(limits->ptMinTrackSize.x,
                   qMax(limits->ptMaxTrackSize.x, info.rcWork.right - info.rcWork.left));
        limits->ptMaxTrackSize.y = this->maximumHeight() < QWIDGETSIZE_MAX
            ? qMax(limits->ptMinTrackSize.y, nativeLength(this->maximumHeight()))
            : qMax(limits->ptMinTrackSize.y,
                   qMax(limits->ptMaxTrackSize.y, info.rcWork.bottom - info.rcWork.top));
        // Win32 monitor rectangles already use native coordinates; do not scale them again.
        limits->ptMaxPosition.x = info.rcWork.left - info.rcMonitor.left;
        limits->ptMaxPosition.y = info.rcWork.top - info.rcMonitor.top;
        limits->ptMaxSize.x = qBound(limits->ptMinTrackSize.x,
                                    info.rcWork.right - info.rcWork.left, limits->ptMaxTrackSize.x);
        limits->ptMaxSize.y = qBound(limits->ptMinTrackSize.y,
                                    info.rcWork.bottom - info.rcWork.top, limits->ptMaxTrackSize.y);
        *result = 0;
        return true;
    }
#endif

    bool event(QEvent *event) override
    {
        const bool handled = T::event(event);
#ifdef Q_OS_WIN
        if (event && event->type() == QEvent::WinIdChange) {
            ensureNativeWindowStyles();
        }
#endif
        return handled;
    }

    void showEvent(QShowEvent *event) override
    {
        updateFrame();
        T::showEvent(event);
#ifdef Q_OS_WIN
        ensureNativeWindowStyles();
        scheduleWindowBounds();
#endif
        clampTitleBarIntoWorkArea();
    }

    void hideEvent(QHideEvent *event) override
    {
        resetDragAndResizeState();
        T::hideEvent(event);
    }

    void moveEvent(QMoveEvent *event) override
    {
        T::moveEvent(event);
        if (this->isMaximized()) {
#ifdef Q_OS_WIN
            scheduleWindowBounds();
#endif
        } else {
            clampTitleBarIntoWorkArea();
        }
    }

    void resizeEvent(QResizeEvent *event) override
    {
        updateFrame();
        T::resizeEvent(event);
#ifdef Q_OS_WIN
        scheduleWindowBounds();
#endif
    }

    void changeEvent(QEvent *event) override
    {
        T::changeEvent(event);
        if (event->type() == QEvent::WindowStateChange
            || (event->type() == QEvent::ActivationChange && !this->isActiveWindow())) {
            resetDragAndResizeState();
        }
        if (event->type() == QEvent::WindowStateChange || event->type() == QEvent::WindowTitleChange
            || event->type() == QEvent::WindowIconChange || event->type() == QEvent::FontChange
            || event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange) {
            updateFrame();
        }
#ifdef Q_OS_WIN
        if (event->type() == QEvent::WindowStateChange) scheduleWindowBounds();
#endif
        if (event->type() == QEvent::WindowStateChange && !this->isMinimized() && !this->isMaximized()) {
            clampTitleBarIntoWorkArea();
        }
    }

    void paintEvent(QPaintEvent *event) override
    {
        T::paintEvent(event);
        QPainter painter(this);
        // Clear the corners as well as the body when restoring from maximized state.
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.fillRect(this->rect(), Qt::transparent);
        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        painter.setRenderHint(QPainter::Antialiasing);
        const QColor surface = this->palette().color(QPalette::Window);
        painter.setPen(surface.lightness() < 128 ? QColor("#616976") : QColor("#c4d3e5"));
        painter.setBrush(surface);
        const qreal radius = this->isMaximized() || this->isFullScreen() ? 0.0 : 8.0;
        painter.drawRoundedRect(QRectF(this->rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
    }

    bool eventFilter(QObject *target, QEvent *event) override
    {
        const bool mouseEvent = event->type() == QEvent::MouseMove || event->type() == QEvent::MouseButtonPress
            || event->type() == QEvent::MouseButtonRelease || event->type() == QEvent::MouseButtonDblClick;
        if (event->type() == QEvent::MouseMove && this->m_bLeftPressed) {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            if (!mouse->buttons().testFlag(Qt::LeftButton)) {
                resetDragAndResizeState();
            }
        }
        if (target == m_titleBar && mouseEvent) {
            if (event->type() == QEvent::MouseMove && this->isMaximized() && this->m_bLeftPressed) {
                const auto *mouse = static_cast<QMouseEvent *>(event);
                const qreal fraction = qBound(0.0, qreal(mouse->pos().x()) / qMax(1, m_titleBar->width()), 1.0);
                QRect restored;
#ifdef Q_OS_WIN
                if (m_normalGeometryBeforeCorrection.isValid()) {
                    restored = m_normalGeometryBeforeCorrection;
                    m_normalGeometryBeforeCorrection = QRect();
                }
#endif
                if (!restored.isValid()) restored = this->normalGeometry();
                this->showNormal();
                if (restored.isValid()) {
                    this->resize(restored.size());
                }
                const int dragWidth = restored.isValid() ? restored.width() : this->width();
                this->m_DragPos = QPoint(qRound(dragWidth * fraction), qMax(8, m_titleBar->height() / 2));
            }
            Base::eventFilter(target, event);
            if (event->type() == QEvent::MouseMove && this->m_bLeftPressed) {
                clampTitleBarIntoWorkArea();
            }
            // Consume title-bar events here so they are not processed again by the parent.
            return true;
        }
        if (target == this && mouseEvent && this->isMaximized()) {
            if (event->type() == QEvent::MouseButtonRelease) {
                resetDragAndResizeState();
            } else if (event->type() == QEvent::MouseMove) {
                this->m_Direction = Base::Direction::NONE;
                this->unsetCursor();
            }
            return T::eventFilter(target, event);
        }
        const bool handled = Base::eventFilter(target, event);
        if (event->type() == QEvent::MouseMove && this->m_bLeftPressed) {
            clampTitleBarIntoWorkArea();
        }
        return handled;
    }

private:
    void resetDragAndResizeState()
    {
        this->m_bLeftPressed = false;
        this->m_bCurUseSystemMove = false;
        if (this->m_Direction != Base::Direction::NONE) {
            this->m_Direction = Base::Direction::NONE;
            this->releaseMouse();
            this->unsetCursor();
        }
    }

    QScreen *screenForRect(const QRect &rect) const
    {
        const QList<QScreen *> screens = QGuiApplication::screens();
        if (screens.isEmpty()) return nullptr;
        QScreen *best = nullptr;
        qint64 bestArea = -1;
        for (QScreen *screen : screens) {
            if (!screen) continue;
            const QRect inter = rect.intersected(screen->availableGeometry());
            if (!inter.isEmpty()) {
                const qint64 area = qint64(inter.width()) * inter.height();
                if (area > bestArea) {
                    bestArea = area;
                    best = screen;
                }
            }
        }
        if (best) return best;
        if (QWindow *handle = this->windowHandle()) {
            if (handle->screen()) return handle->screen();
        }
        if (QScreen *atCenter = QGuiApplication::screenAt(rect.center())) return atCenter;
        return QGuiApplication::primaryScreen();
    }

    QPoint clampedTopLeftForTitleBar(const QRect &frameRect) const
    {
        const QList<QScreen *> screens = QGuiApplication::screens();
        QScreen *primary = screenForRect(frameRect);
        if (!primary) return frameRect.topLeft();

        const int border = this->isMaximized() || this->isFullScreen() ? 0 : 6;
        const int titleHeight = (m_titleBar && m_titleBar->height() > 0)
            ? m_titleBar->height()
            : qMax(32, this->fontMetrics().height() + 12);
        const int minVisibleWidth = qMin(qMax(1, frameRect.width()), 120);
        const QRect titleRect(frameRect.left() + border,
                              frameRect.top() + border,
                              qMax(1, frameRect.width() - border * 2),
                              titleHeight);

        bool topCovered = false;
        bool bottomOk = false;
        bool horizCovered = false;
        for (QScreen *screen : screens) {
            if (!screen) continue;
            const QRect avail = screen->availableGeometry();
            if (!avail.isValid()) continue;
            const int overlapLeft = qMax(titleRect.left(), avail.left());
            const int overlapRight = qMin(titleRect.right(), avail.right());
            const int horizOverlap = overlapRight - overlapLeft + 1;
            if (horizOverlap >= qMin(minVisibleWidth, titleRect.width())) {
                horizCovered = true;
                if (frameRect.top() >= avail.top() && frameRect.top() <= avail.bottom()) {
                    topCovered = true;
                }
                if (titleRect.top() <= avail.bottom() - qMin(titleHeight, 24) && titleRect.bottom() >= avail.top()) {
                    bottomOk = true;
                }
            }
        }

        if (topCovered && bottomOk && horizCovered) {
            return frameRect.topLeft();
        }

        const QRect avail = primary->availableGeometry();
        if (!avail.isValid()) return frameRect.topLeft();

        int x = frameRect.left();
        int y = frameRect.top();
        if (!topCovered || !bottomOk) {
            const int minTop = avail.top();
            const int maxTop = qMax(minTop, avail.bottom() - titleHeight - border + 1);
            y = qBound(minTop, y, maxTop);
        }
        if (!horizCovered) {
            const int minLeft = avail.left() - frameRect.width() + minVisibleWidth;
            const int maxLeft = avail.right() - minVisibleWidth + 1;
            x = qBound(minLeft, x, qMax(minLeft, maxLeft));
        }
        return QPoint(x, y);
    }

    void clampTitleBarIntoWorkArea()
    {
        if (m_clampingBounds || !this->isWindow() || !this->isVisible()
            || this->isMinimized() || this->isMaximized() || this->isFullScreen()) {
            return;
        }
        const QRect cur = this->frameGeometry();
        if (!cur.isValid()) return;
        const QPoint clamped = clampedTopLeftForTitleBar(cur);
        if (clamped == cur.topLeft()) return;
        m_clampingBounds = true;
        this->move(clamped);
        m_clampingBounds = false;
    }

#ifdef Q_OS_WIN
    void ensureNativeWindowStyles()
    {
        if (!this->isWindow() || !this->testAttribute(Qt::WA_WState_Created)
            || !this->windowFlags().testFlag(Qt::WindowMinimizeButtonHint)) {
            return;
        }
        const HWND hwnd = reinterpret_cast<HWND>(this->effectiveWinId());
        if (!hwnd || !IsWindow(hwnd)) return;
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        // 仅补充最小化与系统菜单样式位（不添加 WS_CAPTION / WS_THICKFRAME），
        // 在保持透明圆角无边框外观的同时恢复任务栏图标点击与 Win+Down 最小化能力。
        const LONG_PTR wanted = WS_MINIMIZEBOX | WS_SYSMENU;
        if ((style & wanted) == wanted) return;
        SetWindowLongPtrW(hwnd, GWL_STYLE, style | wanted);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }

    QScreen *screenForMonitor(const MONITORINFO &info, QWindow *handle) const
    {
        QScreen *fallback = handle ? handle->screen() : nullptr;
        const QList<QScreen *> screens = QGuiApplication::screens();
        if (screens.size() <= 1) return fallback ? fallback : QGuiApplication::primaryScreen();
        const QPoint nativeCenter((info.rcWork.left + info.rcWork.right) / 2,
                                  (info.rcWork.top + info.rcWork.bottom) / 2);
        for (QScreen *screen : screens) {
            if (!screen) continue;
            const qreal dpr = screen->devicePixelRatio();
            if (!qIsFinite(dpr) || dpr <= 0) continue;
            const QRect geo = screen->geometry();
            const QRect phys(qRound(geo.left() * dpr), qRound(geo.top() * dpr),
                             qRound(geo.width() * dpr), qRound(geo.height() * dpr));
            if (phys.contains(nativeCenter)) return screen;
        }
        return fallback ? fallback : QGuiApplication::primaryScreen();
    }

    void scheduleWindowBounds()
    {
        if (m_boundsCorrectionPending || this->isMinimized() || this->isFullScreen()
            || (!this->isMaximized() && !m_normalGeometryBeforeCorrection.isValid())) return;
        m_boundsCorrectionPending = true;
        // Layered frameless windows can change state without adopting the maximized size.
        QTimer::singleShot(0, this, [this]() {
            if (this->isVisible() && !this->isMinimized() && !this->isFullScreen()) {
                if (this->isMaximized()) {
                    applyMaximizedBounds();
                } else if (m_normalGeometryBeforeCorrection.isValid()) {
                    const QRect normal = m_normalGeometryBeforeCorrection;
                    m_normalGeometryBeforeCorrection = QRect();
                    this->setGeometry(normal);
                    clampTitleBarIntoWorkArea();
                }
            }
            m_boundsCorrectionPending = false;
        });
    }

    void applyMaximizedBounds()
    {
        const HWND hwnd = reinterpret_cast<HWND>(this->effectiveWinId());
        if (!hwnd || !IsWindow(hwnd) || !IsZoomed(hwnd)) return;
        RECT bounds = {};
        MONITORINFO info = {};
        info.cbSize = sizeof(info);
        const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        if (!monitor || !GetMonitorInfo(monitor, &info) || !GetWindowRect(hwnd, &bounds)) return;
        MINMAXINFO limits = {};
        MSG message = {};
        message.hwnd = hwnd;
        message.message = WM_GETMINMAXINFO;
        message.lParam = reinterpret_cast<LPARAM>(&limits);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        qintptr result = 0;
#else
        long result = 0;
#endif
        if (!nativeEvent("windows_generic_MSG", &message, &result)
            || limits.ptMaxSize.x <= 0 || limits.ptMaxSize.y <= 0) return;
        const LONG left = info.rcMonitor.left + limits.ptMaxPosition.x;
        const LONG top = info.rcMonitor.top + limits.ptMaxPosition.y;
        const RECT wanted = {left, top, left + limits.ptMaxSize.x, top + limits.ptMaxSize.y};
        if (EqualRect(&bounds, &wanted)) return;
        QWindow *handle = this->windowHandle();
        QScreen *screen = screenForMonitor(info, handle);
        if (!handle || !screen) return;
        const qreal scale = screen->devicePixelRatio() > 0 ? screen->devicePixelRatio() : this->devicePixelRatioF();
        const QPoint offset(qRound(limits.ptMaxPosition.x / scale), qRound(limits.ptMaxPosition.y / scale));
        const QSize size(qRound(limits.ptMaxSize.x / scale), qRound(limits.ptMaxSize.y / scale));
        // QWindow geometry changes can overwrite Qt's restore geometry while maximized.
        if (!m_normalGeometryBeforeCorrection.isValid()) {
            QRect candidate = this->normalGeometry();
            if (!candidate.isValid()) candidate = this->geometry();
            if (candidate.isValid()) {
                candidate.moveTopLeft(clampedTopLeftForTitleBar(candidate));
                m_normalGeometryBeforeCorrection = candidate;
            }
        }
        // QWindow updates the layered backing store without clearing the widget's maximized state.
        handle->setGeometry(QRect(screen->geometry().topLeft() + offset, size));
    }
#endif

    QToolButton *createTitleBarButton(QHBoxLayout *layout, QStyle::StandardPixmap icon, const QString &text)
    {
        auto *button = new QToolButton(m_titleBar);
        button->setAutoRaise(true);
        button->setFixedSize(32, 28);
        button->setIcon(this->style()->standardIcon(icon));
        button->setToolTip(text);
        button->setAccessibleName(text);
        button->setFocusPolicy(Qt::NoFocus);
        layout->addWidget(button);
        return button;
    }

    QIcon frameIcon(QStyle::StandardPixmap type) const
    {
        const auto icon = this->style()->standardIcon(type);
        if (this->palette().color(QPalette::Window).lightness() >= 128) return icon;
        auto pixmap = icon.pixmap(16, 16);
        QPainter painter(&pixmap);
        painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        painter.fillRect(pixmap.rect(), QColor("#edf2f8"));
        painter.end();
        return QIcon(pixmap);
    }

    void updateFrame()
    {
        if (!m_close || m_updatingFrame) return;
        m_updatingFrame = true;
        const bool fullScreen = this->isFullScreen();
        const bool maximized = this->isMaximized();
        const int border = maximized || fullScreen ? 0 : 6;
        const int titleHeight = fullScreen ? 0 : qMax(32, this->fontMetrics().height() + 12);
        const QMargins margins(border, border + titleHeight, border, border);
        if (this->contentsMargins() != margins) this->setContentsMargins(margins);
        const bool resizable = this->minimumSize() != this->maximumSize();
        // The upstream hit test starts at contentsRect; expand it to include our frame.
        this->setResizeable(resizable && !fullScreen,
                           QMargins(-margins.left(), -margins.top(), -margins.right(), -margins.bottom()));
        m_titleBar->setVisible(!fullScreen);
        m_titleBar->setGeometry(border, border, qMax(0, this->width() - border * 2), titleHeight);
        m_titleBar->raise();
        const Qt::WindowFlags flags = this->windowFlags();
        m_minimize->setVisible(flags.testFlag(Qt::WindowMinimizeButtonHint));
        m_maximize->setVisible(resizable && flags.testFlag(Qt::WindowMaximizeButtonHint));
        m_close->setVisible(flags.testFlag(Qt::WindowCloseButtonHint));
        m_minimize->setIcon(frameIcon(QStyle::SP_TitleBarMinButton));
        m_close->setIcon(frameIcon(QStyle::SP_TitleBarCloseButton));
        m_maximize->setIcon(frameIcon(maximized ? QStyle::SP_TitleBarNormalButton : QStyle::SP_TitleBarMaxButton));
        const QString maximizeText = maximized ? QString::fromUtf8("还原") : QString::fromUtf8("最大化");
        m_maximize->setToolTip(maximizeText);
        m_maximize->setAccessibleName(maximizeText);
        m_title->setText(this->windowTitle());
        m_title->setToolTip(this->windowTitle());
        m_icon->setPixmap(this->windowIcon().pixmap(m_icon->size()));
        m_updatingFrame = false;
        this->update();
    }

    QWidget *m_titleBar = nullptr;
    QLabel *m_icon = nullptr;
    QLabel *m_title = nullptr;
    QToolButton *m_minimize = nullptr;
    QToolButton *m_maximize = nullptr;
    QToolButton *m_close = nullptr;
    bool m_updatingFrame = false;
    bool m_clampingBounds = false;
#ifdef Q_OS_WIN
    bool m_boundsCorrectionPending = false;
    QRect m_normalGeometryBeforeCorrection;
#endif
};

using RoundedMainWindow = RoundedWindow<QMainWindow>;
using RoundedDialog = RoundedWindow<QDialog>;

class RoundedMessageBox : public RoundedWindow<QMessageBox>
{
public:
    explicit RoundedMessageBox(QWidget *parent = nullptr) : RoundedWindow<QMessageBox>(parent) {}

    RoundedMessageBox(Icon icon, const QString &title, const QString &text, StandardButtons buttons, QWidget *parent)
        : RoundedMessageBox(parent)
    {
        setIcon(icon);
        setWindowTitle(title);
        setText(text);
        setStandardButtons(buttons);
    }

    static StandardButton information(QWidget *parent, const QString &title, const QString &text,
                                      StandardButtons buttons = Ok, StandardButton defaultButton = NoButton)
    {
        return run(Information, parent, title, text, buttons, defaultButton);
    }

    static StandardButton warning(QWidget *parent, const QString &title, const QString &text,
                                  StandardButtons buttons = Ok, StandardButton defaultButton = NoButton)
    {
        return run(Warning, parent, title, text, buttons, defaultButton);
    }

    static StandardButton question(QWidget *parent, const QString &title, const QString &text,
                                   StandardButtons buttons = StandardButtons(Yes | No), StandardButton defaultButton = NoButton)
    {
        return run(Question, parent, title, text, buttons, defaultButton);
    }

protected:
    void closeEvent(QCloseEvent *event) override
    {
        RoundedWindow<QMessageBox>::closeEvent(event);
        if (event && !event->isAccepted() && windowFlags().testFlag(Qt::WindowCloseButtonHint)) {
            // Qt 的 QMessageBox 在存在多个自定义按钮且未指定 RejectRole/escapeButton 时会忽略关闭事件；
            // 这里统一兜底为安全取消退出，确保标题栏关闭按钮始终生效且不误触发 ActionRole 按钮。
            event->accept();
            reject();
        }
    }

private:
    static StandardButton run(Icon icon, QWidget *parent, const QString &title, const QString &text,
                              StandardButtons buttons, StandardButton defaultButton)
    {
        RoundedMessageBox box(icon, title, text, buttons, parent);
        if (defaultButton != NoButton && buttons.testFlag(defaultButton)) box.setDefaultButton(defaultButton);
        return static_cast<StandardButton>(box.exec());
    }
};

class RoundedInputDialog
{
public:
    static QString getText(QWidget *parent, const QString &title, const QString &label,
                           QLineEdit::EchoMode echo = QLineEdit::Normal,
                           const QString &text = QString(), bool *ok = nullptr)
    {
        RoundedDialog dialog(parent);
        dialog.setWindowTitle(title);
        dialog.setModal(true);
        dialog.setMinimumWidth(360);

        auto *layout = new QVBoxLayout(&dialog);
        auto *prompt = new QLabel(label, &dialog);
        prompt->setWordWrap(true);
        auto *edit = new QLineEdit(text, &dialog);
        edit->setEchoMode(echo);
        edit->selectAll();

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
        if (auto *okButton = buttons->button(QDialogButtonBox::Ok)) {
            okButton->setText(QString::fromUtf8("确定"));
        }
        if (auto *cancelButton = buttons->button(QDialogButtonBox::Cancel)) {
            cancelButton->setText(QString::fromUtf8("取消"));
        }
        QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

        layout->addWidget(prompt);
        layout->addWidget(edit);
        layout->addWidget(buttons);
        edit->setFocus();

        const bool accepted = dialog.exec() == QDialog::Accepted;
        if (ok) *ok = accepted;
        return accepted ? edit->text() : QString();
    }
};
