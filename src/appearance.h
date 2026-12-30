#pragma once

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QEvent>
#include <QFile>
#include <QFont>
#include <QFontDatabase>
#include <QFrame>
#include <QMenu>
#include <QObject>
#include <QVariant>
#include <QWidget>
#include <cstring>

namespace Appearance
{
namespace detail
{
inline bool isComboBoxPopupContainer(const QObject *object)
{
    return object && object->metaObject()
           && std::strcmp(object->metaObject()->className(), "QComboBoxPrivateContainer") == 0;
}

inline bool isToolTipLabel(const QObject *object)
{
    return object && object->metaObject()
           && std::strcmp(object->metaObject()->className(), "QTipLabel") == 0;
}

inline void configureRoundedPopup(QWidget *popup, bool isComboContainer)
{
    if (!popup || popup->property("_syncRoundedPopupApplied").toBool()) {
        return;
    }
    popup->setProperty("_syncRoundedPopupApplied", true);

    const Qt::WindowFlags requiredFlags = Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint;
    if (!popup->isVisible() && (popup->windowFlags() & requiredFlags) != requiredFlags) {
        popup->setWindowFlags(popup->windowFlags() | requiredFlags);
    }
    popup->setAttribute(Qt::WA_TranslucentBackground, true);
    popup->setAutoFillBackground(false);

    if (isComboContainer) {
        if (auto *frame = qobject_cast<QFrame *>(popup)) {
            frame->setFrameShape(QFrame::NoFrame);
        }
        if (auto *view = popup->findChild<QAbstractItemView *>()) {
            if (QWidget *viewport = view->viewport()) {
                viewport->setAutoFillBackground(false);
            }
        }
    }
}

class RoundedPopupFilter final : public QObject
{
public:
    explicit RoundedPopupFilter(QObject *parent = nullptr)
        : QObject(parent)
    {
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event && event->type() == QEvent::Polish) {
            if (auto *menu = qobject_cast<QMenu *>(watched)) {
                configureRoundedPopup(menu, false);
            } else if (isComboBoxPopupContainer(watched)) {
                configureRoundedPopup(qobject_cast<QWidget *>(watched), true);
            } else if (isToolTipLabel(watched)) {
                configureRoundedPopup(qobject_cast<QWidget *>(watched), false);
            }
        } else if (event && event->type() == QEvent::Wheel) {
            // 禁止未展开的 QComboBox 吃掉鼠标滚轮直接切换条目，防止鼠标划过目录/方案下拉框时误切配置触发错误同步。
            if (auto *combo = qobject_cast<QComboBox *>(watched)) {
                if (!combo->view() || !combo->view()->isVisible()) {
                    event->ignore();
                    return true;
                }
            }
        }
        return QObject::eventFilter(watched, event);
    }
};
} // namespace detail

inline void prepareApplication()
{
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
#endif
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    QApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
#endif
    QApplication::setAttribute(Qt::AA_DisableWindowContextHelpButton);
}

inline void apply(QApplication &app)
{
    QApplication::setEffectEnabled(Qt::UI_AnimateMenu, false);
    QApplication::setEffectEnabled(Qt::UI_FadeMenu, false);
    QApplication::setEffectEnabled(Qt::UI_AnimateCombo, false);
    QApplication::setEffectEnabled(Qt::UI_AnimateTooltip, false);
    QApplication::setEffectEnabled(Qt::UI_FadeTooltip, false);

    if (!app.property("_syncRoundedPopupFilterInstalled").toBool()) {
        app.setProperty("_syncRoundedPopupFilterInstalled", true);
        app.installEventFilter(new detail::RoundedPopupFilter(&app));
    }

    QFont font = app.font();
#ifdef Q_OS_WIN
    // Use the Windows UI family for Chinese text when it is installed.
    if (QFontDatabase().families().contains(QStringLiteral("Microsoft YaHei UI"), Qt::CaseInsensitive)) {
        font.setFamily(QStringLiteral("Microsoft YaHei UI"));
    }
#endif
    font.setPointSize(10);
    app.setFont(font);

    QFile stylesheet(":/interface.qss");
    if (stylesheet.open(QIODevice::ReadOnly)) {
        app.setStyleSheet(QString::fromUtf8(stylesheet.readAll()));
    }
}
}
