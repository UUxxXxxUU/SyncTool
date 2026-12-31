#pragma execution_character_set("utf-8")
#include "mainwindow.h"
#include "themes.h"

#include "configmanager.h"
#include "diagnostics.h"
#include "downloadprogress.h"
#include "feedbackdialog.h"
#include "remotedebugger.h"
#include "memmonitordialog.h"
#include "memsymbolizer.h"
#include "vsdebugdialog.h"
#include "dumpdialog.h"
#include "shortcutmanager.h"
#include "networkhostdialog.h"
#include "networkresources.h"
#include "processresources.h"
#include "resourceusagedialog.h"
#include "syncworker.h"
#include "synccompletiontoast.h"
#include "syncplan.h"
#include "ui_mainwindow.h"
#include "ui_preferencesdialog.h"
#include "ui_syncruledialog.h"
#include "ui_usagetipsdialog.h"
#include "ui_recentcopypreview.h"
#include "ui_updatedialog.h"
#include <QDialogButtonBox>
#include <QDateTimeEdit>

#include <algorithm>
#include <memory>
#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QCoreApplication>
#include <QMenu>
#include <QModelIndex>
#include <QSettings>
#include <QSysInfo>
#include <QSystemTrayIcon>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QStyleOptionViewItem>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDialog>
#include <QCursor>
#include <QDir>
#include <QDirIterator>
#include <QEvent>
#include <QFile>
#include <QSaveFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QMouseEvent>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPainter>
#include <QPainterPath>
#include <QPersistentModelIndex>
#include <QProcess>
#include <QPoint>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QSslSocket>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTableWidget>
#include <QTabBar>
#include <QTableWidgetItem>
#include <QThread>
#include <QTextBrowser>
#include <QTextOption>
#include <QTimer>
#include <QToolButton>
#include <QToolButton>
#include <QToolTip>
#include <QUrl>
#include <QVBoxLayout>
#include <QVersionNumber>
#include <QUuid>
#include <qdatetime.h>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#pragma comment(lib, "Shell32.lib")
#endif

class RecentCopyPreview : public QFrame
{
public:
    explicit RecentCopyPreview(QWidget *parent)
        : QFrame(parent, Qt::ToolTip | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus)
    {
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_ShowWithoutActivating);
        Ui::RecentCopyPreview ui;
        ui.setupUi(this);
        m_title = ui.titleLabel;
        m_text = ui.textEdit;
        m_text->viewport()->setAutoFillBackground(false);
        m_text->setWordWrapMode(QTextOption::WrapAnywhere);
        m_showTimer.setSingleShot(true);
        m_showTimer.setInterval(100);
        connect(&m_showTimer, &QTimer::timeout, this, [this]() {
            if (!anchorContainsCursor()) {
                dismiss();
                return;
            }

            if (!positionNearAnchor(anchorRect())) {
                return;
            }
            updateContents();
            QToolTip::hideText();
            show();
        });

        m_hideTimer.setSingleShot(true);
        m_hideTimer.setInterval(200);
        connect(&m_hideTimer, &QTimer::timeout, this, [this]() {
            const QPoint cursor = QCursor::pos();
            if ((isVisible() && rect().contains(mapFromGlobal(cursor)))
                || anchorContainsCursor()) {
                return;
            }
            dismiss();
        });
        m_repositionTimer.setSingleShot(true);
        connect(&m_repositionTimer, &QTimer::timeout, this, [this]() {
            const QRect anchor = anchorRect();
            if (m_anchor == nullptr || !m_anchor->rect().intersects(anchor)) {
                dismiss();
                return;
            }
            if (!rect().contains(mapFromGlobal(QCursor::pos()))) {
                positionNearAnchor(anchor);
            }
        });
        parent->installEventFilter(this);
    }

    void watch(QProgressBar *bar, const QString &hostId)
    {
        bar->setProperty("copyPreviewHostId", hostId);
        bar->installEventFilter(this);
    }

    void watchDetails(QTableWidget *table)
    {
        m_table = table;
        table->viewport()->setMouseTracking(true);
        table->viewport()->installEventFilter(this);
        connect(table->verticalScrollBar(), &QScrollBar::valueChanged, this, [this]() { dismiss(); });
        connect(table->horizontalScrollBar(), &QScrollBar::valueChanged, this, [this]() { dismiss(); });
        connect(table->horizontalHeader(), &QHeaderView::sectionResized, this, &RecentCopyPreview::tableGeometryChanged);
        connect(table->verticalHeader(), &QHeaderView::sectionResized, this, &RecentCopyPreview::tableGeometryChanged);
    }

    void setRecentFiles(const QString &hostId, const QStringList &files, const QString &title)
    {
        m_files.insert(hostId, files);
        m_titles.insert(hostId, title);
        if (isVisible() && !m_detailsMode && m_hostId == hostId) {
            if (files.isEmpty()) {
                m_text->clear();
            }
            updateContents();
        }
    }

    void setDetails(const QString &hostId, const QString &text, bool remember)
    {
        if (remember) {
            m_details.insert(hostId, text);
        }
        if (isVisible() && m_detailsMode && m_hostId == hostId) {
            updateContents();
        }
    }

    void removeHost(const QString &hostId)
    {
        m_files.remove(hostId);
        m_titles.remove(hostId);
        m_details.remove(hostId);
    }

    void dismiss()
    {
        m_showTimer.stop();
        m_hideTimer.stop();
        m_repositionTimer.stop();
        hide();
        m_anchor.clear();
        m_hostId.clear();
        m_detailIndex = QPersistentModelIndex();
        m_detailsMode = false;
        m_text->clear();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        // 显式绘制半透明底板，避免透明顶层窗口仅显示文字。
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QColor(163, 171, 181));
        painter.setBrush(QColor(248, 250, 252, 245));
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 6, 6);
    }

    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (watched == parentWidget()) {
            if (event->type() == QEvent::Hide || event->type() == QEvent::WindowDeactivate
                || event->type() == QEvent::Move || event->type() == QEvent::Resize) {
                dismiss();
            }
        } else if (m_table != nullptr && watched == m_table->viewport()) {
            if (event->type() == QEvent::MouseMove || event->type() == QEvent::Enter
                || event->type() == QEvent::ToolTip) {
                const QModelIndex index = m_table->indexAt(m_table->viewport()->mapFromGlobal(QCursor::pos()));
                if (index.isValid() && index.column() == 6 && m_table->item(index.row(), 0) != nullptr) {
                    beginPreview(m_table->viewport(), m_table->item(index.row(), 0)->data(Qt::UserRole).toString(), index);
                    if (event->type() == QEvent::ToolTip) {
                        return true;
                    }
                } else if (m_detailsMode) {
                    m_showTimer.stop();
                    m_hideTimer.start();
                }
            } else if (event->type() == QEvent::Leave && m_detailsMode) {
                m_showTimer.stop();
                m_hideTimer.start();
            } else if (event->type() == QEvent::Hide) {
                dismiss();
            } else if (event->type() == QEvent::Resize) {
                tableGeometryChanged();
            }
        } else if (auto *bar = qobject_cast<QProgressBar *>(watched)) {
            if (event->type() == QEvent::Enter) {
                beginPreview(bar, bar->property("copyPreviewHostId").toString());
            } else if (event->type() == QEvent::Leave && m_anchor == bar) {
                m_showTimer.stop();
                m_hideTimer.start();
            }
        }
        return QFrame::eventFilter(watched, event);
    }

    bool event(QEvent *event) override
    {
        if (event->type() == QEvent::Enter) {
            m_hideTimer.stop();
        } else if (event->type() == QEvent::Leave) {
            m_hideTimer.start();
        }
        return QFrame::event(event);
    }

private:
    void tableGeometryChanged()
    {
        if (!m_detailsMode) {
            dismiss();
        } else if (isVisible()) {
            m_repositionTimer.start(0);
        }
    }

    bool positionNearAnchor(const QRect &anchor)
    {
        QScreen *screen = QGuiApplication::screenAt(QCursor::pos());
        if (screen == nullptr) {
            screen = QGuiApplication::primaryScreen();
        }
        if (screen == nullptr) {
            return false;
        }

        const QRect area = screen->availableGeometry();
        resize(qMin(520, area.width()), qMin(300, area.height()));
        // 紧贴悬停区域，避免移入浮窗时穿过下一行并切换到其他主机。
        QPoint position = m_anchor->mapToGlobal(QPoint(anchor.left(), anchor.bottom() + 1));
        if (position.y() + height() > area.bottom() + 1) {
            position.setY(m_anchor->mapToGlobal(anchor.topLeft()).y() - height());
        }
        position.setX(qBound(area.left(), position.x(), area.right() - width() + 1));
        position.setY(qBound(area.top(), position.y(), area.bottom() - height() + 1));
        move(position);
        return true;
    }

    void beginPreview(QWidget *anchor, const QString &hostId, const QModelIndex &detailIndex = QModelIndex())
    {
        m_hideTimer.stop();
        if (m_anchor != anchor || m_hostId != hostId || m_detailIndex != detailIndex) {
            m_showTimer.stop();
            m_repositionTimer.stop();
            hide();
            m_text->clear();
            m_anchor = anchor;
            m_hostId = hostId;
            m_detailIndex = detailIndex;
            m_detailsMode = detailIndex.isValid();
        }
        if (!isVisible() && !m_showTimer.isActive()) {
            m_showTimer.start();
        }
    }

    QRect anchorRect() const
    {
        if (m_anchor == nullptr) {
            return QRect();
        }
        return m_detailsMode
            ? (m_table != nullptr && m_detailIndex.isValid() ? m_table->visualRect(m_detailIndex) : QRect())
            : m_anchor->rect();
    }

    bool anchorContainsCursor() const
    {
        if (m_anchor == nullptr || !m_anchor->isVisible() || !m_anchor->isEnabled()) {
            return false;
        }
        const QPoint position = m_anchor->mapFromGlobal(QCursor::pos());
        if (!anchorRect().contains(position)) {
            return false;
        }
        return !m_detailsMode || (m_table != nullptr && m_table->indexAt(position) == m_detailIndex);
    }

    void updateContents()
    {
        if (m_anchor == nullptr) {
            return;
        }
        QString text;
        if (m_detailsMode) {
            m_title->setText("同步详情");
            const QTableWidgetItem *item = m_table != nullptr && m_detailIndex.isValid()
                ? m_table->item(m_detailIndex.row(), 6) : nullptr;
            text = m_details.value(m_hostId, item != nullptr ? item->toolTip() : QString());
        } else {
            const QStringList files = m_files.value(m_hostId);
            m_title->setText(m_titles.value(m_hostId, "本轮拷贝预览"));
            text = files.isEmpty()
                ? (m_titles.contains(m_hostId) ? QString("本轮未产生文件处理记录") : QString("暂无文件记录"))
                : files.join("\n\n");
        }
        if (m_text->toPlainText() == text) {
            return;
        }
        // 阅读旧记录时保持滚动位置，避免批量更新把视图跳回顶部。
        const int scroll = m_text->verticalScrollBar()->value();
        m_text->setPlainText(text);
        m_text->verticalScrollBar()->setValue(scroll);
    }

    QLabel *m_title = nullptr;
    QPlainTextEdit *m_text = nullptr;
    QPointer<QWidget> m_anchor;
    QPointer<QTableWidget> m_table;
    QPersistentModelIndex m_detailIndex;
    QString m_hostId;
    bool m_detailsMode = false;
    QHash<QString, QStringList> m_files;
    QHash<QString, QString> m_titles;
    QHash<QString, QString> m_details;
    QTimer m_showTimer;
    QTimer m_hideTimer;
    QTimer m_repositionTimer;
};

namespace
{
class LinkSpeedDelegate final : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

protected:
    void initStyleOption(QStyleOptionViewItem *option, const QModelIndex &index) const override
    {
        QStyledItemDelegate::initStyleOption(option, index);
        // 选中行使用 HighlightedText，沿用速率前景色并保留表格原有高亮背景。
        option->palette.setBrush(QPalette::HighlightedText, option->palette.brush(QPalette::Text));
        option->font.setWeight(QFont::DemiBold);
        option->fontMetrics = QFontMetrics(option->font);
    }
};

class CheckableItemDelegate final : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    bool editorEvent(QEvent *event, QAbstractItemModel *model,
                     const QStyleOptionViewItem &option, const QModelIndex &index) override
    {
        const auto flags = index.flags();
        if (event->type() != QEvent::MouseButtonRelease
            || !flags.testFlag(Qt::ItemIsUserCheckable) || !flags.testFlag(Qt::ItemIsEnabled)
            || !option.state.testFlag(QStyle::State_Enabled)) {
            return QStyledItemDelegate::editorEvent(event, model, option, index);
        }

        const auto *mouse = static_cast<QMouseEvent *>(event);
        const QVariant value = index.data(Qt::CheckStateRole);
        if (mouse->button() != Qt::LeftButton || !option.rect.contains(mouse->pos()) || !value.isValid()) {
            return QStyledItemDelegate::editorEvent(event, model, option, index);
        }

        const auto currentState = static_cast<Qt::CheckState>(value.toInt());
        const auto nextState = flags.testFlag(Qt::ItemIsUserTristate)
            ? static_cast<Qt::CheckState>((currentState + 1) % 3)
            : (currentState == Qt::Checked ? Qt::Unchecked : Qt::Checked);
        return model->setData(index, nextState, Qt::CheckStateRole);
    }
};

class SyncTabCountBadge final : public QLabel
{
public:
    SyncTabCountBadge(const QString &text, QTabBar *bar, int tab)
        : QLabel(text, bar), m_tab(tab)
    {
    }

protected:
    bool event(QEvent *event) override
    {
        const bool handled = QLabel::event(event);
        const auto type = event->type();
        if (!m_repositioning && (type == QEvent::Move || type == QEvent::Resize || type == QEvent::Show)) {
            m_repositioning = true;
            // 内置页签按钮占位正常参与布局，等 Qt 布局完成后再将泡泡对齐到角落。
            QTimer::singleShot(0, this, [this]() {
                auto *bar = static_cast<QTabBar *>(parentWidget());
                if (bar->tabButton(m_tab, QTabBar::RightSide) == this) {
                    const QRect tab = bar->tabRect(m_tab);
                    constexpr int inset = 3;
                    constexpr int tabGap = 3;
                    move(tab.right() + 1 - width() - inset - tabGap, tab.top() + inset);
                }
                m_repositioning = false;
            });
        }
        return handled;
    }

private:
    const int m_tab;
    bool m_repositioning = false;
};

struct SyncRoundFeedback
{
    int running = 0;
    bool deferred = false;
    QStringList copied;
    QStringList failures;
    int upToDate = 0;

    void showResult(SyncCompletionToast &toast, bool feedback) const
    {
        if (copied.isEmpty() && !feedback) return;
        if (!failures.isEmpty()) {
            const QString title = copied.isEmpty() ? QStringLiteral("同步未全部完成")
                : QStringLiteral("%1 台同步完成，%2 台未完成").arg(copied.size()).arg(failures.size());
            toast.present(title, failures.join(QStringLiteral("、")), SyncCompletionToast::Warning);
        } else if (!copied.isEmpty()) {
            const QString title = copied.size() == 1 ? QStringLiteral("同步完成")
                : QStringLiteral("%1 台主机同步完成").arg(copied.size());
            toast.present(title, copied.join(QStringLiteral("、")), SyncCompletionToast::Success);
        } else if (upToDate > 0) {
            toast.present(QStringLiteral("文件已是最新，无需同步"), {}, SyncCompletionToast::Information);
        }
    }
};

QString normalizePathForUi(const QString &value)
{
    return QDir::toNativeSeparators(QDir::cleanPath(QDir::fromNativeSeparators(value.trimmed())));
}

bool removeMatchingReleaseDirs(QStringList &history, const QString &normalized)
{
    const auto firstRemoved = std::remove_if(history.begin(), history.end(), [&](const QString &item) {
        return normalizePathForUi(item).compare(normalized, Qt::CaseInsensitive) == 0;
    });
    if (firstRemoved == history.end()) return false;
    history.erase(firstRemoved, history.end());
    return true;
}

QString defaultHostNameFromPath(const QString &path)
{
    const QString native = QDir::toNativeSeparators(path);
    if (!native.startsWith("\\\\")) {
        return QFileInfo(native).fileName();
    }

    const QStringList parts = native.mid(2).split('\\', QString::SkipEmptyParts);
    return parts.isEmpty() ? path : parts.first();
}

QString hostNameFromSharePath(const QString &path)
{
    const QString native = QDir::toNativeSeparators(path.trimmed());
    if (native.startsWith("\\\\")) {
        const QStringList parts = native.mid(2).split('\\', QString::SkipEmptyParts);
        if (!parts.isEmpty()) {
            return parts.first();
        }
    }

    return defaultHostNameFromPath(path);
}

QString hostDisplayText(const HostEntry &host)
{
    if (!host.name.trimmed().isEmpty()) {
        return host.name.trimmed();
    }

    return defaultHostNameFromPath(host.sharePath);
}

QString sharePathTooltip(const QString &sharePath)
{
    return QString("Ctrl+点击打开共享目录；双击复制主机名\n%1").arg(sharePath);
}

static const int kMaxReleaseDirHistory = 20;
static const int kUpdateCheckIntervalMs = 2 * 60 * 60 * 1000;
static const char *kUpdateApiUrl = "https://api.github.com/repos/UUxxXxxUU/SyncTool/contents/update.json?ref=master";
static const char *kUpdateInfoUrl = "https://raw.githubusercontent.com/UUxxXxxUU/SyncTool/master/update.json";
static const char *kReleaseListUrl = "https://github.com/UUxxXxxUU/SyncTool/releases";
static const char *kReleaseTagUrl = "https://github.com/UUxxXxxUU/SyncTool/releases/tag/v%1";
static const char *kInstallerUrl = "https://github.com/UUxxXxxUU/SyncTool/releases/download/v%1/RemoteReleaseSync-%1-windows-x64-setup.exe";
static const char *kRcloneComponentUrl = "https://github.com/UUxxXxxUU/SyncTool/releases/download/components-rclone-v1.76.0/rclone-1.76.0-windows-x64.zip";
static const char *kRcloneComponentSha256 = "193059fb53b628a303f81c89c5d361c037395fc3d8062007408044656466d2f7";
static const qint64 kMaxRcloneArchiveBytes = 128LL * 1024 * 1024;
static const int kInstallerStallTimeoutMs = 60000;
static const qint64 kMaxInstallerBytes = 512LL * 1024 * 1024;
static const int kInstallDialogResult = 2;
#ifdef Q_OS_WIN
static const char *kAutoStartRunKey = "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const char *kAutoStartValueName = "RemoteReleaseSync";
#endif

QString startupCommand()
{
#ifdef Q_OS_WIN
    return QString("\"%1\" --startup").arg(QDir::toNativeSeparators(QCoreApplication::applicationFilePath()));
#else
    return QString();
#endif
}

QString updateDownloadDir()
{
    return QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation)).filePath("RemoteReleaseSync-update");
}

bool isDirectoryWritable(const QString &dirPath)
{
    QFile probe(QDir(dirPath).filePath(QString(".write-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))));
    if (!probe.open(QIODevice::WriteOnly)) {
        return false;
    }
    probe.close();
    probe.remove();
    return true;
}

QUrl optionalHttpsUrl(const QJsonObject &info, const QString &key, const QUrl &fallback)
{
    if (!info.value(key).isString()) {
        return fallback;
    }
    const QUrl url(info.value(key).toString().trimmed(), QUrl::StrictMode);
    return url.isValid() && url.scheme() == "https" && !url.host().isEmpty() ? url : fallback;
}

QNetworkRequest makeDownloadRequest(const QUrl &url)
{
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    request.setRawHeader("User-Agent", "RemoteReleaseSync");
    return request;
}

QString describeDownloadError(QNetworkReply *reply)
{
    if (reply->property("timedOut").toBool()) {
        return QString("下载超时，请检查网络后重试。");
    }
    if (reply->property("tooLarge").toBool()) {
        return QString("安装包大小异常，已停止下载。");
    }
    if (reply->property("writeFailed").toBool()) {
        return QString("写入临时文件失败，请检查磁盘空间。");
    }
    const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (statusCode == 404) {
        return QString("安装包尚未发布或已被移除（HTTP 404），可前往发布页手动下载。");
    }
    if (statusCode > 0 && statusCode != 200) {
        return QString("下载服务器返回 HTTP %1。").arg(statusCode);
    }
    return QString("下载失败，请检查网络后重试。\n%1").arg(reply->errorString());
}

}

namespace
{
constexpr int kLinkColumn = 8;
constexpr int kDumpColumn = kLinkColumn + 1;
constexpr int kHostTableColumnCount = kDumpColumn + 1;
constexpr int kHostTableMinColumnWidth = 36;

QString typeDisplayText(const QString &type)
{
    return type == QLatin1String("*") ? QStringLiteral("*（全部文件）") : type;
}

QString typeKeyForItem(const QListWidgetItem *item)
{
    if (item == nullptr) return QString();
    const QString stored = item->data(Qt::UserRole).toString().trimmed().toLower();
    if (!stored.isEmpty()) return stored;
    const QString text = item->text().trimmed().toLower();
    if (SyncPlan::isAllTypesToken(text) || text.startsWith(QStringLiteral("*（"))) {
        return QStringLiteral("*");
    }
    QString normalized = text;
    if (normalized.startsWith(QLatin1String("*."))) normalized.remove(0, 2);
    while (normalized.startsWith(QLatin1Char('.'))) normalized.remove(0, 1);
    return normalized;
}

QString defaultReleaseProfileName(const QString &releaseDir, int index)
{
    const QString cleaned = QDir::cleanPath(QDir::fromNativeSeparators(releaseDir.trimmed()));
    if (!cleaned.isEmpty()) {
        const QFileInfo info(cleaned);
        const QString base = info.fileName();
        const QString parent = QFileInfo(info.path()).fileName();
        if (!base.isEmpty() && !parent.isEmpty() && parent != base) {
            return QStringLiteral("%1/%2").arg(parent, base);
        }
        if (!base.isEmpty()) return base;
    }
    return index == 0 ? QStringLiteral("默认方案") : QStringLiteral("方案 %1").arg(index + 1);
}
}

MainWindow::MainWindow(QWidget *parent, const QString &configPath, bool manageSystemStartup)
    : RoundedMainWindow(parent)
    , m_ui(new Ui::MainWindow)
    , m_configPath(configPath.isEmpty() ? ConfigManager::defaultConfigPath() : configPath)
    , m_manageSystemStartup(manageSystemStartup)
{
    m_uptime.start();
    setupUi();
    m_syncCompletionToast = std::make_unique<SyncCompletionToast>(this);
    m_copyPreview = new RecentCopyPreview(this);
    m_copyPreview->watchDetails(m_hostTable);
    m_dumps = new Dumps::Monitor(this);
    m_dumps->updated = [this](const HostEntry &host, const Dumps::Result &res) {
        const int row = hostRowForId(host.id);
        if (!m_isClosing && row >= 0) updateDumpBadge(row);
        if (!m_isClosing && !res.files.isEmpty()) {
            const QString newest = res.files.first().path;
            const QString prev = m_lastNotifiedDumpByHost.value(host.id);
            m_lastNotifiedDumpByHost.insert(host.id, newest);
            if (!prev.isEmpty() && prev != newest && m_memMonitorDialog) {
                m_memMonitorDialog->recordExternalMarker(
                    host.id,
                    hostNameFromSharePath(host.sharePath),
                    QStringLiteral("Dump"),
                    QStringLiteral("检测到新 Dump：%1").arg(QFileInfo(newest).fileName()));
            }
        }
    };
    loadConfiguration();
    m_shortcuts = std::make_unique<ShortcutManager>(this);
    m_shortcuts->add({"manualSync", QStringLiteral("手动同步"), [this]() { m_ui->syncButton->click(); }, QStringLiteral("同步")});
    m_shortcuts->add({"stopSync", QStringLiteral("停止所有同步"), [this]() { m_ui->stopButton->click(); }, QStringLiteral("同步")});
    applyShortcuts();

    m_updateCheckTimer = new QTimer(this);
    m_updateCheckTimer->setTimerType(Qt::PreciseTimer);
    connect(m_updateCheckTimer, &QTimer::timeout, this, [this]() {
        startUpdateCheck(false);
    });
    m_updateCheckTimer->start(kUpdateCheckIntervalMs);
    if (m_config.checkUpdatesOnStartup) {
        QTimer::singleShot(3000, this, [this]() {
            startUpdateCheck(false);
        });
    }

    m_pollTimer = new QTimer(this);
    m_pollTimer->setObjectName("pollTimer");
    connect(m_pollTimer, &QTimer::timeout, this, &MainWindow::pollForChanges);
    updateTimerInterval();
    m_pollTimer->start();

    auto *lastSyncTimer = new QTimer(this);
    connect(lastSyncTimer, &QTimer::timeout, this, &MainWindow::refreshLastSyncTimes);
    connect(lastSyncTimer, &QTimer::timeout, this, [this] { expireElapsedHostModes(); });
    connect(lastSyncTimer, &QTimer::timeout, this, &MainWindow::updateUptime);
    lastSyncTimer->start(1000);
    updateUptime();
    Diagnostics::maintain(m_config.logRetentionDays);
    auto *retentionTimer = new QTimer(this);
    connect(retentionTimer, &QTimer::timeout, this, [this]() { Diagnostics::maintain(m_config.logRetentionDays); });
    retentionTimer->start(60 * 60 * 1000);

    statusBar()->showMessage(QString("配置文件：%1").arg(QDir::toNativeSeparators(m_configPath)), 5000);
    QTimer::singleShot(300, this, [this]() {
        if (m_startupCheckPending && !m_backgroundTasksPaused) {
            startOperations(m_config.autoSync);
        }
    });

    // ===== 系统托盘 =====
    m_trayIcon = new QSystemTrayIcon(this);
    m_trayIcon->setIcon(QApplication::windowIcon());
    m_trayIcon->setToolTip("远程 Release 同步工具");

    m_trayMenu = new QMenu(this);
    m_showAction = m_trayMenu->addAction("显示主界面");
    connect(m_showAction, &QAction::triggered, this, [this]() {
        showNormal();
        activateWindow();
        raise();
    });
    m_trayMenu->addSeparator();
    m_exitAction = m_trayMenu->addAction("退出");
    connect(m_exitAction, &QAction::triggered, this, &MainWindow::realExit);

    m_trayIcon->setContextMenu(m_trayMenu);
    connect(m_feedback, &FeedbackDialog::deskNotice, this, [this](const QString &id) {
        m_trayIcon->setProperty("deskReport", id);
        m_trayIcon->showMessage("反馈管理中心", QString("工单 %1 有新的用户消息").arg(id), QSystemTrayIcon::Information, 10000);
        QTimer::singleShot(15000, this, [this, id] {
            if (m_trayIcon->property("deskReport").toString() == id) m_trayIcon->setProperty("deskReport", QVariant());
        });
    });
    connect(m_trayIcon, &QSystemTrayIcon::messageClicked, this, [this] {
        const auto id = m_trayIcon->property("deskReport").toString();
        if (!id.isEmpty()) m_feedback->openDesk(id);
    });
    connect(m_trayIcon, &QSystemTrayIcon::activated, this, &MainWindow::trayIconActivated);

    m_trayIcon->show();

    m_copyActivity.setWindow(this);
    m_copyActivity.setTrayIcon(m_trayIcon);
    m_copyActivity.setBaseIcon(QApplication::windowIcon());
    updateSyncProgressIndicators();

    if (QCoreApplication::arguments().contains("--updated")) {
        m_trayIcon->showMessage("远程 Release 同步工具",
                                QString("已更新到 v%1。").arg(QCoreApplication::applicationVersion()),
                                QSystemTrayIcon::Information,
                                5000);
    }
    // 安装程序重启本程序后会自行退出，稍后再清理上次下载的安装包。
    QTimer::singleShot(60000, this, [this]() {
        if (m_installerReply == nullptr && m_readyInstallerPath.isEmpty()) {
            QDir(updateDownloadDir()).removeRecursively();
        }
    });
    Diagnostics::watch(this);
    QJsonArray hostDetails;
    for (const auto &host : m_config.hosts) hostDetails.append(QJsonObject{{"host", host.id}, {"name", host.name},
        {"share", host.sharePath}, {"user", host.username}, {"credential_configured", !host.password.isEmpty()}, {"enabled", host.enabled}});
    Diagnostics::event("config.loaded", {{"path", m_configPath}, {"release", m_config.releaseDir},
        {"hosts", hostDetails}, {"auto_sync", m_config.autoSync}, {"interval", m_config.scanIntervalSeconds},
        {"rules", m_config.syncRules.size()}, {"exclusions", QJsonArray::fromStringList(m_config.excludedFilePatterns)}});
}

MainWindow::~MainWindow()
{
    m_isClosing = true;
    m_copyActivity.stop();
    m_shortcuts.reset();
    m_syncCompletionToast->dismiss();
    stopUpdateChecks();
    requestWorkersToStop();

    for (auto it = m_runningThreads.constBegin(); it != m_runningThreads.constEnd(); ++it) {
        QThread *thread = it.value();
        if (thread != nullptr && thread->isRunning()) {
            thread->quit();
            thread->wait();
        }
    }
    SyncWorker::releaseShareConnections();
    // QWidget 析构隐藏窗口时仍会发送焦点/选择信号；先断开，避免访问已析构的配置和 Ui 成员。
    for (QObject *child : findChildren<QObject *>()) {
        QObject::disconnect(child, nullptr, this, nullptr);
    }
}

bool MainWindow::event(QEvent *event)
{
    const bool handled = RoundedMainWindow::event(event);
    if (event->type() == QEvent::WindowDeactivate || event->type() == QEvent::Hide) {
        if (m_hostPasswordEdit) setPasswordVisible(false);
    }
    if (event->type() == QEvent::Show || event->type() == QEvent::Hide
        || event->type() == QEvent::WindowStateChange) {
        updateUpdateIndicators();
    }
    if (event->type() == QEvent::Show || event->type() == QEvent::Resize
        || event->type() == QEvent::WindowStateChange) {
        positionFeedbackUnreadBadge();
    }
    if ((event->type() == QEvent::Hide || (event->type() == QEvent::WindowStateChange && isMinimized()))
        && m_resourceUsageDialog) {
        m_resourceUsageDialog->close();
    }
#ifdef Q_OS_WIN
    if (event->type() == QEvent::WinIdChange) {
        m_copyActivity.resetTaskbarInterface();
    }
    if (event->type() == QEvent::Show || event->type() == QEvent::WinIdChange) {
        QTimer::singleShot(0, &m_copyActivity, [this]() { m_copyActivity.refreshTaskbarProgress(true); });
    }
#endif
    if (event->type() == QEvent::Show && !isMinimized() && !m_isClosing && !m_featureGuideCheckedOnShow) {
        m_featureGuideCheckedOnShow = true;
        QTimer::singleShot(0, this, &MainWindow::maybeShowFeatureGuide);
    }
    return handled;
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_ui->menubar
        && (event->type() == QEvent::Resize || event->type() == QEvent::LayoutRequest
            || event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange
            || event->type() == QEvent::Show)) {
        positionFeedbackUnreadBadge();
    }
    if (watched == m_ui->showPasswordButton
        && (event->type() == QEvent::Leave || event->type() == QEvent::FocusOut
            || event->type() == QEvent::UngrabMouse || event->type() == QEvent::Hide
            || event->type() == QEvent::MouseButtonRelease)) {
        setPasswordVisible(false);
    }
    if (m_releaseDirEdit) {
        if (watched == m_releaseDirEdit->lineEdit() && event->type() == QEvent::MouseButtonPress) {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() == Qt::LeftButton && mouse->modifiers() == Qt::ControlModifier) {
                const QString path = normalizePathForUi(m_releaseDirEdit->currentText());
                const QFileInfo directory(path);
                if (path.isEmpty() || !directory.isDir()) {
                    statusBar()->showMessage(QStringLiteral("请输入有效的 Release 目录。"), 5000);
                } else if (!QDesktopServices::openUrl(QUrl::fromLocalFile(directory.absoluteFilePath()))) {
                    statusBar()->showMessage(QStringLiteral("无法打开 Release 目录：%1").arg(path), 5000);
                }
                return true;
            }
        }
        auto *history = m_releaseDirEdit->view();
        if (watched == history && event->type() == QEvent::KeyPress) {
            const auto *key = static_cast<QKeyEvent *>(event);
            const QModelIndex index = history->currentIndex();
            if (key->key() == Qt::Key_Delete && key->modifiers() == Qt::NoModifier && index.isValid()) {
                if (!hasActiveCopyWorkers()) removeReleaseDirHistory(index.data().toString());
                return true;
            }
        }
        if (watched == history->viewport()
            && (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonRelease)) {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() == Qt::RightButton) {
                // 拦截右键事件，以免误选条目并切换同步目录。
                if (event->type() == QEvent::MouseButtonRelease && !hasActiveCopyWorkers()) {
                    const QModelIndex index = history->indexAt(mouse->pos());
                    if (index.isValid()) {
                        const QString path = index.data().toString();
                        QMenu menu(this);
                        QAction *remove = menu.addAction("移除这条历史记录");
                        if (menu.exec(mouse->globalPos()) == remove) removeReleaseDirHistory(path);
                    }
                }
                return true;
            }
        }
    }
    return RoundedMainWindow::eventFilter(watched, event);
}

#ifdef Q_OS_WIN
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
bool MainWindow::nativeEvent(const QByteArray &eventType, void *message, qintptr *result)
#else
bool MainWindow::nativeEvent(const QByteArray &eventType, void *message, long *result)
#endif
{
    if (eventType == "windows_generic_MSG" && message != nullptr) {
        static const UINT taskbarButtonCreated = RegisterWindowMessageW(L"TaskbarButtonCreated");
        const auto *windowMessage = static_cast<const MSG *>(message);
        if (taskbarButtonCreated != 0 && windowMessage->message == taskbarButtonCreated) {
            // The taskbar button can be recreated when the window returns from the tray.
            m_copyActivity.resetTaskbarInterface();
            QTimer::singleShot(0, &m_copyActivity, [this]() { m_copyActivity.refreshTaskbarProgress(true); });
        }
    }
    return RoundedMainWindow::nativeEvent(eventType, message, result);
}
#endif

void MainWindow::closeEvent(QCloseEvent *event)
{
    if ((QApplication::keyboardModifiers() & Qt::ControlModifier) != 0) {
        event->ignore();
        realExit();
        return;
    }

    // 点击关闭按钮默认为隐藏到托盘
    hide();
    m_trayIcon->showMessage("远程 Release 同步工具",
                             "程序已最小化到系统托盘，右键点击图标可退出。",
                             QSystemTrayIcon::Information,
                             3000);
    event->ignore();
}

void MainWindow::trayIconActivated(QSystemTrayIcon::ActivationReason reason)
{
    if (reason == QSystemTrayIcon::DoubleClick) {
        showNormal();
        activateWindow();
        raise();
    }
}

void MainWindow::realExit()
{
    if (m_exitFinished) {
        return;
    }
    if (m_remoteDebugger && m_remoteDebugger->isDeploying()) {
        m_remoteDebugger->show();
        m_remoteDebugger->raise();
        RoundedMessageBox::warning(this, "远程操作进行中", "请等待远程安装或自启设置返回结果后再退出。");
        return;
    }

    m_isClosing = true;
    if (m_memMonitorDialog && m_memMonitorDialog->isMonitoringActive()) {
        m_memMonitorDialog->stopActiveMonitoring(QStringLiteral("主程序退出自动停止并归档"));
    }
    if (m_resourceUsageDialog)
        m_resourceUsageDialog->close();
    m_syncCompletionToast->dismiss();
    stopUpdateChecks();
    setEnabled(false);

    // 停止定时器，防止关闭过程中触发新的检查
    if (m_pollTimer != nullptr) {
        m_pollTimer->stop();
    }

    m_pendingSyncAfterCurrentRun = false;
    m_pendingSyncStatusMessage.clear();

    if (m_exitAction != nullptr) {
        m_exitAction->setEnabled(false);
    }
    if (m_showAction != nullptr) {
        m_showAction->setEnabled(false);
    }

    // 取消所有进行中的工作线程，等线程自然结束后再退出
    if (hasRunningWorkers()) {
        statusBar()->showMessage("正在停止后台任务...");
        if (m_trayIcon != nullptr) {
            m_trayIcon->showMessage("远程 Release 同步工具",
                                    "正在停止后台任务，完成后会自动退出。",
                                    QSystemTrayIcon::Information,
                                    3000);
        }

        requestWorkersToStop();
        return;
    }

    finishExit();
}

void MainWindow::requestWorkerToStop(const QString &hostId)
{
    const auto cancelled = m_cancellationFlags.value(hostId);
    if (!cancelled) {
        return;
    }

    // 取消标记独立于工作对象存活，避免线程结束时跨线程访问已销毁的对象。
    if (const auto cancelCtx = m_cancelContexts.value(hostId)) {
        cancelCtx->requestCancel();
    } else {
        cancelled->store(true);
    }
    if (const auto worker = m_runningWorkers.value(hostId)) {
        QMetaObject::invokeMethod(worker.data(), "cancel", Qt::QueuedConnection);
    }
    m_stoppingHostIds.insert(hostId);
    if (m_hostsCopying.contains(hostId)) {
        updateCopyActivityForHostState(hostId, SyncWorker::Stopping);
    }
    HostRuntimeState &runtime = m_hostRuntimeStates[hostId];
    runtime.hasState = true;
    runtime.state = SyncWorker::Stopping;
    runtime.mismatchPercent = 0;
    runtime.statusText = QStringLiteral("正在停止");
    runtime.detail = QStringLiteral("正在等待后台任务停止...");
    runtime.detailTooltip = runtime.detail;
    const int row = hostRowForId(hostId);
    if (row >= 0) {
        const RowWidgets widgets = m_rowWidgets.value(hostId);
        const int progress = widgets.progressBar != nullptr ? widgets.progressBar->value() : runtime.progressPercent;
        runtime.progressPercent = progress;
        updateHostRow(row, SyncWorker::Stopping, 0, runtime.statusText, runtime.detail, QString(), progress);
    }
    updateSyncLockState();
}

void MainWindow::requestWorkersToStop()
{
    for (auto it = m_runningThreads.constBegin(); it != m_runningThreads.constEnd(); ++it) {
        requestWorkerToStop(it.key());
    }
}

void MainWindow::finishExit()
{
    if (m_exitFinished) {
        return;
    }

    m_exitFinished = true;

    m_hostsCopying.clear();
    updateSyncProgressIndicators();
    m_copyActivity.stop();

    // 保存配置
    saveConfiguration();

    // 隐藏托盘图标
    if (m_trayIcon != nullptr) {
        m_trayIcon->hide();
    }

    // 真正退出
    QApplication::quit();
}

namespace {
const QStringList hostModes{"停用", "单次", "今天", "七天", "每天", "自定义天数…", "指定时间…"};

QString modeTip(const HostEntry &host)
{
    if (!host.enabled) return "停用，不参与同步";
    if (host.syncMode == HostSyncMode::Once) return "完成一轮同步后停用，仅刷新状态不消耗次数";
    if (!host.syncExpireUtc.isValid()) return "每天持续参与同步";
    const qint64 minutes = qMax<qint64>(0, QDateTime::currentDateTimeUtc().secsTo(host.syncExpireUtc) + 59) / 60;
    return QString("到期时间：%1，剩余约 %2 小时 %3 分钟")
        .arg(host.syncExpireUtc.toLocalTime().toString("yyyy-MM-dd HH:mm:ss")).arg(minutes / 60).arg(minutes % 60);
}

void paintHostMode(QTableWidgetItem *item, const HostEntry &host)
{
    if (!item) return;
    const HostSyncMode mode = host.enabled ? host.syncMode : HostSyncMode::Disabled;
    item->setText(mode == HostSyncMode::CustomDays ? QString("%1 天").arg(host.customSyncDays)
        : mode == HostSyncMode::UntilTime ? QString("定时") : hostModes.value(int(mode)));
    item->setTextAlignment(Qt::AlignCenter);
    item->setToolTip(modeTip(host));
    const auto palette = QApplication::palette();
    item->setForeground(palette.brush(host.enabled ? QPalette::Active : QPalette::Disabled,
                                     host.enabled ? QPalette::Link : QPalette::Text));
}

bool chooseHostMode(QWidget *parent, HostSyncMode mode, HostEntry &choice)
{
    const auto now = QDateTime::currentDateTime();
    QDateTime until;
    int days = 0;
    if (mode == HostSyncMode::Today) until = QDateTime(now.date().addDays(1), QTime(0, 0));
    if (mode == HostSyncMode::SevenDays) until = now.addDays(7);
    if (mode == HostSyncMode::CustomDays || mode == HostSyncMode::UntilTime) {
        RoundedDialog dialog(parent);
        dialog.setWindowTitle(mode == HostSyncMode::CustomDays ? "参与同步的天数" : "到期时间（本地时间）");
        dialog.setMinimumWidth(300);
        auto *layout = new QVBoxLayout(&dialog);
        QSpinBox *count = nullptr;
        QDateTimeEdit *end = nullptr;
        if (mode == HostSyncMode::CustomDays) {
            count = new QSpinBox(&dialog);
            count->setRange(1, 365);
            count->setValue(choice.customSyncDays > 0 ? choice.customSyncDays : 7);
            count->setSuffix(" 天");
            layout->addWidget(count);
        } else {
            end = new QDateTimeEdit(choice.syncExpireUtc > now ? choice.syncExpireUtc.toLocalTime() : now.addDays(1), &dialog);
            end->setDisplayFormat("yyyy-MM-dd HH:mm:ss");
            layout->addWidget(end);
        }
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
        buttons->button(QDialogButtonBox::Ok)->setText("确定");
        buttons->button(QDialogButtonBox::Cancel)->setText("取消");
        layout->addWidget(buttons);
        QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
            if (end && end->dateTime() <= QDateTime::currentDateTime()) {
                RoundedMessageBox::warning(&dialog, "到期时间", "请选择晚于当前时间的日期和时间。");
                return;
            }
            dialog.accept();
        });
        QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        if (dialog.exec() != QDialog::Accepted) return false;
        days = count ? count->value() : 0;
        until = end ? end->dateTime() : QDateTime::currentDateTime().addDays(days);
    }
    choice.setSyncMode(mode, until, days);
    return true;
}
}

void MainWindow::setupUi()
{
    m_ui->setupUi(this);
    QString title = QString("远程 Release 同步工具 v%1").arg(QCoreApplication::applicationVersion());
    const QString hostName = QSysInfo::machineHostName();
    if (!hostName.isEmpty()) {
        title += QStringLiteral(" · 本机：%1").arg(hostName);
    }
    setWindowTitle(title);
    setFocusProxy(m_ui->syncTabs);
    if (QScreen *screen = QGuiApplication::primaryScreen()) {
        resize(QSize(1280, 860).boundedTo(screen->availableGeometry().size() - QSize(40, 60)));
    }

    m_ui->exclusionsEdit->setFixedHeight(m_ui->exclusionsEdit->fontMetrics().lineSpacing() * 4 + 16);
    m_ui->rulePreview->setFixedHeight(m_ui->rulePreview->fontMetrics().lineSpacing() * 2 + 20);
    m_ui->typeList->setMaximumHeight(m_ui->typeList->fontMetrics().lineSpacing() * 7 + 12);
    m_ui->localLayout->addStretch();
    m_ui->settingsLayout->addStretch();
    m_ui->localGroup->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_ui->hostEditorGroup->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_ui->syncTabs->setFixedHeight(m_ui->syncTabs->minimumSizeHint().height());

    // The scroll area can change its content size without moving the host list.
    auto *splitter = new QSplitter(Qt::Vertical, m_ui->centralWidget);
    splitter->setObjectName("workspaceSplitter");
    splitter->setChildrenCollapsible(false);
    splitter->setHandleWidth(8);
    m_ui->rootLayout->removeWidget(m_ui->settingsScroll);
    m_ui->rootLayout->removeWidget(m_ui->tableGroup);
    splitter->addWidget(m_ui->settingsScroll);
    splitter->addWidget(m_ui->tableGroup);
    m_ui->rootLayout->addWidget(splitter);
    splitter->setStretchFactor(1, 1);
    splitter->handle(1)->setToolTip("拖动调整设置区与主机列表的高度");
    m_releaseDirEdit = m_ui->releaseDirEdit;
    m_typeList = m_ui->typeList;
    m_newTypeEdit = m_ui->newTypeEdit;
    auto *modes = m_ui->hostSyncModeCombo;
    modes->addItems(hostModes);
    displayEditorMode(HostEntry{});
    connect(modes, QOverload<int>::of(&QComboBox::activated), this, [this](int index) {
        if (index < 0 || index >= hostModes.size()) return;
        HostEntry choice = m_editorMode;
        if (chooseHostMode(this, static_cast<HostSyncMode>(index), choice)) displayEditorMode(choice);
        else displayEditorMode(m_editorMode);
    });
    m_hostNameEdit = m_ui->hostNameEdit;
    m_hostPathEdit = m_ui->hostPathEdit;
    m_hostUserEdit = m_ui->hostUserEdit;
    m_hostPasswordEdit = m_ui->hostPasswordEdit;
    m_ui->showPasswordButton->installEventFilter(this);
    connect(m_ui->showPasswordButton, &QToolButton::pressed, this, [this]() { setPasswordVisible(true); });
    connect(m_ui->showPasswordButton, &QToolButton::released, this, [this]() { setPasswordVisible(false); });
    setPasswordVisible(false);
    connect(m_ui->scanHostsButton, &QPushButton::clicked, this, &MainWindow::scanNetworkHosts);
    connect(m_ui->hostnameHelpButton, &QToolButton::clicked, this, &MainWindow::showHostnameHelp);
    m_hostTable = m_ui->hostTable;
    const int checkableRowHeight = qMax(32, m_hostTable->fontMetrics().height() + 16);
    m_hostTable->verticalHeader()->setDefaultSectionSize(checkableRowHeight);
    m_ui->ruleTable->verticalHeader()->setDefaultSectionSize(checkableRowHeight);
    m_hostTable->setItemDelegateForColumn(kLinkColumn, new LinkSpeedDelegate(m_hostTable));
    m_ui->ruleTable->setItemDelegateForColumn(0, new CheckableItemDelegate(m_ui->ruleTable));
    m_typeList->setItemDelegate(new CheckableItemDelegate(m_typeList));
    m_releaseDirEdit->lineEdit()->setPlaceholderText("选择或输入本地 Release 目录路径...");
    m_releaseDirEdit->lineEdit()->setToolTip(QStringLiteral("Ctrl+点击打开 Release 目录"));
    m_releaseDirEdit->lineEdit()->installEventFilter(this);
    m_releaseDirEdit->setToolTip("展开列表后，右键点击条目可移除历史记录，也可以选中条目后按 Delete。");
    auto *releaseHistory = m_releaseDirEdit->view();
    releaseHistory->installEventFilter(this);
    releaseHistory->viewport()->installEventFilter(this);
    m_ui->stopButton->setIcon(style()->standardIcon(QStyle::SP_MediaStop));
    m_stopButtonDefaultText = m_ui->stopButton->text();
    m_syncEtaLabel = new QLabel(this);
    m_syncEtaLabel->setObjectName(QStringLiteral("syncEtaLabel"));
    m_syncEtaLabel->setVisible(false);
    statusBar()->addPermanentWidget(m_syncEtaLabel);
    auto *hostHeader = m_hostTable->horizontalHeader();
    // 逻辑列追加到末尾，保持历史列宽和现有列索引不变。
    hostHeader->moveSection(kLinkColumn, 4);
    hostHeader->moveSection(kDumpColumn, 2);
    hostHeader->setStretchLastSection(false);
    hostHeader->setMinimumSectionSize(kHostTableMinColumnWidth);
    for (int column = 0; column < kHostTableColumnCount; ++column) {
        hostHeader->setSectionResizeMode(column, QHeaderView::Interactive);
    }
    m_columnWidthSaveTimer = new QTimer(this);
    m_columnWidthSaveTimer->setSingleShot(true);
    m_columnWidthSaveTimer->setInterval(400);
    connect(m_columnWidthSaveTimer, &QTimer::timeout, this, &MainWindow::saveHostTableColumnWidths);
    connect(hostHeader, &QHeaderView::sectionResized, this, [this](int, int, int) {
        if (!m_isApplyingColumnWidths && !m_isClosing && m_columnWidthSaveTimer != nullptr) {
            m_columnWidthSaveTimer->start();
        }
    });
    applyHostTableColumnWidths();
    m_ui->ruleTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_ui->ruleTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_ui->ruleTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    statusBar()->addPermanentWidget(m_ui->statusControls);
#ifdef Q_OS_WIN
    m_resourceMonitor = std::make_shared<ProcessResourceMonitor>();
    m_networkMonitor = std::make_shared<NetworkResourceMonitor>();
    auto *linkTimer = new QTimer(this);
    connect(linkTimer, &QTimer::timeout, this, [this] {
        if (m_isClosing || m_config.hosts.isEmpty()) return;
        if (m_hostsCopying.isEmpty()) return;
        m_networkMonitor->refreshLocalState(false);
        refreshHostLinks();
    });
    linkTimer->start(2000);
    connect(m_ui->resourceUsageButton, &QPushButton::clicked, this, &MainWindow::showResourceUsage);
#else
    m_ui->resourceUsageButton->hide();
#endif
    const int workspaceHeight = height() - menuBar()->sizeHint().height() - statusBar()->sizeHint().height()
        - m_ui->rootLayout->contentsMargins().top() - m_ui->rootLayout->contentsMargins().bottom() - splitter->handleWidth();
    const int settingsHeight = qMin(m_ui->settingsContent->sizeHint().height() + 8, workspaceHeight * 2 / 3);
    splitter->setSizes({settingsHeight, workspaceHeight - settingsHeight});
    addAction(m_ui->usageTipsAction);
    connect(m_ui->usageTipsAction, &QAction::triggered, this, &MainWindow::showUsageTips);
    connect(m_ui->featureGuideAction, &QAction::triggered, this, [this]() { showFeatureGuide(true); });
    connect(m_ui->preferencesAction, &QAction::triggered, this, &MainWindow::showPreferences);
    auto *themes = new QAction("外观与主题…", this);
    themes->setObjectName("themesAction");
    m_ui->settingsMenu->insertAction(m_ui->saveConfigAction, themes);
    connect(themes, &QAction::triggered, this, [this]() {
        Themes::choose(this, Themes::directory(), [this]() { refreshTheme(); });
    });
    connect(m_ui->checkUpdatesAction, &QAction::triggered, this, &MainWindow::checkForUpdates);
    auto *feedbackAction = m_ui->helpMenu->addAction(QStringLiteral("反馈问题 / 提需求"));
    feedbackAction->setObjectName(QStringLiteral("feedbackCenterAction"));
    m_feedback = new FeedbackDialog(this, m_resourceMonitor);
    auto *feedback = m_feedback;
    m_feedbackUnreadBadge = new QPushButton(m_ui->menubar);
    m_feedbackUnreadBadge->setObjectName("feedbackUnreadBadge");
    m_feedbackUnreadBadge->setToolTip("查看未读反馈");
    m_feedbackUnreadBadge->setFocusPolicy(Qt::NoFocus);
    m_feedbackUnreadBadge->setCursor(Qt::PointingHandCursor);
    m_feedbackUnreadBadge->hide();
    m_ui->menubar->installEventFilter(this);
    connect(m_feedbackUnreadBadge, &QPushButton::clicked, feedback, &FeedbackDialog::openUnread);
    connect(feedback, &FeedbackDialog::unreadChanged, this, [this, feedbackAction](int unread) {
        m_feedbackUnreadCount = qMax(0, unread);
        m_copyActivity.setFeedbackUnread(m_feedbackUnreadCount);
        positionFeedbackUnreadBadge();
        feedbackAction->setText(m_feedbackUnreadCount > 0 ? QStringLiteral("反馈问题 / 提需求（%1）").arg(m_feedbackUnreadCount)
                                                          : QStringLiteral("反馈问题 / 提需求"));
    });
    connect(feedback, &FeedbackDialog::checkUpdatesRequested, this, &MainWindow::checkForUpdates);
    connect(feedbackAction, &QAction::triggered, feedback, [feedback] {
        feedback->show();
        feedback->raise();
        feedback->activateWindow();
    });
    connect(m_ui->saveConfigAction, &QAction::triggered, this, &MainWindow::saveConfiguration);
    connect(m_ui->remoteDebuggerAction, &QAction::triggered, this, &MainWindow::showRemoteDebugger);
    connect(m_ui->memMonitorAction, &QAction::triggered, this, [this]() { showMemMonitor(-1); });
    connect(m_ui->memMonitorHelpAction, &QAction::triggered, this, [this]() { MemMon::MemMonitorDialog::showHelpDialog(this); });
    connect(m_ui->diagnosticsAction, &QAction::triggered, this, [this]() {
        const QString path = Diagnostics::directory();
        if (!QDir().mkpath(path) || !QDesktopServices::openUrl(QUrl::fromLocalFile(path))) {
            showNotice("诊断目录", "无法打开诊断目录：" + QDir::toNativeSeparators(path), true);
        }
    });
    connect(m_ui->settingsSummaryLabel, &QLabel::linkActivated, this, [this]() { showPreferences(); });
    connect(m_ui->updateNoticeLabel, &QLabel::linkActivated, this, [this]() { checkForUpdates(); });
    connect(m_ui->autoSyncAction, &QAction::toggled, this, [this](bool enabled) {
        if (m_isClosing) {
            updateSettingsSummary();
            return;
        }
        AppConfig preferences = m_config;
        preferences.autoSync = enabled;
        QString error;
        if (!applyPreferences(preferences, &error)) {
            Diagnostics::event("config.preferences_failed", {{"error", error}}, true);
            updateSettingsSummary();
            RoundedMessageBox::warning(this, "保存失败", error);
        }
    });
    connect(m_ui->addRuleButton, &QPushButton::clicked, this, [this]() { editSyncRule(false); });
    connect(m_ui->editRuleButton, &QPushButton::clicked, this, [this]() { editSyncRule(true); });
    connect(m_ui->removeRuleButton, &QPushButton::clicked, this, &MainWindow::removeSyncRule);
    connect(m_ui->ruleTable, &QTableWidget::cellDoubleClicked, this, [this](int, int) { editSyncRule(true); });
    connect(m_ui->ruleTable, &QTableWidget::itemSelectionChanged, this, &MainWindow::updateRulePreview);
    connect(m_ui->ruleTable, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *item) {
        if (item->column() != 0 || item->row() >= m_config.syncRules.size()) return;
        const bool wantEnabled = item->checkState() == Qt::Checked;
        if (wantEnabled) {
            collectUiToConfig();
            AppConfig candidate = m_config;
            candidate.syncRules[item->row()].enabled = true;
            candidate.syncActiveProfileFromTopLevel();
            QString conflict;
            if (findRemoteConflict(candidate, &conflict)) {
                const QSignalBlocker blocker(m_ui->ruleTable);
                item->setCheckState(Qt::Unchecked);
                RoundedMessageBox::warning(this, "远端目录冲突", conflict);
                return;
            }
        }
        m_config.syncRules[item->row()].enabled = wantEnabled;
        syncRulesChanged();
    });
    connect(m_releaseDirEdit, &QComboBox::editTextChanged, this, &MainWindow::updateRulePreview);
    connect(m_hostPathEdit, &QLineEdit::textChanged, this, &MainWindow::updateRulePreview);
    updateUpdateIndicators();

    connect(m_ui->browseButton, &QPushButton::clicked, this, &MainWindow::browseReleaseDir);
    connect(m_ui->addTypeButton, &QPushButton::clicked, this, &MainWindow::addFileType);
    connect(m_ui->removeTypeButton, &QPushButton::clicked, this, &MainWindow::removeSelectedFileType);
    connect(m_ui->invertTypeButton, &QPushButton::clicked, this, [this]() {
        if (!m_typeList->count() || m_isClosing) return;
        {
            const QSignalBlocker blocker(m_typeList);
            for (int index = 0; index < m_typeList->count(); ++index) {
                auto *item = m_typeList->item(index);
                item->setCheckState(item->checkState() == Qt::Checked ? Qt::Unchecked : Qt::Checked);
            }
        }
        handleTypeItemChanged(nullptr);
    });
    connect(m_ui->applyExclusionsButton, &QPushButton::clicked, this, &MainWindow::saveExclusions);
    connect(m_ui->exclusionsExampleButton, &QPushButton::clicked, this, &MainWindow::showExclusionsExample);
    connect(m_ui->exclusionsEdit, &QPlainTextEdit::textChanged, this, [this]() {
        m_ui->exclusionsError->hide();
    });
    connect(m_typeList, &QListWidget::itemChanged, this, &MainWindow::handleTypeItemChanged);
    connect(m_ui->refreshButton, &QPushButton::clicked, this, [this]() {
        m_backgroundTasksPaused = false;
        startOperations(false);
    });
    connect(m_ui->syncButton, &QPushButton::clicked, this, &MainWindow::syncNow);
    m_ui->toolsMenu->setToolTipsVisible(true);
    m_ui->troubleshootingMenu->setToolTipsVisible(true);
    connect(m_ui->strictSyncAction, &QAction::triggered, this, [this] {
        RoundedDialog dialog(this);
        dialog.setObjectName(QStringLiteral("strictSyncConfirmDialog"));
        dialog.setWindowTitle(QStringLiteral("按内容逐字节比对并修复"));
        dialog.setModal(true);
        dialog.setMinimumWidth(460);

        auto *layout = new QVBoxLayout(&dialog);
        layout->setContentsMargins(18, 16, 18, 16);
        layout->setSpacing(12);

        auto *infoLabel = new QLabel(
            QStringLiteral(
                "常规自动同步与手动同步已按「文件大小 + 精确修改时间」比对，日常编译更新足够可靠且仅需毫秒级，平时无需使用本功能。\n\n"
                "本功能仅用于极端排障场景（例如怀疑远端磁盘静默损坏、异常断电导致文件内容不一致，或文件修改时间被人为篡改）：\n"
                "• 将通过网络逐字节读取本地与远端文件内容并强制覆盖差异文件；\n"
                "• 仅本次生效，大目录（GB 级）逐字节回读可能耗时数分钟。\n\n"
                "确认要立即执行一次按内容逐字节比对并修复吗？"),
            &dialog);
        infoLabel->setObjectName(QStringLiteral("strictSyncConfirmLabel"));
        infoLabel->setWordWrap(true);
        layout->addWidget(infoLabel);

        auto *buttonRow = new QHBoxLayout();
        buttonRow->addStretch();
        auto *startButton = new QPushButton(QStringLiteral("开始比对"), &dialog);
        auto *cancelButton = new QPushButton(QStringLiteral("取消"), &dialog);
        cancelButton->setDefault(true);
        buttonRow->addWidget(startButton);
        buttonRow->addWidget(cancelButton);
        layout->addLayout(buttonRow);

        connect(startButton, &QPushButton::clicked, &dialog, &QDialog::accept);
        connect(cancelButton, &QPushButton::clicked, &dialog, &QDialog::reject);

        if (dialog.exec() == QDialog::Accepted) {
            requestManualSync(true);
        }
    });
    connect(m_ui->stopButton, &QPushButton::clicked, this, &MainWindow::stopAllOperations);
    connect(m_ui->addHostButton, &QPushButton::clicked, this, [this]() { addOrUpdateHost(false); });
    connect(m_ui->updateHostButton, &QPushButton::clicked, this, [this]() { addOrUpdateHost(true); });
    connect(m_ui->removeHostButton, &QPushButton::clicked, this, &MainWindow::removeSelectedHost);
    connect(m_ui->clearEditorButton, &QPushButton::clicked, this, &MainWindow::clearHostEditor);
    connect(m_ui->importHostsButton, &QPushButton::clicked, this, &MainWindow::importHostsFromOtherProfiles);
    connect(m_ui->releaseProfileCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (m_isRefreshingProfiles || m_isClosing || index < 0) return;
        const QString profileId = m_ui->releaseProfileCombo->itemData(index).toString();
        if (!profileId.isEmpty()) switchReleaseProfile(profileId);
    });
    connect(m_ui->profileEnabledCheck, &QCheckBox::toggled, this, [this](bool enabled) {
        if (m_isRefreshingProfiles || m_isClosing) return;
        toggleActiveProfileEnabled(enabled);
    });
    connect(m_ui->addProfileButton, &QPushButton::clicked, this, &MainWindow::createReleaseProfile);
    connect(m_ui->renameProfileButton, &QPushButton::clicked, this, &MainWindow::renameReleaseProfile);
    connect(m_ui->removeProfileButton, &QPushButton::clicked, this, &MainWindow::removeReleaseProfile);

    m_ui->profileCopyEngineCombo->addItem(QStringLiteral("Robocopy"), int(CopyEngine::Robocopy));
    m_ui->profileCopyEngineCombo->addItem(QStringLiteral("rclone"), int(CopyEngine::Rclone));
    m_ui->profileCopyEngineCombo->addItem(QStringLiteral("FastCopy 3.63"), int(CopyEngine::FastCopy));
    connect(m_ui->applyCopySettingsButton, &QPushButton::clicked, this, &MainWindow::saveCopySettings);
    connect(m_ui->profileCopyEngineCombo, QOverload<int>::of(&QComboBox::activated), this, [this](int) { saveCopySettings(); });
    connect(m_ui->profileTestCopyTypesEdit, &QLineEdit::textChanged, this, [this]() { m_ui->profileCopyError->hide(); });
    {
        const QString customCopyDir = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("CustomCopy"));
        const QString customCopyNativePath = QDir::toNativeSeparators(customCopyDir);
        m_ui->profileCopyHelpLabel->setToolTip(customCopyNativePath);
        connect(m_ui->profileCopyHelpLabel, &QLabel::linkActivated, this, [this, customCopyDir, customCopyNativePath]() {
            if (QApplication::keyboardModifiers() != Qt::ControlModifier) return;
            const QString error = QStringLiteral("无法打开自定义组件目录：%1").arg(customCopyNativePath);
            if (!QDir().mkpath(customCopyDir) || !QDesktopServices::openUrl(QUrl::fromLocalFile(customCopyDir))) {
                m_ui->profileCopyError->setText(error);
                m_ui->profileCopyError->show();
            } else if (m_ui->profileCopyError->text() == error) {
                m_ui->profileCopyError->hide();
            }
        });
    }

    connect(m_hostTable, &QTableWidget::cellClicked, this, &MainWindow::handleHostTableCellClicked);
    connect(m_hostTable, &QTableWidget::cellDoubleClicked, this, &MainWindow::handleHostTableCellDoubleClicked);
    connect(m_hostTable, &QTableWidget::customContextMenuRequested, this, &MainWindow::showHostTableContextMenu);
    connect(m_hostTable, &QTableWidget::itemSelectionChanged, this, &MainWindow::loadSelectedHostToEditor);
    connect(m_releaseDirEdit->lineEdit(), &QLineEdit::editingFinished, this, [this]() { onReleaseDirEditFinished(false); });
    connect(m_releaseDirEdit->lineEdit(), &QLineEdit::returnPressed, this, [this]() { onReleaseDirEditFinished(true); });
    connect(m_releaseDirEdit, QOverload<int>::of(&QComboBox::activated), this, [this]() { onReleaseDirEditFinished(true); });
}

void MainWindow::showMemMonitor(int hostRow)
{
    if (m_isClosing) return;
    if (!m_memMonitorDialog) {
        m_memMonitorDialog = new MemMon::MemMonitorDialog(this);
        m_memMonitorDialog->setSyncBusyChecker([this](const QString &hostId, const QString &server) -> bool {
            if (m_hostsCopying.isEmpty()) return false;
            if (!hostId.isEmpty() && m_hostsCopying.contains(hostId)) return true;
            if (server.trimmed().isEmpty()) return true;
            for (const HostEntry &h : m_config.hosts) {
                if (!m_hostsCopying.contains(h.id)) continue;
                if (hostNameFromSharePath(h.sharePath).compare(server.trimmed(), Qt::CaseInsensitive) == 0)
                    return true;
            }
            return false;
        });
        connect(m_memMonitorDialog, &MemMon::MemMonitorDialog::activeMonitorStateChanged, this, [this]() {
            if (m_ui && m_ui->memMonitorAction) {
                const bool active = m_memMonitorDialog && m_memMonitorDialog->isMonitoringActive();
                m_ui->memMonitorAction->setText(active
                    ? QStringLiteral("内存泄漏监控（运行中）…")
                    : QStringLiteral("内存泄漏监控…"));
            }
        });
        connect(m_memMonitorDialog, &MemMon::MemMonitorDialog::hiddenWhileRunning, this, [this]() {
            statusBar()->showMessage(
                QStringLiteral("内存泄漏监控仍在后台持续运行，可从「工具 → 内存泄漏监控（运行中）…」随时重新打开。"),
                8000);
        });
    }
    const QString releaseDir = m_releaseDirEdit ? m_releaseDirEdit->currentText().trimmed() : QString();
    m_memMonitorDialog->setHosts(m_config.hosts, releaseDir, hostRow);
    if (m_memMonitorDialog->isMinimized()) {
        m_memMonitorDialog->showNormal();
    }
    m_memMonitorDialog->show();
    m_memMonitorDialog->raise();
    m_memMonitorDialog->activateWindow();
}

void MainWindow::showRemoteDebugger()
{
    if (m_isClosing) return;
    if (!m_remoteDebugger) {
        m_remoteDebugger = new RemoteDebugger(this, m_resourceMonitor);
        connect(m_remoteDebugger, &RemoteDebugger::downloadFinished, this, [this](const QString &path, const QString &error) {
            if (error.isEmpty()) showNotice("远程调试器下载完成", QString("安装包已保存到“下载”：\n%1").arg(path), false);
            else showNotice("远程调试器下载失败", error, true);
        });
        connect(m_remoteDebugger, &RemoteDebugger::deploymentFinished, this, [this]() {
            m_remoteDebugger->setHosts(allConfiguredHosts(), -1);
        });
    }
    const QVector<HostEntry> allHosts = allConfiguredHosts();
    int selectedIndex = -1;
    const int currentRow = m_hostTable->currentRow();
    if (currentRow >= 0 && currentRow < m_config.hosts.size()) {
        const QString selectedId = m_config.hosts.at(currentRow).id;
        for (int i = 0; i < allHosts.size(); ++i) {
            if (allHosts.at(i).id == selectedId) {
                selectedIndex = i;
                break;
            }
        }
    }
    m_remoteDebugger->setHosts(allHosts, selectedIndex);
    m_remoteDebugger->show();
    m_remoteDebugger->raise();
    m_remoteDebugger->activateWindow();
}

void MainWindow::refreshTheme()
{
    refreshHostLinks();
    updateSettingsSummary();
    setPasswordVisible(m_hostPasswordEdit->echoMode() == QLineEdit::Normal);
}

void MainWindow::setPasswordVisible(bool visible)
{
    if (m_hostPasswordEdit->echoMode() != (visible ? QLineEdit::Normal : QLineEdit::Password))
        Diagnostics::event("ui.password_visibility", {{"visible", visible}});
    m_hostPasswordEdit->setEchoMode(visible ? QLineEdit::Normal : QLineEdit::Password);
    QPixmap pixmap(48, 48);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    const auto buttonText = m_ui->showPasswordButton->palette().color(QPalette::ButtonText);
    painter.setPen(QPen(palette().color(QPalette::Window).lightness() < 128 ? QColor("#edf2f8") : buttonText, 3.0));
    QPainterPath outline;
    outline.moveTo(5, 24);
    outline.cubicTo(15, 8, 33, 8, 43, 24);
    outline.cubicTo(33, 40, 15, 40, 5, 24);
    painter.drawPath(outline);
    painter.drawEllipse(QPointF(24, 24), 6, 6);
    if (!visible) painter.drawLine(QPointF(8, 7), QPointF(40, 41));
    painter.end();
    m_ui->showPasswordButton->setIcon(QIcon(pixmap));
    m_ui->showPasswordButton->setIconSize(QSize(20, 20));
}

void MainWindow::scanNetworkHosts()
{
    NetworkHostDialog dialog(this, true, m_resourceMonitor);
    QStringList configuredServers;
    for (const auto &host : allConfiguredHosts()) {
        const QString path = normalizePathForUi(host.sharePath);
        if (path.startsWith("\\\\")) configuredServers.append(hostNameFromSharePath(path));
    }
    dialog.setConfiguredServers(configuredServers);
    connect(&dialog, &NetworkHostDialog::browseSharesRequested, this, &MainWindow::openShareInExplorer);
    if (dialog.exec() != QDialog::Accepted) return;
    const QString server = dialog.selectedServer();
    if (server.isEmpty()) return;
    QString path = normalizePathForUi(m_hostPathEdit->text());
    if (path.startsWith("\\\\")) {
        const int separator = path.indexOf('\\', 2);
        path = "\\\\" + server + (separator >= 0 ? path.mid(separator) : "\\");
    } else {
        path = "\\\\" + server + "\\";
    }
    m_hostPathEdit->setText(path);
    Diagnostics::event("host.scan_selection", {{"server", server}, {"path", path}, {"saved", false}});
    if (m_hostNameEdit->text().trimmed().isEmpty()) m_hostNameEdit->setText(server);
    m_hostPathEdit->setFocus();
}

void MainWindow::showHostnameHelp()
{
    QFile resource(":/hostname-help.html");
    if (!resource.open(QIODevice::ReadOnly)) {
        RoundedMessageBox::warning(this, "帮助", "无法读取主机名图文帮助。");
        return;
    }
    RoundedDialog dialog(this);
    dialog.setWindowTitle("如何查看远程电脑的主机名");
    dialog.resize(800, 650);
    if (QScreen *screen = QGuiApplication::screenAt(frameGeometry().center()))
        dialog.resize(QSize(800, 650).boundedTo(screen->availableGeometry().size() - QSize(32, 48)));
    auto *layout = new QVBoxLayout(&dialog);
    auto *browser = new QTextBrowser(&dialog);
    browser->setHtml(QString::fromUtf8(resource.readAll()));
    layout->addWidget(browser);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    buttons->button(QDialogButtonBox::Close)->setText("关闭");
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}

void MainWindow::showNotice(const QString &title, const QString &message, bool warning, const QString &details)
{
    if (m_isClosing) return;
    if ((!isVisible() || isMinimized()) && m_trayIcon && QSystemTrayIcon::supportsMessages()) {
        m_trayIcon->showMessage(title, message, warning ? QSystemTrayIcon::Warning : QSystemTrayIcon::Information, 12000);
        statusBar()->showMessage(title + " · " + message.section('\n', 0, 0), 12000);
        return;
    }

    QWidget *parent = m_remoteDebugger && m_remoteDebugger->isActiveWindow()
        ? static_cast<QWidget *>(m_remoteDebugger) : this;
    auto *notice = new RoundedMessageBox(warning ? QMessageBox::Warning : QMessageBox::Information,
                                   title, message, QMessageBox::Ok, parent);
    notice->setTextFormat(Qt::PlainText);
    if (!details.isEmpty()) notice->setDetailedText(details);
    notice->setAttribute(Qt::WA_DeleteOnClose);
    notice->setModal(false);
    notice->show();
}

void MainWindow::updateUptime()
{
    const qint64 seconds = m_uptime.elapsed() / 1000;
    const QString clock = QString("%1:%2:%3")
        .arg(seconds / 3600 % 24, 2, 10, QLatin1Char('0'))
        .arg(seconds / 60 % 60, 2, 10, QLatin1Char('0'))
        .arg(seconds % 60, 2, 10, QLatin1Char('0'));
    const qint64 days = seconds / (24 * 3600);
    m_ui->uptimeLabel->setText(days > 0 ? QString("运行 %1 天 %2").arg(days).arg(clock) : "运行 " + clock);
}

void MainWindow::showResourceUsage()
{
    if (m_isClosing)
        return;

    if (!m_resourceUsageDialog)
        m_resourceUsageDialog = createResourceUsageDialog(m_resourceMonitor, this, m_networkMonitor);
    if (!m_resourceUsageDialog)
        return;

    m_resourceUsageDialog->showNormal();
    m_resourceUsageDialog->raise();
    m_resourceUsageDialog->activateWindow();
}

void MainWindow::saveExclusions()
{
    if (m_isClosing) return;
    QString error;
    QStringList patterns;
    const auto entries = m_ui->exclusionsEdit->toPlainText().split(QRegularExpression("[;；\\n]"), QString::SkipEmptyParts);
    if (SyncPlan::normalizeExclusions(entries, &patterns, &error)) {
        collectUiToConfig();
        if (patterns == m_config.excludedFilePatterns) return;
        AppConfig next = m_config;
        next.excludedFilePatterns = patterns;
        for (HostEntry &host : next.hosts) host.lastSyncUtc = QDateTime();
        next.syncActiveProfileFromTopLevel();
        if (ConfigManager::save(m_configPath, next, &error)) {
            m_config = std::move(next);
            for (const HostEntry &host : m_config.hosts) ++m_syncContextRevisions[host.id];
            refreshLastSyncTimes();
            m_ui->exclusionsEdit->setPlainText(patterns.join('\n'));
            refreshSyncTabBadges();
            Diagnostics::record("config.exclusions_saved", QString("count=%1").arg(patterns.size()));
            statusBar()->showMessage("排除规则已保存", 3000);
            requestAutoSync("排除规则已更新，开始自动同步");
            return;
        }
    }
    m_ui->exclusionsError->setText(error);
    m_ui->exclusionsError->show();
}

void MainWindow::showExclusionsExample()
{
    QFile example(":/exclusions-example.html");
    if (!example.open(QIODevice::ReadOnly)) {
        showNotice("排除文件示例", "无法加载排除文件示例。", true);
        return;
    }
    const QByteArray html = example.readAll();
    if (example.error() != QFile::NoError) {
        showNotice("排除文件示例", "无法读取排除文件示例。", true);
        return;
    }
    auto *dialog = new RoundedDialog(this);
    dialog->setObjectName("exclusionsExampleDialog");
    dialog->setWindowTitle("排除文件示例");
    dialog->setAttribute(Qt::WA_DeleteOnClose);

    auto *layout = new QVBoxLayout(dialog);
    auto *document = new QTextBrowser(dialog);
    document->setObjectName("exclusionsExampleDocument");
    document->setAccessibleName("排除规则示例图和通配符说明");
    document->document()->setDocumentMargin(10);
    document->setHtml(QString::fromUtf8(html));
    layout->addWidget(document);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    buttons->button(QDialogButtonBox::Close)->setText("关闭");
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    layout->addWidget(buttons);

    QScreen *screen = QGuiApplication::screenAt(frameGeometry().center());
    const QSize preferred(690, qMax(420, document->fontMetrics().lineSpacing() * 17 + 76));
    dialog->resize(screen ? preferred.boundedTo(screen->availableGeometry().size() - QSize(32, 48)) : preferred);
    dialog->open();
}

void MainWindow::applyShortcuts()
{
    const QString issues = m_shortcuts->apply(m_config.shortcuts);
    const auto setHint = [&](QPushButton *button, const QString &action, QString hint) {
        for (const auto &binding : m_config.shortcuts)
            if (binding.action == action) hint += QStringLiteral("（%1）").arg(binding.keys);
        if (!issues.isEmpty()) hint += '\n' + issues;
        button->setToolTip(hint);
    };
    setHint(m_ui->syncButton, QStringLiteral("manualSync"), QStringLiteral("手动同步"));
    setHint(m_ui->stopButton, QStringLiteral("stopSync"), QStringLiteral("停止所有同步并关闭自动同步"));
    if (!issues.isEmpty()) {
        statusBar()->showMessage(issues);
        Diagnostics::event("shortcut.unavailable", {{"reason", issues}}, true);
    }
}

void MainWindow::showPreferences()
{
    if (m_isClosing) return;
    if (m_preferencesDialog != nullptr) {
        m_preferencesDialog->raise();
        m_preferencesDialog->activateWindow();
        return;
    }
    RoundedDialog dialog(this);
    Ui::PreferencesDialog ui;
    ui.setupUi(&dialog);
    ui.buttonBox->button(QDialogButtonBox::Save)->setText("保存");
    ui.buttonBox->button(QDialogButtonBox::Cancel)->setText("取消");
    m_preferencesDialog = &dialog;
    // 暂时释放本程序的全局注册，使原组合键可以被录入，也避免探测到自己的注册。
    m_shortcuts->suspend();
    auto *shortcuts = new ShortcutPreferences(*m_shortcuts, m_config.shortcuts, ui.shortcutsTab);
    ui.shortcutsLayout->addWidget(shortcuts);
    ui.shortcutFeedbackCheck->setChecked(m_config.showShortcutFeedback);
    ui.feedbackNotificationsCheck->setChecked(m_config.feedbackNotifications);
    ui.feedbackPreviewCheck->setChecked(m_config.feedbackPreview);
    ui.feedbackPreviewCheck->setEnabled(m_config.feedbackNotifications);
    connect(ui.feedbackNotificationsCheck, &QCheckBox::toggled, ui.feedbackPreviewCheck, &QWidget::setEnabled);
    ui.autoSyncCheck->setChecked(m_config.autoSync);
    ui.showTaskbarSyncProgressCheck->setChecked(m_config.showTaskbarSyncProgress);
    ui.showStatusBarSyncProgressCheck->setChecked(m_config.showStatusBarSyncProgress);
    ui.startWithSystemCheck->setChecked(m_config.startWithSystem);
    ui.intervalSpin->setValue(m_config.scanIntervalSeconds);
    ui.copyEngineLabel->setText(QStringLiteral("复制引擎（%1）：").arg(activeProfileName()));
    ui.testCopyTypesLabel->setText(QStringLiteral("当前方案「%1」由自定义复制组件处理的文件类型").arg(activeProfileName()));
    ui.copyEngineCombo->addItem(QStringLiteral("Robocopy"), int(CopyEngine::Robocopy));
    ui.copyEngineCombo->addItem(QStringLiteral("rclone"), int(CopyEngine::Rclone));
    ui.copyEngineCombo->addItem(QStringLiteral("FastCopy 3.63"), int(CopyEngine::FastCopy));
    ui.copyEngineCombo->setCurrentIndex(qMax(0, ui.copyEngineCombo->findData(int(m_config.copyEngine))));
    ui.testCopyTypesEdit->setText(m_config.testCopyFileTypes.join(QStringLiteral("; ")));
    const QString customCopyDir = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("CustomCopy"));
    const QString customCopyNativePath = QDir::toNativeSeparators(customCopyDir);
    ui.testCopyDirectoryLabel->setToolTip(customCopyNativePath);
    connect(ui.testCopyDirectoryLabel, &QLabel::linkActivated, &dialog, [&, customCopyDir, customCopyNativePath]() {
        if (QApplication::keyboardModifiers() != Qt::ControlModifier) return;
        const QString error = QStringLiteral("无法打开自定义组件目录：%1").arg(customCopyNativePath);
        if (!QDir().mkpath(customCopyDir) || !QDesktopServices::openUrl(QUrl::fromLocalFile(customCopyDir))) {
            ui.errorLabel->setText(error);
            ui.errorLabel->show();
        } else if (ui.errorLabel->text() == error) {
            ui.errorLabel->hide();
        }
    });
    ui.checkUpdatesOnStartupCheck->setChecked(m_config.checkUpdatesOnStartup);
    ui.silentUpdateCheck->setChecked(m_config.silentUpdate);
    ui.logRetentionSpin->setValue(m_config.logRetentionDays);
    dialog.ensurePolished();
    // 首次定高时计入整页内容，随后放开限制，让小窗口可以滚动。
    ui.generalScroll->setMinimumHeight(ui.generalContent->sizeHint().height());
    int preferredHeight = qMax(dialog.height(), dialog.sizeHint().height());
    ui.generalScroll->setMinimumHeight(0);
    if (QScreen *screen = QGuiApplication::screenAt(frameGeometry().center())) {
        const int available = screen->availableGeometry().height();
        dialog.setMinimumHeight(qMin(dialog.minimumHeight(), available));
        preferredHeight = qMin(preferredHeight, available);
    }
    dialog.resize(dialog.width(), preferredHeight);
    connect(ui.buttonBox, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(ui.buttonBox, &QDialogButtonBox::accepted, &dialog, [&]() {
        if (!shortcuts->validate()) {
            ui.preferencesTabs->setCurrentWidget(ui.shortcutsTab);
            ui.errorLabel->setText(QStringLiteral("请检查快捷键格式，或清除该绑定。"));
            ui.errorLabel->show();
            return;
        }
        AppConfig preferences = m_config;
        preferences.shortcuts = shortcuts->bindings();
        preferences.showShortcutFeedback = ui.shortcutFeedbackCheck->isChecked();
        preferences.feedbackNotifications = ui.feedbackNotificationsCheck->isChecked();
        preferences.feedbackPreview = ui.feedbackPreviewCheck->isChecked();
        preferences.autoSync = ui.autoSyncCheck->isChecked();
        preferences.showTaskbarSyncProgress = ui.showTaskbarSyncProgressCheck->isChecked();
        preferences.showStatusBarSyncProgress = ui.showStatusBarSyncProgressCheck->isChecked();
        preferences.startWithSystem = ui.startWithSystemCheck->isChecked();
        preferences.scanIntervalSeconds = ui.intervalSpin->value();
        preferences.copyEngine = static_cast<CopyEngine>(ui.copyEngineCombo->currentData().toInt());
        preferences.checkUpdatesOnStartup = ui.checkUpdatesOnStartupCheck->isChecked();
        preferences.silentUpdate = ui.silentUpdateCheck->isChecked();
        preferences.logRetentionDays = ui.logRetentionSpin->value();
        QString error;
        const auto types = ui.testCopyTypesEdit->text().split(QRegularExpression(QStringLiteral("[\\s,;，；、]+")),
                                                             QString::SkipEmptyParts);
        if (!SyncPlan::normalizeTypes(types, &preferences.testCopyFileTypes, &error)) {
            ui.preferencesTabs->setCurrentWidget(ui.testCopyTab);
            ui.testCopyTypesEdit->setFocus();
            ui.errorLabel->setText(error);
            ui.errorLabel->show();
            return;
        }
        if (preferences.copyEngine == CopyEngine::Rclone && m_manageSystemStartup
            && SyncWorker::findRcloneExecutable().isEmpty()) {
            ensureRcloneComponentAvailable(&dialog);
        }
        if (!applyPreferences(preferences, &error)) {
            ui.errorLabel->setText(error);
            ui.errorLabel->show();
            return;
        }
        dialog.accept();
    });
    dialog.exec();
    m_preferencesDialog.clear();
    applyShortcuts();
}

bool MainWindow::applyPreferences(const AppConfig &preferences, QString *errorMessage)
{
    if (m_isClosing) return false;
    collectUiToConfig();
    // Keep current host records: a copy can finish while the dialog is open.
    AppConfig next = m_config;
    next.autoSync = preferences.autoSync;
    next.showTaskbarSyncProgress = preferences.showTaskbarSyncProgress;
    next.showStatusBarSyncProgress = preferences.showStatusBarSyncProgress;
    next.shortcuts = preferences.shortcuts;
    next.showShortcutFeedback = preferences.showShortcutFeedback;
    next.feedbackNotifications = preferences.feedbackNotifications;
    next.feedbackPreview = preferences.feedbackPreview;
    next.startWithSystem = preferences.startWithSystem;
    next.scanIntervalSeconds = qBound(1, preferences.scanIntervalSeconds, 3600);
    next.copyEngine = preferences.copyEngine;
    next.testCopyFileTypes = preferences.testCopyFileTypes;
    next.checkUpdatesOnStartup = preferences.checkUpdatesOnStartup;
    next.silentUpdate = preferences.silentUpdate;
    next.logRetentionDays = qBound(0, preferences.logRetentionDays, 365);
    next.syncActiveProfileFromTopLevel();

    const bool previousStartup = m_manageSystemStartup && isSystemAutoStartEnabled();
    const bool startupChanged = m_manageSystemStartup && previousStartup != next.startWithSystem;
    if (startupChanged && !setSystemAutoStartEnabled(next.startWithSystem, errorMessage)) return false;
    if (!ConfigManager::save(m_configPath, next, errorMessage)) {
        if (startupChanged) {
            QString rollbackError;
            if (!setSystemAutoStartEnabled(previousStartup, &rollbackError) && errorMessage != nullptr)
                *errorMessage += QString("\n恢复开机自启设置失败：%1").arg(rollbackError);
        }
        return false;
    }
    const bool enableAutoSync = !m_config.autoSync && next.autoSync;
    const bool shortcutsChanged = next.shortcuts != m_config.shortcuts;
    const bool silentUpdateChanged = m_config.silentUpdate != next.silentUpdate;
    m_config = std::move(next);
    m_feedback->setNotifications(m_config.feedbackNotifications, m_config.feedbackPreview);
    Diagnostics::record("config.preferences_saved", QString("auto=%1 interval=%2 retention_days=%3")
                        .arg(m_config.autoSync).arg(m_config.scanIntervalSeconds).arg(m_config.logRetentionDays));
    Diagnostics::maintain(m_config.logRetentionDays);
    refreshCopySettingsUi();
    refreshSyncTabBadges();
    updateTimerInterval();
    updateSettingsSummary();
    updateSyncProgressIndicators();
    statusBar()->showMessage("设置已保存", 3000);
    if (shortcutsChanged && !m_preferencesDialog) applyShortcuts();
    if (silentUpdateChanged) {
        if (m_config.silentUpdate) {
            m_silentInstallFailedVersion.clear();
            if (!m_availableUpdateVersion.isEmpty() && !isReadyInstallerCurrent()) startInstallerDownload(false);
        } else if (m_installerReply != nullptr && !m_installerDownloadInteractive) {
            abortInstallerDownload();
        }
    }
    if (enableAutoSync) {
        m_backgroundTasksPaused = false;
        requestAutoSync("已开启自动同步");
    }
    return true;
}

void MainWindow::updateSettingsSummary()
{
    QSignalBlocker blocker(m_ui->autoSyncAction);
    m_ui->autoSyncAction->setChecked(m_config.autoSync);
    const QString summary = QString("自动同步：%1 · 扫描间隔：%2 秒")
        .arg(m_config.autoSync ? "开启" : "关闭").arg(m_config.scanIntervalSeconds);
    m_ui->settingsSummaryLabel->setText(
        QString("<a href=\"preferences\" style=\"color: %1; text-decoration: none;\">%2</a>")
            .arg(palette().color(QPalette::Window).lightness() < 128 ? "#bfcddd" : "#52606d", summary));
}

void MainWindow::refreshRuleTable()
{
    QSignalBlocker blocker(m_ui->ruleTable);
    const int selectedRow = m_ui->ruleTable->currentRow();
    m_ui->ruleTable->setRowCount(m_config.syncRules.size());
    for (int row = 0; row < m_config.syncRules.size(); ++row) {
        const SyncRule &rule = m_config.syncRules.at(row);
        auto *enabled = new QTableWidgetItem();
        enabled->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
        enabled->setCheckState(rule.enabled ? Qt::Checked : Qt::Unchecked);
        const QString displayPath = rule.relativePath.startsWith('.') ? rule.relativePath : "./" + rule.relativePath;
        auto *path = new QTableWidgetItem(displayPath);
        path->setToolTip(rule.relativePath);
        const bool allRuleTypes = rule.fileTypes.isEmpty() || rule.fileTypes.contains(QStringLiteral("*"));
        auto *types = new QTableWidgetItem(allRuleTypes ? QString("全部文件") : rule.fileTypes.join(';'));
        types->setToolTip(types->text());
        m_ui->ruleTable->setItem(row, 0, enabled);
        m_ui->ruleTable->setItem(row, 1, path);
        m_ui->ruleTable->setItem(row, 2, types);
    }
    if (!m_config.syncRules.isEmpty()) m_ui->ruleTable->selectRow(qBound(0, selectedRow, m_config.syncRules.size() - 1));
    refreshSyncTabBadges();
    updateRulePreview();
}

void MainWindow::refreshSyncTabBadges()
{
    auto *tabBar = m_ui->syncTabs->tabBar();
    const auto setBadge = [&](QWidget *page, int enabled, int total) {
        const int tab = m_ui->syncTabs->indexOf(page);
        auto *previous = tabBar->tabButton(tab, QTabBar::RightSide);
        const QString text = QStringLiteral("%1/%2").arg(enabled).arg(total);
        if (auto *label = qobject_cast<QLabel *>(previous); label && label->text() == text) return;
        if (previous) {
            tabBar->setTabButton(tab, QTabBar::RightSide, nullptr);
            previous->deleteLater();
        }
        auto *badge = new SyncTabCountBadge(text, tabBar, tab);
        badge->setObjectName("syncTabCountBadge");
        badge->setAttribute(Qt::WA_TransparentForMouseEvents);
        badge->setAlignment(Qt::AlignCenter);
        badge->ensurePolished();
        const QFontMetrics metrics = badge->fontMetrics();
        badge->setFixedSize(qMax(18, metrics.horizontalAdvance(text) + 10), qMax(18, metrics.height() + 2));
        tabBar->setTabButton(tab, QTabBar::RightSide, badge);
        tabBar->setTabToolTip(tab, QStringLiteral("已启用 %1 项，共 %2 项").arg(enabled).arg(total));
    };
    int selected = 0;
    for (int row = 0; row < m_typeList->count(); ++row) {
        if (m_typeList->item(row)->checkState() == Qt::Checked) ++selected;
    }
    const int exclusions = m_config.excludedFilePatterns.size();
    const int enabledRules = int(std::count_if(m_config.syncRules.cbegin(), m_config.syncRules.cend(),
                                               [](const SyncRule &rule) { return rule.enabled; }));
    const int testCopyCount = m_config.testCopyFileTypes.size();
    setBadge(m_ui->basicTab, selected, m_typeList->count());
    setBadge(m_ui->exclusionsTab, exclusions, exclusions);
    setBadge(m_ui->rulesTab, enabledRules, m_config.syncRules.size());
    setBadge(m_ui->copyTab, testCopyCount, testCopyCount);
}

void MainWindow::updateRulePreview()
{
    if (m_isClosing) return;
    const int row = m_ui->ruleTable->currentRow();
    const bool selected = row >= 0 && row < m_config.syncRules.size();
    m_ui->editRuleButton->setEnabled(selected);
    m_ui->removeRuleButton->setEnabled(selected);
    if (!selected) {
        m_ui->rulePreview->setPlainText("路径相对于两端的 Release 目录。./image 在其内部，../Lang 在其同级。双击规则可编辑。");
        return;
    }
    const QString relative = m_config.syncRules.at(row).relativePath;
    const QString local = SyncPlan::resolvePath(m_releaseDirEdit->currentText(), relative);
    const QString remote = SyncPlan::resolvePath(m_hostPathEdit->text(), relative);
    QString error;
    const bool valid = SyncPlan::validateRemotePath(m_hostPathEdit->text(), relative, &error);
    m_ui->rulePreview->setPlainText(QString("本地  %1\n远端  %2")
        .arg(local.isEmpty() ? QString("请先选择 Release 目录") : QDir::toNativeSeparators(local),
             !valid ? error : remote.isEmpty() ? QString("请选择主机，或在主机编辑区填写共享目录") : QDir::toNativeSeparators(remote)));
}

void MainWindow::syncRulesChanged()
{
    // 当前任务保留原规则快照，旧成功回调不能恢复已失效的同步记录。
    for (HostEntry &host : m_config.hosts) {
        host.lastSyncUtc = QDateTime();
        ++m_syncContextRevisions[host.id];
    }
    refreshLastSyncTimes();
    refreshRuleTable();
    saveConfiguration();
    requestAutoSync("附加同步规则已更新，开始自动同步");
}

void MainWindow::editSyncRule(bool editExisting)
{
    const int row = m_ui->ruleTable->currentRow();
    if (editExisting && (row < 0 || row >= m_config.syncRules.size())) return;
    RoundedDialog dialog(this);
    Ui::SyncRuleDialog ui;
    ui.setupUi(&dialog);
    dialog.setWindowFlags(dialog.windowFlags() & ~Qt::WindowContextHelpButtonHint);
    dialog.setWindowTitle(editExisting ? "编辑附加同步规则" : "添加附加同步规则");
    ui.buttonBox->button(QDialogButtonBox::Save)->setText("保存");
    ui.buttonBox->button(QDialogButtonBox::Cancel)->setText("取消");
    const SyncRule initial = editExisting ? m_config.syncRules.at(row) : SyncRule();
    ui.pathEdit->setText(initial.relativePath);
    ui.typesEdit->setText(initial.fileTypes.join(';'));
    ui.enabledCheck->setChecked(initial.enabled);
    auto preview = [&]() {
        QString path, error;
        if (!SyncPlan::normalizeRelativePath(ui.pathEdit->text(), &path, &error)) {
            ui.previewLabel->setText(error);
            return;
        }
        const QString local = SyncPlan::resolvePath(m_releaseDirEdit->currentText(), path);
        const QString remote = SyncPlan::resolvePath(m_hostPathEdit->text(), path);
        const bool valid = SyncPlan::validateRemotePath(m_hostPathEdit->text(), path, &error);
        ui.previewLabel->setText(QString("本地：%1\n远端：%2")
            .arg(local.isEmpty() ? QString("请先配置本地 Release 目录") : QDir::toNativeSeparators(local),
                 !valid ? error : remote.isEmpty() ? QString("请选择主机以预览远端路径") : QDir::toNativeSeparators(remote)));
    };
    connect(ui.pathEdit, &QLineEdit::textChanged, &dialog, preview);
    auto browse = [&](bool file) {
        const QString base = m_releaseDirEdit->currentText().trimmed();
        if (base.isEmpty()) {
            RoundedMessageBox::information(&dialog, "选择 Release 目录", "请先在主窗口设置本地 Release 目录。");
            return;
        }
        const QString selected = file ? QFileDialog::getOpenFileName(&dialog, "选择规则文件", base)
                                      : QFileDialog::getExistingDirectory(&dialog, "选择规则目录", base);
        if (!selected.isEmpty()) ui.pathEdit->setText(QDir(base).relativeFilePath(selected));
    };
    connect(ui.browseDirButton, &QPushButton::clicked, &dialog, [&]() { browse(false); });
    connect(ui.browseFileButton, &QPushButton::clicked, &dialog, [&]() { browse(true); });
    connect(ui.buttonBox, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    SyncRule result;
    connect(ui.buttonBox, &QDialogButtonBox::accepted, &dialog, [&]() {
        QString error;
        const QString text = ui.typesEdit->text().trimmed();
        const QStringList types = text.isEmpty() ? QStringList() : text.split(QRegularExpression("[;,，；\\s]+"), QString::SkipEmptyParts);
        if (!SyncPlan::normalizeRelativePath(ui.pathEdit->text(), &result.relativePath, &error)
            || !SyncPlan::normalizeTypes(types, &result.fileTypes, &error)) {
            RoundedMessageBox::warning(&dialog, "规则无效", error);
            return;
        }
        result.enabled = ui.enabledCheck->isChecked();
        if (result.enabled) {
            QVector<SyncPlan::Scope> scopes;
            if (!SyncPlan::build(m_releaseDirEdit->currentText(), QString(), {}, {result}, &scopes, &error)) {
                RoundedMessageBox::warning(&dialog, "规则无效", error);
                return;
            }
            collectUiToConfig();
            AppConfig candidate = m_config;
            if (editExisting) candidate.syncRules[row] = result;
            else candidate.syncRules.append(result);
            candidate.syncActiveProfileFromTopLevel();
            QString conflict;
            if (findRemoteConflict(candidate, &conflict)) {
                RoundedMessageBox::warning(&dialog, "远端目录冲突", conflict);
                return;
            }
        }
        dialog.accept();
    });
    preview();
    if (dialog.exec() != QDialog::Accepted) return;
    if (editExisting) m_config.syncRules[row] = result;
    else m_config.syncRules.append(result);
    syncRulesChanged();
    m_ui->ruleTable->selectRow(editExisting ? row : m_config.syncRules.size() - 1);
}

void MainWindow::removeSyncRule()
{
    const int row = m_ui->ruleTable->currentRow();
    if (row < 0 || row >= m_config.syncRules.size()) return;
    m_config.syncRules.removeAt(row);
    syncRulesChanged();
}

void MainWindow::showUsageTips()
{
    if (m_isClosing) {
        return;
    }
    if (m_usageTipsDialog != nullptr) {
        m_usageTipsDialog->showNormal();
        m_usageTipsDialog->raise();
        m_usageTipsDialog->activateWindow();
        return;
    }

    auto *dialog = new RoundedDialog(this);
    m_usageTipsDialog = dialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle("使用技巧 · 快捷操作与隐藏功能");
    dialog->setWindowFlags(dialog->windowFlags() & ~Qt::WindowContextHelpButtonHint);
    QScreen *screen = QGuiApplication::screenAt(frameGeometry().center());
    if (screen == nullptr) {
        screen = QGuiApplication::primaryScreen();
    }
    const QSize available = screen != nullptr
        ? screen->availableGeometry().size() - QSize(64, 80) : QSize(1080, 760);
    dialog->resize(QSize(1080, 760).boundedTo(available));
    Ui::UsageTipsDialog ui;
    ui.setupUi(dialog);
    ui.buttonBox->button(QDialogButtonBox::Ok)->setText("知道了");
    connect(ui.buttonBox, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
    dialog->show();
}

void MainWindow::showFeatureGuide(bool interactive)
{
    if (m_isClosing) return;
    if (m_featureGuideDialog != nullptr) {
        m_featureGuideDialog->showNormal();
        m_featureGuideDialog->raise();
        m_featureGuideDialog->activateWindow();
        return;
    }

    QFile resource(":/feature-guide.html");
    if (!resource.open(QIODevice::ReadOnly)) {
        if (interactive) RoundedMessageBox::warning(this, "新功能指引", "无法读取新功能指引内容。");
        return;
    }

    const QString appVersion = QCoreApplication::applicationVersion().trimmed();
    const QString versionLabel = appVersion.isEmpty()
        ? QString()
        : QStringLiteral("v") + appVersion.toHtmlEscaped();
    QString guideHtml = QString::fromUtf8(resource.readAll());
    guideHtml.replace(QStringLiteral("{{APP_VERSION}}"), versionLabel);

    auto *dialog = new RoundedDialog(this);
    m_featureGuideDialog = dialog;
    dialog->setObjectName(QStringLiteral("featureGuideDialog"));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setModal(false);
    dialog->setWindowTitle(appVersion.isEmpty()
        ? QStringLiteral("新功能指引")
        : QStringLiteral("新功能指引 · v%1").arg(appVersion));
    dialog->setWindowFlags(dialog->windowFlags() & ~Qt::WindowContextHelpButtonHint);

    auto *layout = new QVBoxLayout(dialog);
    auto *browser = new QTextBrowser(dialog);
    browser->setObjectName(QStringLiteral("featureGuideDocument"));
    browser->setHtml(guideHtml);
    layout->addWidget(browser);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok, dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("我知道了"));
    connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
    layout->addWidget(buttons);

    connect(dialog, &QDialog::finished, this, [this](int) {
        if (m_isClosing) return;
        if (m_config.seenFeatureGuideVersion < AppConfig::kCurrentFeatureGuideVersion) {
            m_config.seenFeatureGuideVersion = AppConfig::kCurrentFeatureGuideVersion;
            QString error;
            ConfigManager::save(m_configPath, m_config, &error);
        }
    });

    QScreen *screen = QGuiApplication::screenAt(frameGeometry().center());
    const QSize preferred(720, 560);
    dialog->resize(screen ? preferred.boundedTo(screen->availableGeometry().size() - QSize(32, 48)) : preferred);
    dialog->show();
}

void MainWindow::maybeShowFeatureGuide()
{
    if (m_isClosing || isMinimized() || !isVisible()) return;
    if (m_config.seenFeatureGuideVersion >= AppConfig::kCurrentFeatureGuideVersion) return;
    showFeatureGuide(false);
}

void MainWindow::checkForUpdates()
{
    if (m_isClosing) {
        return;
    }
    if (!m_availableUpdateVersion.isEmpty()) {
        showAvailableUpdate();
        return;
    }
    startUpdateCheck(true);
}

void MainWindow::startUpdateCheck(bool interactive)
{
    Diagnostics::event("update.check_requested", {{"interactive", interactive}, {"action", Diagnostics::lastUserAction()}});
    if (m_isClosing) {
        return;
    }
    if (m_updateCheckInProgress) {
        m_updateCheckInteractive = m_updateCheckInteractive || interactive;
        return;
    }
    m_updateCheckInProgress = true;
    m_updateCheckInteractive = interactive;
    updateUpdateIndicators();
    if (!QSslSocket::supportsSsl()) {
        finishUpdateCheck("当前发布包缺少 HTTPS 支持，请补齐与 Qt 配套的 TLS 运行库。");
        return;
    }

    if (m_updateNetworkManager == nullptr) {
        m_updateNetworkManager = new QNetworkAccessManager(this);
    }
    requestUpdateInfo(false);
}

void MainWindow::requestUpdateInfo(bool useRawFallback)
{
    if (m_isClosing || !m_updateCheckInProgress || m_updateNetworkManager == nullptr) {
        return;
    }
    QNetworkRequest request(QUrl(QString::fromLatin1(useRawFallback ? kUpdateInfoUrl : kUpdateApiUrl)));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    request.setRawHeader("Accept", useRawFallback ? "application/json" : "application/vnd.github+json");
    request.setRawHeader("User-Agent", "RemoteReleaseSync");
    QNetworkReply *reply = m_updateNetworkManager->get(request);
    ProcessResourceMonitor::trackReply(m_resourceMonitor, reply, QStringLiteral("检查更新"));
    m_updateReply = reply;

    // Qt 5.12 没有请求超时接口，用单次定时器中止迟迟未完成的请求。
    QTimer *timeout = new QTimer(reply);
    timeout->setSingleShot(true);
    timeout->setTimerType(Qt::PreciseTimer);
    connect(timeout, &QTimer::timeout, reply, &QNetworkReply::abort);
    connect(reply, &QNetworkReply::finished, this, [this, reply, timeout, useRawFallback]() {
        timeout->stop();
        m_updateReply.clear();
        reply->deleteLater();
        if (m_isClosing) {
            return;
        }
        const auto failCheck = [this, useRawFallback](const QString &reason) {
            if (useRawFallback) {
                finishUpdateCheck(reason);
            } else {
                requestUpdateInfo(true);
            }
        };

        if (reply->error() != QNetworkReply::NoError) {
            const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QString reason = reply->error() == QNetworkReply::OperationCanceledError
                ? QString("检查超时，请稍后重试。")
                : (statusCode > 0 ? QString("更新服务器返回 HTTP %1。").arg(statusCode)
                                  : QString("无法获取更新信息，请检查网络后重试。\n%1").arg(reply->errorString()));
            failCheck(reason);
            return;
        }
        const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (statusCode != 200) {
            failCheck(QString("更新服务器返回 HTTP %1。").arg(statusCode));
            return;
        }

        QByteArray payload = reply->readAll();
        if (!useRawFallback) {
            QJsonParseError apiParseError;
            const QJsonDocument apiDocument = QJsonDocument::fromJson(payload, &apiParseError);
            const QJsonObject apiInfo = apiDocument.object();
            if (apiParseError.error != QJsonParseError::NoError || !apiDocument.isObject()
                || apiInfo.value("encoding").toString() != "base64" || !apiInfo.value("content").isString()) {
                failCheck("更新接口未返回有效的文件内容。");
                return;
            }
            // Contents API 返回 Base64 文件内容，解码后与 raw 共用同一套清单校验。
            payload = QByteArray::fromBase64(apiInfo.value("content").toString().toLatin1());
        }
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            failCheck("更新信息不是有效的 JSON 对象。");
            return;
        }
        const QJsonObject info = document.object();
        if (!info.value("version").isString() || !info.value("notes").isString()
            || !info.value("downloadUrl").isString()) {
            failCheck("更新信息缺少有效的 version、notes 或 downloadUrl 字段。");
            return;
        }

        const QString latestVersionText = info.value("version").toString().trimmed();
        const QString currentVersionText = QCoreApplication::applicationVersion();
        const QRegularExpression versionPattern("\\A[0-9]+\\.[0-9]+\\.[0-9]+\\z");
        const QVersionNumber latestVersion = QVersionNumber::fromString(latestVersionText);
        const QVersionNumber currentVersion = QVersionNumber::fromString(currentVersionText);
        if (!versionPattern.match(latestVersionText).hasMatch() || latestVersion.segmentCount() != 3
            || !versionPattern.match(currentVersionText).hasMatch() || currentVersion.segmentCount() != 3) {
            failCheck("版本号必须为三段数字，例如 1.0.0。");
            return;
        }
        const QUrl downloadUrl(info.value("downloadUrl").toString().trimmed(), QUrl::StrictMode);
        if (!downloadUrl.isValid() || downloadUrl.scheme() != "https" || downloadUrl.host().isEmpty()) {
            failCheck("更新信息中的下载地址必须为有效的 HTTPS 地址。");
            return;
        }
        // sections、releaseUrl、installerUrl 为可选字段，缺失或无效时使用默认值，兼容旧格式清单。
        QVector<UpdateNoteSection> sections;
        const QJsonArray sectionArray = info.value("sections").toArray();
        for (const QJsonValue &sectionValue : sectionArray) {
            const QJsonObject sectionObject = sectionValue.toObject();
            UpdateNoteSection section;
            section.title = sectionObject.value("title").toString().trimmed();
            const QJsonArray itemArray = sectionObject.value("items").toArray();
            for (const QJsonValue &itemValue : itemArray) {
                const QString item = itemValue.toString().trimmed();
                if (!item.isEmpty()) {
                    section.items.append(item);
                }
            }
            if (!section.title.isEmpty() && !section.items.isEmpty()) {
                sections.append(section);
            }
        }
        // 仅完整校验成功的结果可以替换缓存，断网或清单异常时保留已发现的新版本。
        if (QVersionNumber::compare(latestVersion, currentVersion) > 0) {
            m_availableUpdateVersion = latestVersionText;
            m_availableUpdateNotes = info.value("notes").toString().trimmed();
            m_availableUpdateUrl = downloadUrl;
            m_availableReleaseUrl = optionalHttpsUrl(info, "releaseUrl",
                                                     QUrl(QString::fromLatin1(kReleaseTagUrl).arg(latestVersionText)));
            m_availableInstallerUrl = optionalHttpsUrl(info, "installerUrl",
                                                       QUrl(QString::fromLatin1(kInstallerUrl).arg(latestVersionText)));
            m_availablePatchUrl = optionalHttpsUrl(info, "patchUrl", QUrl());
            m_availableMinPatchBaseVersion = info.value("minPatchBaseVersion").toString().trimmed();
            m_availableUpdateSections = sections;
        } else {
            m_availableUpdateVersion.clear();
            m_availableUpdateNotes.clear();
            m_availableUpdateUrl = QUrl();
            m_availableReleaseUrl = QUrl();
            m_availableInstallerUrl = QUrl();
            m_availablePatchUrl = QUrl();
            m_availableMinPatchBaseVersion.clear();
            m_availableUpdateSections.clear();
        }
        finishUpdateCheck();
    });
    timeout->start(10000);
}

void MainWindow::finishUpdateCheck(const QString &errorMessage)
{
    Diagnostics::event("update.check_finished", {{"error", errorMessage}, {"available_version", m_availableUpdateVersion},
        {"installer_url", m_availableInstallerUrl.toString()}}, !errorMessage.isEmpty());
    const bool interactive = m_updateCheckInteractive;
    m_updateCheckInProgress = false;
    m_updateCheckInteractive = false;
    updateUpdateIndicators();
    if (m_isClosing) {
        return;
    }
    if (errorMessage.isEmpty() && !m_availableUpdateVersion.isEmpty() && m_config.silentUpdate
        && !isReadyInstallerCurrent() && m_installerDownloadVersion != m_availableUpdateVersion) {
        startInstallerDownload(false);
    }
    if (!interactive) {
        return;
    }
    if (!errorMessage.isEmpty()) {
        RoundedMessageBox::warning(this, "检查更新失败", errorMessage);
    } else if (m_availableUpdateVersion.isEmpty()) {
        showUpdateHistoryLink(QString("当前已是最新版本（%1）。").arg(QCoreApplication::applicationVersion()));
    } else {
        showAvailableUpdate();
    }
}

void MainWindow::showAvailableUpdate()
{
    if (m_isClosing || m_updateDialogOpen || m_availableUpdateVersion.isEmpty()) {
        return;
    }
    // 对话框会运行嵌套事件循环，保留本次展示的内容，避免后台结果替换显示信息。
    const QString version = m_availableUpdateVersion;
    const QString notes = m_availableUpdateNotes;
    const QVector<UpdateNoteSection> sections = m_availableUpdateSections;
    const QUrl historyUrl = m_availableUpdateUrl;
    const QUrl releaseUrl = m_availableReleaseUrl.isValid() ? m_availableReleaseUrl : m_availableUpdateUrl;
    m_updateDialogOpen = true;
    updateUpdateIndicators();

    RoundedDialog dialog(this);
    Ui::UpdateDialog ui;
    ui.setupUi(&dialog);
    dialog.setWindowFlags(dialog.windowFlags() & ~Qt::WindowContextHelpButtonHint);
    ui.titleLabel->setText(QString("新版本 v%1").arg(version));
    ui.currentVersionLabel->setText(QString("当前版本 v%1").arg(QCoreApplication::applicationVersion()));
    auto *notesWidget = ui.notesWidget;
    auto *notesLayout = ui.notesLayout;
    auto *releasePageButton = ui.releasePageButton;
    if (!notes.isEmpty() || sections.isEmpty()) {
        auto *summaryLabel = new QLabel(notes.isEmpty() ? QString("暂无更新说明。") : notes, notesWidget);
        summaryLabel->setTextFormat(Qt::PlainText);
        summaryLabel->setWordWrap(true);
        summaryLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
        if (!sections.isEmpty()) {
            summaryLabel->setProperty("role", "muted");
        }
        notesLayout->addWidget(summaryLabel);
    }
    for (const UpdateNoteSection &section : sections) {
        auto *sectionButton = new QToolButton(notesWidget);
        sectionButton->setObjectName("sectionButton");
        sectionButton->setText(QString("%1（%2）").arg(section.title).arg(section.items.size()));
        sectionButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        sectionButton->setArrowType(Qt::RightArrow);
        sectionButton->setCheckable(true);
        sectionButton->setAutoRaise(true);
        sectionButton->setCursor(Qt::PointingHandCursor);
        QFont sectionFont = sectionButton->font();
        sectionFont.setPointSize(sectionFont.pointSize() + 1);
        sectionFont.setBold(true);
        sectionButton->setFont(sectionFont);

        QStringList itemsHtml;
        for (const QString &item : section.items) {
            itemsHtml.append(QString("<li>%1</li>").arg(item.toHtmlEscaped()));
        }
        auto *itemsLabel = new QLabel(QString("<ul style=\"margin-top:0px; margin-bottom:0px; -qt-list-indent:1;\">%1</ul>")
                                          .arg(itemsHtml.join(QString())),
                                      notesWidget);
        itemsLabel->setTextFormat(Qt::RichText);
        itemsLabel->setWordWrap(true);
        itemsLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
        itemsLabel->setContentsMargins(18, 0, 0, 4);
        itemsLabel->setVisible(false);
        connect(sectionButton, &QToolButton::toggled, itemsLabel, [sectionButton, itemsLabel](bool expanded) {
            sectionButton->setArrowType(expanded ? Qt::DownArrow : Qt::RightArrow);
            itemsLabel->setVisible(expanded);
        });
        notesLayout->addWidget(sectionButton, 0, Qt::AlignLeft);
        notesLayout->addWidget(itemsLabel);
    }
    notesLayout->addStretch(1);
    connect(ui.linksLabel, &QLabel::linkActivated, this, [this, releaseUrl, historyUrl](const QString &link) {
        openUpdateUrl(link == "history" ? historyUrl : releaseUrl);
    });
    auto *progressBar = ui.progressBar;
    auto *statusLabel = ui.statusLabel;
    auto *cancelButton = ui.cancelButton;
    auto *installButton = ui.installButton;
    m_updateDialog = &dialog;
    m_updateDialogProgress = progressBar;
    m_updateDialogStatus = statusLabel;
    m_updateDialogInstallButton = installButton;
    if (isReadyInstallerCurrent()) {
        setUpdateDialogStatus(QString("安装包已下载并通过校验（%1），点击“更新”立即安装，程序会自动重启。")
                                  .arg(DownloadProgress::size(QFileInfo(m_readyInstallerPath).size())), 100);
    } else if (m_installerReply != nullptr) {
        setUpdateDialogStatus(m_installerProgressText.isEmpty() ? QString("正在连接下载服务器...") : m_installerProgressText,
                              m_installerProgressText.isEmpty() ? -1 : m_installerProgressPercent);
    } else {
        setUpdateDialogStatus("点击“更新”下载安装包，安装完成后程序会自动重启。", 0);
    }

    connect(releasePageButton, &QPushButton::clicked, this, [this, releaseUrl]() {
        openUpdateUrl(releaseUrl);
    });
    connect(cancelButton, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(installButton, &QPushButton::clicked, &dialog, [this, &dialog, installButton]() {
        if (isReadyInstallerCurrent()) {
            dialog.done(kInstallDialogResult);
            return;
        }
        m_installAfterDownload = true;
        installButton->setEnabled(false);
        installButton->setText("下载中...");
        startInstallerDownload(true);
    });

    const int result = dialog.exec();
    m_updateDialog.clear();
    m_updateDialogProgress.clear();
    m_updateDialogStatus.clear();
    m_updateDialogInstallButton.clear();
    m_updateDialogOpen = false;
    m_dismissedUpdateVersion = version;
    if (result != kInstallDialogResult) {
        m_installAfterDownload = false;
        // 用户取消时停止由对话框发起的下载；开启无感更新时保留后台下载。
        if (m_installerReply != nullptr && m_installerDownloadInteractive && !m_config.silentUpdate) {
            abortInstallerDownload();
        }
        m_installerDownloadInteractive = false;
    }
    updateUpdateIndicators();
    if (!m_isClosing && result == kInstallDialogResult) {
        installUpdateNow();
    }
}

void MainWindow::openUpdateUrl(const QUrl &url)
{
    const QUrl target = url.isValid() ? url : QUrl(QString::fromLatin1(kReleaseListUrl));
    if (!QDesktopServices::openUrl(target)) {
        RoundedMessageBox::warning(this, "打开页面失败", QString("请在浏览器中访问：\n%1").arg(target.toString()));
    }
}

void MainWindow::showUpdateHistoryLink(const QString &message)
{
    RoundedMessageBox box(this);
    box.setWindowTitle("检查更新");
    box.setIcon(QMessageBox::Information);
    box.setText(message);
    QPushButton *okButton = box.addButton("确定", QMessageBox::AcceptRole);
    QPushButton *historyButton = box.addButton("历史版本下载", QMessageBox::ActionRole);
    box.setDefaultButton(okButton);
    box.setEscapeButton(okButton);
    box.exec();
    if (!m_isClosing && box.clickedButton() == historyButton) {
        openUpdateUrl(QUrl(QString::fromLatin1(kReleaseListUrl)));
    }
}

bool MainWindow::isReadyInstallerCurrent() const
{
    return !m_readyInstallerPath.isEmpty() && !m_availableUpdateVersion.isEmpty()
        && m_readyInstallerVersion == m_availableUpdateVersion && QFileInfo::exists(m_readyInstallerPath);
}

void MainWindow::setUpdateDialogStatus(const QString &text, int percent)
{
    m_installerProgressText = text;
    m_installerProgressPercent = percent < 0 ? -1 : qBound(0, percent, 100);
    if (m_updateDialogStatus != nullptr) {
        m_updateDialogStatus->setText(text);
    }
    DownloadProgress::apply(m_updateDialogProgress.data(), m_installerProgressPercent);
    updateUpdateIndicators();
}

void MainWindow::startInstallerDownload(bool interactive)
{
    Diagnostics::event("update.download_requested", {{"interactive", interactive}, {"version", m_availableUpdateVersion}, {"url", m_availableInstallerUrl.toString()}});
    if (m_isClosing || m_availableUpdateVersion.isEmpty() || !m_availableInstallerUrl.isValid()) {
        return;
    }
    if (isReadyInstallerCurrent()) {
        m_installerDownloadInteractive = m_installerDownloadInteractive || interactive;
        finishInstallerDownload();
        return;
    }
    if (m_installerReply != nullptr && m_installerDownloadVersion == m_availableUpdateVersion) {
        m_installerDownloadInteractive = m_installerDownloadInteractive || interactive;
        return;
    }

    const bool installAfterDownload = m_installAfterDownload;
    abortInstallerDownload();
    m_installAfterDownload = installAfterDownload;
    m_installerDownloadVersion = m_availableUpdateVersion;
    const QVersionNumber currentVer = QVersionNumber::fromString(QCoreApplication::applicationVersion());
    m_installerDownloadIsPatch = canUsePatchUpdate(currentVer);
    m_installerDownloadUrl = m_installerDownloadIsPatch ? m_availablePatchUrl : m_availableInstallerUrl;
    m_installerDownloadInteractive = interactive;
    if (!QSslSocket::supportsSsl()) {
        failInstallerDownload("当前发布包缺少 HTTPS 支持，请补齐与 Qt 配套的 TLS 运行库。");
        return;
    }
    if (m_updateNetworkManager == nullptr) {
        m_updateNetworkManager = new QNetworkAccessManager(this);
    }
    requestInstallerChecksum();
}

void MainWindow::requestInstallerChecksum()
{
    // 增量包和完整安装器可能来自不同版本。直接下载与补丁失败回退都经过这里。
    if (!m_installerDownloadIsPatch) {
        const QRegularExpression version(R"((?:/releases/download/v?|/RemoteReleaseSync-)(\d+(?:\.\d+)+)(?=/|-))",
                                         QRegularExpression::CaseInsensitiveOption);
        auto matches = version.globalMatch(m_installerDownloadUrl.path());
        const auto expected = QVersionNumber::fromString(m_installerDownloadVersion);
        if (expected.isNull() || (!matches.hasNext() && !m_availablePatchUrl.isEmpty())) {
            failInstallerDownload("无法确认完整安装包版本，已保留当前版本。请稍后重试。");
            return;
        }
        while (matches.hasNext()) {
            if (QVersionNumber::fromString(matches.next().captured(1)) != expected) {
                failInstallerDownload("完整安装包与目标版本不一致，已保留当前版本。请稍后重试增量更新。");
                return;
            }
        }
    }
    const QUrl checksumUrl(m_installerDownloadUrl.toString() + ".sha256");
    QNetworkReply *reply = m_updateNetworkManager->get(makeDownloadRequest(checksumUrl));
    ProcessResourceMonitor::trackReply(m_resourceMonitor, reply, QStringLiteral("下载校验文件"));
    m_installerReply = reply;
    setUpdateDialogStatus("正在连接校验文件服务器...", -1);
    connect(reply, &QNetworkReply::downloadProgress, this, [this, reply](qint64 received, qint64 total) {
        if (m_installerReply != reply || m_isClosing
            || reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) return;
        setUpdateDialogStatus(QString("获取校验文件：%1").arg(DownloadProgress::text(received, total)),
                              DownloadProgress::percentage(received, total));
    });

    QTimer *timeout = new QTimer(reply);
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, reply, [reply]() {
        reply->setProperty("timedOut", true);
        reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, timeout]() {
        timeout->stop();
        reply->deleteLater();
        if (m_installerReply != reply) {
            return;
        }
        m_installerReply.clear();
        if (m_isClosing) {
            return;
        }
        const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() != QNetworkReply::NoError || statusCode != 200) {
            if (m_installerDownloadIsPatch && m_availableInstallerUrl.isValid() && m_availableInstallerUrl != m_installerDownloadUrl) {
                Diagnostics::event("update.patch_fallback", {{"reason", "checksum_fetch_failed"}, {"version", m_installerDownloadVersion}}, true);
                m_installerDownloadIsPatch = false;
                m_installerDownloadUrl = m_availableInstallerUrl;
                requestInstallerChecksum();
                return;
            }
            failInstallerDownload(describeDownloadError(reply));
            return;
        }
        // 校验文件格式为“摘要 *文件名”，只取开头的 64 位十六进制 SHA256。
        const QString content = QString::fromLatin1(reply->read(4096));
        const QRegularExpressionMatch match = QRegularExpression("\\A\\s*([0-9A-Fa-f]{64})(\\s|\\z)").match(content);
        if (!match.hasMatch()) {
            failInstallerDownload("安装包校验文件格式无效。");
            return;
        }
        requestInstallerFile(match.captured(1).toLower());
    });
    timeout->start(15000);
}

void MainWindow::requestInstallerFile(const QString &expectedSha256)
{
    Diagnostics::event("update.download_request", {{"url", m_installerDownloadUrl.toString()}, {"expected_sha256", expectedSha256}});
    const QString dirPath = updateDownloadDir();
    if (!QDir().mkpath(dirPath)) {
        failInstallerDownload(QString("无法创建临时目录：%1").arg(QDir::toNativeSeparators(dirPath)));
        return;
    }
    const QString partPath = QDir(dirPath).filePath(
        QString(m_installerDownloadIsPatch ? "RemoteReleaseSync-%1-windows-x64-patch.zip.part"
                                           : "RemoteReleaseSync-%1-windows-x64-setup.exe.part").arg(m_installerDownloadVersion));
    QFile::remove(partPath);
    m_installerFile = new QFile(partPath, this);
    if (!m_installerFile->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        failInstallerDownload(QString("无法写入临时文件：%1").arg(m_installerFile->errorString()));
        return;
    }
    m_installerHash.reset(new QCryptographicHash(QCryptographicHash::Sha256));

    QNetworkReply *reply = m_updateNetworkManager->get(makeDownloadRequest(m_installerDownloadUrl));
    ProcessResourceMonitor::trackReply(m_resourceMonitor, reply, QStringLiteral("下载安装包"));
    m_installerReply = reply;
    setUpdateDialogStatus("正在连接安装包下载服务器...", -1);

    // 只在长时间没有收到数据时中止，避免大文件在慢速网络下被误判超时。
    QTimer *stallTimer = new QTimer(reply);
    stallTimer->setSingleShot(true);
    connect(stallTimer, &QTimer::timeout, reply, [reply]() {
        reply->setProperty("timedOut", true);
        reply->abort();
    });
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        appendInstallerChunk(reply);
    });
    connect(reply, &QNetworkReply::downloadProgress, this, [this, reply, stallTimer](qint64 received, qint64 total) {
        if (m_installerReply != reply || m_isClosing) return;
        stallTimer->start(kInstallerStallTimeoutMs);
        if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) return;
        const QString stage = total > 0 && received >= total
            ? QString("正在完成下载与校验：%1")
            : (m_installerDownloadIsPatch ? QString("下载增量补丁：%1") : QString("下载安装包：%1"));
        setUpdateDialogStatus(stage.arg(DownloadProgress::text(received, total)), DownloadProgress::percentage(received, total));
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, stallTimer, expectedSha256]() {
        stallTimer->stop();
        reply->deleteLater();
        if (m_installerReply != reply) {
            return;
        }
        const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const bool succeeded = reply->error() == QNetworkReply::NoError && statusCode == 200 && appendInstallerChunk(reply);
        m_installerReply.clear();
        if (m_isClosing) {
            abortInstallerDownload();
            return;
        }
        if (!succeeded) {
            if (m_installerDownloadIsPatch && m_availableInstallerUrl.isValid() && m_availableInstallerUrl != m_installerDownloadUrl) {
                if (m_installerFile != nullptr) {
                    const QString failedPart = m_installerFile->fileName();
                    m_installerFile->close();
                    delete m_installerFile;
                    m_installerFile = nullptr;
                    QFile::remove(failedPart);
                }
                m_installerHash.reset();
                Diagnostics::event("update.patch_fallback", {{"reason", "patch_download_failed"}, {"version", m_installerDownloadVersion}}, true);
                m_installerDownloadIsPatch = false;
                m_installerDownloadUrl = m_availableInstallerUrl;
                requestInstallerChecksum();
                return;
            }
            failInstallerDownload(describeDownloadError(reply));
            return;
        }

        setUpdateDialogStatus(QString("正在校验安装包（%1）...").arg(DownloadProgress::size(m_installerFile->size())), -1);
        const QString partPath = m_installerFile->fileName();
        const bool flushed = m_installerFile->flush();
        m_installerFile->close();
        delete m_installerFile;
        m_installerFile = nullptr;
        const QString actualSha256 = QString::fromLatin1(m_installerHash->result().toHex());
        m_installerHash.reset();
        if (!flushed) {
            QFile::remove(partPath);
            failInstallerDownload("写入临时文件失败，请检查磁盘空间。");
            return;
        }
        if (actualSha256 != expectedSha256) {
            QFile::remove(partPath);
            failInstallerDownload("安装包 SHA256 校验失败，已删除下载的文件，请稍后重试。");
            return;
        }
        const QString finalPath = partPath.left(partPath.size() - QString(".part").size());
        QFile::remove(finalPath);
        if (!QFile::rename(partPath, finalPath)) {
            QFile::remove(partPath);
            failInstallerDownload(QString("无法保存安装包：%1").arg(QDir::toNativeSeparators(finalPath)));
            return;
        }
        m_readyInstallerPath = finalPath;
        m_readyInstallerVersion = m_installerDownloadVersion;
        m_readyInstallerIsPatch = m_installerDownloadIsPatch;
        finishInstallerDownload();
    });
    stallTimer->start(kInstallerStallTimeoutMs);
}

bool MainWindow::appendInstallerChunk(QNetworkReply *reply)
{
    if (m_installerReply != reply || m_installerFile == nullptr || !m_installerHash) {
        return false;
    }
    // 自动跟随重定向时，跳转响应的内容不属于安装包。
    if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) {
        reply->readAll();
        return true;
    }
    const QByteArray chunk = reply->readAll();
    if (chunk.isEmpty()) {
        return true;
    }
    if (m_installerFile->size() + chunk.size() > kMaxInstallerBytes) {
        reply->setProperty("tooLarge", true);
        reply->abort();
        return false;
    }
    if (m_installerFile->write(chunk) != chunk.size()) {
        reply->setProperty("writeFailed", true);
        reply->abort();
        return false;
    }
    m_installerHash->addData(chunk);
    return true;
}

void MainWindow::abortInstallerDownload()
{
    if (m_installerReply) Diagnostics::event("update.download_abort", {{"version", m_installerDownloadVersion}, {"url", m_installerDownloadUrl.toString()}});
    if (m_installerReply != nullptr) {
        QNetworkReply *reply = m_installerReply;
        m_installerReply.clear();
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }
    if (m_installerFile != nullptr) {
        const QString partPath = m_installerFile->fileName();
        m_installerFile->close();
        delete m_installerFile;
        m_installerFile = nullptr;
        QFile::remove(partPath);
    }
    m_installerHash.reset();
    m_installerDownloadVersion.clear();
    m_installerDownloadUrl = QUrl();
    m_installerDownloadInteractive = false;
    m_installAfterDownload = false;
    m_installerProgressText.clear();
    m_installerProgressPercent = 0;
    updateUpdateIndicators();
}

void MainWindow::failInstallerDownload(const QString &errorMessage)
{
    Diagnostics::event("update.download_failed", {{"version", m_installerDownloadVersion}, {"url", m_installerDownloadUrl.toString()}, {"error", errorMessage}}, true);
    const bool interactive = m_installerDownloadInteractive;
    abortInstallerDownload();
    if (m_isClosing) {
        return;
    }
    if (m_updateDialog != nullptr) {
        setUpdateDialogStatus(QString("下载失败：%1").arg(errorMessage), 0);
        if (m_updateDialogInstallButton != nullptr) {
            m_updateDialogInstallButton->setEnabled(true);
            m_updateDialogInstallButton->setText("重试");
        }
    } else if (interactive) {
        RoundedMessageBox::warning(this, "下载更新失败", errorMessage);
    } else {
        statusBar()->showMessage(QString("后台下载更新失败，将在下次检查时重试：%1").arg(errorMessage.section('\n', 0, 0)), 8000);
    }
}

void MainWindow::finishInstallerDownload()
{
    Diagnostics::event("update.download_completed", {{"version", m_installerDownloadVersion}, {"path", m_installerFile ? m_installerFile->fileName() : QString()}});
    const bool installNow = m_installAfterDownload;
    m_installerDownloadVersion.clear();
    m_installerDownloadUrl = QUrl();
    m_installerDownloadInteractive = false;
    m_installAfterDownload = false;
    if (m_isClosing) {
        return;
    }
    if (installNow && m_updateDialog != nullptr) {
        setUpdateDialogStatus(QString("安装包已下载并通过校验（%1），正在准备安装...")
                                  .arg(DownloadProgress::size(QFileInfo(m_readyInstallerPath).size())), 100);
        m_updateDialog->done(kInstallDialogResult);
        return;
    }
    setUpdateDialogStatus(QString("安装包已下载并通过校验（%1），点击“更新”立即安装，程序会自动重启。")
                              .arg(DownloadProgress::size(QFileInfo(m_readyInstallerPath).size())), 100);
    if (m_updateDialog != nullptr) {
        if (m_updateDialogInstallButton != nullptr) {
            m_updateDialogInstallButton->setEnabled(true);
            m_updateDialogInstallButton->setText("更新");
        }
    }
    if (m_config.silentUpdate) {
        statusBar()->showMessage(QString("新版本 %1 已下载，将在没有同步任务时自动安装。").arg(m_readyInstallerVersion), 8000);
        QTimer::singleShot(0, this, [this]() {
            installSilentUpdateIfIdle();
        });
    }
}

bool MainWindow::canUsePatchUpdate(const QVersionNumber &currentVersion) const
{
    if (!m_availablePatchUrl.isValid() || m_availablePatchUrl.scheme() != QStringLiteral("https")) {
        return false;
    }
    if (!m_availableMinPatchBaseVersion.isEmpty()) {
        const QVersionNumber minBase = QVersionNumber::fromString(m_availableMinPatchBaseVersion);
        if (!minBase.isNull() && QVersionNumber::compare(currentVersion, minBase) < 0) {
            return false;
        }
    }
    const QString appDir = QCoreApplication::applicationDirPath();
    return QFileInfo::exists(QDir(appDir).filePath(QStringLiteral("Qt5Core.dll")));
}

bool MainWindow::launchPatchUpdater(bool silent, QString *errorMessage)
{
#ifdef Q_OS_WIN
    const QString appDir = QDir::toNativeSeparators(QCoreApplication::applicationDirPath());
    const bool writable = isDirectoryWritable(appDir);
    if (silent && !writable) {
        if (errorMessage) *errorMessage = QString("程序目录没有写入权限：%1").arg(appDir);
        return false;
    }
    const QString scriptPath = QDir::toNativeSeparators(QDir(updateDownloadDir()).filePath(QStringLiteral("apply-patch.ps1")));
    const QString logPath = QDir::toNativeSeparators(QDir(updateDownloadDir()).filePath(QStringLiteral("patch-install.log")));
    const QString patchScript = QString::fromUtf8(R"PS(param([int]$ParentPid, [string]$PatchZip, [string]$AppDir, [string]$Relaunch, [string]$LogFile)
$ErrorActionPreference = 'Stop'
function Write-Log([string]$m) { Add-Content -LiteralPath $LogFile -Value ("[" + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + "] " + $m) -Encoding UTF8 }
try {
  Write-Log "Applying patch $PatchZip to $AppDir (parent=$ParentPid, relaunch=$Relaunch)"
  for ($i = 0; $i -lt 80; $i++) {
    if (!(Get-Process -Id $ParentPid -ErrorAction SilentlyContinue)) { break }
    Start-Sleep -Milliseconds 250
  }
  Add-Type -AssemblyName System.IO.Compression
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  $extractDir = Join-Path ([System.IO.Path]::GetTempPath()) ("synctool-patch-" + [Guid]::NewGuid().ToString('N'))
  New-Item -ItemType Directory -Path $extractDir -Force | Out-Null
  try {
    [System.IO.Compression.ZipFile]::ExtractToDirectory($PatchZip, $extractDir)
    $exeCandidate = Join-Path $extractDir 'RemoteReleaseSync.exe'
    if (!(Test-Path -LiteralPath $exeCandidate -PathType Leaf)) { throw 'Missing RemoteReleaseSync.exe in patch zip' }
    Get-ChildItem -LiteralPath $extractDir -Recurse -File | ForEach-Object {
      $rel = $_.FullName.Substring($extractDir.Length).TrimStart('\', '/')
      $dest = Join-Path $AppDir $rel
      $destParent = Split-Path -Parent $dest
      if ($destParent -and !(Test-Path -LiteralPath $destParent)) { New-Item -ItemType Directory -Path $destParent -Force | Out-Null }
      $copied = $false
      for ($try = 0; $try -lt 20; $try++) {
        try { Copy-Item -LiteralPath $_.FullName -Destination $dest -Force; $copied = $true; break }
        catch { Start-Sleep -Milliseconds 300 }
      }
      if (!$copied) { throw "Cannot overwrite file: $dest" }
    }
    Write-Log 'Patch files copied successfully.'
  } finally {
    Remove-Item -LiteralPath $extractDir -Recurse -Force -ErrorAction SilentlyContinue
  }
  $exePath = Join-Path $AppDir 'RemoteReleaseSync.exe'
  $launchArgs = if ($Relaunch -eq 'hidden') { @('--startup', '--updated') } else { @('--updated') }
  Start-Process -FilePath $exePath -ArgumentList $launchArgs -WorkingDirectory $AppDir
  Write-Log 'Relaunched updated application.'
} catch {
  Write-Log ("ERROR: " + $_.Exception.Message)
  exit 1
}
)PS");
    QSaveFile scriptFile(scriptPath);
    if (!scriptFile.open(QIODevice::WriteOnly)) {
        if (errorMessage) *errorMessage = QString("无法写入补丁脚本：%1").arg(scriptFile.errorString());
        return false;
    }
    const char utf8Bom[3] = {static_cast<char>(0xEF), static_cast<char>(0xBB), static_cast<char>(0xBF)};
    scriptFile.write(utf8Bom, 3);
    scriptFile.write(patchScript.toUtf8());
    if (!scriptFile.commit()) {
        if (errorMessage) *errorMessage = QString("无法保存补丁脚本：%1").arg(scriptPath);
        return false;
    }

    const QString parameters = QStringLiteral(
        "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"%1\" "
        "-ParentPid %2 -PatchZip \"%3\" -AppDir \"%4\" -Relaunch %5 -LogFile \"%6\"")
                                   .arg(scriptPath)
                                   .arg(QCoreApplication::applicationPid())
                                   .arg(QDir::toNativeSeparators(m_readyInstallerPath))
                                   .arg(appDir)
                                   .arg(isVisible() ? QStringLiteral("show") : QStringLiteral("hidden"))
                                   .arg(logPath);
    const LPCWSTR verb = writable ? L"open" : L"runas";
    const HINSTANCE result = ShellExecuteW(nullptr,
                                           verb,
                                           L"powershell.exe",
                                           reinterpret_cast<LPCWSTR>(parameters.utf16()),
                                           nullptr,
                                           SW_HIDE);
    if (reinterpret_cast<INT_PTR>(result) <= 32) {
        if (errorMessage) *errorMessage = QString("无法启动补丁更新脚本（错误码 %1）。").arg(static_cast<qlonglong>(reinterpret_cast<INT_PTR>(result)));
        return false;
    }
    return true;
#else
    Q_UNUSED(silent);
    if (errorMessage) *errorMessage = QString("当前系统不支持自动补丁更新。");
    return false;
#endif
}

bool MainWindow::ensureRcloneComponentAvailable(QWidget *dialogParent)
{
    if (!SyncWorker::findRcloneExecutable().isEmpty()) {
        return true;
    }
    QWidget *parentWidget = dialogParent ? dialogParent : this;
    const auto answer = RoundedMessageBox::question(
        parentWidget,
        QStringLiteral("下载 rclone 组件"),
        QStringLiteral("为减小主安装包体积，软件默认未内置 rclone（约 28.5 MB）。\n"
                       "是否现在自动下载并安装 rclone v1.76.0？（仅首次需要下载，后续升级软件无需重复下载）"));
    if (answer != QMessageBox::Yes) {
        return false;
    }
    if (!QSslSocket::supportsSsl()) {
        RoundedMessageBox::warning(parentWidget, QStringLiteral("无法下载 rclone"),
                                   QStringLiteral("当前环境缺少 HTTPS 支持，无法自动下载 rclone 组件。"));
        return false;
    }
    if (m_updateNetworkManager == nullptr) {
        m_updateNetworkManager = new QNetworkAccessManager(this);
    }

    const QString targetDir = SyncWorker::managedRcloneDir();
    if (!QDir().mkpath(targetDir)) {
        RoundedMessageBox::warning(parentWidget, QStringLiteral("无法下载 rclone"),
                                   QStringLiteral("无法创建组件目录：%1").arg(QDir::toNativeSeparators(targetDir)));
        return false;
    }
    const QString partPath = QDir(targetDir).filePath(QStringLiteral("rclone-1.76.0-windows-x64.zip.part"));
    QFile::remove(partPath);
    QFile archiveFile(partPath);
    if (!archiveFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        RoundedMessageBox::warning(parentWidget, QStringLiteral("无法下载 rclone"),
                                   QStringLiteral("无法写入临时文件：%1").arg(archiveFile.errorString()));
        return false;
    }

    RoundedDialog progressDialog(parentWidget);
    progressDialog.setWindowTitle(QStringLiteral("下载 rclone 组件"));
    progressDialog.setModal(true);
    progressDialog.resize(440, 140);
    auto *box = new QVBoxLayout(&progressDialog);
    auto *statusLabel = new QLabel(QStringLiteral("正在连接组件下载服务器..."), &progressDialog);
    statusLabel->setWordWrap(true);
    auto *progressBar = new QProgressBar(&progressDialog);
    progressBar->setRange(0, 0);
    auto *cancelBtn = new QPushButton(QStringLiteral("取消"), &progressDialog);
    box->addWidget(statusLabel);
    box->addWidget(progressBar);
    box->addWidget(cancelBtn, 0, Qt::AlignRight);

    QCryptographicHash hasher(QCryptographicHash::Sha256);
    bool canceled = false;
    bool downloadOk = false;
    QString failReason;

    QNetworkReply *reply = m_updateNetworkManager->get(makeDownloadRequest(QUrl(QString::fromLatin1(kRcloneComponentUrl))));
    ProcessResourceMonitor::trackReply(m_resourceMonitor, reply, QStringLiteral("下载 rclone 组件"));
    QTimer stallTimer(&progressDialog);
    stallTimer.setSingleShot(true);
    connect(&stallTimer, &QTimer::timeout, reply, [reply]() {
        reply->setProperty("timedOut", true);
        reply->abort();
    });
    connect(cancelBtn, &QPushButton::clicked, &progressDialog, [&]() {
        canceled = true;
        reply->abort();
        progressDialog.reject();
    });
    connect(reply, &QNetworkReply::readyRead, &progressDialog, [&]() {
        if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) {
            reply->readAll();
            return;
        }
        const QByteArray chunk = reply->readAll();
        if (chunk.isEmpty()) return;
        if (archiveFile.size() + chunk.size() > kMaxRcloneArchiveBytes) {
            failReason = QStringLiteral("组件压缩包体积异常。");
            reply->abort();
            return;
        }
        if (archiveFile.write(chunk) != chunk.size()) {
            failReason = QStringLiteral("写入磁盘失败：%1").arg(archiveFile.errorString());
            reply->abort();
            return;
        }
        hasher.addData(chunk);
    });
    connect(reply, &QNetworkReply::downloadProgress, &progressDialog, [&](qint64 received, qint64 total) {
        stallTimer.start(kInstallerStallTimeoutMs);
        if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) return;
        statusLabel->setText(QStringLiteral("正在下载 rclone v1.76.0：%1").arg(DownloadProgress::text(received, total)));
        DownloadProgress::apply(progressBar, DownloadProgress::percentage(received, total));
    });
    connect(reply, &QNetworkReply::finished, &progressDialog, [&]() {
        stallTimer.stop();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 200 && reply->error() == QNetworkReply::NoError) {
            const QByteArray rest = reply->readAll();
            if (!rest.isEmpty() && archiveFile.write(rest) == rest.size()) {
                hasher.addData(rest);
            }
            downloadOk = archiveFile.flush();
        } else if (!canceled && failReason.isEmpty()) {
            failReason = describeDownloadError(reply);
        }
        reply->deleteLater();
        progressDialog.accept();
    });
    stallTimer.start(kInstallerStallTimeoutMs);
    progressDialog.exec();
    archiveFile.close();

    if (canceled) {
        QFile::remove(partPath);
        return false;
    }
    if (!downloadOk) {
        QFile::remove(partPath);
        RoundedMessageBox::warning(parentWidget, QStringLiteral("下载 rclone 失败"),
                                   failReason.isEmpty() ? QStringLiteral("下载未完成，请稍后重试。") : failReason);
        return false;
    }

    const QString actualHash = QString::fromLatin1(hasher.result().toHex()).toLower();
    if (actualHash != QString::fromLatin1(kRcloneComponentSha256)) {
        QFile::remove(partPath);
        RoundedMessageBox::warning(parentWidget, QStringLiteral("校验 rclone 失败"),
                                   QStringLiteral("下载的 rclone 压缩包 SHA256 校验未通过，已删除临时文件，请稍后重试。"));
        return false;
    }

    const QString zipPath = QDir(targetDir).filePath(QStringLiteral("rclone-1.76.0-windows-x64.zip"));
    QFile::remove(zipPath);
    if (!QFile::rename(partPath, zipPath)) {
        QFile::remove(partPath);
        RoundedMessageBox::warning(parentWidget, QStringLiteral("安装 rclone 失败"),
                                   QStringLiteral("无法保存压缩包到组件目录。"));
        return false;
    }

#ifdef Q_OS_WIN
    QProcess extract;
    extract.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
    const QString extractCmd = QStringLiteral(
        "Add-Type -AssemblyName System.IO.Compression; "
        "Add-Type -AssemblyName System.IO.Compression.FileSystem; "
        "$z = '%1'; $d = '%2'; "
        "$arc = [System.IO.Compression.ZipFile]::OpenRead($z); "
        "try { foreach ($e in $arc.Entries) { "
        "  if ([string]::IsNullOrEmpty($e.Name)) { continue }; "
        "  $dest = Join-Path $d $e.FullName; "
        "  $p = Split-Path -Parent $dest; if ($p -and !(Test-Path $p)) { New-Item -ItemType Directory -Path $p -Force | Out-Null }; "
        "  [System.IO.Compression.ZipFileExtensions]::ExtractToFile($e, $dest, $true) "
        "} } finally { $arc.Dispose() }")
                                   .arg(QString(QDir::toNativeSeparators(zipPath)).replace(QLatin1Char('\''), QStringLiteral("''")),
                                        QString(QDir::toNativeSeparators(targetDir)).replace(QLatin1Char('\''), QStringLiteral("''")));
    extract.start(QStringLiteral("powershell.exe"),
                  {QStringLiteral("-NoProfile"), QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                   QStringLiteral("-WindowStyle"), QStringLiteral("Hidden"), QStringLiteral("-Command"), extractCmd});
    const bool finished = extract.waitForFinished(60000) && extract.exitCode() == 0;
    QFile::remove(zipPath);
    if (!finished || SyncWorker::findRcloneExecutable().isEmpty()) {
        RoundedMessageBox::warning(parentWidget, QStringLiteral("解压 rclone 失败"),
                                   QStringLiteral("组件解压未成功，请检查磁盘空间后重试。"));
        return false;
    }
    statusBar()->showMessage(QStringLiteral("rclone v1.76.0 组件已安装完成"), 5000);
    return true;
#else
    QFile::remove(zipPath);
    return false;
#endif
}

bool MainWindow::launchInstaller(bool silent, QString *errorMessage)
{
    Diagnostics::event("update.install_requested", {{"silent", silent}, {"version", m_readyInstallerVersion}, {"path", m_readyInstallerPath},
        {"patch", m_readyInstallerIsPatch}, {"directory", QCoreApplication::applicationDirPath()}});
    if (m_remoteDebugger && m_remoteDebugger->isDeploying()) {
        if (errorMessage) *errorMessage = "远程部署正在进行，请等待完成后再更新本程序。";
        return false;
    }
    if (m_readyInstallerIsPatch) {
        return launchPatchUpdater(silent, errorMessage);
    }
#ifdef Q_OS_WIN
    const QString appDir = QDir::toNativeSeparators(QCoreApplication::applicationDirPath());
    const bool writable = isDirectoryWritable(appDir);
    if (silent && !writable) {
        *errorMessage = QString("程序目录没有写入权限：%1").arg(appDir);
        return false;
    }
    // 安装到当前程序所在目录；安装程序等待本程序退出后替换文件，并按当前窗口状态重启程序。
    QStringList arguments;
    arguments << (silent ? "/VERYSILENT" : "/SILENT") << "/SUPPRESSMSGBOXES" << "/NORESTART" << "/SP-"
              << QString("/DIR=\"%1\"").arg(appDir)
              << QString("/RELAUNCH=%1").arg(isVisible() ? "show" : "hidden")
              << QString("/LOG=\"%1\"").arg(QDir::toNativeSeparators(QDir(updateDownloadDir()).filePath("install.log")));
    if (!writable) {
        // 目录需要管理员权限时让安装程序请求提升权限。
        arguments << "/ALLUSERS";
    }
    const QString installerPath = QDir::toNativeSeparators(m_readyInstallerPath);
    const QString parameters = arguments.join(' ');
    const HINSTANCE result = ShellExecuteW(nullptr,
                                           L"open",
                                           reinterpret_cast<LPCWSTR>(installerPath.utf16()),
                                           reinterpret_cast<LPCWSTR>(parameters.utf16()),
                                           nullptr,
                                           SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(result) <= 32) {
        *errorMessage = QString("无法启动安装程序（错误码 %1）。").arg(static_cast<qlonglong>(reinterpret_cast<INT_PTR>(result)));
        return false;
    }
    return true;
#else
    Q_UNUSED(silent);
    *errorMessage = QString("当前系统不支持自动安装更新。");
    return false;
#endif
}

void MainWindow::installUpdateNow()
{
    if (m_isClosing || m_isInstallingUpdate || !isReadyInstallerCurrent()) {
        return;
    }
    if (hasRunningWorkers()
        && RoundedMessageBox::question(this, "安装更新", "当前有同步任务正在运行，安装更新会停止这些任务。是否继续？")
               != QMessageBox::Yes) {
        return;
    }
    QString error;
    if (!launchInstaller(false, &error)) {
        RoundedMessageBox::warning(this, "安装更新失败", QString("%1\n可前往发布页手动下载安装包。").arg(error));
        return;
    }
    m_isInstallingUpdate = true;
    realExit();
}

bool MainWindow::installSilentUpdateIfIdle()
{
    if (m_isClosing || m_isInstallingUpdate || !m_config.silentUpdate || !isReadyInstallerCurrent()
        || m_silentInstallFailedVersion == m_readyInstallerVersion || m_updateDialogOpen
        || hasRunningWorkers() || (m_remoteDebugger && m_remoteDebugger->isDeploying())
        || m_pendingSyncAfterCurrentRun || (isVisible() && isActiveWindow())
        || QApplication::activeModalWidget() != nullptr || QApplication::activePopupWidget() != nullptr) {
        return false;
    }
    QString error;
    if (!launchInstaller(true, &error)) {
        // 同一版本不再反复尝试，用户仍可通过“检查更新”手动安装。
        m_silentInstallFailedVersion = m_readyInstallerVersion;
        statusBar()->showMessage(QString("无感更新未执行：%1").arg(error), 10000);
        return false;
    }
    m_isInstallingUpdate = true;
    realExit();
    return true;
}

void MainWindow::updateUpdateIndicators()
{
    const bool hasUpdate = !m_availableUpdateVersion.isEmpty();
    m_ui->checkUpdatesAction->setEnabled(!m_isClosing && (!m_updateCheckInProgress || hasUpdate));
    m_ui->checkUpdatesAction->setText(hasUpdate
        ? QString("发现新版本 %1...").arg(m_availableUpdateVersion)
        : (m_updateCheckInProgress ? QString("正在检查更新...") : QString("检查更新...")));
    m_ui->checkUpdatesAction->setToolTip(hasUpdate
        ? QString("发现版本 %1，点击查看更新说明并选择是否更新。").arg(m_availableUpdateVersion)
        : QString("手动检查软件更新；程序每 2 小时自动检查一次。"));
    m_ui->updateNoticeLabel->setVisible(hasUpdate && !m_isClosing);
    const bool downloading = m_installerReply != nullptr && !m_installerProgressText.isEmpty();
    const QString notice = downloading ? m_installerProgressText : QString("发现新版本 %1").arg(m_availableUpdateVersion);
    m_ui->updateNoticeLabel->setText(hasUpdate
        ? QString("<a href=\"update\">%1</a>").arg(notice.toHtmlEscaped()) : QString());
    m_ui->updateNoticeLabel->setToolTip(downloading ? m_installerProgressText : m_ui->checkUpdatesAction->toolTip());
}

void MainWindow::stopUpdateChecks()
{
    if (m_updateCheckTimer != nullptr) {
        m_updateCheckTimer->stop();
    }
    m_updateCheckInProgress = false;
    m_updateCheckInteractive = false;
    if (m_updateReply != nullptr) {
        m_updateReply->abort();
        m_updateReply.clear();
    }
    abortInstallerDownload();
}

void MainWindow::onReleaseDirEditFinished(bool explicitSelection)
{
    if (m_isClosing) return;
    const QString path = normalizePathForUi(m_releaseDirEdit->currentText());
    if (path == normalizePathForUi(m_config.releaseDir)
        && (!explicitSelection || path.isEmpty() || path == m_config.releaseDirHistory.value(0))) {
        return;
    }
    if (!path.isEmpty()) {
        addToReleaseDirHistory(path);
    }
    saveConfiguration();
}

void MainWindow::addToReleaseDirHistory(const QString &path)
{
    const QString normalized = normalizePathForUi(path);
    if (normalized.isEmpty()) {
        return;
    }

    // 移除已存在的相同路径（稍后会添加到最前面）
    removeMatchingReleaseDirs(m_config.releaseDirHistory, normalized);

    // 插入到最前面
    m_config.releaseDirHistory.prepend(normalized);

    // 限制历史记录数量
    while (m_config.releaseDirHistory.size() > kMaxReleaseDirHistory) {
        m_config.releaseDirHistory.removeLast();
    }

    refreshReleaseDirHistory(normalized);
}

void MainWindow::removeReleaseDirHistory(const QString &path)
{
    if (m_isClosing || path.trimmed().isEmpty()) return;
    AppConfig updated = m_config;
    if (!removeMatchingReleaseDirs(updated.releaseDirHistory, normalizePathForUi(path))) return;

    const QString currentText = m_releaseDirEdit->currentText();
    {
        const QSignalBlocker editor(m_releaseDirEdit->lineEdit());
        m_releaseDirEdit->hidePopup();
    }
    // 只保存历史变更，避免把尚未提交的输入当作新的同步目录。
    QString error;
    if (!ConfigManager::save(m_configPath, updated, &error)) {
        Diagnostics::event("config.write_failed", {{"path", m_configPath}, {"error", error}}, true);
        RoundedMessageBox::warning(this, "保存失败", QString("配置文件写入失败：%1").arg(error));
        return;
    }
    m_config.releaseDirHistory = updated.releaseDirHistory;
    refreshReleaseDirHistory(currentText);
    statusBar()->showMessage("已移除 Release 目录历史记录", 3000);
}

void MainWindow::refreshReleaseDirHistory(const QString &currentText)
{
    QSignalBlocker blocker(m_releaseDirEdit);
    m_releaseDirEdit->clear();
    m_releaseDirEdit->addItems(m_config.releaseDirHistory);
    const int currentIndex = m_releaseDirEdit->findText(currentText, Qt::MatchExactly);
    m_releaseDirEdit->setCurrentIndex(currentIndex);
    if (currentIndex < 0) m_releaseDirEdit->setEditText(currentText);
}

void MainWindow::loadConfiguration()
{
    m_config = ConfigManager::load(m_configPath);
    // Preserve the former spin box's limits before starting the polling timer.
    m_config.scanIntervalSeconds = qBound(1, m_config.scanIntervalSeconds, 3600);
    const bool systemAutoStartEnabled = m_manageSystemStartup && isSystemAutoStartEnabled();
    if (m_manageSystemStartup && m_config.startWithSystem && !systemAutoStartEnabled) {
        QString error;
        if (!setSystemAutoStartEnabled(true, &error)) {
            m_config.startWithSystem = false;
        }
    } else if (m_manageSystemStartup && !m_config.startWithSystem && systemAutoStartEnabled) {
        m_config.startWithSystem = true;
    }
    applyConfigToUi();
}

void MainWindow::applyConfigToUi()
{
    m_feedback->setNotifications(m_config.feedbackNotifications, m_config.feedbackPreview);
    applyHostTableColumnWidths();
    updateSettingsSummary();
    updateSyncProgressIndicators();
    applyActiveProfileToUi();
}

void MainWindow::applyActiveProfileToUi()
{
    if (m_config.fileTypes.isEmpty()) {
        m_config.fileTypes = QStringList() << "dll" << "exe" << "pdb";
    }
    refreshReleaseProfilesUi();
    m_ui->exclusionsEdit->setPlainText(m_config.excludedFilePatterns.join('\n'));
    m_ui->exclusionsError->hide();
    refreshReleaseDirHistory(normalizePathForUi(m_config.releaseDir));
    refreshTypeList();
    refreshCopySettingsUi();
    refreshRuleTable();
    refreshHostTable();
    clearHostEditor();
}

void MainWindow::applyHostTableColumnWidths()
{
    if (!m_hostTable) return;
    m_isApplyingColumnWidths = true;
    const int progressDefault = qMax(140, m_hostTable->fontMetrics().horizontalAdvance("100%") + 40);
    const int linkWidth = qMax(120, m_hostTable->fontMetrics().horizontalAdvance("缓存 100 Mbps") + 24);
    const QVector<int> defaults{108, 100, 190, 76, progressDefault, 84, 182, 140, linkWidth, 70};
    const int savedCount = m_config.hostTableColumnWidths.size();
    const bool useSaved = (savedCount >= kLinkColumn && savedCount <= kHostTableColumnCount)
        && std::all_of(m_config.hostTableColumnWidths.cbegin(), m_config.hostTableColumnWidths.cend(),
                       [](int width) { return width >= kHostTableMinColumnWidth; });
    for (int col = 0; col < kHostTableColumnCount; ++col) {
        const int width = useSaved && col < savedCount ? m_config.hostTableColumnWidths.at(col) : defaults.at(col);
        m_hostTable->setColumnWidth(col, col == 0 ? qMax(width, defaults.first()) : width);
    }
    m_isApplyingColumnWidths = false;
}

void MainWindow::saveHostTableColumnWidths()
{
    if (m_isClosing || m_isApplyingColumnWidths || !m_hostTable) return;
    QVector<int> widths;
    widths.reserve(kHostTableColumnCount);
    for (int col = 0; col < kHostTableColumnCount; ++col) {
        widths.append(qMax(kHostTableMinColumnWidth, m_hostTable->columnWidth(col)));
    }
    if (widths == m_config.hostTableColumnWidths) return;
    m_config.hostTableColumnWidths = widths;
    QString error;
    ConfigManager::save(m_configPath, m_config, &error);
}

QString MainWindow::activeProfileName() const
{
    const int index = m_config.activeProfileIndex();
    if (index >= 0 && index < m_config.releaseProfiles.size()) {
        return m_config.releaseProfiles.at(index).name;
    }
    return QStringLiteral("默认方案");
}

int MainWindow::hostRowForId(const QString &hostId) const
{
    for (int row = 0; row < m_config.hosts.size(); ++row) {
        if (m_config.hosts.at(row).id == hostId) return row;
    }
    return -1;
}

QVector<HostEntry> MainWindow::allConfiguredHosts() const
{
    QVector<HostEntry> all;
    for (const ReleaseProfile &profile : m_config.releaseProfiles) {
        for (const HostEntry &host : profile.hosts) {
            all.append(host);
        }
    }
    if (all.isEmpty()) return m_config.hosts;
    return all;
}

bool MainWindow::findRemoteConflict(const AppConfig &config, QString *conflictMessage) const
{
    struct EffectiveTarget
    {
        QString profileId;
        QString profileName;
        QString hostName;
        QString path;
    };
    QVector<EffectiveTarget> targets;
    for (const ReleaseProfile &profile : config.releaseProfiles) {
        if (!profile.enabled) continue;
        for (const HostEntry &host : profile.hosts) {
            if (!host.isSyncActive() || host.sharePath.trimmed().isEmpty()) continue;
            const QString hostLabel = hostDisplayText(host);
            const QString rootRemote = SyncPlan::resolvePath(host.sharePath, QStringLiteral("."));
            if (!rootRemote.isEmpty()) {
                targets.append({profile.id, profile.name, hostLabel, rootRemote});
            }
            for (const SyncRule &rule : profile.syncRules) {
                if (!rule.enabled) continue;
                // 只检查实际参与同步的组合。启用方案、主机或规则时也会经过这里。
                QString normalizedRel, error;
                if (!SyncPlan::normalizeRelativePath(rule.relativePath, &normalizedRel, &error)
                    || !SyncPlan::validateRemotePath(host.sharePath, normalizedRel, &error)) {
                    if (conflictMessage) {
                        *conflictMessage = QStringLiteral("方案「%1」的主机「%2」无法使用附加规则「%3」。%4")
                            .arg(profile.name, hostLabel, rule.relativePath, error);
                    }
                    return true;
                }
                const QString ruleRemote = SyncPlan::resolvePath(host.sharePath, normalizedRel);
                if (!ruleRemote.isEmpty()) {
                    targets.append({profile.id, profile.name, hostLabel, ruleRemote});
                }
            }
        }
    }
    for (int i = 0; i < targets.size(); ++i) {
        for (int j = i + 1; j < targets.size(); ++j) {
            if (targets.at(i).profileId == targets.at(j).profileId) continue;
            if (SyncPlan::pathsOverlap(targets.at(i).path, targets.at(j).path)) {
                if (conflictMessage != nullptr) {
                    *conflictMessage = QStringLiteral("方案「%1」的主机「%2」（%3）与方案「%4」的主机「%5」（%6）指向了相同或互相包含的远端目录，不能同时启用以防互相覆盖。")
                        .arg(targets.at(i).profileName, targets.at(i).hostName, QDir::toNativeSeparators(targets.at(i).path),
                             targets.at(j).profileName, targets.at(j).hostName, QDir::toNativeSeparators(targets.at(j).path));
                }
                return true;
            }
        }
    }
    return false;
}

void MainWindow::refreshReleaseProfilesUi()
{
    m_isRefreshingProfiles = true;
    const QSignalBlocker comboBlocker(m_ui->releaseProfileCombo);
    const QSignalBlocker checkBlocker(m_ui->profileEnabledCheck);
    m_ui->releaseProfileCombo->clear();

    const int activeIdx = m_config.activeProfileIndex();
    bool hasOtherProfileHosts = false;
    for (int index = 0; index < m_config.releaseProfiles.size(); ++index) {
        const ReleaseProfile &profile = m_config.releaseProfiles.at(index);
        if (index != activeIdx && !profile.hosts.isEmpty()) hasOtherProfileHosts = true;
        int enabledHosts = 0;
        bool copying = false;
        for (const HostEntry &host : profile.hosts) {
            if (host.isSyncActive()) ++enabledHosts;
            if (m_hostsCopying.contains(host.id)) copying = true;
        }
        const QString mark = profile.enabled ? QStringLiteral("☑ ") : QStringLiteral("☐ ");
        const QString statusSuffix = copying ? QStringLiteral(" · 同步中") : QString();
        const QString label = QStringLiteral("%1%2（%3/%4 主机）%5")
            .arg(mark, profile.name).arg(enabledHosts).arg(profile.hosts.size()).arg(statusSuffix);
        m_ui->releaseProfileCombo->addItem(label, profile.id);
    }
    if (activeIdx >= 0 && activeIdx < m_config.releaseProfiles.size()) {
        m_ui->releaseProfileCombo->setCurrentIndex(activeIdx);
        m_ui->profileEnabledCheck->setChecked(m_config.releaseProfiles.at(activeIdx).enabled);
    }
    m_ui->removeProfileButton->setEnabled(m_config.releaseProfiles.size() > 1);
    m_ui->importHostsButton->setEnabled(hasOtherProfileHosts);
    m_isRefreshingProfiles = false;
    updateSyncLockState();
}

void MainWindow::refreshCopySettingsUi()
{
    const QSignalBlocker engineBlocker(m_ui->profileCopyEngineCombo);
    const QSignalBlocker typesBlocker(m_ui->profileTestCopyTypesEdit);
    m_ui->profileCopyEngineCombo->setCurrentIndex(
        qMax(0, m_ui->profileCopyEngineCombo->findData(int(m_config.copyEngine))));
    m_ui->profileTestCopyTypesEdit->setText(m_config.testCopyFileTypes.join(QStringLiteral("; ")));
    m_ui->profileCopyError->hide();
}

void MainWindow::saveCopySettings()
{
    if (m_isClosing) return;
    collectUiToConfig();
    QString error;
    const auto rawTypes = m_ui->profileTestCopyTypesEdit->text().split(
        QRegularExpression(QStringLiteral("[\\s,;，；、]+")), QString::SkipEmptyParts);
    QStringList normalizedTypes;
    if (!SyncPlan::normalizeTypes(rawTypes, &normalizedTypes, &error)) {
        m_ui->profileCopyError->setText(error);
        m_ui->profileCopyError->show();
        return;
    }
    const CopyEngine engine = static_cast<CopyEngine>(m_ui->profileCopyEngineCombo->currentData().toInt());
    if (engine == m_config.copyEngine && normalizedTypes == m_config.testCopyFileTypes) {
        m_ui->profileCopyError->hide();
        return;
    }
    if (engine == CopyEngine::Rclone && m_manageSystemStartup && SyncWorker::findRcloneExecutable().isEmpty()) {
        ensureRcloneComponentAvailable(this);
    }
    AppConfig next = m_config;
    next.copyEngine = engine;
    next.testCopyFileTypes = normalizedTypes;
    next.syncActiveProfileFromTopLevel();
    if (!ConfigManager::save(m_configPath, next, &error)) {
        m_ui->profileCopyError->setText(error);
        m_ui->profileCopyError->show();
        return;
    }
    m_config = std::move(next);
    refreshCopySettingsUi();
    refreshSyncTabBadges();
    statusBar()->showMessage(QStringLiteral("方案「%1」的复制方式已保存").arg(activeProfileName()), 3000);
    requestAutoSync(QStringLiteral("方案「%1」复制方式已更新，开始自动同步").arg(activeProfileName()));
}

void MainWindow::switchReleaseProfile(const QString &profileId)
{
    if (m_isClosing || profileId.isEmpty() || profileId == m_config.activeProfileId) return;
    collectUiToConfig();
    int targetIndex = -1;
    for (int index = 0; index < m_config.releaseProfiles.size(); ++index) {
        if (m_config.releaseProfiles.at(index).id == profileId) {
            targetIndex = index;
            break;
        }
    }
    if (targetIndex < 0) return;
    m_config.activeProfileId = profileId;
    m_config.syncTopLevelFromActiveProfile();
    applyActiveProfileToUi();
    QString error;
    ConfigManager::save(m_configPath, m_config, &error);
    statusBar()->showMessage(QStringLiteral("已切换到同步方案：%1").arg(activeProfileName()), 3000);
}

void MainWindow::createReleaseProfile()
{
    if (m_isClosing) return;
    collectUiToConfig();
    const QString suggested = QStringLiteral("方案 %1").arg(m_config.releaseProfiles.size() + 1);
    bool ok = false;
    const QString name = RoundedInputDialog::getText(this, QStringLiteral("新建同步方案"),
                                                     QStringLiteral("请输入新 Release 同步方案名称："),
                                                     QLineEdit::Normal, suggested, &ok).trimmed();
    if (!ok || name.isEmpty()) return;

    ReleaseProfile profile;
    profile.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    profile.name = name;
    profile.enabled = true;
    profile.fileTypes = QStringList() << "dll" << "exe" << "pdb";
    profile.selectedFileTypes = profile.fileTypes;
    profile.copyEngine = CopyEngine::Robocopy;

    QSet<QString> seenSharePaths;
    auto reuseHostsFrom = [&](const QVector<HostEntry> &sourceHosts) {
        for (const HostEntry &existing : sourceHosts) {
            const QString key = QDir::cleanPath(QDir::fromNativeSeparators(existing.sharePath.trimmed())).toCaseFolded();
            if (key.isEmpty() || seenSharePaths.contains(key)) continue;
            seenSharePaths.insert(key);
            HostEntry clone = existing;
            clone.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            clone.setSyncMode(HostSyncMode::Disabled);
            clone.lastSyncUtc = QDateTime();
            profile.hosts.append(clone);
        }
    };
    reuseHostsFrom(m_config.hosts);
    for (const ReleaseProfile &existingProfile : m_config.releaseProfiles) {
        if (existingProfile.id == m_config.activeProfileId) continue;
        reuseHostsFrom(existingProfile.hosts);
    }

    m_config.releaseProfiles.append(profile);
    m_config.activeProfileId = profile.id;
    m_config.syncTopLevelFromActiveProfile();
    applyActiveProfileToUi();
    saveConfiguration();
    const QString message = profile.hosts.isEmpty()
        ? QStringLiteral("已创建并切换到新方案：%1").arg(profile.name)
        : QStringLiteral("已创建并切换到新方案：%1（已复用 %2 台主机，默认停用）")
              .arg(profile.name).arg(profile.hosts.size());
    statusBar()->showMessage(message, 4000);
}

void MainWindow::renameReleaseProfile()
{
    if (m_isClosing) return;
    const int activeIdx = m_config.activeProfileIndex();
    if (activeIdx < 0 || activeIdx >= m_config.releaseProfiles.size()) return;
    bool ok = false;
    const QString current = m_config.releaseProfiles.at(activeIdx).name;
    const QString name = RoundedInputDialog::getText(this, QStringLiteral("重命名同步方案"),
                                                     QStringLiteral("请输入新的方案名称："),
                                                     QLineEdit::Normal, current, &ok).trimmed();
    if (!ok || name.isEmpty() || name == current) return;
    m_config.releaseProfiles[activeIdx].name = name;
    refreshReleaseProfilesUi();
    saveConfiguration();
    statusBar()->showMessage(QStringLiteral("方案已重命名为：%1").arg(name), 3000);
}

void MainWindow::removeReleaseProfile()
{
    if (m_isClosing) return;
    if (m_config.releaseProfiles.size() <= 1) {
        RoundedMessageBox::warning(this, QStringLiteral("提示"), QStringLiteral("至少需要保留一个同步方案。"));
        return;
    }
    const int activeIdx = m_config.activeProfileIndex();
    if (activeIdx < 0 || activeIdx >= m_config.releaseProfiles.size()) return;
    const ReleaseProfile profile = m_config.releaseProfiles.at(activeIdx);
    for (const HostEntry &host : profile.hosts) {
        if (m_runningThreads.contains(host.id)) {
            RoundedMessageBox::warning(this, QStringLiteral("提示"),
                                       QStringLiteral("方案「%1」中有主机正在执行任务，请先停止后再删除。").arg(profile.name));
            return;
        }
    }
    const auto answer = RoundedMessageBox::question(
        this, QStringLiteral("删除同步方案"),
        QStringLiteral("确定删除方案「%1」（包含 %2 台远程主机配置）吗？").arg(profile.name).arg(profile.hosts.size()));
    if (answer != QMessageBox::Yes) return;

    for (const HostEntry &host : profile.hosts) {
        m_hostRuntimeStates.remove(host.id);
        m_syncContextRevisions.remove(host.id);
        m_checkDisplays.remove(host.id);
        m_copyPreview->removeHost(host.id);
    }
    m_config.releaseProfiles.removeAt(activeIdx);
    const int nextIdx = qBound(0, activeIdx, m_config.releaseProfiles.size() - 1);
    m_config.activeProfileId = m_config.releaseProfiles.at(nextIdx).id;
    m_config.syncTopLevelFromActiveProfile();
    applyActiveProfileToUi();
    saveConfiguration();
    statusBar()->showMessage(QStringLiteral("已删除方案：%1").arg(profile.name), 3000);
}

void MainWindow::toggleActiveProfileEnabled(bool enabled)
{
    if (m_isClosing) return;
    collectUiToConfig();
    const int activeIdx = m_config.activeProfileIndex();
    if (activeIdx < 0 || activeIdx >= m_config.releaseProfiles.size()) return;
    if (m_config.releaseProfiles.at(activeIdx).enabled == enabled) return;

    if (enabled) {
        AppConfig candidate = m_config;
        candidate.releaseProfiles[activeIdx].enabled = true;
        QString conflict;
        if (findRemoteConflict(candidate, &conflict)) {
            const QSignalBlocker blocker(m_ui->profileEnabledCheck);
            m_ui->profileEnabledCheck->setChecked(false);
            RoundedMessageBox::warning(this, QStringLiteral("远端目录冲突"), conflict);
            return;
        }
    }

    m_config.releaseProfiles[activeIdx].enabled = enabled;
    refreshReleaseProfilesUi();
    if (!enabled) {
        for (const HostEntry &host : m_config.hosts) {
            requestWorkerToStop(host.id);
        }
    }
    saveConfiguration();
    if (enabled) {
        requestAutoSync(QStringLiteral("已启用方案「%1」，开始自动同步").arg(activeProfileName()));
    } else {
        statusBar()->showMessage(QStringLiteral("已停用方案「%1」").arg(activeProfileName()), 3000);
    }
}

void MainWindow::importHostsFromOtherProfiles()
{
    if (m_isClosing) return;
    collectUiToConfig();
    struct CandidateHost {
        QString profileName;
        HostEntry host;
    };
    QVector<CandidateHost> candidates;
    for (const ReleaseProfile &profile : m_config.releaseProfiles) {
        if (profile.id == m_config.activeProfileId) continue;
        for (const HostEntry &host : profile.hosts) {
            candidates.append({profile.name, host});
        }
    }
    if (candidates.isEmpty()) {
        RoundedMessageBox::information(this, QStringLiteral("导入远程主机"), QStringLiteral("其他同步方案中暂无可导入的远程主机。"));
        return;
    }

    RoundedDialog dialog(this);
    dialog.setObjectName(QStringLiteral("importHostsDialog"));
    dialog.setWindowTitle(QStringLiteral("从其他方案导入远程主机"));
    dialog.resize(620, 380);
    auto *layout = new QVBoxLayout(&dialog);
    auto *hint = new QLabel(QStringLiteral("勾选要导入当前方案「%1」的远程主机。导入后默认停用，请确认路径后设置更新模式。").arg(activeProfileName()), &dialog);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto *list = new QListWidget(&dialog);
    list->setObjectName(QStringLiteral("importHostsList"));
    for (int index = 0; index < candidates.size(); ++index) {
        const CandidateHost &entry = candidates.at(index);
        const QString text = QStringLiteral("[%1] %2 — %3").arg(entry.profileName, hostDisplayText(entry.host), normalizePathForUi(entry.host.sharePath));
        auto *item = new QListWidgetItem(text, list);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsSelectable | Qt::ItemIsEnabled);
        item->setCheckState(Qt::Unchecked);
        item->setData(Qt::UserRole, index);
    }
    layout->addWidget(list);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Ok, &dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("导入选中"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) return;

    int importedCount = 0;
    for (int row = 0; row < list->count(); ++row) {
        if (list->item(row)->checkState() != Qt::Checked) continue;
        const int idx = list->item(row)->data(Qt::UserRole).toInt();
        if (idx < 0 || idx >= candidates.size()) continue;
        HostEntry clone = candidates.at(idx).host;
        clone.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        clone.lastSyncUtc = QDateTime();
        clone.setSyncMode(HostSyncMode::Disabled);
        m_config.hosts.append(clone);
        ++importedCount;
    }
    if (importedCount == 0) return;

    m_config.syncActiveProfileFromTopLevel();
    refreshHostTable();
    refreshReleaseProfilesUi();
    saveConfiguration();
    statusBar()->showMessage(QStringLiteral("已导入 %1 台远程主机（默认停用，确认路径后请设置更新模式）").arg(importedCount), 4000);
}

void MainWindow::collectUiToConfig()
{
    const QString previousReleaseDir = normalizePathForUi(m_config.releaseDir);
    QStringList previousTypes = m_config.selectedFileTypes;
    previousTypes.removeDuplicates();
    previousTypes.sort();

    m_config.releaseDir = normalizePathForUi(m_releaseDirEdit->currentText());

    QStringList types;
    QStringList allTypes;
    for (int index = 0; index < m_typeList->count(); ++index) {
        QListWidgetItem *item = m_typeList->item(index);
        const QString key = typeKeyForItem(item);
        if (key.isEmpty()) continue;
        allTypes.append(key);
        if (item->checkState() == Qt::Checked) {
            types.append(key);
        }
    }

    allTypes.removeDuplicates();
    types.removeDuplicates();
    m_config.fileTypes = allTypes;
    m_config.selectedFileTypes = types;

    types.sort();
    if (previousReleaseDir.compare(m_config.releaseDir, Qt::CaseInsensitive) != 0 || previousTypes != types) {
        // 配置变化后，旧任务的成功回调不能恢复已清除的同步记录。
        for (HostEntry &host : m_config.hosts) {
            host.lastSyncUtc = QDateTime();
            ++m_syncContextRevisions[host.id];
        }
        refreshLastSyncTimes();
    }
    m_config.syncActiveProfileFromTopLevel();
}

void MainWindow::refreshTypeList()
{
    QSignalBlocker blocker(m_typeList);
    m_typeList->clear();

    QStringList allTypes = m_config.fileTypes;
    QStringList selectedTypes = m_config.selectedFileTypes;
    allTypes.removeDuplicates();
    selectedTypes.removeDuplicates();
    std::sort(allTypes.begin(), allTypes.end(), [](const QString &a, const QString &b) {
        if (a == QLatin1String("*")) return b != QLatin1String("*");
        if (b == QLatin1String("*")) return false;
        return a < b;
    });

    for (const QString &type : allTypes) {
        auto *item = new QListWidgetItem(typeDisplayText(type), m_typeList);
        item->setData(Qt::UserRole, type);
        if (type == QLatin1String("*")) {
            item->setToolTip(QStringLiteral("同步整个 Release 目录下的全部文件（含无扩展名文件），仍适用排除文件与按类型复制"));
        }
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsSelectable | Qt::ItemIsEnabled);
        item->setCheckState(selectedTypes.contains(type) ? Qt::Checked : Qt::Unchecked);
    }
}

void MainWindow::refreshHostTable()
{
    m_copyPreview->dismiss();
    m_isRefreshingTable = true;
    m_rowWidgets.clear();
    m_hostTable->setRowCount(m_config.hosts.size());
    QMap<QString, QString> displayServers;

    for (int row = 0; row < m_config.hosts.size(); ++row) {
        const HostEntry &host = m_config.hosts.at(row);

        auto *enabledItem = new QTableWidgetItem();
        enabledItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        paintHostMode(enabledItem, host);
        enabledItem->setData(Qt::UserRole, host.id);
        m_hostTable->setItem(row, 0, enabledItem);

        auto *nameItem = new QTableWidgetItem(host.name.trimmed().isEmpty() ? defaultHostNameFromPath(host.sharePath) : host.name.trimmed());
        auto *pathItem = new QTableWidgetItem(normalizePathForUi(host.sharePath));
        auto *userItem = new QTableWidgetItem(host.username);
        auto *statusItem = new QTableWidgetItem("未检测");
        statusItem->setTextAlignment(Qt::AlignCenter);
        auto *detailItem = new QTableWidgetItem("等待状态刷新");
        pathItem->setToolTip(sharePathTooltip(pathItem->text()));
        m_hostTable->setItem(row, 1, nameItem);
        m_hostTable->setItem(row, 2, pathItem);
        m_hostTable->setItem(row, 3, userItem);
        m_hostTable->setItem(row, 5, statusItem);
        m_hostTable->setItem(row, 6, detailItem);
        m_hostTable->setItem(row, 7, new QTableWidgetItem());
        auto *linkItem = new QTableWidgetItem("—");
        linkItem->setTextAlignment(Qt::AlignCenter);
#ifdef Q_OS_WIN
        const QString server = smbServerForPath(host.sharePath);
        linkItem->setData(Qt::UserRole, server);
        if (!server.isEmpty()) displayServers.insert(server, hostDisplayText(host));
#endif
        m_hostTable->setItem(row, kLinkColumn, linkItem);
        auto *cell = new QWidget;
        cell->setAttribute(Qt::WA_TransparentForMouseEvents);
        auto *layout = new QHBoxLayout(cell);
        layout->setContentsMargins(1, 1, 1, 1);
        auto *badge = new QLabel;
        badge->setObjectName("dumpCount");
        badge->setAlignment(Qt::AlignCenter);
        badge->setFixedHeight(qMax(20, badge->fontMetrics().height() + 4));
        layout->addWidget(badge, 0, Qt::AlignCenter);
        m_hostTable->setCellWidget(row, kDumpColumn, cell);
        m_hostTable->setItem(row, kDumpColumn, new QTableWidgetItem);
        updateDumpBadge(row);

        auto *progressCell = new QWidget(m_hostTable);
        auto *progressLayout = new QHBoxLayout(progressCell);
        progressLayout->setContentsMargins(6, 2, 6, 2);
        auto *progressBar = new QProgressBar(progressCell);
        progressBar->setMinimumWidth(0);
        progressBar->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
        progressBar->setRange(0, 100);
        progressBar->setValue(0);
        progressBar->setFormat("%p%");
        m_copyPreview->watch(progressBar, host.id);
        progressLayout->addWidget(progressBar);
        m_hostTable->setCellWidget(row, 4, progressCell);

        RowWidgets widgets;
        widgets.progressBar = progressBar;
        m_rowWidgets.insert(host.id, widgets);

        const auto cached = m_hostRuntimeStates.constFind(host.id);
        if (m_stoppingHostIds.contains(host.id)) {
            updateHostRow(row, SyncWorker::Stopping, 0, "正在停止", "正在等待后台任务停止...", QString(),
                          cached != m_hostRuntimeStates.cend() ? cached->progressPercent : 0);
        } else if (cached != m_hostRuntimeStates.cend() && cached->hasState) {
            updateHostRow(row, cached->state, cached->mismatchPercent, cached->statusText,
                          cached->detail, cached->detailTooltip, cached->progressPercent);
        } else {
            updateHostRow(row, SyncWorker::Checking, 0, "未检测", "等待状态刷新", "等待状态刷新", 0);
        }
    }

    m_isRefreshingTable = false;
    if (m_networkMonitor) {
        m_networkMonitor->setDisplayServers(displayServers);
        refreshHostLinks();
    }
    refreshLastSyncTimes();
    refreshReleaseProfilesUi();
}

void MainWindow::updateDumpBadge(int row)
{
    auto *cell = m_hostTable->cellWidget(row, kDumpColumn);
    if (!cell) return;
    auto *badge = cell->findChild<QLabel *>("dumpCount");
    const auto *result = m_dumps->cached(m_config.hosts.at(row).id);
    QString text = "…", tone = "neutral", tip = "等待检测";
    if (result && !result->error.isEmpty()) {
        text = "?";
        tip = result->error;
    } else if (result && result->files.isEmpty()) {
        text = "—";
        tip = "没有 Dump 文件";
    } else if (result) {
        const auto &latest = result->files.first();
        const auto now = QDateTime::currentDateTimeUtc();
        const bool recent = latest.modified > now.addSecs(-86400) && latest.modified <= now;
        tone = recent ? "recent" : "history";
        text = QString::number(result->files.size());
        qint64 total = 0;
        for (const auto &file : result->files) total += file.size;
        tip = QString("共 %1 个 Dump 文件\n最近修改：%2\n最新大小：%3\n文件总计：%4")
            .arg(text, Dumps::timeText(latest), Dumps::sizeText(latest.size), Dumps::sizeText(total));
    }
    badge->setText(text);
    badge->setProperty("tone", tone);
    badge->style()->unpolish(badge);
    badge->style()->polish(badge);
    const QSignalBlocker block(m_hostTable);
    m_hostTable->item(row, kDumpColumn)->setToolTip(tip + "\n单击查看全部文件");
}

void MainWindow::showDumps(const HostEntry &host)
{
    Dumps::Dialog dialog(this, m_dumps, host, [this, path = normalizePathForUi(host.sharePath)] {
        openShareInExplorer(path);
    });
    dialog.exec();
}

void MainWindow::refreshHostLinks()
{
    if (!m_hostTable) return;
    const QSignalBlocker block(m_hostTable);
    QSet<QString> activeConflictServers;
    QString firstNewConflictHost;
    for (int row = 0; row < m_hostTable->rowCount(); ++row) {
        auto *item = m_hostTable->item(row, kLinkColumn);
        if (!item) continue;
        const QString server = item->data(Qt::UserRole).toString();
        const QString hostId = row < m_config.hosts.size() ? m_config.hosts.at(row).id : QString();
        const QString hostName = row < m_config.hosts.size() && !m_config.hosts.at(row).name.trimmed().isEmpty()
            ? m_config.hosts.at(row).name.trimmed() : server;
        const bool copying = !hostId.isEmpty() && m_hostsCopying.contains(hostId);
        const HostCopySpeedState speedState = m_hostCopySpeeds.value(hostId);

        // 冲突 B 仅在拷贝持续 >= 10 秒且均速确实卡死在 < 0.5 MiB/s 时才参与门控，正常高速拷贝绝不误报。
        const bool copyStalled = copying && speedState.activeElapsedMs >= 10000
            && (speedState.activeBytesPerSecond < 0.0 || speedState.activeBytesPerSecond < 512.0 * 1024.0);
        const ProxyConflictInfo conflict = (copying && m_networkMonitor && !server.isEmpty())
            ? m_networkMonitor->checkProxyConflict(server, copyStalled)
            : ProxyConflictInfo{};

        QString text = QStringLiteral("—");
        QColor color = m_linkUnknownColor;
        QStringList tipLines;

        if (conflict.detected) {
            text = QStringLiteral("代理冲突");
            color = m_linkSlowColor;
            if (!server.isEmpty()) tipLines << server;
            if (copying && speedState.activeBytesPerSecond >= 0.0)
                tipLines << QStringLiteral("当前拷贝均速：%1").arg(formatNetworkRate(speedState.activeBytesPerSecond));
            tipLines << conflict.summary;
            tipLines.append(conflict.hints);
            activeConflictServers.insert(server);
            if (copying && !m_notifiedProxyConflictServers.contains(server) && firstNewConflictHost.isEmpty()) {
                m_notifiedProxyConflictServers.insert(server);
                firstNewConflictHost = hostName;
            }
        } else if (copying) {
            if (speedState.activeBytesPerSecond >= 0.0) {
                text = formatNetworkRate(speedState.activeBytesPerSecond);
                color = speedState.activeBytesPerSecond >= 10.0 * 1024.0 * 1024.0 ? m_linkFastColor
                      : speedState.activeBytesPerSecond >= 2.0 * 1024.0 * 1024.0 ? m_linkLimitedColor
                      : m_linkSlowColor;
                tipLines << QStringLiteral("当前拷贝均速：%1").arg(text);
                if (!server.isEmpty()) tipLines << QStringLiteral("目标服务器：%1").arg(server);
                tipLines << QStringLiteral("可在左下角「资源占用」查看 30 分钟实时网卡收发曲线。");
            } else {
                text = QStringLiteral("计算中…");
                tipLines << QStringLiteral("正在启动同步，稍后显示实时拷贝速率。");
            }
        } else {
            if (speedState.lastBytesPerSecond >= 0.0 && speedState.lastUpdated.isValid()) {
                tipLines << QStringLiteral("上轮拷贝均速：%1（%2）")
                    .arg(formatNetworkRate(speedState.lastBytesPerSecond),
                         speedState.lastUpdated.toString(QStringLiteral("HH:mm:ss")));
            }
            tipLines << QStringLiteral("当前未在拷贝，开始同步后将实时显示拷贝速率。");
        }

        const QString tip = tipLines.join(QLatin1Char('\n'));
        const QBrush brush = color.isValid() ? QBrush(color) : QBrush();
        if (item->text() != text) item->setText(text);
        if (item->toolTip() != tip) item->setToolTip(tip);
        if (item->foreground() != brush) item->setForeground(brush);
    }
    for (auto it = m_notifiedProxyConflictServers.begin(); it != m_notifiedProxyConflictServers.end();) {
        if (!activeConflictServers.contains(*it))
            it = m_notifiedProxyConflictServers.erase(it);
        else
            ++it;
    }
    if (!firstNewConflictHost.isEmpty() && statusBar()) {
        statusBar()->showMessage(
            QStringLiteral("检测到 %1 存在代理虚拟网卡冲突，请将鼠标悬停在「拷贝速率」列查看排查方法。")
                .arg(firstNewConflictHost),
            12000);
    }
}

void MainWindow::refreshLastSyncTimes()
{
    if (m_isClosing) {
        return;
    }

    const QDateTime now = QDateTime::currentDateTimeUtc();
    for (int row = 0; row < m_config.hosts.size(); ++row) {
        QTableWidgetItem *item = m_hostTable->item(row, 7);
        if (item == nullptr) {
            continue;
        }

        const HostEntry &host = m_config.hosts.at(row);
        if (host.syncExpireUtc.isValid()) {
            if (auto *mode = m_hostTable->item(row, 0)) mode->setToolTip(modeTip(host));
            if (m_editorMode.id == host.id && m_editorMode.syncExpireUtc == host.syncExpireUtc)
                m_ui->hostSyncModeCombo->setToolTip("更新模式：" + modeTip(host));
        }
        QString text = "暂无同步记录";
        QString tooltip = "暂无实际复制成功的记录";
        if (host.lastSyncUtc.isValid()) {
            tooltip = QString("上次实际复制成功：%1").arg(host.lastSyncUtc.toLocalTime().toString("yyyy-MM-dd HH:mm:ss t"));
            const qint64 seconds = host.lastSyncUtc.secsTo(now);
            if (host.lastSyncUtc > now) {
                text = "时间异常";
                tooltip += "\n记录时间晚于当前时间，请检查系统时间。";
            } else if (seconds < 5) {
                text = "刚刚";
            } else if (seconds < 60) {
                text = QString("%1 秒前").arg(seconds);
            } else if (seconds < 3600) {
                text = QString("%1 分钟前").arg(seconds / 60);
            } else if (seconds < 86400) {
                text = QString("%1 小时前").arg(seconds / 3600);
            } else {
                text = QString("%1 天前").arg(seconds / 86400);
            }
        }

        if (item->text() != text) {
            item->setText(text);
        }
        if (item->toolTip() != tooltip) {
            item->setToolTip(tooltip);
        }
    }
}

void MainWindow::browseReleaseDir()
{
    const QString dir = QFileDialog::getExistingDirectory(this, "选择本地 Release 目录", m_releaseDirEdit->currentText());
    if (dir.isEmpty()) {
        return;
    }

    addToReleaseDirHistory(dir);
    saveConfiguration();
    requestAutoSync("本地目录已更新，开始自动同步");
}

void MainWindow::addOrUpdateHost(bool updateExisting)
{
    Diagnostics::rememberSecret(m_hostPasswordEdit->text());
    Diagnostics::event("host.save_requested", {{"update", updateExisting}, {"row", m_hostTable->currentRow()},
        {"name", m_hostNameEdit->text()}, {"share", m_hostPathEdit->text()}, {"user", m_hostUserEdit->text()},
        {"credential_configured", !m_hostPasswordEdit->text().isEmpty()}, {"enabled", m_editorMode.enabled}});
    const QString sharePath = normalizePathForUi(m_hostPathEdit->text());
    if (sharePath.isEmpty()) {
        RoundedMessageBox::warning(this, "提示", "请填写共享目录路径。");
        return;
    }

    HostEntry host;
    host.name = m_hostNameEdit->text().trimmed();
    host.sharePath = sharePath;
    host.username = m_hostUserEdit->text().trimmed();
    host.password = m_hostPasswordEdit->text();
    host.setSyncMode(m_editorMode.syncMode, m_editorMode.syncExpireUtc, m_editorMode.customSyncDays);
    if (host.isExpired(QDateTime::currentDateTimeUtc())) {
        RoundedMessageBox::warning(this, "更新模式", "所选时间已到期，请重新选择更新模式。");
        return;
    }

    const int row = m_hostTable->currentRow();
    if (updateExisting) {
        if (row < 0 || row >= m_config.hosts.size()) {
            RoundedMessageBox::warning(this, "提示", "请在表格中选择一台主机后再更新。");
            return;
        }
        const HostEntry &previousHost = m_config.hosts.at(row);
        host.id = previousHost.id;
        if (normalizePathForUi(previousHost.sharePath).compare(host.sharePath, Qt::CaseInsensitive) == 0) {
            host.lastSyncUtc = previousHost.lastSyncUtc;
        }
    } else {
        host.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (host.name.isEmpty()) {
            host.name = defaultHostNameFromPath(host.sharePath);
        }
    }

    if (host.enabled) {
        collectUiToConfig();
        AppConfig candidate = m_config;
        if (updateExisting) candidate.hosts[row] = host;
        else candidate.hosts.push_back(host);
        candidate.syncActiveProfileFromTopLevel();
        QString conflict;
        if (findRemoteConflict(candidate, &conflict)) {
            RoundedMessageBox::warning(this, QStringLiteral("远端目录冲突"), conflict);
            return;
        }
    }

    if (updateExisting) {
        const HostEntry &previousHost = m_config.hosts.at(row);
        if (normalizePathForUi(previousHost.sharePath).compare(host.sharePath, Qt::CaseInsensitive) != 0) {
            ++m_syncContextRevisions[host.id];
            m_hostRuntimeStates.remove(host.id);
        }
        m_config.hosts[row] = host;
        m_dumps->invalidate(host.id);
    } else {
        m_config.hosts.push_back(host);
    }
    m_config.syncActiveProfileFromTopLevel();

    refreshHostTable();
    m_dumps->scan(host, true);
    if (!host.enabled) {
        requestWorkerToStop(host.id);
    }
    Diagnostics::event("host.saved", {{"host", host.id}, {"name", host.name}, {"share", host.sharePath},
        {"user", host.username}, {"enabled", host.enabled}, {"update", updateExisting}});
    saveConfiguration();
    if (host.enabled) {
        requestAutoSync(QString("主机 [%1] 配置已更新，开始自动同步").arg(hostDisplayText(host)));
    }
}

void MainWindow::removeSelectedHost()
{
    const int row = m_hostTable->currentRow();
    if (row < 0 || row >= m_config.hosts.size()) {
        RoundedMessageBox::warning(this, "提示", "请先选择需要删除的主机。");
        return;
    }

    if (m_runningThreads.contains(m_config.hosts.at(row).id)) {
        RoundedMessageBox::warning(this, "提示", "该主机正在执行任务，请等待完成后再删除。");
        return;
    }

    const QString removedId = m_config.hosts.at(row).id;
    m_syncContextRevisions.remove(removedId);
    m_hostRuntimeStates.remove(removedId);
    m_checkDisplays.remove(removedId);
    m_dumps->invalidate(removedId);
    m_copyPreview->removeHost(removedId);
    Diagnostics::event("host.removed", {{"host", removedId}, {"name", m_config.hosts.at(row).name},
        {"share", m_config.hosts.at(row).sharePath}});
    m_config.hosts.removeAt(row);
    m_config.syncActiveProfileFromTopLevel();
    refreshHostTable();
    clearHostEditor();
    saveConfiguration();
}

void MainWindow::clearHostEditor()
{
    setPasswordVisible(false);
    displayEditorMode(HostEntry{});
    m_hostNameEdit->clear();
    m_hostPathEdit->clear();
    m_hostUserEdit->clear();
    m_hostPasswordEdit->clear();
    m_hostTable->clearSelection();
}

void MainWindow::loadSelectedHostToEditor()
{
    if (m_isClosing) return;
    setPasswordVisible(false);
    const int row = m_hostTable->currentRow();
    if (row < 0 || row >= m_config.hosts.size()) {
        return;
    }

    const HostEntry &host = m_config.hosts.at(row);
    Diagnostics::event("host.selected", {{"host", host.id}, {"row", row}, {"name", host.name}, {"share", host.sharePath}});
    displayEditorMode(host);
    m_hostNameEdit->setText(host.name);
    m_hostPathEdit->setText(normalizePathForUi(host.sharePath));
    m_hostUserEdit->setText(host.username);
    m_hostPasswordEdit->setText(host.password);
}

void MainWindow::saveConfiguration()
{
    collectUiToConfig();
    refreshSyncTabBadges();

    QString error;
    if (!ConfigManager::save(m_configPath, m_config, &error)) {
        Diagnostics::event("config.write_failed", {{"path", m_configPath}, {"error", error}}, true);
        RoundedMessageBox::warning(this, "保存失败", QString("配置文件写入失败：%1").arg(error));
        return;
    }
    if (m_manageSystemStartup && !setSystemAutoStartEnabled(m_config.startWithSystem, &error)) {
        RoundedMessageBox::warning(this, "自启设置失败", QString("开机自启设置写入失败：%1").arg(error));
        return;
    }

    if (m_remoteDebugger) m_remoteDebugger->setHosts(allConfiguredHosts(), -1);
    refreshReleaseProfilesUi();
    statusBar()->showMessage("配置已保存", 3000);
    Diagnostics::record("config.saved", QString("hosts=%1 types=%2 rules=%3")
                        .arg(m_config.hosts.size()).arg(m_config.selectedFileTypes.size()).arg(m_config.syncRules.size()));
    Diagnostics::event("config.snapshot", {{"path", m_configPath}, {"release", m_config.releaseDir},
        {"auto_sync", m_config.autoSync}, {"startup", m_config.startWithSystem}, {"silent_update", m_config.silentUpdate},
        {"types", QJsonArray::fromStringList(m_config.selectedFileTypes)}, {"exclusions", QJsonArray::fromStringList(m_config.excludedFilePatterns)}});
}

void MainWindow::positionFeedbackUnreadBadge()
{
    if (!m_feedbackUnreadBadge || !m_ui || !m_ui->menubar || !m_ui->helpMenu) return;
    if (m_feedbackUnreadCount <= 0) {
        m_feedbackUnreadBadge->hide();
        return;
    }
    const QRect rect = m_ui->menubar->actionGeometry(m_ui->helpMenu->menuAction());
    if (!rect.isValid() || rect.width() <= 0) {
        m_feedbackUnreadBadge->setText(m_feedbackUnreadCount > 99 ? "99+" : QString::number(m_feedbackUnreadCount));
        m_feedbackUnreadBadge->show();
        return;
    }
    const int width = m_feedbackUnreadCount > 9 ? 32 : 20;
    const int x = qMin(rect.right() + 2, qMax(0, m_ui->menubar->width() - width - 4));
    const int y = qMax(0, rect.center().y() - 9);
    m_feedbackUnreadBadge->setText(m_feedbackUnreadCount > 99 ? "99+" : QString::number(m_feedbackUnreadCount));
    m_feedbackUnreadBadge->setGeometry(x, y, width, 20);
    m_feedbackUnreadBadge->show();
    m_feedbackUnreadBadge->raise();
}

void MainWindow::syncNow()
{
    requestManualSync(false);
}

void MainWindow::requestManualSync(bool strict)
{
    if (m_isClosing) {
        return;
    }

    m_backgroundTasksPaused = false;
    const bool fromShortcut = m_shortcuts && m_shortcuts->isDispatching();
    if (hasRunningWorkers()) {
        if (fromShortcut && m_config.showShortcutFeedback) {
            m_syncCompletionToast->present(m_pendingSyncAfterCurrentRun ? QStringLiteral("手动同步已在队列中")
                : QStringLiteral("手动同步已排队"), QStringLiteral("当前任务结束后执行"), SyncCompletionToast::Information);
        }
        m_pendingShortcut |= fromShortcut;
        m_pendingStrictSync |= strict;
        m_pendingSyncAfterCurrentRun = true;
        const bool interruptingStrict = !m_strictRunningHostIds.isEmpty();
        if (interruptingStrict) {
            for (const auto &flag : m_verificationYieldFlags) flag->store(true);
        }
        statusBar()->showMessage(m_pendingStrictSync ? "严格校验并同步已排队"
            : interruptingStrict ? "快速同步已排队，将中断严格校验，正在复制的文件会继续完成"
                                 : "当前正在检查/同步，完成后会自动执行一次同步", 3000);
    } else {
        startOperations(true, false, fromShortcut, {}, strict);
    }
}

void MainWindow::stopAllOperations()
{
    Diagnostics::event("sync.stop_all_requested", {{"running", m_runningThreads.size()}, {"auto_sync", m_config.autoSync}});
    if (m_isClosing) {
        return;
    }

    m_backgroundTasksPaused = true;
    m_pendingSyncAfterCurrentRun = false;
    m_pendingStrictSync = false;
    m_pendingShortcut = false;
    m_deferredCopies.clear();
    m_strictRunningHostIds.clear();
    m_pendingSyncStatusMessage.clear();
    m_config.autoSync = false;
    updateSettingsSummary();
    requestWorkersToStop();
    for (auto it = m_hostCopySpeeds.begin(); it != m_hostCopySpeeds.end(); ++it) {
        it.value().etaSeconds = -1;
    }
    if (!m_hostsCopying.isEmpty()) {
        m_hostsCopying.clear();
        updateSyncProgressIndicators();
        if (m_config.releaseProfiles.size() > 1) {
            refreshReleaseProfilesUi();
        }
    }
    updateSyncLockState();
    saveConfiguration();
    const QString status = hasRunningWorkers() ? QStringLiteral("正在停止所有后台任务...") : QStringLiteral("已停止，自动同步已关闭");
    statusBar()->showMessage(status);
    if (m_shortcuts && m_shortcuts->isDispatching() && m_config.showShortcutFeedback)
        m_syncCompletionToast->present(status, {}, SyncCompletionToast::Information);
}

void MainWindow::addFileType()
{
    const QString type = normalizedExtension(m_newTypeEdit->text());
    if (type.isEmpty()) {
        RoundedMessageBox::warning(this, "提示", "请输入有效的扩展名（如 dll），或输入 * 表示同步全部文件。");
        return;
    }

    for (int index = 0; index < m_typeList->count(); ++index) {
        if (typeKeyForItem(m_typeList->item(index)) == type) {
            m_typeList->item(index)->setCheckState(Qt::Checked);
            m_newTypeEdit->clear();
            saveConfiguration();
            return;
        }
    }

    auto *item = new QListWidgetItem(typeDisplayText(type), m_typeList);
    item->setData(Qt::UserRole, type);
    if (type == QLatin1String("*")) {
        item->setToolTip(QStringLiteral("同步整个 Release 目录下的全部文件（含无扩展名文件），仍适用排除文件与按类型复制"));
    }
    item->setFlags(item->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsSelectable | Qt::ItemIsEnabled);
    item->setCheckState(Qt::Checked);
    m_newTypeEdit->clear();
    saveConfiguration();
}

void MainWindow::removeSelectedFileType()
{
    QListWidgetItem *item = m_typeList->currentItem();
    if (item == nullptr) {
        RoundedMessageBox::warning(this, "提示", "请先选择一个扩展名。");
        return;
    }

    delete m_typeList->takeItem(m_typeList->row(item));
    saveConfiguration();
}

void MainWindow::handleTypeItemChanged(QListWidgetItem *item)
{
    Q_UNUSED(item);
    saveConfiguration();
    requestAutoSync("同步类型已更新，开始自动同步");
}

void MainWindow::displayEditorMode(const HostEntry &host)
{
    m_editorMode.id = host.id;
    m_editorMode.setSyncMode(host.enabled ? host.syncMode : HostSyncMode::Disabled, host.syncExpireUtc, host.customSyncDays);
    auto *combo = m_ui->hostSyncModeCombo;
    combo->setCurrentIndex(int(m_editorMode.syncMode));
    combo->setToolTip("更新模式：" + modeTip(m_editorMode));
}

void MainWindow::populateHostModes(QMenu *menu, int row)
{
    const auto host = m_config.hosts.at(row);
    const QStringList labels{"停用", "单次（完成一轮同步后停用）", "今天（到次日零点）",
                             "七天", "每天（持续）", "自定义天数…", "指定到期时间…"};
    for (int i = 0; i < labels.size(); ++i) {
        const auto mode = static_cast<HostSyncMode>(i);
        if (mode == HostSyncMode::CustomDays) menu->addSeparator();
        auto *action = menu->addAction(labels.at(i));
        action->setCheckable(true);
        action->setChecked(mode == (host.enabled ? host.syncMode : HostSyncMode::Disabled));
        connect(action, &QAction::triggered, this, [this, mode, id = host.id] {
            const int current = hostRowForId(id);
            if (current < 0) return;
            HostEntry choice = m_config.hosts.at(current);
            if (chooseHostMode(this, mode, choice)) applyHostMode(hostRowForId(id), choice);
        });
    }
}

void MainWindow::applyHostMode(int row, const HostEntry &choice)
{
    if (m_isClosing || row < 0 || row >= m_config.hosts.size()) return;
    collectUiToConfig();
    AppConfig candidate = m_config;
    auto &host = candidate.hosts[row];
    host.setSyncMode(choice.syncMode, choice.syncExpireUtc, choice.customSyncDays);
    if (host.isExpired(QDateTime::currentDateTimeUtc())) return;
    candidate.syncActiveProfileFromTopLevel();
    QString conflict;
    if (host.enabled && findRemoteConflict(candidate, &conflict)) {
        RoundedMessageBox::warning(this, "远端目录冲突", conflict);
        return;
    }
    m_config.hosts[row] = host;
    m_config.syncActiveProfileFromTopLevel();
    paintHostMode(m_hostTable->item(row, 0), host);
    if (m_hostTable->currentRow() == row) displayEditorMode(host);
    if (!host.enabled) requestWorkerToStop(host.id);
    saveConfiguration();
    if (host.enabled) requestAutoSync(QString("已启用主机 [%1]，开始自动同步").arg(hostDisplayText(host)));
}

void MainWindow::expireElapsedHostModes(const QString &completedOnce)
{
    if (m_isClosing) return;
    const auto now = QDateTime::currentDateTimeUtc();
    QStringList changed;
    for (int p = 0; p < m_config.releaseProfiles.size(); ++p) {
        const auto hosts = m_config.releaseProfiles.at(p).hosts;
        for (int row = 0; row < hosts.size(); ++row) {
            const auto &h = hosts.at(row);
            const bool consumed = !completedOnce.isEmpty() && h.id == completedOnce && h.syncMode == HostSyncMode::Once;
            if (!h.enabled || (!consumed && !h.isExpired(now))) continue;
            // 修改可能触发 QVector 隐式共享分离，先复制标识，再回写活动方案。
            HostEntry stopped = h;
            stopped.setSyncMode(HostSyncMode::Disabled);
            m_config.releaseProfiles[p].hosts[row] = stopped;
            if (p == m_config.activeProfileIndex()) {
                const int visible = hostRowForId(stopped.id);
                if (visible >= 0) {
                    m_config.hosts[visible] = stopped;
                    paintHostMode(m_hostTable->item(visible, 0), stopped);
                    if (m_editorMode.id == stopped.id && m_editorMode.syncMode == h.syncMode
                        && m_editorMode.syncExpireUtc == h.syncExpireUtc)
                        displayEditorMode(stopped);
                }
            }
            changed.append(hostDisplayText(stopped));
            Diagnostics::event("host.sync_mode_expired", {{"host", stopped.id}, {"once", consumed}});
        }
    }
    if (!changed.isEmpty()) {
        saveConfiguration();
        statusBar()->showMessage(QString("更新期限或次数已用完，已停用：%1").arg(changed.join("、")), 5000);
    }
}

void MainWindow::handleHostTableCellClicked(int row, int column)
{
    if (!m_isClosing && column == 0 && row >= 0 && row < m_config.hosts.size()) {
        QMenu menu(this);
        populateHostModes(&menu, row);
        menu.exec(QCursor::pos());
        return;
    }
    if (!m_isClosing && column == kDumpColumn && row >= 0 && row < m_config.hosts.size()) {
        showDumps(m_config.hosts.at(row));
        return;
    }
    if (m_isClosing || column != 2 || row < 0 || row >= m_config.hosts.size()) {
        return;
    }
    if ((QApplication::keyboardModifiers() & Qt::ControlModifier) == 0) {
        return;
    }

    openShareInExplorer(normalizePathForUi(m_config.hosts.at(row).sharePath));
}

void MainWindow::openShareInExplorer(const QString &sharePath)
{
    if (m_isClosing || sharePath.isEmpty()) return;
    if (m_isOpeningShare
        || (m_lastShareOpenPath.compare(sharePath, Qt::CaseInsensitive) == 0
            && m_shareOpenClickTimer.isValid()
            && m_shareOpenClickTimer.elapsed() < QApplication::doubleClickInterval())) {
        return;
    }

    m_isOpeningShare = true;
    m_lastShareOpenPath = sharePath;
    m_shareOpenClickTimer.start();

    const auto started = std::make_shared<bool>(false);
    // 启动调用可能阻塞；线程不以窗口为父对象，避免退出时销毁仍在运行的线程。
    auto *thread = QThread::create([sharePath, started]() {
        *started = QProcess::startDetached("explorer.exe", QStringList() << sharePath);
    });
    connect(thread, &QThread::finished, this, [this, sharePath, started]() {
        m_isOpeningShare = false;
        if (m_isClosing) {
            return;
        }

        statusBar()->showMessage(QString(*started ? "已请求打开共享目录：%1" : "启动资源管理器失败：%1")
                                     .arg(sharePath), 3000);
    }, Qt::QueuedConnection);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);

    statusBar()->showMessage(QString("正在请求打开共享目录：%1").arg(sharePath));
    thread->start();
}

void MainWindow::handleHostTableCellDoubleClicked(int row, int column)
{
    if (m_isClosing || (column != 1 && column != 2)
        || (QApplication::keyboardModifiers() & Qt::ControlModifier) != 0) {
        return;
    }

    copyHostNameFromRow(row);
}

void MainWindow::showHostTableContextMenu(const QPoint &position)
{
    const QModelIndex index = m_hostTable->indexAt(position);
    if (!index.isValid()) {
        return;
    }

    const int row = index.row();
    if (row < 0 || row >= m_config.hosts.size()) {
        return;
    }

    QMenu menu(this);
    QAction *copyHostNameAction = menu.addAction("复制主机名");
    populateHostModes(menu.addMenu("更新模式"), row);
    const HostEntry host = m_config.hosts.at(row);
#ifdef Q_OS_WIN
    QAction *debugAction = menu.addAction("设置 VS 远程调试…");
    QAction *attachAction = menu.addAction("附加到远程进程…");
    QAction *quickAttach = menu.addAction("快速附加");
    QAction *quickAttachMemMon = menu.addAction("快速附加并监控内存");
    QAction *memMonAction = menu.addAction("远程内存泄漏监控…");
    menu.addSeparator();
    auto *file = menu.addAction("复制最新 Dump 文件");
    auto *path = menu.addAction("复制最新 Dump 完整路径");
    auto *list = menu.addAction("查看 Dump 文件…");
#endif
    QAction *selectedAction = menu.exec(m_hostTable->viewport()->mapToGlobal(position));
#ifdef Q_OS_WIN
    if (selectedAction == list) showDumps(host);
    if (selectedAction == file || selectedAction == path) {
        statusBar()->showMessage("正在查找最新 Dump 文件…");
        const auto request = ++m_dumpCopyRequest;
        const auto sequence = GetClipboardSequenceNumber();
        m_dumps->scan(host, true, [this, request, sequence, paths = selectedAction == path](const Dumps::Result &value) {
            if (m_isClosing || request != m_dumpCopyRequest) return;
            // 网络等待期间用户可能已复制其他内容，不能覆盖新的剪贴板。
            if (!value.error.isEmpty()) statusBar()->showMessage(value.error, 6000);
            else if (value.files.isEmpty()) statusBar()->showMessage("此目录没有 Dump 文件", 4000);
            else if (sequence != GetClipboardSequenceNumber()) statusBar()->showMessage("剪贴板已变化，已取消复制", 4000);
            else {
                Dumps::copy(this, {value.files.first()}, paths, [this, paths](bool ok) {
                    if (!ok) statusBar()->showMessage("剪贴板被占用或已变化，请重新复制", 4000);
                    else statusBar()->showMessage(paths ? "已复制最新 Dump 完整路径" : "已复制最新 Dump 文件，请在目标文件夹中粘贴", 4000);
                });
            }
        });
    }
#endif
    if (selectedAction == copyHostNameAction) {
        copyHostNameFromRow(row);
    }
#ifdef Q_OS_WIN
    if (selectedAction == attachAction || selectedAction == quickAttach || selectedAction == quickAttachMemMon) {
        const bool isQuick = (selectedAction == quickAttach || selectedAction == quickAttachMemMon);
        const bool defaultMemMon = (selectedAction == quickAttachMemMon);
        const QString server = hostNameFromSharePath(host.sharePath);
        VsAttachDialog dialog(this, host.name, server,
                              m_releaseDirEdit->currentText(), isQuick, true, defaultMemMon);
        if (dialog.exec() == QDialog::Accepted) {
            if (dialog.shouldStartMemMonitor()) {
                if (!m_memMonitorDialog || !m_memMonitorDialog->isMonitoringActive()) {
                    showMemMonitor(row);
                } else {
                    m_memMonitorDialog->show();
                    m_memMonitorDialog->raise();
                    m_memMonitorDialog->activateWindow();
                }
                const auto eng = dialog.usePoissonHookForMemMonitor()
                    ? MemMon::StackEngineMode::DevPrecisionHook
                    : MemMon::StackEngineMode::None;
                const quint64 sampleBytes = dialog.usePoissonHookForMemMonitor() ? 65536ULL : 0ULL;
                QString memErr;
                if (m_memMonitorDialog->startMonitoringForAttachedProcess(
                        row, dialog.attachedProcessName(), dialog.attachedPid(),
                        dialog.attachedProcessPath(), eng, sampleBytes, &memErr)) {
                    statusBar()->showMessage("已向 VS 发送远程附加请求，并联动启动内存泄漏监控", 5000);
                } else {
                    statusBar()->showMessage(QString("VS 已附加，但联动启动内存监控失败：%1").arg(memErr), 6000);
                }
            } else {
                if (m_memMonitorDialog && m_memMonitorDialog->isMonitoringActive()) {
                    m_memMonitorDialog->recordExternalMarker(
                        host.id, server, QStringLiteral("Debug"),
                        QStringLiteral("VS 远程调试已附加：%1 (PID %2)")
                            .arg(dialog.attachedProcessName()).arg(dialog.attachedPid()));
                }
                statusBar()->showMessage("已向 VS 发送远程附加请求", 4000);
            }
        }
    }
    if (selectedAction == memMonAction) {
        showMemMonitor(row);
    }
    if (selectedAction == debugAction) {
        VsDebugDialog dialog(this, host.name, host.sharePath, hostNameFromSharePath(host.sharePath),
                             m_releaseDirEdit->currentText());
        if (dialog.exec() == QDialog::Accepted)
            statusBar()->showMessage("已保存并核对 VS 远程调试设置", 4000);
    }
#endif
}

void MainWindow::copyHostNameFromRow(int row)
{
    if (row < 0 || row >= m_config.hosts.size()) {
        return;
    }

    const QString hostName = hostNameFromSharePath(m_config.hosts.at(row).sharePath);
    if (hostName.isEmpty()) {
        statusBar()->showMessage("复制主机名失败：共享目录为空", 3000);
        return;
    }

    QApplication::clipboard()->setText(hostName);
    statusBar()->showMessage(QString("已复制主机名：%1").arg(hostName), 3000);
}

void MainWindow::handleWorkerProgress(const QString &hostId, int percent, const QString &detail)
{
    if (m_stoppingHostIds.contains(hostId)) {
        return;
    }

    HostRuntimeState &runtime = m_hostRuntimeStates[hostId];
    runtime.progressPercent = percent;
    runtime.detail = detail;
    runtime.detailTooltip = detail;
    m_copyPreview->setDetails(hostId, detail, false);

    RowWidgets widgets = m_rowWidgets.value(hostId);
    if (widgets.progressBar != nullptr) {
        widgets.progressBar->setValue(percent);
    }

    const int row = hostRowForId(hostId);
    if (row >= 0 && m_hostTable->item(row, 6) != nullptr) {
        m_hostTable->item(row, 6)->setText(detail);
        m_hostTable->item(row, 6)->setToolTip(detail);
    }
    if (m_hostsCopying.contains(hostId)) {
        updateSyncProgressIndicators();
    }
}

SyncProgressSummary MainWindow::currentSyncProgressSummary() const
{
    QHash<QString, int> hostProgress;
    hostProgress.reserve(m_hostsCopying.size());
    for (const QString &hostId : m_hostsCopying) {
        const auto it = m_hostRuntimeStates.constFind(hostId);
        hostProgress.insert(hostId, it != m_hostRuntimeStates.constEnd() ? it->progressPercent : 0);
    }
    return SyncActivityIndicator::aggregateProgress(m_hostsCopying, hostProgress);
}

void MainWindow::updateSyncProgressIndicators()
{
    const SyncProgressSummary summary = currentSyncProgressSummary();
    m_copyActivity.updateProgressState(summary.active, summary.averagePercent, m_config.showTaskbarSyncProgress);

    if (m_syncEtaLabel != nullptr) {
        if (summary.active) {
            QVector<qint64> hostEtas;
            hostEtas.reserve(m_hostsCopying.size());
            for (const QString &hostId : m_hostsCopying) {
                const auto speedIt = m_hostCopySpeeds.constFind(hostId);
                hostEtas.append(speedIt != m_hostCopySpeeds.constEnd() ? speedIt->etaSeconds : -1);
            }
            const qint64 totalEta = SyncEtaEstimator::aggregateTotalEtaSeconds(hostEtas);
            const QString etaText = totalEta >= 0
                ? QStringLiteral("总剩余%1").arg(SyncEtaEstimator::formatEta(totalEta))
                : QStringLiteral("总剩余时间估算中…");
            const QString etaTip = totalEta >= 0
                ? QStringLiteral("共 %1 台主机同步中，预计全部完成还需%2").arg(summary.copyingCount).arg(SyncEtaEstimator::formatEta(totalEta))
                : QStringLiteral("共 %1 台主机同步中，正在采样计算预计剩余时间…").arg(summary.copyingCount);
            m_syncEtaLabel->setText(etaText);
            m_syncEtaLabel->setToolTip(etaTip);
            m_syncEtaLabel->setVisible(true);
        } else {
            m_syncEtaLabel->clear();
            m_syncEtaLabel->setToolTip(QString());
            m_syncEtaLabel->setVisible(false);
        }
    }

    if (!m_ui || m_ui->syncProgressWidget == nullptr) {
        return;
    }
    const bool showStatusProgress = summary.active && m_config.showStatusBarSyncProgress;
    m_ui->syncProgressWidget->setVisible(showStatusProgress);
    if (showStatusProgress) {
        m_ui->syncProgressBar->setValue(summary.averagePercent);
        m_ui->syncProgressLabel->setText(QStringLiteral("同步 %1%").arg(summary.averagePercent));
        const QString tooltip = summary.copyingCount == 1
            ? QStringLiteral("正在同步 1 台主机（%1%）").arg(summary.averagePercent)
            : QStringLiteral("正在同步 %1 台主机（平均 %2%）").arg(summary.copyingCount).arg(summary.averagePercent);
        m_ui->syncProgressWidget->setToolTip(tooltip);
        m_ui->syncProgressBar->setToolTip(tooltip);
        m_ui->syncProgressLabel->setToolTip(tooltip);
    } else {
        m_ui->syncProgressBar->setValue(0);
        m_ui->syncProgressLabel->setText(QStringLiteral("同步 0%"));
        m_ui->syncProgressWidget->setToolTip(QString());
        m_ui->syncProgressBar->setToolTip(QString());
        m_ui->syncProgressLabel->setToolTip(QString());
    }
}

void MainWindow::updateCopyActivityForHostState(const QString &hostId, int state)
{
    const bool wasCopying = m_hostsCopying.contains(hostId);
    const bool nowCopying = state == SyncWorker::Syncing;
    if (nowCopying) {
        if (!wasCopying) {
            m_hostRuntimeStates[hostId].progressPercent = 0;
            auto &speed = m_hostCopySpeeds[hostId];
            speed.activeBytesPerSecond = -1.0;
            speed.activeElapsedMs = 0;
            speed.etaSeconds = -1;
        }
        m_hostsCopying.insert(hostId);
    } else {
        if (wasCopying) {
            auto &speed = m_hostCopySpeeds[hostId];
            speed.activeBytesPerSecond = -1.0;
            speed.activeElapsedMs = 0;
            speed.etaSeconds = -1;
        }
        m_hostsCopying.remove(hostId);
    }
    if (wasCopying != nowCopying) {
        if (nowCopying && m_networkMonitor)
            m_networkMonitor->refreshLocalState(true);
        refreshHostLinks();
    }
    updateSyncProgressIndicators();
    if (wasCopying != nowCopying && m_config.releaseProfiles.size() > 1) {
        refreshReleaseProfilesUi();
    }
}

void MainWindow::handleWorkerState(const QString &hostId,
                                   int state,
                                   int mismatchPercent,
                                   const QString &statusText,
                                   const QString &detail,
                                   const QString &detailTooltip)
{
    // 停止请求之后到达的旧信号不得覆盖停止状态；等线程退出后再显示已停止。
    if (m_stoppingHostIds.contains(hostId)) {
        return;
    }

    const bool wasCopying = m_hostsCopying.contains(hostId);
    updateCopyActivityForHostState(hostId, state);

    HostRuntimeState &runtime = m_hostRuntimeStates[hostId];
    runtime.hasState = true;
    runtime.state = state;
    runtime.mismatchPercent = mismatchPercent;
    runtime.statusText = statusText;
    runtime.detail = detail;
    runtime.detailTooltip = detailTooltip.isEmpty() ? detail : detailTooltip;
    const bool remember = state != SyncWorker::Checking && state != SyncWorker::Syncing
        && state != SyncWorker::Stopping;
    m_copyPreview->setDetails(hostId, runtime.detailTooltip, remember);

    const int row = hostRowForId(hostId);
    if (row >= 0) {
        RowWidgets widgets = m_rowWidgets.value(hostId);
        int currentProgress = widgets.progressBar != nullptr ? widgets.progressBar->value() : runtime.progressPercent;
        if (!wasCopying && state == SyncWorker::Syncing) {
            currentProgress = 0;
        }
        if (state != SyncWorker::Checking) runtime.progressPercent = currentProgress;
        updateHostRow(row, state, mismatchPercent, statusText, detail, detailTooltip, currentProgress);
    }
}

bool MainWindow::handleWorkerCopySucceeded(const QString &hostId, const QDateTime &completedUtc, quint64 revision)
{
    if (m_isClosing || !completedUtc.isValid() || m_stoppingHostIds.contains(hostId)) {
        return false;
    }

    collectUiToConfig();
    if (m_syncContextRevisions.value(hostId) != revision) {
        return false;
    }

    bool updated = false;
    bool updatedActive = false;
    for (ReleaseProfile &profile : m_config.releaseProfiles) {
        for (HostEntry &host : profile.hosts) {
            if (host.id == hostId) {
                host.lastSyncUtc = completedUtc.toUTC();
                updated = true;
                if (profile.id == m_config.activeProfileId) updatedActive = true;
                break;
            }
        }
        if (updated) break;
    }
    if (!updated) return false;

    if (updatedActive) {
        m_config.syncTopLevelFromActiveProfile();
        refreshLastSyncTimes();
    }
    QString error;
    if (!ConfigManager::save(m_configPath, m_config, &error)) {
        RoundedMessageBox::warning(this, "同步时间保存失败", QString("文件同步已完成，但同步时间无法写入配置：%1").arg(error));
    }
    return true;
}

void MainWindow::handleWorkerFinished(const QString &hostId)
{
    if (m_hostsCopying.remove(hostId)) {
        updateSyncProgressIndicators();
        if (m_config.releaseProfiles.size() > 1) {
            refreshReleaseProfilesUi();
        }
    }
    QThread *thread = m_runningThreads.value(hostId, nullptr);
    if (thread != nullptr) {
        thread->quit();
    }
}

void MainWindow::pollForChanges()
{
    if (m_isClosing || hasRunningWorkers()) {
        return;
    }
    if (m_backgroundTasksPaused) {
        installSilentUpdateIfIdle();
        return;
    }

    // 由后台任务一次完成扫描与比较，界面线程不再重复遍历 Release。
    startOperations(m_config.autoSync, true);
    if (!hasRunningWorkers()) installSilentUpdateIfIdle();
}

void MainWindow::updateHostRow(int row,
                               int state,
                               int mismatchPercent,
                               const QString &statusText,
                               const QString &detail,
                               const QString &detailTooltip,
                               int progressPercent)
{
    if (row < 0 || row >= m_hostTable->rowCount()) {
        return;
    }

    const QColor color = colorForState(state, mismatchPercent);
    if (QTableWidgetItem *status = m_hostTable->item(row, 5)) {
        status->setBackground(color);
        status->setForeground(QColor("#172b42"));
        status->setText(statusText);
        status->setToolTip(statusText);
    }
    const QString hostId = m_config.hosts.value(row).id;
    m_checkDisplays.remove(hostId);
    if (m_hostTable->item(row, 6) != nullptr) {
        m_hostTable->item(row, 6)->setText(detail);
        const QString tooltip = detailTooltip.isEmpty() ? detail : detailTooltip;
        m_hostTable->item(row, 6)->setToolTip(tooltip);
        // 扫描和复制中的短提示不覆盖最近一次完整检查结果。
        const bool remember = state != SyncWorker::Checking && state != SyncWorker::Syncing
            && state != SyncWorker::Stopping;
        m_copyPreview->setDetails(hostId, tooltip, remember);
    }

    RowWidgets widgets = m_rowWidgets.value(hostId);
    // 检查阶段保留上次同步进度，避免周期检查造成进度条闪动。
    if (widgets.progressBar != nullptr && state != SyncWorker::Checking) {
        if (widgets.progressBar->value() != progressPercent) {
            widgets.progressBar->setValue(progressPercent);
        }
        const QString progressStyle = QString("QProgressBar { text-align: center; color: #213852; background-color: #f5f8fc; } QProgressBar::chunk { background-color: %1; }")
                                          .arg(color.darker(110).name());
        if (widgets.progressBar->styleSheet() != progressStyle) {
            widgets.progressBar->setStyleSheet(progressStyle);
        }
    }
}

QColor MainWindow::colorForState(int state, int mismatchPercent) const
{
    switch (state) {
    case SyncWorker::InSync:
        return QColor("#d8f0e2");
    case SyncWorker::Mismatch: {
        const int intensity = qBound(0, mismatchPercent, 100);
        const int green = 231 - intensity / 3;
        const int blue = 231 - intensity / 4;
        return QColor(255, green, blue);
    }
    case SyncWorker::Disconnected:
    case SyncWorker::Stopped:
        return QColor("#e5eaf1");
    case SyncWorker::Error:
        return QColor("#ffe3c6");
    case SyncWorker::Syncing:
        return QColor("#cee5fc");
    case SyncWorker::Checking:
    case SyncWorker::Stopping:
    default:
        return QColor("#e7f1fc");
    }
}

QString MainWindow::normalizedExtension(const QString &value) const
{
    QStringList normalized;
    if (!SyncPlan::normalizeTypes(QStringList{value}, &normalized) || normalized.isEmpty()) {
        return QString();
    }
    return normalized.first();
}

void MainWindow::requestAutoSync(const QString &statusMessage)
{
    if (m_isClosing || !m_config.autoSync) {
        return;
    }

    if (hasRunningWorkers()) {
        m_pendingSyncAfterCurrentRun = true;
        m_pendingSyncStatusMessage = statusMessage;
        statusBar()->showMessage(QString("%1，当前任务完成后立即执行").arg(statusMessage), 3000);
        return;
    }

    m_pendingSyncStatusMessage.clear();
    statusBar()->showMessage(statusMessage, 3000);
    startOperations(true);
}

QVector<int> MainWindow::targetRows() const
{
    QVector<int> rows;
    for (int row = 0; row < m_config.hosts.size(); ++row) {
        if (m_config.hosts.at(row).isSyncActive()) {
            rows.push_back(row);
        }
    }

    return rows;
}

void MainWindow::startOperations(bool performCopy, bool backgroundPoll, bool fromShortcut,
                                 const QString &onlyProfileId, bool strict)
{
    if (m_isClosing || m_backgroundTasksPaused) {
        return;
    }

    // 启动后立即手动同步时，延迟检查不得再次扫描或覆盖刚完成的结果。
    if (onlyProfileId.isEmpty()) m_startupCheckPending = false;
    collectUiToConfig();
    expireElapsedHostModes();
    // 执行复制时延后到复制完成后再扫描 Dump，避免在复制刚开始时与 SMB 传输争抢同一通道。
    if (!performCopy) {
        for (const auto &host : m_config.hosts) m_dumps->scan(host, !backgroundPoll);
    }
    const bool feedback = fromShortcut && m_config.showShortcutFeedback;
    auto logSkipped = [&](const QString &reason) {
        const QJsonObject result{{"reason", reason}, {"copy", performCopy}};
        if (backgroundPoll) Diagnostics::backgroundState(m_configPath + "/eligibility", {}, result, {{"trigger", "background_poll"}, {"configuration", m_configPath}});
        else Diagnostics::event("sync.skipped", result);
    };

    QString conflict;
    if (findRemoteConflict(m_config, &conflict)) {
        logSkipped("remote_conflict");
        statusBar()->showMessage("同步已阻止：存在冲突的远端共享目录", 5000);
        if (!backgroundPoll) {
            if (feedback) m_syncCompletionToast->present("无法同步", "存在冲突的远端目录", SyncCompletionToast::Warning);
            else RoundedMessageBox::warning(this, QStringLiteral("远端目录冲突"), conflict);
        }
        return;
    }

    struct PlannedTask {
        ReleaseProfile profile;
        HostEntry host;
        QStringList selectedTypes;
        std::shared_ptr<SyncWorker::LocalSnapshot> snapshot;
    };
    QVector<PlannedTask> tasks;
    int enabledProfiles = 0;
    int enabledHostsCount = 0;
    int profilesWithRulesOrTypes = 0;
    for (const ReleaseProfile &profile : m_config.releaseProfiles) {
        if (!onlyProfileId.isEmpty() && profile.id != onlyProfileId) continue;
        if (!profile.enabled) continue;
        ++enabledProfiles;

        QVector<HostEntry> enabledHosts;
        for (const HostEntry &host : profile.hosts) {
            if (host.isSyncActive()) enabledHosts.append(host);
        }
        enabledHostsCount += enabledHosts.size();
        if (enabledHosts.isEmpty()) continue;

        QStringList selectedTypes = profile.selectedFileTypes;
        selectedTypes.removeDuplicates();
        const bool hasRules = std::any_of(profile.syncRules.cbegin(), profile.syncRules.cend(),
                                          [](const SyncRule &rule) { return rule.enabled; });
        if (selectedTypes.isEmpty() && !hasRules) continue;
        ++profilesWithRulesOrTypes;

        const auto snapshot = enabledHosts.size() > 1 ? std::make_shared<SyncWorker::LocalSnapshot>() : nullptr;
        for (const HostEntry &host : enabledHosts) {
            tasks.append({profile, host, selectedTypes, snapshot});
        }
    }

    if (enabledProfiles == 0) {
        logSkipped("no_enabled_profiles");
        if (performCopy) {
            statusBar()->showMessage("没有启用参与同步的 Release 方案。", 3000);
            if (feedback) m_syncCompletionToast->present("无法同步", "请先勾选至少一个参与同步的方案", SyncCompletionToast::Warning);
        }
        return;
    }
    if (enabledHostsCount == 0) {
        logSkipped("no_target_hosts");
        if (performCopy) {
            statusBar()->showMessage("没有已启用的主机。", 3000);
            if (feedback) m_syncCompletionToast->present("无法同步", "请先启用目标主机", SyncCompletionToast::Warning);
        }
        return;
    }
    if (profilesWithRulesOrTypes == 0 || tasks.isEmpty()) {
        logSkipped("no_types_or_rules");
        if (performCopy) {
            statusBar()->showMessage("请勾选基本同步类型，或启用至少一条附加同步规则。", 3000);
            if (feedback) m_syncCompletionToast->present("无法同步", "请选择文件类型或启用同步规则", SyncCompletionToast::Warning);
        }
        return;
    }

    if (performCopy && m_memMonitorDialog) {
        const QVector<MemMon::ActiveMonitorInfo> activeMons = m_memMonitorDialog->activeMonitors();
        if (!activeMons.isEmpty()) {
            QVector<int> conflictIndices;
            QStringList conflictLines;
            for (int i = 0; i < tasks.size(); ++i) {
                const QString hName = hostNameFromSharePath(tasks[i].host.sharePath);
                const auto hits = MemMon::findSyncConflictingMonitors(activeMons, QVector<HostEntry>{tasks[i].host}, tasks[i].profile.releaseDir);
                if (!hits.isEmpty()) {
                    conflictIndices.append(i);
                    QStringList procs;
                    for (const auto &m : hits) procs.append(m.processName);
                    conflictLines.append(QStringLiteral("• %1（%2）正在监控：%3")
                                             .arg(hostDisplayText(tasks[i].host), hName.isEmpty() ? QStringLiteral("本机") : hName, procs.join(QStringLiteral("、"))));
                }
            }
            if (!conflictIndices.isEmpty()) {
                if (backgroundPoll) {
                    QSet<int> skipSet;
                    for (int idx : conflictIndices) skipSet.insert(idx);
                    QVector<PlannedTask> filtered;
                    for (int i = 0; i < tasks.size(); ++i) {
                        if (!skipSet.contains(i)) filtered.append(tasks[i]);
                    }
                    tasks = filtered;
                    statusBar()->showMessage(QStringLiteral("已暂缓向正在内存泄漏监控的主机自动同步（避免覆盖运行中 PDB）。"), 5000);
                    if (tasks.isEmpty()) return;
                } else {
                    RoundedMessageBox box(this);
                    box.setIcon(QMessageBox::Warning);
                    box.setWindowTitle(QStringLiteral("检测到正在进行的内存泄漏监控"));
                    box.setText(QStringLiteral("以下目标正在进行内存泄漏监控，直接同步会覆盖程序及 .pdb 文件，可能导致运行中程序占用冲突或后续 PDB 堆栈符号失配：\n\n%1\n\n请选择处理方式：")
                                    .arg(conflictLines.join(QStringLiteral("\n"))));
                    QPushButton *skipBtn = box.addButton(QStringLiteral("跳过正在监控的主机"), QMessageBox::AcceptRole);
                    QPushButton *archiveBtn = box.addButton(QStringLiteral("先归档远端旧 PDB 再同步"), QMessageBox::ActionRole);
                    QPushButton *stopBtn = box.addButton(QStringLiteral("停止监控后再同步"), QMessageBox::DestructiveRole);
                    QPushButton *cancelBtn = box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
                    box.setDefaultButton(skipBtn);
                    box.setEscapeButton(cancelBtn);
                    box.exec();
                    QAbstractButton *clicked = box.clickedButton();
                    if (!clicked || clicked == cancelBtn) {
                        return;
                    } else if (clicked == skipBtn) {
                        QSet<int> skipSet;
                        for (int idx : conflictIndices) skipSet.insert(idx);
                        QVector<PlannedTask> filtered;
                        for (int i = 0; i < tasks.size(); ++i) {
                            if (!skipSet.contains(i)) filtered.append(tasks[i]);
                        }
                        tasks = filtered;
                        if (tasks.isEmpty()) {
                            statusBar()->showMessage(QStringLiteral("已跳过正在进行内存泄漏监控的主机。"), 4000);
                            return;
                        }
                    } else if (clicked == archiveBtn) {
                        int totalArchived = 0;
                        for (int idx : conflictIndices) {
                            const HostEntry &ch = tasks[idx].host;
                            const QString srv = hostNameFromSharePath(ch.sharePath);
                            const int n = m_memMonitorDialog->archiveRemotePdbsForMonitor(ch.id, srv);
                            totalArchived += n;
                            if (n > 0) {
                                m_memMonitorDialog->recordExternalMarker(
                                    ch.id, srv, QStringLiteral("Sync"),
                                    QStringLiteral("同步前已归档 %1 个远端旧 PDB").arg(n));
                            }
                        }
                        statusBar()->showMessage(
                            totalArchived > 0
                                ? QStringLiteral("已归档 %1 个远端旧 PDB 至本机缓存，继续同步…").arg(totalArchived)
                                : QStringLiteral("未发现需归档的新 PDB，继续同步…"),
                            5000);
                    } else if (clicked == stopBtn) {
                        for (int idx : conflictIndices) {
                            const HostEntry &ch = tasks[idx].host;
                            m_memMonitorDialog->stopMonitoringForHost(ch.id, hostNameFromSharePath(ch.sharePath), QStringLiteral("用户选择停止监控后再同步"));
                        }
                    }
                }
            }
        }
    }
    if (backgroundPoll) Diagnostics::backgroundState(m_configPath + "/eligibility", {}, {{"reason", "ready"}, {"copy", performCopy}}, {{"trigger", "background_poll"}, {"configuration", m_configPath}});
    if (feedback) m_syncCompletionToast->present("已收到手动同步请求", "正在检查文件", SyncCompletionToast::Information);
    const auto round = std::make_shared<SyncRoundFeedback>();
    const bool multipleEnabledProfiles = enabledProfiles > 1;
    for (const PlannedTask &task : tasks) {
        const ReleaseProfile &profile = task.profile;
        const HostEntry &host = task.host;
        const QString profileName = profile.name;
        if (m_runningThreads.contains(host.id)) {
            continue;
        }

        auto *thread = new QThread(this);
        auto *worker = new SyncWorker(host, profile.releaseDir, task.selectedTypes, performCopy,
                                      profile.syncRules, nullptr, profile.excludedFilePatterns,
                                      m_resourceMonitor, profile.copyEngine, profile.testCopyFileTypes);
        worker->setLocalSnapshot(task.snapshot);
        worker->setStrictVerification(strict);
        worker->setProperty("diagnosticsSourceClass", sender() ? sender()->metaObject()->className() : "startup_or_direct");
        worker->setProperty("diagnosticsSourceObject", sender() ? sender()->objectName() : QString());
        worker->setProperty("diagnosticsBackground", backgroundPoll);
        worker->setProperty("diagnosticsScope", m_configPath);
        worker->moveToThread(thread);

        const quint64 revision = m_syncContextRevisions.value(host.id);
        const auto previous = m_checkDisplays.constFind(host.id);
        const bool preserveChecking = backgroundPoll && previous != m_checkDisplays.constEnd() && previous->revision == revision;
        ++round->running;
        struct OperationDisplay {
            bool copying = false;
            bool verifying = false;
            bool deferredCopy = false;
            int pendingPercent = -1;
            QString pendingDetail;
            int finalState = SyncWorker::Checking;
            QString finalStatus;
            bool copied = false;
        };
        const auto display = std::make_shared<OperationDisplay>();
        if (m_deferredCopies.contains(host.id))
            display->deferredCopy = m_deferredCopies.take(host.id) == revision && performCopy;
        connect(thread, &QThread::started, worker, &SyncWorker::process);
        connect(worker, &SyncWorker::verificationProgress, this, [this, revision, display](
                const QString &id, int percent, const QString &detail) {
            if (m_syncContextRevisions.value(id) != revision || m_stoppingHostIds.contains(id)) return;
            if (!display->verifying) {
                display->verifying = true;
                handleWorkerState(id, SyncWorker::Checking, 0, QStringLiteral("校验中"), detail, detail);
            }
            handleWorkerProgress(id, percent, detail);
        });
        connect(worker, &SyncWorker::verificationDeferred, this, [this, revision, display, round](
                const QString &id, bool copied) {
            round->deferred = true;
            if (m_syncContextRevisions.value(id) != revision || m_stoppingHostIds.contains(id)) return;
            // 已复制的批次等下一轮核对成功再更新上次同步时间。
            if (copied || display->deferredCopy) m_deferredCopies.insert(id, revision);
            handleWorkerState(id, SyncWorker::Checking, 0, QStringLiteral("已排队"),
                              QStringLiteral("本次校验已中断，等待手动同步"), QString());
        });
        connect(worker, &SyncWorker::copySpeedUpdated, this, [this, revision](const QString &hostId, double bytesPerSecond, qint64 elapsedMs) {
            if (m_syncContextRevisions.value(hostId) != revision || m_stoppingHostIds.contains(hostId)) return;
            auto &speed = m_hostCopySpeeds[hostId];
            speed.activeBytesPerSecond = bytesPerSecond;
            speed.activeElapsedMs = elapsedMs;
            if (bytesPerSecond >= 0.0) {
                speed.lastBytesPerSecond = bytesPerSecond;
                speed.lastUpdated = QDateTime::currentDateTime();
            }
            refreshHostLinks();
        });
        connect(worker, &SyncWorker::copyEtaUpdated, this, [this, revision](const QString &hostId, qint64 etaSeconds) {
            if (m_syncContextRevisions.value(hostId) != revision || m_stoppingHostIds.contains(hostId)) return;
            m_hostCopySpeeds[hostId].etaSeconds = etaSeconds;
            if (m_hostsCopying.contains(hostId)) {
                updateSyncProgressIndicators();
            }
        });
        connect(worker, &SyncWorker::progressChanged, this, [this, revision, preserveChecking, display](const QString &hostId, int percent, const QString &detail) {
            if (m_syncContextRevisions.value(hostId) != revision) return;
            if (preserveChecking && !display->copying && !display->verifying) { display->pendingPercent = percent; display->pendingDetail = detail; return; }
            handleWorkerProgress(hostId, percent, detail);
        });
        connect(worker, &SyncWorker::recentFilesChanged, this, [this](const QString &hostId, const QStringList &files, const QString &title) {
            if (!m_isClosing) {
                m_copyPreview->setRecentFiles(hostId, files, title);
            }
        });
        connect(worker, &SyncWorker::stateChanged, this, [this, revision, backgroundPoll, preserveChecking, display](const QString &hostId,
            int state, int mismatch, const QString &status, const QString &detail, const QString &tooltip, const QByteArray &signature) {
            if (m_syncContextRevisions.value(hostId) != revision || m_stoppingHostIds.contains(hostId)) return;
            // 后台检查保留上一轮最终显示；真正复制的状态先于进度到达，之后正常显示复制过程。
            if (state == SyncWorker::Syncing) {
                if (backgroundPoll && !display->copying) statusBar()->showMessage("检测到文件差异，开始自动同步", 3000);
                display->copying = true;
                display->verifying = false;
            }
            if (preserveChecking && state == SyncWorker::Checking) return;
            const bool terminal = state != SyncWorker::Checking && state != SyncWorker::Syncing && state != SyncWorker::Stopping;
            if (terminal) {
                display->finalState = state;
                display->finalStatus = status;
                if (state == SyncWorker::InSync && display->deferredCopy && !display->copying)
                    display->copied = handleWorkerCopySucceeded(hostId, QDateTime::currentDateTimeUtc(), revision);
            }
            const auto previous = m_checkDisplays.constFind(hostId);
            if (terminal && backgroundPoll && !display->copying && !display->verifying && previous != m_checkDisplays.constEnd()
                && previous->revision == revision && previous->signature == signature) return;
            // 先等最终结果决定是否更新，恢复一致时仍须应用被暂存的“无需复制”完成进度。
            if (terminal && display->pendingPercent >= 0) handleWorkerProgress(hostId, display->pendingPercent, display->pendingDetail);
            handleWorkerState(hostId, state, mismatch, status, detail, tooltip);
            if (terminal) m_checkDisplays.insert(hostId, {revision, signature});
        });
        connect(worker, &SyncWorker::copySucceeded, this, [this, revision, display](const QString &hostId, const QDateTime &completedUtc) {
            display->copied = handleWorkerCopySucceeded(hostId, completedUtc, revision);
        });
        connect(worker, &SyncWorker::finished, this, &MainWindow::handleWorkerFinished);
        connect(worker, &SyncWorker::finished, worker, &QObject::deleteLater);
        connect(thread, &QThread::finished, thread, &QObject::deleteLater);
        connect(thread, &QThread::finished, this, [this, host, profileName, multipleEnabledProfiles, revision, display, round, feedback, backgroundPoll, performCopy]() {
            if (performCopy && host.syncMode == HostSyncMode::Once && !m_isClosing && !round->deferred
                && !m_stoppingHostIds.contains(host.id) && m_syncContextRevisions.value(host.id) == revision)
                expireElapsedHostModes(host.id);
            const bool wasCopying = m_hostsCopying.remove(host.id);
            if (display->copied && !m_isClosing && m_syncContextRevisions.value(host.id) == revision) {
                m_dumps->scan(host, true);
                if (m_memMonitorDialog) {
                    m_memMonitorDialog->recordExternalMarker(
                        host.id,
                        hostNameFromSharePath(host.sharePath),
                        QStringLiteral("Sync"),
                        QStringLiteral("同步完成：%1").arg(hostDisplayText(host)));
                }
            }
            updateSyncProgressIndicators();
            if (wasCopying && m_config.releaseProfiles.size() > 1) {
                refreshReleaseProfilesUi();
            }
            // 同一轮的工作线程可能以任意顺序退出，最后一个负责发布本轮的实际结果。
            if (m_syncContextRevisions.value(host.id) == revision && !m_stoppingHostIds.contains(host.id)) {
                const auto name = multipleEnabledProfiles
                    ? QStringLiteral("[%1] %2").arg(profileName, hostDisplayText(host))
                    : hostDisplayText(host);
                if (display->copied) round->copied.append(name);
                else if (display->finalState == SyncWorker::InSync) ++round->upToDate;
                else if (!display->finalStatus.isEmpty())
                    round->failures.append(QStringLiteral("%1（%2）").arg(name, display->finalStatus));
            }
            if (--round->running == 0 && !m_isClosing && !m_backgroundTasksPaused && !round->deferred)
                round->showResult(*m_syncCompletionToast, feedback && m_config.showShortcutFeedback);
            m_runningThreads.remove(host.id);
            m_runningWorkers.remove(host.id);
            m_cancellationFlags.remove(host.id);
            m_cancelContexts.remove(host.id);
            m_verificationYieldFlags.remove(host.id);
            m_activeCopyHostIds.remove(host.id);
            m_strictRunningHostIds.remove(host.id);
            if (auto speedIt = m_hostCopySpeeds.find(host.id); speedIt != m_hostCopySpeeds.end()) {
                speedIt->etaSeconds = -1;
            }
            if (m_stoppingHostIds.remove(host.id)) {
                HostRuntimeState &runtime = m_hostRuntimeStates[host.id];
                runtime.hasState = true;
                runtime.state = SyncWorker::Stopped;
                runtime.mismatchPercent = 0;
                runtime.statusText = QStringLiteral("已停止");
                runtime.detail = QStringLiteral("操作已被用户停止");
                runtime.detailTooltip = runtime.detail;
                const int row = hostRowForId(host.id);
                if (row >= 0) {
                    const RowWidgets widgets = m_rowWidgets.value(host.id);
                    const int progress = widgets.progressBar != nullptr ? widgets.progressBar->value() : runtime.progressPercent;
                    runtime.progressPercent = progress;
                    updateHostRow(row, SyncWorker::Stopped, 0, runtime.statusText, runtime.detail, QString(), progress);
                }
            }
            updateSyncLockState();
            if (!hasRunningWorkers()) {
                if (m_isClosing) {
                    finishExit();
                    return;
                }

                if (m_pendingSyncAfterCurrentRun) {
                    m_pendingSyncAfterCurrentRun = false;
                    const QString pendingMessage = m_pendingSyncStatusMessage.isEmpty()
                        ? QString("开始执行队列中的同步任务")
                        : m_pendingSyncStatusMessage;
                    m_pendingSyncStatusMessage.clear();
                    statusBar()->showMessage(pendingMessage, 3000);
                    const bool fromShortcut = m_pendingShortcut;
                    const bool strictSync = m_pendingStrictSync;
                    m_pendingStrictSync = false;
                    m_pendingShortcut = false;
                    startOperations(true, false, fromShortcut, {}, strictSync);
                    return;
                }

                if (backgroundPoll && round->copied.isEmpty() && installSilentUpdateIfIdle()) return;
                statusBar()->showMessage(m_backgroundTasksPaused ? "已停止，自动同步已关闭" : "所有后台任务已结束", 3000);
            }
        });

        m_runningThreads.insert(host.id, thread);
        m_runningWorkers.insert(host.id, worker);
        m_cancellationFlags.insert(host.id, worker->cancellationFlag());
        m_cancelContexts.insert(host.id, worker->cancelContext());
        m_verificationYieldFlags.insert(host.id, worker->verificationYieldFlag());
        if (performCopy) m_activeCopyHostIds.insert(host.id);
        if (strict) m_strictRunningHostIds.insert(host.id);
        updateSyncLockState();
        if (!preserveChecking) {
            HostRuntimeState &runtime = m_hostRuntimeStates[host.id];
            runtime.hasState = true;
            runtime.state = SyncWorker::Checking;
            runtime.mismatchPercent = 0;
            runtime.statusText = QStringLiteral("检测中");
            runtime.detail = QStringLiteral("准备检测...");
            runtime.detailTooltip = runtime.detail;
            const int row = hostRowForId(host.id);
            if (row >= 0) {
                updateHostRow(row, SyncWorker::Checking, 0,
                              runtime.statusText,
                              runtime.detail,
                              runtime.detailTooltip,
                              0);
            }
        }
        thread->start();
    }
}

bool MainWindow::hasRunningWorkers() const
{
    return !m_runningThreads.isEmpty();
}

bool MainWindow::hasActiveCopyWorkers() const
{
    return !m_activeCopyHostIds.isEmpty() || !m_hostsCopying.isEmpty();
}

void MainWindow::updateSyncLockState()
{
    if (!m_ui) return;
    const bool locked = hasActiveCopyWorkers();
    const QString lockTip = QStringLiteral("同步进行中，停止后可修改");
    const QVector<QWidget *> targets = {
        m_ui->releaseDirEdit,
        m_ui->browseButton,
        m_ui->releaseProfileCombo,
        m_ui->profileEnabledCheck,
        m_ui->addProfileButton,
        m_ui->renameProfileButton,
        m_ui->removeProfileButton,
    };

    if (locked && !m_syncControlsLocked) {
        m_savedSyncLockToolTips.clear();
        for (QWidget *w : targets) {
            if (!w) continue;
            m_savedSyncLockToolTips.insert(w, w->toolTip());
        }
    }

    for (QWidget *w : targets) {
        if (!w) continue;
        if (w == m_ui->removeProfileButton) {
            w->setEnabled(!locked && m_config.releaseProfiles.size() > 1);
        } else {
            w->setEnabled(!locked);
        }
        if (locked) {
            w->setToolTip(lockTip);
        } else if (m_syncControlsLocked && m_savedSyncLockToolTips.contains(w)) {
            w->setToolTip(m_savedSyncLockToolTips.value(w));
        }
    }
    if (!locked && m_syncControlsLocked) {
        m_savedSyncLockToolTips.clear();
    }
    m_syncControlsLocked = locked;

    if (m_ui->stopButton) {
        bool allStopping = !m_runningThreads.isEmpty();
        for (auto it = m_runningThreads.constBegin(); it != m_runningThreads.constEnd(); ++it) {
            if (!m_stoppingHostIds.contains(it.key())) {
                allStopping = false;
                break;
            }
        }
        if (allStopping) {
            m_ui->stopButton->setText(QStringLiteral("正在停止…"));
            m_ui->stopButton->setEnabled(false);
        } else {
            m_ui->stopButton->setText(m_stopButtonDefaultText.isEmpty() ? QStringLiteral("停止") : m_stopButtonDefaultText);
            m_ui->stopButton->setEnabled(true);
        }
    }
}

void MainWindow::updateTimerInterval()
{
    if (m_pollTimer != nullptr) {
        m_pollTimer->setInterval(qMax(1, m_config.scanIntervalSeconds) * 1000);
    }
}

bool MainWindow::isSystemAutoStartEnabled() const
{
#ifdef Q_OS_WIN
    QSettings settings(kAutoStartRunKey, QSettings::NativeFormat);
    const QString value = settings.value(kAutoStartValueName).toString().trimmed();
    return value.compare(startupCommand(), Qt::CaseInsensitive) == 0;
#else
    return false;
#endif
}

bool MainWindow::setSystemAutoStartEnabled(bool enabled, QString *errorMessage) const
{
#ifndef Q_OS_WIN
    if (enabled && errorMessage != nullptr) {
        *errorMessage = "当前平台不支持开机自启。";
    }
    return !enabled;
#else
    QSettings settings(kAutoStartRunKey, QSettings::NativeFormat);
    if (enabled) {
        settings.setValue(kAutoStartValueName, startupCommand());
    } else {
        settings.remove(kAutoStartValueName);
    }
    settings.sync();

    if (settings.status() != QSettings::NoError) {
        if (errorMessage != nullptr) {
            *errorMessage = "无法写入当前用户的 Run 注册表项。";
        }
        return false;
    }

    return true;
#endif
}
