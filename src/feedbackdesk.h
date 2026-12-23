#pragma once

#include "roundedwindow.h"
#include <QJsonObject>
#include <QCache>
#include <QHash>
#include <QNetworkAccessManager>
#include <QPointer>
#include <functional>

class QComboBox;
class QCheckBox;
class QLineEdit;
class QTreeWidget;
class QPlainTextEdit;
class QListWidget;
class QLabel;
class QPushButton;
class QTimer;

class FeedbackDesk final : public RoundedDialog
{
    friend class SyncTests;
public:
    using Notify = std::function<void(bool, int, const QString &)>;
    FeedbackDesk(QWidget *parent, Notify notify);
    void openDesk(const QString &id = {});

private:
    static QString statusName(const QString &code);
    static QByteArray savedSession();
    static bool storeSession(const QByteArray &token);
    void buildLogin();
    void buildWorkspace();
    void signIn();
    void completeLogin(const QString &login, const QByteArray &proof);
    void signOut(const QString &reason);
    void switchPage(bool logged);
    void summary();
    void refresh();
    void load(QString id, bool force = false);
    void render(const QJsonObject &data);
    void markRead(const QString &id, int seen);
    void updateDirty();
    enum Mode { Blocking, Summary, Async };
    void clearReport();
    void update();
    void preview(const QString &id);
    void showImage(const QImage &image);
    void request(const QString &route, const QJsonObject *payload,
                 std::function<void(QJsonObject, QByteArray)> done, Mode mode = Blocking, std::function<void()> failed = {});

    Notify notify;
    QNetworkAccessManager network;
    QUrl root;
    QByteArray token;
    quint64 generation = 0;
    bool busy = false, polling = false, baseline = false;
    int page = 0, unreadCount = 0;
    qint64 newest = 0;
    QString target, current, previous, pendingKey;
    QJsonObject pending;
    struct Draft { QString text, key; QJsonObject body; };
    QHash<QString, Draft> drafts;
    QCache<QString, QJsonObject> cache{30};
    QHash<QString, int> seenIds, reading;
    quint64 selection = 0;
    bool loading = false;
    QPushButton *undo = nullptr;
    QLabel *dirty = nullptr;
    QUrl issue;
    QWidget *loginPage = nullptr, *workspace = nullptr;
    QLineEdit *account = nullptr, *password = nullptr, *search = nullptr;
    QCheckBox *remember = nullptr, *persist = nullptr, *unread = nullptr;
    QLabel *notice = nullptr, *counts = nullptr, *who = nullptr, *title = nullptr, *pageLabel = nullptr;
    QComboBox *filter = nullptr, *kind = nullptr, *status = nullptr;
    QPushButton *next = nullptr, *back = nullptr, *github = nullptr, *manual = nullptr, *send = nullptr;
    QTreeWidget *reports = nullptr;
    QPlainTextEdit *thread = nullptr, *replyText = nullptr;
    QListWidget *files = nullptr;
    QTimer *timer = nullptr;
    QPointer<RoundedDialog> imageDialog;
};
