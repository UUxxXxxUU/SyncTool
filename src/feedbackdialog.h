#pragma once

#include "roundedwindow.h"
#include <QCache>
#include <QImage>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QSet>
#include <QUrl>
#include <functional>
#include <memory>

class ProcessResourceMonitor;
class FeedbackDesk;

class QCheckBox;
class QComboBox;
class QDragEnterEvent;
class QDropEvent;
class QNetworkReply;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QHideEvent;
class QShowEvent;
class QTimer;
class QTreeWidget;
class QWidget;

class FeedbackDialog : public RoundedDialog
{
    Q_OBJECT
    Q_PROPERTY(QColor userLabelColor MEMBER m_userLabelColor)
    Q_PROPERTY(QColor aiLabelColor MEMBER m_aiLabelColor)
    Q_PROPERTY(QColor maintainerLabelColor MEMBER m_maintainerLabelColor)
    friend class SyncTests;
public:
    explicit FeedbackDialog(QWidget *parent = nullptr,
                            const std::shared_ptr<ProcessResourceMonitor> &resourceMonitor = {});

    static QString defaultServiceUrl();
    static QString sanitizeDiagnosticsText(const QString &raw);
    static QString formatProgressTimeline(const QJsonArray &progress);
    void setNotifications(bool enabled, bool preview);
    void openUnread();
    void openDesk(const QString &id = {});

signals:
    void unreadChanged(int total);
    void deskNotice(const QString &id);
    void checkUpdatesRequested();

protected:
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    using Response = std::function<void(const QJsonObject &)>;
    void request(const QString &route, const QJsonObject *payload, Response handler, bool authenticated = true,
                 bool background = false);
    void poll();
    void updateReports(const QJsonObject &result, const QString &opening = {});
    void checkNextReport();
    QString activityKey(const QString &id) const;
    void observe(const QString &id, const QJsonObject &detail);
    void markViewed();
    void updateBadges();
    void presentNotice();
    void openReport(QString id);
    void activate();
    void ensureActivated(std::function<void()> onReady = {});
    void refresh();
    void showReport(const QString &report, bool forceNetwork = false);
    void applyReportDetail(const QString &report, const QJsonObject &result);
    void renderConversation(const QString &header, const QJsonObject &result);
    void setThreadLoading(bool loading, const QString &message = {});
    void submit();
    void saveDraft() const;
    void restoreDraft();
    void updateAttachments();
    void addAttachment(const QString &name, const QByteArray &bytes);
    void attachFile(const QString &path);
    void openAttachment(const QString &attachment);
    void queueAttachments();
    void startAttachmentLoads();
    void finishAttachment(const QString &id, const QImage &image);
    void stopAttachmentLoads(bool clearCache = false);
    void resetFeedbackSession();
    void preview(const QImage &image);
    void markResolution(bool resolved);
    void setBusy(bool busy);
    void updateActiveRefreshTimer();
    QString credentialKey() const;

    std::shared_ptr<ProcessResourceMonitor> m_resourceMonitor;
    QNetworkAccessManager m_network;
    QUrl m_endpoint;
    QByteArray m_token;
    QByteArray m_activationToken;
    QString m_report;
    QString m_reportStatus;
    QHash<QString, QJsonObject> m_reportCache;
    QHash<QString, qint64> m_reportUpdated;
    QSet<QString> m_unread;
    FeedbackDesk *m_desk = nullptr;
    int m_deskUnread = 0;
    QStringList m_toCheck;
    quint64 m_generation = 0;
    bool m_polling = false;
    bool m_notifications = true;
    bool m_preview = false;
    struct Notice { QString label, tone, text; };
    QHash<QString, Notice> m_notices;
    QTimer *m_mergeTimer = nullptr;
    std::unique_ptr<RoundedDialog> m_popup;
    QStringList m_popupReports;
    QString m_displayedReport;
    qint64 m_displayedUpdate = 0;
    QString m_ownResolution;
    QColor m_userLabelColor, m_aiLabelColor, m_maintainerLabelColor;
    QCache<QString, QImage> m_imageCache{64 * 1024 * 1024};
    QStringList m_imageQueue;
    QSet<QString> m_prefetched;
    QHash<QString, QNetworkReply *> m_imageLoads;
    int m_activeImageLoads = 0;
    quint64 m_imageGeneration = 0;
    QString m_previewId;
    RoundedDialog *m_previewWindow = nullptr;
    QLabel *m_previewImage = nullptr;
    QWidget *m_previewOverlay = nullptr;
    QWidget *m_loadingOverlay = nullptr;
    QTimer *m_activeRefreshTimer = nullptr;
    QJsonObject m_pending;
    QJsonArray m_files;
    bool m_busy = false;
    bool m_showAutoActivateScheduled = false;
    std::function<void()> m_afterActivate;
    QWidget *m_connectionPanel;
    QLineEdit *m_service;
    QLineEdit *m_invite;
    QLineEdit *m_contact;
    QLineEdit *m_title;
    QComboBox *m_type;
    QCheckBox *m_diagnostics;
    QPlainTextEdit *m_body;
    QPlainTextEdit *m_thread;
    QListWidget *m_attachments;
    QListWidget *m_received;
    QTreeWidget *m_reports;
    QPushButton *m_activate;
    QPushButton *m_refresh;
    QPushButton *m_submit;
    QPushButton *m_checkUpdate;
    QPushButton *m_resolved;
    QPushButton *m_reopen;
    QLabel *m_status;
};
