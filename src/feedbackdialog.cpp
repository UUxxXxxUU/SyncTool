#include "feedbackdialog.h"
#include "feedbackdesk.h"
#include "diagnostics.h"
#include "processresources.h"

#include <QApplication>
#include <QBuffer>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDialogButtonBox>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QEvent>
#include <QHeaderView>
#include <QPainter>
#include <QPen>
#include <QHBoxLayout>
#include <QHash>
#include <QImage>
#include <QImageReader>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QNetworkReply>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScreen>
#include <QScrollBar>
#include <QSet>
#include <QSettings>
#include <QDateTime>
#include <QHideEvent>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTextCursor>
#include <QThread>
#include <QTimer>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>
#include <QWidget>

#ifdef Q_OS_WIN
#include <windows.h>
#include <wincred.h>
#endif

namespace {
constexpr const char *kDefaultFeedbackService = "https://synctool-feedback.2697751293.workers.dev";
constexpr int kMaxUploadImageBytes = 4 * 1024 * 1024;
constexpr int kMaxRawImageBytes = 20 * 1024 * 1024;
constexpr int kMaxDownloadBytes = kMaxUploadImageBytes + 1024 * 1024;
constexpr int kMaxImageLoads = 2;
constexpr int kMaxDiagnosticsSummaryChars = 1500;

QImage decodeFeedbackPreview(QByteArray bytes)
{
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::ReadOnly)) return {};
    QImageReader reader(&buffer);
    const QSize size = reader.size();
    // 压缩体积不能限制解码后的内存，先校验像素数，再优先使用解码器缩放。
    if (size.isEmpty() || qint64(size.width()) * size.height() > 32LL * 1024 * 1024) return {};
    const QSize target = size.scaled(760, 520, Qt::KeepAspectRatio);
    if (target.isEmpty()) return {};
    if (reader.supportsOption(QImageIOHandler::ScaledSize) && target.width() < size.width())
        reader.setScaledSize(target);
    const QImage image = reader.read();
    if (image.isNull()) return {};
    return image.scaled(target, Qt::KeepAspectRatio, Qt::SmoothTransformation);
}

QString draftPath()
{
    const QString root = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    return QDir(root).filePath(QStringLiteral("RemoteReleaseSync/Feedback/Drafts/current.json"));
}

QByteArray credential(const QString &key)
{
#ifdef Q_OS_WIN
    PCREDENTIALW value = nullptr;
    if (CredReadW(reinterpret_cast<LPCWSTR>(key.utf16()), CRED_TYPE_GENERIC, 0, &value)) {
        const QByteArray token(reinterpret_cast<const char *>(value->CredentialBlob), int(value->CredentialBlobSize));
        CredFree(value);
        return token;
    }
#else
    Q_UNUSED(key);
#endif
    return {};
}

bool saveCredential(const QString &key, const QByteArray &token)
{
#ifdef Q_OS_WIN
    CREDENTIALW value{};
    value.Type = CRED_TYPE_GENERIC;
    value.TargetName = const_cast<LPWSTR>(reinterpret_cast<LPCWSTR>(key.utf16()));
    value.CredentialBlobSize = DWORD(token.size());
    value.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<char *>(token.constData()));
    value.Persist = CRED_PERSIST_LOCAL_MACHINE;
    return CredWriteW(&value, 0) != FALSE;
#else
    Q_UNUSED(key);
    Q_UNUSED(token);
    return false;
#endif
}

QByteArray deviceToken()
{
    quint32 words[8];
    QRandomGenerator::system()->fillRange(words);
    return QByteArray(reinterpret_cast<const char *>(words), sizeof(words)).toHex();
}

QUrl feedbackUrl(const QString &text)
{
    const QUrl url(text.trimmed(), QUrl::StrictMode);
    const QString host = url.host().toLower();
    const bool local = host == QStringLiteral("localhost") || host == QStringLiteral("127.0.0.1") || host == QStringLiteral("::1");
    const bool validScheme = url.scheme() == QStringLiteral("https") || (local && url.scheme() == QStringLiteral("http"));
    if (!url.isValid() || !validScheme || host.isEmpty() || !url.userInfo().isEmpty() || url.hasQuery() || url.hasFragment()
        || (!url.path().isEmpty() && url.path() != QStringLiteral("/"))) {
        return {};
    }
    return url;
}

bool isLegacyLocalService(const QString &text)
{
    const QUrl url(text.trimmed(), QUrl::StrictMode);
    if (!url.isValid()) return false;
    const QString host = url.host().toLower();
    return url.scheme() == QStringLiteral("http")
        && (host == QStringLiteral("127.0.0.1") || host == QStringLiteral("localhost") || host == QStringLiteral("::1"));
}

QString statusText(const QString &status)
{
    static const QHash<QString, QString> names{
        {"received", QStringLiteral("已收到")}, {"analysing", QStringLiteral("分析中")},
        {"needs_input", QStringLiteral("待你补充")}, {"answered", QStringLiteral("已有回复")},
        {"awaiting_decision", QStringLiteral("待维护者决定")}, {"deferred", QStringLiteral("已暂缓")},
        {"declined", QStringLiteral("未采纳")}, {"developing", QStringLiteral("修复中")},
        {"tracking", QStringLiteral("跟进同类问题")},
        {"awaiting_publish", QStringLiteral("等待发布确认")}, {"ready_to_publish", QStringLiteral("待发布")},
        {"published", QStringLiteral("已发布，待验证")}, {"resolved", QStringLiteral("已解决")},
        {"blocked", QStringLiteral("处理中断")}};
    return names.value(status, status);
}

bool isActiveReportStatus(const QString &status)
{
    static const QSet<QString> activeStatuses{
        QStringLiteral("received"),
        QStringLiteral("analysing"),
        QStringLiteral("awaiting_decision"),
        QStringLiteral("developing"),
        QStringLiteral("awaiting_publish"),
        QStringLiteral("ready_to_publish")
    };
    return activeStatuses.contains(status);
}

class FeedbackLoadingOverlay : public QWidget
{
public:
    explicit FeedbackLoadingOverlay(QWidget *parent)
        : QWidget(parent)
    {
        setObjectName(QStringLiteral("feedbackLoadingOverlay"));
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
        m_timer = new QTimer(this);
        m_timer->setInterval(40);
        connect(m_timer, &QTimer::timeout, this, [this] {
            m_angle = (m_angle + 18) % 360;
            update();
        });
        hide();
    }

    void setLoading(bool active, const QString &text = QStringLiteral("正在加载会话…"))
    {
        if (!text.isEmpty()) m_text = text;
        if (active) {
            if (parentWidget()) setGeometry(parentWidget()->rect());
            raise();
            show();
            if (!m_timer->isActive()) m_timer->start();
        } else {
            m_timer->stop();
            hide();
        }
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        // Subtle translucent backdrop over the conversation viewport
        p.fillRect(rect(), QColor(255, 255, 255, 185));

        const int pillW = 186;
        const int pillH = 44;
        const QRect pill((width() - pillW) / 2, (height() - pillH) / 2, pillW, pillH);
        p.setPen(QPen(QColor(219, 226, 238), 1.0));
        p.setBrush(QColor(255, 255, 255, 245));
        p.drawRoundedRect(pill, 10, 10);

        const QRect spinnerRect(pill.left() + 16, pill.top() + (pillH - 18) / 2, 18, 18);
        p.setPen(QPen(QColor(224, 232, 245), 2.4, Qt::SolidLine, Qt::RoundCap));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(spinnerRect);

        p.setPen(QPen(QColor(37, 99, 235), 2.4, Qt::SolidLine, Qt::RoundCap));
        p.drawArc(spinnerRect, (90 - m_angle) * 16, -240 * 16);

        p.setPen(QColor(51, 65, 85));
        const QRect textRect(spinnerRect.right() + 10, pill.top(), pill.right() - spinnerRect.right() - 18, pillH);
        p.drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft, m_text);
    }

private:
    QTimer *m_timer = nullptr;
    int m_angle = 0;
    QString m_text = QStringLiteral("正在加载会话…");
};

class ViewportResizeSync : public QObject
{
public:
    ViewportResizeSync(QWidget *viewport, QWidget *overlay)
        : QObject(viewport), m_viewport(viewport), m_overlay(overlay)
    {
        viewport->installEventFilter(this);
    }
protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (watched == m_viewport && m_overlay && (event->type() == QEvent::Resize || event->type() == QEvent::Show)) {
            m_overlay->setGeometry(m_viewport->rect());
        }
        return QObject::eventFilter(watched, event);
    }
private:
    QWidget *m_viewport;
    QWidget *m_overlay;
};


QString collectRecentErrorSummary()
{
    const QDir logDir(QDir(Diagnostics::directory()).filePath(QStringLiteral("Logs")));
    const QFileInfoList logs = logDir.entryInfoList({QStringLiteral("*.log")}, QDir::Files, QDir::Time);
    if (logs.isEmpty()) return {};

    QFile file(logs.first().absoluteFilePath());
    if (!file.open(QIODevice::ReadOnly)) return {};
    constexpr qint64 kTailBytes = 40 * 1024;
    if (file.size() > kTailBytes) file.seek(file.size() - kTailBytes);
    const QString text = QString::fromUtf8(file.readAll());
    const QStringList lines = text.split(QLatin1Char('\n'), QString::SkipEmptyParts);
    QStringList selected;
    for (int i = lines.size() - 1; i >= 0 && selected.size() < 12; --i) {
        const QString line = lines.at(i).trimmed();
        if (line.isEmpty()) continue;
        if (line.contains(QStringLiteral("[warning]"), Qt::CaseInsensitive)
            || line.contains(QStringLiteral("[error]"), Qt::CaseInsensitive)
            || line.contains(QStringLiteral("fail"), Qt::CaseInsensitive)
            || line.contains(QStringLiteral("error"), Qt::CaseInsensitive)
            || line.contains(QStringLiteral("失败"))
            || line.contains(QStringLiteral("异常"))
            || line.contains(QStringLiteral("超时"))) {
            selected.prepend(FeedbackDialog::sanitizeDiagnosticsText(line));
        }
    }
    if (selected.isEmpty()) return {};
    QString joined = selected.join(QLatin1Char('\n'));
    if (joined.size() > kMaxDiagnosticsSummaryChars) {
        joined = joined.right(kMaxDiagnosticsSummaryChars);
    }
    return joined;
}

QByteArray prepareUploadImage(const QByteArray &rawBytes, const QString &name, QString *outName)
{
    if (outName) *outName = name;
    if (rawBytes.isEmpty() || rawBytes.size() > kMaxRawImageBytes) return {};
    if (rawBytes.size() <= kMaxUploadImageBytes) return rawBytes;

    QImage image;
    if (!image.loadFromData(rawBytes) || image.isNull()) return {};

    const QList<int> maxEdges{1920, 1440, 1080};
    const QList<int> qualities{85, 75, 65};
    for (int edge : maxEdges) {
        QImage scaled = image;
        if (scaled.width() > edge || scaled.height() > edge) {
            scaled = scaled.scaled(edge, edge, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
        for (int quality : qualities) {
            QByteArray compressed;
            QBuffer buffer(&compressed);
            if (buffer.open(QIODevice::WriteOnly) && scaled.save(&buffer, "JPG", quality)
                && !compressed.isEmpty() && compressed.size() <= kMaxUploadImageBytes) {
                if (outName) {
                    const QFileInfo info(name);
                    const QString base = info.completeBaseName().isEmpty() ? QStringLiteral("截图") : info.completeBaseName();
                    *outName = base + QStringLiteral(".jpg");
                }
                return compressed;
            }
        }
    }
    return {};
}
}

QString FeedbackDesk::statusName(const QString &code)
{
    return code == "needs_input" ? QStringLiteral("待用户补充") : statusText(code);
}

QByteArray FeedbackDesk::savedSession()
{
    return credential(QStringLiteral("RemoteReleaseSync/Feedback/Desk/v1"));
}

bool FeedbackDesk::storeSession(const QByteArray &value)
{
    const QString name = QStringLiteral("RemoteReleaseSync/Feedback/Desk/v1");
#ifdef Q_OS_WIN
    if (value.isEmpty())
        return CredDeleteW(reinterpret_cast<LPCWSTR>(name.utf16()), CRED_TYPE_GENERIC, 0) || GetLastError() == ERROR_NOT_FOUND;
#endif
    return saveCredential(name, value);
}

void FeedbackDialog::openDesk(const QString &id)
{
    if (parentWidget() && (!parentWidget()->isVisible() || parentWidget()->isMinimized())) parentWidget()->showNormal();
    m_desk->openDesk(id);
}

QString FeedbackDialog::defaultServiceUrl()
{
    return QString::fromLatin1(kDefaultFeedbackService);
}

QString FeedbackDialog::formatProgressTimeline(const QJsonArray &progress)
{
    if (progress.isEmpty()) return {};
    QStringList lines{QStringLiteral("处理进度：")};
    for (const QJsonValue &value : progress) {
        const QJsonObject item = value.toObject();
        const QString text = item.value(QStringLiteral("text")).toString().trimmed();
        if (text.isEmpty()) continue;
        const qint64 ts = item.value(QStringLiteral("time")).toVariant().toLongLong();
        const QString stamp = ts > 0
            ? QDateTime::fromSecsSinceEpoch(ts).toLocalTime().toString(QStringLiteral("MM-dd HH:mm:ss"))
            : QStringLiteral("--:--:--");
        lines << QStringLiteral("· %1  %2").arg(stamp, text);
    }
    return lines.size() > 1 ? lines.join(QLatin1Char('\n')) : QString();
}

QString FeedbackDialog::sanitizeDiagnosticsText(const QString &raw)
{
    QString s = raw;
    // Mask UNC paths (\\server\share\...)
    s.replace(QRegularExpression(QStringLiteral(R"(\\\\[A-Za-z0-9._-]+\\[^\s"'<>|,;]+)")),
              QStringLiteral("<UNC>"));
    // Mask IPv4 addresses
    s.replace(QRegularExpression(QStringLiteral(R"(\b(?:\d{1,3}\.){3}\d{1,3}\b)")),
              QStringLiteral("<IP>"));
    // Mask Windows user profile directory names
    s.replace(QRegularExpression(QStringLiteral(R"(([A-Za-z]:[\\/]+Users[\\/]+)[^\\/\s"'<>|,;]+)"),
                                 QRegularExpression::CaseInsensitiveOption),
              QStringLiteral("\\1<USER>"));
    // Mask explicit secret/token/password/authorization fields
    s.replace(QRegularExpression(QStringLiteral(R"(((?:password|passwd|token|secret|authorization)\s*[:=]\s*)[^\s,;}"']+)"),
                                 QRegularExpression::CaseInsensitiveOption),
              QStringLiteral("\\1<REDACTED>"));
    return s;
}

FeedbackDialog::FeedbackDialog(QWidget *parent, const std::shared_ptr<ProcessResourceMonitor> &resourceMonitor)
    : RoundedDialog(parent)
    , m_resourceMonitor(resourceMonitor)
{
    setProperty("diagnosticsPrivate", true);
    setWindowTitle(QStringLiteral("反馈中心"));
    resize(780, 710);
    setAcceptDrops(true);
    auto *layout = new QVBoxLayout(this);

    // Collapsible advanced connection panel (keeps objectNames for backward compatibility & custom endpoints)
    m_connectionPanel = new QWidget(this);
    auto *connection = new QFormLayout(m_connectionPanel);
    connection->setContentsMargins(0, 0, 0, 0);
    m_service = new QLineEdit(m_connectionPanel);
    m_service->setObjectName(QStringLiteral("feedbackService"));
    QString savedService = QSettings().value(QStringLiteral("feedback/service")).toString().trimmed();
    if (savedService.isEmpty()
        || (!qEnvironmentVariableIsSet("SYNC_FEEDBACK_KEEP_LOCAL_ENDPOINT") && isLegacyLocalService(savedService))) {
        savedService = defaultServiceUrl();
        QSettings().setValue(QStringLiteral("feedback/service"), savedService);
    }
    m_service->setText(savedService);
    m_service->setPlaceholderText(defaultServiceUrl());
    auto *serviceRow = new QHBoxLayout;
    auto *resetService = new QPushButton(QStringLiteral("恢复默认"), m_connectionPanel);
    resetService->setObjectName(QStringLiteral("feedbackResetService"));
    serviceRow->addWidget(m_service, 1);
    serviceRow->addWidget(resetService);
    connection->addRow(QStringLiteral("反馈服务"), serviceRow);
    connect(resetService, &QPushButton::clicked, this, [this] {
        if (m_busy) return;
        m_service->setText(defaultServiceUrl());
        m_invite->clear();
        activate();
        if (m_endpoint == feedbackUrl(defaultServiceUrl()))
            QSettings().setValue(QStringLiteral("feedback/service"), defaultServiceUrl());
    });
    auto *activation = new QHBoxLayout;
    m_invite = new QLineEdit(m_connectionPanel);
    m_invite->setObjectName(QStringLiteral("feedbackInvite"));
    m_invite->setEchoMode(QLineEdit::Password);
    m_invite->setPlaceholderText(QStringLiteral("可选（留空即可自动启用）"));
    m_activate = new QPushButton(QStringLiteral("启用反馈"), m_connectionPanel);
    m_activate->setObjectName(QStringLiteral("feedbackActivate"));
    activation->addWidget(m_invite, 1);
    activation->addWidget(m_activate);
    connection->addRow(QStringLiteral("邀请码"), activation);
    m_connectionPanel->hide();
    layout->addWidget(m_connectionPanel);

    auto *reportBar = new QHBoxLayout;
    reportBar->addWidget(new QLabel(QStringLiteral("我的反馈"), this), 1);
    auto *admin = new QPushButton(QStringLiteral("管理员登录"), this);
    admin->setObjectName("feedbackAdminButton");
    reportBar->addWidget(admin);
    m_desk = new FeedbackDesk(this, [this, admin](bool logged, int count, const QString &notice) {
        admin->setText(!logged ? "管理员登录" : count ? QString("全部反馈（%1）").arg(count) : "全部反馈");
        m_deskUnread = count;
        emit unreadChanged(m_unread.size() + count);
        if (m_notifications && !notice.isEmpty()) emit deskNotice(notice);
    });
    connect(admin, &QPushButton::clicked, this, [this] { openDesk(); });
    auto *advancedToggle = new QPushButton(QStringLiteral("高级连接"), this);
    advancedToggle->setObjectName(QStringLiteral("feedbackAdvancedToggle"));
    advancedToggle->setCheckable(true);
    auto *newReport = new QPushButton(QStringLiteral("新反馈"), this);
    m_refresh = new QPushButton(QStringLiteral("刷新"), this);
    reportBar->addWidget(advancedToggle);
    reportBar->addWidget(newReport);
    reportBar->addWidget(m_refresh);
    layout->addLayout(reportBar);
    connect(advancedToggle, &QPushButton::toggled, m_connectionPanel, &QWidget::setVisible);

    m_reports = new QTreeWidget(this);
    m_reports->setObjectName(QStringLiteral("feedbackReports"));
    m_reports->setHeaderLabels({QStringLiteral("标题"), QStringLiteral("状态")});
    m_reports->setRootIsDecorated(false);
    m_reports->setAlternatingRowColors(true);
    m_reports->header()->setStretchLastSection(false);
    m_reports->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_reports->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    layout->addWidget(m_reports, 1);
    m_thread = new QPlainTextEdit(this);
    m_thread->setObjectName(QStringLiteral("feedbackConversation"));
    m_thread->setReadOnly(true);
    m_thread->setPlaceholderText(QStringLiteral("双击一项反馈打开会话。"));
    m_loadingOverlay = new FeedbackLoadingOverlay(m_thread->viewport());
    new ViewportResizeSync(m_thread->viewport(), m_loadingOverlay);
    layout->addWidget(m_thread, 2);
    m_received = new QListWidget(this);
    m_received->setMaximumHeight(88);
    m_received->hide();
    m_received->setContextMenuPolicy(Qt::CustomContextMenu);
    layout->addWidget(m_received);
    connect(m_received, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *item) {
        openAttachment(item->data(Qt::UserRole).toString());
    });
    connect(m_received, &QListWidget::customContextMenuRequested, this, [this](const QPoint &position) {
        const auto *item = m_received->itemAt(position);
        if (!item || !item->data(Qt::UserRole + 1).toBool() || m_busy) return;
        const QString id = item->data(Qt::UserRole).toString();
        QMenu menu(this);
        auto *revoke = menu.addAction(QStringLiteral("关闭此图片的后续 AI 访问"));
        if (menu.exec(m_received->viewport()->mapToGlobal(position)) == revoke) {
            const QJsonObject payload;
            request(QStringLiteral("attachments/") + id + QStringLiteral("/revoke-ai"), &payload,
                    [this](const QJsonObject &) { m_reportCache.remove(m_report); showReport(m_report, true); });
        }
    });

    auto *compose = new QHBoxLayout;
    m_type = new QComboBox(this);
    m_type->addItem(QStringLiteral("问题"), QStringLiteral("bug"));
    m_type->addItem(QStringLiteral("需求"), QStringLiteral("feature"));
    m_title = new QLineEdit(this);
    m_title->setObjectName(QStringLiteral("feedbackTitle"));
    m_title->setMaxLength(120);
    m_title->setPlaceholderText(QStringLiteral("反馈标题"));
    compose->addWidget(m_type);
    compose->addWidget(m_title, 1);
    layout->addLayout(compose);

    m_contact = new QLineEdit(this);
    m_contact->setObjectName(QStringLiteral("feedbackContact"));
    m_contact->setMaxLength(80);
    m_contact->setText(QSettings().value(QStringLiteral("feedback/contact")).toString());
    m_contact->setPlaceholderText(QStringLiteral("称呼或联系方式（选填，方便维护者联系你）"));
    layout->addWidget(m_contact);

    m_body = new QPlainTextEdit(this);
    m_body->setObjectName(QStringLiteral("feedbackBody"));
    m_body->setPlaceholderText(QStringLiteral("描述实际现象、预期表现和复现步骤。可直接拖入或粘贴截图。"));
    layout->addWidget(m_body, 1);
    m_diagnostics = new QCheckBox(QStringLiteral("附上版本、系统信息及脱敏后的最近错误摘要"), this);
    m_diagnostics->setChecked(true);
    layout->addWidget(m_diagnostics);
    m_attachments = new QListWidget(this);
    m_attachments->setMaximumHeight(100);
    m_attachments->hide();
    layout->addWidget(m_attachments);
    auto *fileBar = new QHBoxLayout;
    auto *browse = new QPushButton(QStringLiteral("选照片或截图"), this);
    auto *paste = new QPushButton(QStringLiteral("粘贴截图"), this);
    paste->setObjectName(QStringLiteral("feedbackPaste"));
    auto *remove = new QPushButton(QStringLiteral("移除选中图片"), this);
    auto *clear = new QPushButton(QStringLiteral("清空草稿"), this);
    m_submit = new QPushButton(QStringLiteral("发送"), this);
    m_submit->setObjectName(QStringLiteral("feedbackSubmit"));
    fileBar->addWidget(browse);
    fileBar->addWidget(paste);
    fileBar->addWidget(remove);
    fileBar->addWidget(clear);
    fileBar->addStretch();
    fileBar->addWidget(m_submit);
    layout->addLayout(fileBar);

    auto *verify = new QHBoxLayout;
    m_checkUpdate = new QPushButton(QStringLiteral("检查更新"), this);
    m_checkUpdate->setObjectName(QStringLiteral("feedbackCheckUpdate"));
    m_resolved = new QPushButton(QStringLiteral("已解决"), this);
    m_reopen = new QPushButton(QStringLiteral("问题仍在"), this);
    m_checkUpdate->hide();
    m_resolved->hide();
    m_reopen->hide();
    verify->addWidget(m_checkUpdate);
    verify->addWidget(m_resolved);
    verify->addWidget(m_reopen);
    verify->addStretch();
    layout->addLayout(verify);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    layout->addWidget(m_status);

    m_endpoint = feedbackUrl(m_service->text());
    if (!m_endpoint.isEmpty()) {
        m_token = credential(credentialKey());
    }
    restoreDraft();

    connect(m_activate, &QPushButton::clicked, this, &FeedbackDialog::activate);
    connect(m_refresh, &QPushButton::clicked, this, [this] {
        if (m_token.isEmpty()) ensureActivated();
        else refresh();
    });
    connect(m_submit, &QPushButton::clicked, this, &FeedbackDialog::submit);
    connect(m_checkUpdate, &QPushButton::clicked, this, &FeedbackDialog::checkUpdatesRequested);
    connect(m_resolved, &QPushButton::clicked, this, [this] { markResolution(true); });
    connect(m_reopen, &QPushButton::clicked, this, [this] { markResolution(false); });
    connect(m_reports, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item) {
        if (m_body->toPlainText().trimmed().isEmpty() && m_files.isEmpty() && m_pending.isEmpty()) {
            showReport(item->data(0, Qt::UserRole).toString());
        } else {
            m_status->setText(QStringLiteral("请先发送当前草稿。"));
        }
    });
    connect(newReport, &QPushButton::clicked, this, [this] {
        if (m_busy || !m_pending.isEmpty() || !m_body->toPlainText().trimmed().isEmpty() || !m_files.isEmpty()) {
            m_status->setText(QStringLiteral("请先发送当前草稿。"));
            return;
        }
        stopAttachmentLoads();
        m_report.clear();
        m_reportStatus.clear();
        updateActiveRefreshTimer();
        m_title->show();
        m_type->show();
        m_contact->show();
        m_thread->clear();
        m_received->clear();
        m_received->hide();
        m_checkUpdate->hide();
        m_resolved->hide();
        m_reopen->hide();
        saveDraft();
    });
    connect(browse, &QPushButton::clicked, this, [this] {
        if (m_busy || !m_pending.isEmpty()) return;
        const auto files = QFileDialog::getOpenFileNames(this, QStringLiteral("选择图片"), {}, QStringLiteral("图片 (*.png *.jpg *.jpeg *.webp *.gif)"));
        for (const QString &name : files) attachFile(name);
    });
    connect(paste, &QPushButton::clicked, this, [this] {
        if (m_busy || !m_pending.isEmpty()) return;
        const QImage image = QApplication::clipboard()->image();
        QByteArray bytes;
        QBuffer buffer(&bytes);
        if (image.isNull() || !buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")) {
            m_status->setText(QStringLiteral("剪贴板中没有可用图片。"));
            return;
        }
        addAttachment(QStringLiteral("截图.png"), bytes);
    });
    connect(remove, &QPushButton::clicked, this, [this] {
        if (m_busy || !m_pending.isEmpty()) return;
        const int row = m_attachments->currentRow();
        if (row >= 0) {
            m_files.removeAt(row);
            updateAttachments();
            saveDraft();
        }
    });
    connect(clear, &QPushButton::clicked, this, [this] {
        if (m_busy || RoundedMessageBox::question(this, QStringLiteral("清空草稿"),
                QStringLiteral("删除这份本机草稿和待传图片副本？"), QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No) != QMessageBox::Yes) return;
        m_pending = {};
        m_files = {};
        m_title->clear();
        m_body->clear();
        m_diagnostics->setChecked(true);
        updateAttachments();
        setBusy(false);
        saveDraft();
    });
    connect(m_attachments, &QListWidget::itemChanged, this, [this](QListWidgetItem *item) {
        const int row = m_attachments->row(item);
        QJsonObject file = m_files.at(row).toObject();
        file["allow_ai"] = item->checkState() == Qt::Checked;
        m_files.replace(row, file);
        saveDraft();
    });
    connect(m_attachments, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *item) {
        QImage image;
        image.loadFromData(QByteArray::fromBase64(m_files.at(m_attachments->row(item)).toObject()["data"].toString().toLatin1()));
        preview(image);
    });
    connect(m_body, &QPlainTextEdit::textChanged, this, &FeedbackDialog::saveDraft);
    connect(m_title, &QLineEdit::textChanged, this, &FeedbackDialog::saveDraft);
    connect(m_contact, &QLineEdit::textChanged, this, [this](const QString &value) {
        QSettings().setValue(QStringLiteral("feedback/contact"), value.trimmed());
        saveDraft();
    });
    connect(m_type, qOverload<int>(&QComboBox::currentIndexChanged), this, &FeedbackDialog::saveDraft);
    connect(m_diagnostics, &QCheckBox::toggled, this, &FeedbackDialog::saveDraft);
    m_mergeTimer = new QTimer(this);
    m_mergeTimer->setSingleShot(true);
    connect(m_mergeTimer, &QTimer::timeout, this, &FeedbackDialog::presentNotice);
    connect(qApp, &QApplication::focusChanged, this, [this] { markViewed(); });
    auto *timer = new QTimer(this);
    timer->setObjectName("feedbackPoll");
    connect(timer, &QTimer::timeout, this, &FeedbackDialog::poll);
    timer->start(60000);
    m_activeRefreshTimer = new QTimer(this);
    m_activeRefreshTimer->setInterval(10000);
    connect(m_activeRefreshTimer, &QTimer::timeout, this, [this] {
        if (!isVisible() || isMinimized() || m_busy || m_token.isEmpty() || m_report.isEmpty()) return;
        showReport(m_report, true);
    });
    if (!m_token.isEmpty()) QTimer::singleShot(0, this, &FeedbackDialog::poll);
}

void FeedbackDialog::setThreadLoading(bool loading, const QString &message)
{
    if (auto *overlay = static_cast<FeedbackLoadingOverlay *>(m_loadingOverlay)) {
        overlay->setLoading(loading, message.isEmpty() ? QStringLiteral("正在加载会话…") : message);
    }
}

void FeedbackDialog::updateActiveRefreshTimer()
{
    if (!m_activeRefreshTimer) return;
    const bool shouldPoll = isVisible() && !m_token.isEmpty() && !m_report.isEmpty()
        && isActiveReportStatus(m_reportStatus);
    if (shouldPoll) {
        if (!m_activeRefreshTimer->isActive()) m_activeRefreshTimer->start();
    } else if (m_activeRefreshTimer->isActive()) {
        m_activeRefreshTimer->stop();
    }
}

void FeedbackDialog::hideEvent(QHideEvent *event)
{
    stopAttachmentLoads();
    RoundedDialog::hideEvent(event);
    updateActiveRefreshTimer();
}

void FeedbackDialog::showEvent(QShowEvent *event)
{
    RoundedDialog::showEvent(event);
    QTimer::singleShot(0, this, [this] {
        if (isVisible() && !m_busy && !m_token.isEmpty() && !m_report.isEmpty()
            && (m_report != m_displayedReport || m_displayedUpdate < m_reportUpdated.value(m_report)))
            showReport(m_report, true);
    });
    queueAttachments();
    updateActiveRefreshTimer();
    if (!m_token.isEmpty() || m_endpoint.isEmpty() || m_busy || m_showAutoActivateScheduled) return;
    if (qEnvironmentVariableIsSet("SYNC_FEEDBACK_NO_AUTO_ACTIVATE")) return;
    m_showAutoActivateScheduled = true;
    const QString initialService = m_service->text().trimmed();
    QTimer::singleShot(300, this, [this, initialService] {
        m_showAutoActivateScheduled = false;
        if (!isVisible() || m_busy || !m_token.isEmpty()) return;
        // Skip auto-activation if user/test already edited endpoint or invite field
        if (m_service->text().trimmed() != initialService || !m_invite->text().trimmed().isEmpty()) return;
        ensureActivated();
    });
}

QString FeedbackDialog::credentialKey() const
{
    QUrl origin = m_endpoint;
    origin.setPath({});
    return QStringLiteral("RemoteReleaseSync.Feedback.")
        + QString::fromLatin1(QCryptographicHash::hash(origin.toEncoded(), QCryptographicHash::Sha256).toHex());
}

void FeedbackDialog::request(const QString &route, const QJsonObject *payload, Response handler, bool authenticated,
                             bool background)
{
    if ((!background && m_busy) || m_endpoint.isEmpty() || (authenticated && m_token.isEmpty())) {
        if (background) return;
        if (!m_busy) m_status->setText(QStringLiteral("请先配置反馈地址并启用反馈。"));
        return;
    }
    QUrl url = m_endpoint;
    url.setPath(QStringLiteral("/v1/") + route);
    QNetworkRequest request(url);
    if (background) request.setPriority(QNetworkRequest::LowPriority);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    if (authenticated) request.setRawHeader("Authorization", "Bearer " + m_token);
    auto *reply = payload ? m_network.post(request, QJsonDocument(*payload).toJson(QJsonDocument::Compact)) : m_network.get(request);
    ProcessResourceMonitor::trackReply(m_resourceMonitor, reply, QStringLiteral("反馈中心请求"));
    auto *timeout = new QTimer(reply);
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, reply, &QNetworkReply::abort);
    timeout->start(background ? 15000 : 90000);
    if (background) m_polling = true;
    else {
        setBusy(true);
        m_status->setText(QStringLiteral("正在连接反馈服务…"));
    }
    connect(reply, &QNetworkReply::finished, this, [this, reply, background, generation = m_generation, handler = std::move(handler)] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonDocument result = QJsonDocument::fromJson(reply->readAll());
        const QString netErr = reply->errorString().trimmed();
        const QString host = m_endpoint.host();
        const bool ok = reply->error() == QNetworkReply::NoError && status >= 200 && status < 300 && result.isObject();
        reply->deleteLater();
        if (background) {
            // 切换服务或刷新列表后丢弃过期回复，后台失败不影响用户编辑和重试。
            if (generation != m_generation) return;
            m_polling = false;
            if (ok) handler(result.object());
            else checkNextReport();
            return;
        }
        setBusy(false);
        setThreadLoading(false);
        if (!ok) {
            m_afterActivate = {};
            const QString serverErr = result.isObject() ? result.object().value(QStringLiteral("error")).toString().trimmed() : QString();
            if (!serverErr.isEmpty()) {
                m_status->setText(QStringLiteral("反馈请求未成功：%1。草稿会保留，可重试。").arg(serverErr));
            } else if (status) {
                m_status->setText(QStringLiteral("反馈请求未成功（HTTP %1，%2）。草稿会保留，可重试。").arg(status).arg(host));
            } else {
                m_status->setText(QStringLiteral("无法连接反馈服务（%1：%2）。草稿会保留，可在联网后重试。").arg(host, netErr));
            }
            return;
        }
        m_status->clear();
        handler(result.object());
    });
}

void FeedbackDialog::ensureActivated(std::function<void()> onReady)
{
    if (!m_token.isEmpty()) {
        if (onReady) onReady();
        return;
    }
    m_afterActivate = std::move(onReady);
    activate();
}

void FeedbackDialog::resetFeedbackSession()
{
    ++m_generation;
    m_polling = false;
    m_toCheck.clear();
    m_unread.clear();
    m_notices.clear();
    m_ownResolution.clear();
    m_displayedReport.clear();
    if (m_popup) m_popup->hide();
    emit unreadChanged(m_deskUnread);
    stopAttachmentLoads(true);
    m_report.clear();
    m_reportStatus.clear();
    m_reportCache.clear();
    m_reportUpdated.clear();
    m_thread->clear();
    m_reports->clear();
    m_received->clear();
    m_received->hide();
    m_checkUpdate->hide();
    m_resolved->hide();
    m_reopen->hide();
    m_title->show();
    m_type->show();
    m_contact->show();
    updateActiveRefreshTimer();
}

void FeedbackDialog::activate()
{
    const QUrl selected = feedbackUrl(m_service->text());
    if (selected.isEmpty()) {
        m_afterActivate = {};
        m_status->setText(QStringLiteral("请输入 HTTPS 反馈地址。仅本机测试可使用 HTTP。"));
        return;
    }
    if (selected != m_endpoint) {
        if (!m_endpoint.isEmpty() && (!m_files.isEmpty() || !m_body->toPlainText().trimmed().isEmpty()
                || !m_title->text().trimmed().isEmpty())) {
            m_afterActivate = {};
            m_status->setText(QStringLiteral("请先发送或清空原服务的草稿，再切换反馈地址。"));
            return;
        }
        m_activationToken.clear();
        m_token.clear();
        resetFeedbackSession();
    }
    m_endpoint = selected;
    const QString invite = m_invite->text().trimmed();
    if (invite.isEmpty()) {
        const auto savedToken = credential(credentialKey());
        if (!m_token.isEmpty() && savedToken != m_token) resetFeedbackSession();
        m_token = savedToken;
        if (!m_token.isEmpty()) {
            const auto next = std::move(m_afterActivate);
            m_afterActivate = {};
            if (next) next();
            else refresh();
            return;
        }
    }
    if (m_activationToken.isEmpty()) m_activationToken = deviceToken();
    const QJsonObject payload{{"invite", invite}, {"token", QString::fromLatin1(m_activationToken)}};
    request(QStringLiteral("activate"), &payload, [this](const QJsonObject &) {
        if (!m_token.isEmpty() && m_token != m_activationToken) resetFeedbackSession();
        m_token = m_activationToken;
        m_activationToken.clear();
        m_invite->clear();
        QSettings().setValue(QStringLiteral("feedback/service"), m_endpoint.toString());
        const bool saved = saveCredential(credentialKey(), m_token);
        const auto next = std::move(m_afterActivate);
        m_afterActivate = {};
        if (next) next();
        else refresh();
        if (!saved) m_status->setText(QStringLiteral("本次已启用，但 Windows 凭据保存失败。"));
    }, false);
}

void FeedbackDialog::refresh()
{
    request("reports", nullptr, [this](const QJsonObject &result) {
        ++m_generation;
        m_polling = false;
        const auto opening = isVisible() && !isMinimized() ? m_report : QString();
        updateReports(result, opening);
        if (!opening.isEmpty()) showReport(opening, true);
    });
}

void FeedbackDialog::poll()
{
    if (m_busy || m_polling || m_token.isEmpty() || m_endpoint.isEmpty()) return;
    request("reports", nullptr, [this](const QJsonObject &result) { updateReports(result); }, true, true);
}

QString FeedbackDialog::activityKey(const QString &id) const
{
    // 不持久化令牌、标题或消息正文。相同编号的不同服务和账号各自记录。
    const auto identity = m_endpoint.toEncoded() + '\0' + m_token + '\0' + id.toUtf8();
    return "feedback/activity/" + QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
}

void FeedbackDialog::updateReports(const QJsonObject &result, const QString &opening)
{
    if (!result["reports"].isArray()) return;
    const QString selectedId = m_reports->currentItem()
        ? m_reports->currentItem()->data(0, Qt::UserRole).toString()
        : m_report;
    const int scrollPos = m_reports->verticalScrollBar() ? m_reports->verticalScrollBar()->value() : 0;
    QSettings settings;
    m_toCheck.clear();
    m_reports->clear();
    m_unread.clear();
    QTreeWidgetItem *restoredItem = nullptr;
    for (const auto &value : result["reports"].toArray()) {
        const auto summary = value.toObject();
        const auto id = summary["id"].toString();
        const auto updated = summary["updated"].toVariant().toLongLong();
        if (id.isEmpty() || updated <= 0 || id.contains('/') || id.contains("..")) continue;
        const auto state = settings.value(activityKey(id)).toMap();
        if (state.value("unread").toBool()) m_unread.insert(id);
        const auto status = summary["status"].toString();
        auto *item = new QTreeWidgetItem(m_reports, {summary["title"].toString(), statusText(status)});
        item->setData(0, Qt::UserRole, id);
        item->setData(0, Qt::UserRole + 1, summary["title"].toString());
        if (!selectedId.isEmpty() && id == selectedId) restoredItem = item;
        if (updated < m_reportUpdated.value(id)) continue;
        m_reportUpdated.insert(id, updated);
        if (id != opening && (updated != state.value("updated").toLongLong() || status != state.value("status").toString()))
            m_toCheck.append(id);
    }
    if (restoredItem) {
        QSignalBlocker blocker(m_reports);
        m_reports->setCurrentItem(restoredItem);
    }
    if (m_reports->verticalScrollBar()) m_reports->verticalScrollBar()->setValue(scrollPos);
    updateBadges();
    checkNextReport();
}

void FeedbackDialog::checkNextReport()
{
    if (m_polling || m_toCheck.isEmpty()) return;
    const auto id = m_toCheck.takeFirst();
    // 列表没有发送方，只串行补查变化的会话，不调用附件预加载。
    request("reports/" + id, nullptr, [this, id](const QJsonObject &detail) {
        if (detail["updated"].toVariant().toLongLong() >= m_reportUpdated.value(id)
            && detail["messages"].isArray() && detail["id"].toString(id) == id) {
            observe(id, detail);
            m_reportUpdated.insert(id, detail["updated"].toVariant().toLongLong());
            if (m_report == id && isVisible() && !isMinimized() && !m_busy) {
                m_reportCache.insert(id, detail);
                applyReportDetail(id, detail);
            }
        }
        checkNextReport();
    }, true, true);
}

void FeedbackDialog::observe(const QString &id, const QJsonObject &detail)
{
    const auto updated = detail["updated"].toVariant().toLongLong();
    if (updated <= 0 || id.isEmpty()) return;
    QSettings settings;
    const auto key = activityKey(id);
    auto state = settings.value(key).toMap();
    if (updated < state.value("updated").toLongLong()) return;
    const auto messages = detail["messages"].toArray();
    QJsonObject reply;
    QByteArray signature;
    for (int i = messages.size() - 1; i >= 0; --i) {
        const auto message = messages.at(i).toObject();
        if (message["sender"].toString().isEmpty() || message["sender"] == "user") continue;
        reply = message;
        // 仅比较消息身份与正文，用户修改图片授权等附属信息不应再次提醒。
        const QJsonArray identity{i, message["id"], message["sender"], message["body"]};
        signature = QCryptographicHash::hash(QJsonDocument(identity).toJson(QJsonDocument::Compact),
                                            QCryptographicHash::Sha256);
        break;
    }
    const auto status = detail["status"].toString();
    const auto version = detail["release_version"].toString().trimmed();
    const bool legacyRead = state.isEmpty() && m_endpoint == feedbackUrl(defaultServiceUrl())
        && updated <= settings.value("feedback/read/" + id).toLongLong();
    const bool newReply = !signature.isEmpty() && signature != state.value("reply").toByteArray()
        && (!state.isEmpty() || messages.last().toObject()["sender"] != "user");
    const bool changed = status != state.value("status").toString();
    Notice notice;
    if (status == "published" && (changed || version != state.value("version").toString()))
        notice = {version.isEmpty() ? "修复已发布，请验证" : "修复已发布，请验证 v" + version, "success", {}};
    else if (status == "resolved" && changed && m_ownResolution != id)
        notice = {"问题已解决", "success", {}};
    else if (status == "needs_input" && (changed || newReply))
        notice = {"需要您补充信息", "question", {}};
    else if (newReply)
        notice = reply["sender"] == "ai" ? Notice{"AI 助手回复", "ai", {}} : Notice{"开发者回复", "reply", {}};
    if (id == m_ownResolution) m_ownResolution.clear();
    state.insert("status", status);
    state.insert("updated", updated);
    state.insert("version", version);
    state.insert("reply", signature);
    if (!legacyRead && !notice.label.isEmpty()) {
        state.insert("unread", true);
        m_unread.insert(id);
        if (m_notifications) {
            if (m_preview) {
                notice.text = detail["title"].toString().simplified().left(60);
                if (newReply) notice.text += "\n" + reply["body"].toString().simplified().left(100);
            }
            m_notices.insert(id, notice);
            if (!m_mergeTimer->isActive()) m_mergeTimer->start(800);
        }
    }
    if (state != settings.value(key).toMap()) settings.setValue(key, state);
    if (!notice.label.isEmpty() && !legacyRead) updateBadges();
}

void FeedbackDialog::markViewed()
{
    if (!isVisible() || isMinimized() || !isActiveWindow() || m_report.isEmpty()
        || m_report != m_displayedReport || !m_unread.contains(m_report)
        || m_displayedUpdate < m_reportUpdated.value(m_report)) return;
    QSettings settings;
    const auto key = activityKey(m_report);
    auto state = settings.value(key).toMap();
    if (state.value("updated").toLongLong() > m_displayedUpdate) return;
    state.insert("unread", false);
    settings.setValue(key, state);
    m_unread.remove(m_report);
    updateBadges();
}

void FeedbackDialog::updateBadges()
{
    for (int i = 0; i < m_reports->topLevelItemCount(); ++i) {
        auto *item = m_reports->topLevelItem(i);
        const auto id = item->data(0, Qt::UserRole).toString();
        const bool unread = m_unread.contains(id);
        auto font = item->font(0);
        font.setBold(unread);
        item->setFont(0, font);
        item->setText(0, (unread ? QString("未读 · ") : QString()) + item->data(0, Qt::UserRole + 1).toString());
    }
    for (auto it = m_notices.begin(); it != m_notices.end(); ) {
        if (!m_unread.contains(it.key())) it = m_notices.erase(it);
        else ++it;
    }
    if (m_popup && m_popup->isVisible()) {
        for (int i = m_popupReports.size() - 1; i >= 0; --i)
            if (!m_unread.contains(m_popupReports.at(i))) m_popupReports.removeAt(i);
        if (m_popupReports.isEmpty()) m_popup->hide();
        else if (auto *label = m_popup->findChild<QLabel *>("feedbackNoticeHeading")) {
            if (label->property("grouped").toBool())
                label->setText(QString("%1 条反馈有新动态").arg(m_popupReports.size()));
        }
    }
    emit unreadChanged(m_unread.size() + m_deskUnread);
}

void FeedbackDialog::setNotifications(bool enabled, bool preview)
{
    if (!enabled || preview != m_preview) {
        m_notices.clear();
        if (m_popup) m_popup->hide();
    }
    m_notifications = enabled;
    m_preview = preview;
}

void FeedbackDialog::presentNotice()
{
    if (!m_notifications || m_notices.isEmpty() || !QApplication::primaryScreen()) return;
    // 较慢的网络可能让同轮的详情分批到达，合并到仍在展示的提醒，优先打开待补充项。
    if (!m_popup || !m_popup->isVisible()) m_popupReports.clear();
    for (auto it = m_notices.cbegin(); it != m_notices.cend(); ++it) {
        m_popupReports.removeAll(it.key());
        if (it.value().tone == "question") m_popupReports.prepend(it.key());
        else m_popupReports.append(it.key());
    }
    const auto notice = m_notices.value(m_popupReports.first());
    const int count = m_popupReports.size();
    m_notices.clear();
    // 独立工具窗在主窗口隐藏到托盘时仍可见，只有点击查看才激活反馈中心。
    m_popup = std::make_unique<RoundedDialog>();
    auto *popup = m_popup.get();
    popup->setObjectName("feedbackNotice");
    popup->setProperty("diagnosticsPrivate", true);
    popup->setWindowTitle("反馈中心");
    popup->setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                          | Qt::WindowDoesNotAcceptFocus | Qt::NoDropShadowWindowHint | Qt::WindowCloseButtonHint);
    popup->setAttribute(Qt::WA_ShowWithoutActivating);
    popup->setAttribute(Qt::WA_QuitOnClose, false);
    auto *layout = new QVBoxLayout(popup);
    layout->setContentsMargins(14, 8, 14, 12);
    layout->setSpacing(10);
    auto *heading = new QLabel(popup);
    heading->setObjectName("feedbackNoticeHeading");
    heading->setProperty("grouped", count > 1);
    heading->setProperty("tone", count > 1 ? QString("reply") : notice.tone);
    heading->setTextFormat(Qt::PlainText);
    heading->setText(count > 1 ? QString("%1 条反馈有新动态").arg(count) : notice.label);
    layout->addWidget(heading);
    if (m_preview && count == 1 && !notice.text.trimmed().isEmpty()) {
        auto *text = new QLabel(popup);
        text->setObjectName("feedbackNoticePreview");
        text->setTextFormat(Qt::PlainText);
        text->setWordWrap(true);
        text->setMinimumWidth(0);
        text->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        text->setText(notice.text.trimmed());
        layout->addWidget(text);
    }
    auto *row = new QHBoxLayout;
    auto *later = new QPushButton("稍后处理", popup);
    auto *view = new QPushButton("查看消息", popup);
    view->setObjectName("feedbackNoticeView");
    row->addStretch();
    row->addWidget(later);
    row->addWidget(view);
    layout->addLayout(row);
    connect(later, &QPushButton::clicked, popup, &QWidget::hide);
    connect(view, &QPushButton::clicked, this, [this] {
        if (!m_popupReports.isEmpty()) openReport(m_popupReports.first());
    });
    const auto area = QApplication::primaryScreen()->availableGeometry();
    popup->ensurePolished();
    const int width = qMin(380, area.width() - 24);
    popup->setFixedWidth(width);
    popup->adjustSize();
    popup->move(area.right() - popup->width() - 14, area.bottom() - popup->height() - 14);
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QLatin1String("windows")) {
        // Qt 5.12 仅靠 WindowDoesNotAcceptFocus 不会设置 WS_EX_NOACTIVATE，显式附加以免抢焦点。
        const HWND handle = reinterpret_cast<HWND>(popup->winId());
        const LONG_PTR style = GetWindowLongPtrW(handle, GWL_EXSTYLE);
        SetWindowLongPtrW(handle, GWL_EXSTYLE, style | WS_EX_NOACTIVATE);
    }
#endif
    popup->show();
    QTimer::singleShot(12000, popup, &QWidget::hide);
}

void FeedbackDialog::openUnread()
{
    if (m_deskUnread) { openDesk(); return; }
    for (int i = 0; i < m_reports->topLevelItemCount(); ++i) {
        const auto id = m_reports->topLevelItem(i)->data(0, Qt::UserRole).toString();
        if (m_unread.contains(id)) { openReport(id); return; }
    }
}

void FeedbackDialog::openReport(QString id)
{
    if (m_popup) m_popup->hide();
    if (parentWidget() && (!parentWidget()->isVisible() || parentWidget()->isMinimized())) parentWidget()->showNormal();
    showNormal();
    raise();
    activateWindow();
    if (m_busy || (id != m_report && (!m_body->toPlainText().trimmed().isEmpty() || !m_files.isEmpty()
        || !m_pending.isEmpty() || (m_report.isEmpty() && !m_title->text().trimmed().isEmpty())))) {
        m_status->setText("请先完成当前操作或处理草稿，再双击未读反馈。");
        return;
    }
    if (!id.isEmpty()) showReport(id, true);
}

void FeedbackDialog::applyReportDetail(const QString &report, const QJsonObject &result)
{
    if (m_report != report) stopAttachmentLoads();
    m_report = report;
    m_title->hide();
    m_type->hide();
    m_contact->hide();
    const QString status = result["status"].toString();
    m_reportStatus = status;
    updateActiveRefreshTimer();
    const QString releaseVersion = result["release_version"].toString().trimmed();
    const bool isPublished = status == QStringLiteral("published");
    m_checkUpdate->setVisible(isPublished);
    m_checkUpdate->setText(releaseVersion.isEmpty()
                               ? QStringLiteral("检查更新")
                               : QStringLiteral("检查更新（v%1）").arg(releaseVersion));
    m_resolved->setVisible(isPublished);
    m_reopen->setVisible(isPublished || status == QStringLiteral("resolved"));
    QString header = report + QStringLiteral("  ·  ") + statusText(status);
    if (!releaseVersion.isEmpty()) header += QStringLiteral("  ·  修复版本 v%1").arg(releaseVersion);
    const qint64 updated = result["updated"].toVariant().toLongLong();
    renderConversation(header, result);
    m_displayedReport = report;
    m_displayedUpdate = updated;
    for (int i = 0; i < m_reports->topLevelItemCount(); ++i) {
        auto *item = m_reports->topLevelItem(i);
        if (item->data(0, Qt::UserRole).toString() == report && updated >= m_reportUpdated.value(report)) {
            item->setText(1, statusText(status));
            m_reports->setCurrentItem(item);
            break;
        }
    }
    markViewed();
    queueAttachments();
    saveDraft();
}

void FeedbackDialog::renderConversation(const QString &header, const QJsonObject &result)
{
    m_thread->clear();
    QTextCursor cursor(m_thread->document());
    cursor.beginEditBlock();
    QTextCharFormat bold;
    bold.setFontWeight(QFont::Bold);
    const QTextCharFormat plain;
    cursor.insertText(result["title"].toString(), bold);
    cursor.insertText("\n" + header + "\n\n", plain);
    const QString timeline = formatProgressTimeline(result["progress"].toArray());
    if (!timeline.isEmpty()) {
        cursor.insertText(timeline + "\n──────────\n\n", plain);
    }
    m_received->clear();
    for (const QJsonValue &value : result["messages"].toArray()) {
        const QJsonObject message = value.toObject();
        const QString sender = message["sender"].toString();
        const QString role = sender == "user" ? "我" : sender == "ai" ? "AI 助手" : "维护方";
        const QColor color = sender == "user" ? m_userLabelColor
                           : sender == "ai" ? m_aiLabelColor : m_maintainerLabelColor;
        QTextCharFormat label = bold;
        if (color.isValid()) label.setForeground(color);
        // 只格式化角色标签，消息中的 HTML 和路径始终按原文显示。
        cursor.insertText("【" + role + "】", label);
        cursor.insertText("\n" + message["body"].toString() + "\n\n", plain);
        for (const QJsonValue &file : message["attachments"].toArray()) {
            auto *item = new QListWidgetItem(QStringLiteral("【%1】%2  ·  双击查看附件")
                                             .arg(role, file.toObject()["name"].toString()), m_received);
            item->setData(Qt::UserRole, file.toObject()["id"].toString());
            item->setData(Qt::UserRole + 1, file.toObject()["ai"].toInt() == 1);
        }
    }
    cursor.endEditBlock();
    m_thread->moveCursor(QTextCursor::Start);
    m_received->setVisible(m_received->count() > 0);
}

void FeedbackDialog::showReport(const QString &report, bool forceNetwork)
{
    if (report.isEmpty()) return;
    const bool hasCache = m_reportCache.contains(report);
    if (hasCache) {
        const QJsonObject cached = m_reportCache.value(report);
        applyReportDetail(report, cached);
        const qint64 cachedUpdated = cached["updated"].toVariant().toLongLong();
        const qint64 latestKnownUpdated = m_reportUpdated.value(report, 0);
        const QString cachedStatus = cached["status"].toString();
        if (!forceNetwork && cachedUpdated >= latestKnownUpdated && !isActiveReportStatus(cachedStatus)) {
            return;
        }
    }
    if (m_busy || m_endpoint.isEmpty() || m_token.isEmpty()) {
        if (!m_busy && !hasCache) m_status->setText(QStringLiteral("请先配置反馈地址并启用反馈。"));
        return;
    }
    if (!hasCache) {
        setThreadLoading(true, QStringLiteral("正在加载会话…"));
    }
    request(QStringLiteral("reports/") + report, nullptr, [this, report](const QJsonObject &result) {
        if (result["updated"].toVariant().toLongLong() < m_reportUpdated.value(report)) return;
        observe(report, result);
        m_reportCache.insert(report, result);
        m_reportUpdated.insert(report, result["updated"].toVariant().toLongLong());
        applyReportDetail(report, result);
    });
}

void FeedbackDialog::submit()
{
    if (m_busy) return;
    if (m_token.isEmpty()) {
        ensureActivated([this] { submit(); });
        return;
    }
    if (m_pending.isEmpty()) {
        QString body = m_body->toPlainText().trimmed();
        if (body.isEmpty() || body.size() > 8000 || (m_report.isEmpty() && m_title->text().trimmed().isEmpty())) {
            m_status->setText(QStringLiteral("请填写标题和正文；正文最多 8000 字。"));
            return;
        }
        if (m_diagnostics->isChecked()) {
            QString diag = QStringLiteral("\n\n版本 %1，%2（%3）")
                               .arg(QCoreApplication::applicationVersion(),
                                    QSysInfo::prettyProductName(),
                                    QSysInfo::currentCpuArchitecture());
            const QString recentErrors = collectRecentErrorSummary();
            if (!recentErrors.isEmpty()) {
                diag += QStringLiteral("\n最近错误摘要（已脱敏）：\n") + recentErrors;
            }
            if (body.size() + diag.size() <= 8000) {
                body += diag;
            } else {
                const int remain = 8000 - body.size();
                if (remain > 40) body += diag.left(remain);
            }
        }
        if (body.size() > 8000) {
            m_status->setText(QStringLiteral("正文和诊断信息总计最多 8000 字。"));
            return;
        }
        m_pending = {{"request", QUuid::createUuid().toString(QUuid::WithoutBraces)}, {"body", body}, {"attachments", m_files}};
        if (m_report.isEmpty()) {
            m_pending["title"] = m_title->text().trimmed();
            m_pending["kind"] = m_type->currentData().toString();
            m_pending["version"] = QCoreApplication::applicationVersion();
            const QString contact = m_contact->text().trimmed();
            if (!contact.isEmpty()) m_pending["contact"] = contact;
        }
        saveDraft();
    }
    const QString route = m_report.isEmpty() ? QStringLiteral("reports") : QStringLiteral("reports/") + m_report + QStringLiteral("/messages");
    request(route, &m_pending, [this](const QJsonObject &result) {
        m_pending = {};
        m_files = {};
        m_report = result["id"].toString();
        m_reportCache.remove(m_report);
        m_body->clear();
        m_title->clear();
        updateAttachments();
        setBusy(false);
        saveDraft();
        refresh();
    });
}

void FeedbackDialog::saveDraft() const
{
    const QString path = draftPath();
    if (m_files.isEmpty() && m_pending.isEmpty() && m_title->text().isEmpty() && m_body->toPlainText().isEmpty()) {
        QFile::remove(path);
        return;
    }
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return;
    const QJsonObject draft{{"title", m_title->text()}, {"body", m_body->toPlainText()}, {"type", m_type->currentIndex()},
                            {"report", m_report}, {"attachments", m_files}, {"pending", m_pending}, {"endpoint", m_endpoint.toString()},
                            {"diagnostics", m_diagnostics->isChecked()}, {"contact", m_contact->text()}};
    QSaveFile file(path);
    const QByteArray encoded = QJsonDocument(draft).toJson(QJsonDocument::Compact);
    if (file.open(QIODevice::WriteOnly) && file.write(encoded) == encoded.size()) file.commit();
}

void FeedbackDialog::restoreDraft()
{
    QFile file(draftPath());
    if (!file.open(QIODevice::ReadOnly)) return;
    const QJsonObject draft = QJsonDocument::fromJson(file.readAll()).object();
    const QString endpoint = draft["endpoint"].toString();
    if (!endpoint.isEmpty() && !m_endpoint.isEmpty() && endpoint != m_endpoint.toString() && !isLegacyLocalService(endpoint)) return;
    m_title->setText(draft["title"].toString());
    m_body->setPlainText(draft["body"].toString());
    m_type->setCurrentIndex(qBound(0, draft["type"].toInt(), m_type->count() - 1));
    if (draft.contains(QStringLiteral("diagnostics"))) {
        m_diagnostics->setChecked(draft["diagnostics"].toBool());
    }
    if (!draft["contact"].toString().isEmpty()) {
        m_contact->setText(draft["contact"].toString());
    }
    m_report = draft["report"].toString();
    m_files = draft["attachments"].toArray();
    m_pending = draft["pending"].toObject();
    updateAttachments();
    if (!m_pending.isEmpty()) {
        m_status->setText(QStringLiteral("上次发送未完成，草稿已保留，可直接重试。"));
        setBusy(false);
    }
}

void FeedbackDialog::updateAttachments()
{
    const QSignalBlocker block(m_attachments);
    m_attachments->clear();
    for (const QJsonValue &value : m_files) {
        const QJsonObject file = value.toObject();
        auto *item = new QListWidgetItem(QStringLiteral("允许 AI 分析  ·  %1").arg(file["name"].toString()), m_attachments);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(file["allow_ai"].toBool() ? Qt::Checked : Qt::Unchecked);
    }
    m_attachments->setVisible(!m_files.isEmpty());
}

void FeedbackDialog::addAttachment(const QString &name, const QByteArray &bytes)
{
    if (m_files.size() >= 5 || bytes.isEmpty() || bytes.size() > kMaxRawImageBytes) {
        m_status->setText(QStringLiteral("每条消息最多 5 张图片，单张原始大小不超过 20 MB。"));
        return;
    }
    QString finalName = name;
    const QByteArray prepared = prepareUploadImage(bytes, name, &finalName);
    if (prepared.isEmpty()) {
        m_status->setText(QStringLiteral("图片格式不受支持或压缩后仍超过 4 MB。"));
        return;
    }
    m_files.append(QJsonObject{{"name", finalName}, {"data", QString::fromLatin1(prepared.toBase64())}, {"allow_ai", true}});
    updateAttachments();
    saveDraft();
}

void FeedbackDialog::attachFile(const QString &path)
{
    QFile file(path);
    const QFileInfo details(file);
    if (!details.isFile() || file.size() > kMaxRawImageBytes || !file.open(QIODevice::ReadOnly)) {
        m_status->setText(QStringLiteral("图片无法读取或超过 20 MB。"));
        return;
    }
    addAttachment(details.fileName(), file.read(kMaxRawImageBytes + 1));
}

void FeedbackDialog::dragEnterEvent(QDragEnterEvent *event)
{
    if (!m_busy && m_pending.isEmpty() && event->mimeData()->hasUrls()) event->acceptProposedAction();
}

void FeedbackDialog::dropEvent(QDropEvent *event)
{
    if (m_busy || !m_pending.isEmpty()) return;
    for (const QUrl &url : event->mimeData()->urls()) {
        if (url.isLocalFile()) attachFile(url.toLocalFile());
    }
    event->acceptProposedAction();
}

void FeedbackDialog::preview(const QImage &image)
{
    if (image.isNull()) {
        m_status->setText(QStringLiteral("图片无法预览。"));
        return;
    }
    RoundedDialog window(this);
    window.setWindowTitle(QStringLiteral("附件预览"));
    auto *box = new QVBoxLayout(&window);
    auto *label = new QLabel(&window);
    label->setPixmap(QPixmap::fromImage(image.scaled(760, 520, Qt::KeepAspectRatio, Qt::SmoothTransformation)));
    box->addWidget(label);
    window.exec();
}

void FeedbackDialog::openAttachment(const QString &attachment)
{
    if (m_token.isEmpty() || m_endpoint.isEmpty() || attachment.isEmpty()) return;
    if (!m_previewWindow) {
        m_previewWindow = new RoundedDialog(this);
        m_previewWindow->setWindowTitle("附件预览");
        m_previewWindow->setProperty("diagnosticsPrivate", true);
        auto *layout = new QVBoxLayout(m_previewWindow);
        m_previewImage = new QLabel;
        m_previewImage->setAlignment(Qt::AlignCenter);
        m_previewImage->setMinimumSize(320, 180);
        layout->addWidget(m_previewImage);
        m_previewWindow->resize(790, 580);
        m_previewOverlay = new FeedbackLoadingOverlay(m_previewImage);
        new ViewportResizeSync(m_previewImage, m_previewOverlay);
        connect(m_previewWindow, &QDialog::finished, this, [this] {
            m_previewId.clear();
            m_previewImage->clear();
            static_cast<FeedbackLoadingOverlay *>(m_previewOverlay)->setLoading(false);
        });
    }
    m_previewId = attachment;
    m_previewImage->clear();
    const auto *cached = m_imageCache.object(attachment);
    static_cast<FeedbackLoadingOverlay *>(m_previewOverlay)->setLoading(!cached, "正在加载图片…");
    if (cached) m_previewImage->setPixmap(QPixmap::fromImage(*cached));
    m_previewWindow->show();
    m_previewWindow->raise();
    m_previewWindow->activateWindow();
    if (cached || m_imageLoads.contains(attachment)) return;
    m_imageQueue.removeAll(attachment);
    m_imageQueue.prepend(attachment);
    // 两个预加载都在等待网络时，给用户刚点开的图片腾出一个名额。
    if (m_activeImageLoads >= kMaxImageLoads) {
        for (auto it = m_imageLoads.begin(); it != m_imageLoads.end(); ++it) {
            auto *reply = it.value();
            if (!reply || !reply->isRunning()) continue;
            m_imageQueue.append(it.key());
            reply->abort();
            return;
        }
    }
    startAttachmentLoads();
}

void FeedbackDialog::queueAttachments()
{
    if (!isVisible() || m_token.isEmpty() || m_endpoint.isEmpty()) return;
    for (int row = 0; row < m_received->count(); ++row) {
        const auto id = m_received->item(row)->data(Qt::UserRole).toString();
        // 进行中的会话会定时刷新，失败或已淘汰的预览只在用户再次打开时重试。
        if (id.isEmpty() || m_prefetched.contains(id)) continue;
        m_prefetched.insert(id);
        if (!m_imageCache.contains(id) && !m_imageLoads.contains(id) && !m_imageQueue.contains(id))
            m_imageQueue.append(id);
    }
    startAttachmentLoads();
}

void FeedbackDialog::startAttachmentLoads()
{
    while (!m_imageQueue.isEmpty() && m_activeImageLoads < kMaxImageLoads) {
        const QString id = m_imageQueue.takeFirst();
        QUrl url = m_endpoint;
        url.setPath(QStringLiteral("/v1/attachments/") + id);
        QNetworkRequest request(url);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        request.setRawHeader("Authorization", "Bearer " + m_token);
        auto *reply = m_network.get(request);
        ++m_activeImageLoads;
        m_imageLoads.insert(id, reply);
        ProcessResourceMonitor::trackReply(m_resourceMonitor, reply, QStringLiteral("加载反馈附件"));
        QTimer::singleShot(45000, reply, [reply] { if (reply->isRunning()) reply->abort(); });
        connect(reply, &QNetworkReply::readyRead, reply, [reply] {
            if (reply->bytesAvailable() > kMaxDownloadBytes) reply->abort();
        });
        connect(reply, &QNetworkReply::finished, this, [this, reply, id] {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError
                || reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200
                || reply->bytesAvailable() <= 0 || reply->bytesAvailable() > kMaxDownloadBytes) {
                finishAttachment(id, {});
                return;
            }
            // 解码也占用并发名额。工作线程仅持有图片数据，不访问窗口或网络对象。
            m_imageLoads[id] = nullptr;
            const auto generation = m_imageGeneration;
            const auto result = std::make_shared<QImage>();
            auto *worker = QThread::create([result, bytes = reply->readAll()] {
                *result = decodeFeedbackPreview(bytes);
            });
            connect(worker, &QThread::finished, worker, &QObject::deleteLater);
            connect(worker, &QThread::finished, this, [this, generation, id, result] {
                if (generation == m_imageGeneration) finishAttachment(id, *result);
                else {
                    --m_activeImageLoads;
                    startAttachmentLoads();
                }
            });
            worker->start();
        });
    }
}

void FeedbackDialog::finishAttachment(const QString &id, const QImage &image)
{
    --m_activeImageLoads;
    m_imageLoads.remove(id);
    if (!image.isNull()) m_imageCache.insert(id, new QImage(image), int(image.sizeInBytes()));
    if (id == m_previewId && m_previewWindow) {
        static_cast<FeedbackLoadingOverlay *>(m_previewOverlay)->setLoading(false);
        if (image.isNull()) m_previewImage->setText("图片加载失败，请关闭预览后重新双击附件。");
        else m_previewImage->setPixmap(QPixmap::fromImage(image));
    }
    startAttachmentLoads();
}

void FeedbackDialog::stopAttachmentLoads(bool clearCache)
{
    ++m_imageGeneration;
    m_imageQueue.clear();
    m_prefetched.clear();
    m_previewId.clear();
    if (m_previewWindow) m_previewWindow->reject();
    // abort 会同步发出 finished，先断开回调，避免旧会话推进新会话的队列。
    for (auto *reply : m_imageLoads) {
        if (!reply) continue;
        --m_activeImageLoads;
        disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
    m_imageLoads.clear();
    if (clearCache) m_imageCache.clear();
}

void FeedbackDialog::markResolution(bool resolved)
{
    if (m_report.isEmpty()) return;
    const QJsonObject payload{{"resolved", resolved}};
    request(QStringLiteral("reports/") + m_report + QStringLiteral("/resolution"), &payload,
            [this, resolved](const QJsonObject &) {
                if (resolved) m_ownResolution = m_report;
                m_reportCache.remove(m_report);
                refresh();
            });
}

void FeedbackDialog::setBusy(bool busy)
{
    m_busy = busy;
    m_activate->setEnabled(!busy && m_pending.isEmpty());
    m_service->setEnabled(!busy && m_pending.isEmpty());
    m_refresh->setEnabled(!busy);
    m_submit->setEnabled(!busy);
    m_submit->setText(m_pending.isEmpty() ? QStringLiteral("发送") : QStringLiteral("重试发送"));
    m_title->setReadOnly(busy || !m_pending.isEmpty());
    m_contact->setReadOnly(busy || !m_pending.isEmpty());
    m_body->setReadOnly(busy || !m_pending.isEmpty());
    m_type->setEnabled(!busy && m_pending.isEmpty());
    m_diagnostics->setEnabled(!busy && m_pending.isEmpty());
    m_attachments->setEnabled(!busy && m_pending.isEmpty());
}
