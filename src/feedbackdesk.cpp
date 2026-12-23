#include "feedbackdesk.h"
#include "feedbackdialog.h"

#include <QApplication>
#include <QBuffer>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QFileDialog>
#include <QFormLayout>
#include <QHeaderView>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QNetworkReply>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QTimer>
#include <QTreeWidget>
#include <QUuid>
#include <QRegularExpression>
#include <QThread>
#include <QVBoxLayout>
#ifdef Q_OS_WIN
#include <windows.h>
#include <bcrypt.h>
#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#endif
#endif

FeedbackDesk::FeedbackDesk(QWidget *parent, Notify fn)
    : RoundedDialog(parent), notify(std::move(fn)), root(FeedbackDialog::defaultServiceUrl())
{
    setProperty("diagnosticsPrivate", true);
    auto *layout = new QVBoxLayout(this);
    loginPage = new QWidget(this);
    workspace = new QWidget(this);
    notice = new QLabel(this);
    notice->setTextFormat(Qt::PlainText);
    notice->setWordWrap(true);
    layout->addWidget(loginPage);
    layout->addWidget(workspace, 1);
    layout->addWidget(notice);
    buildLogin();
    buildWorkspace();
    timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &FeedbackDesk::summary);
#ifndef QT_TESTLIB_LIB
    token = savedSession();
#endif
    switchPage(!token.isEmpty());
    if (!token.isEmpty()) QTimer::singleShot(0, this, &FeedbackDesk::summary);
}

void FeedbackDesk::buildLogin()
{
    auto *form = new QFormLayout(loginPage);
    auto *hint = new QLabel("仅登录正式反馈服务。管理员账号由维护者创建。", loginPage);
    hint->setWordWrap(true);
    form->addRow(hint);
    account = new QLineEdit(loginPage);
    account->setObjectName("deskAccount");
    account->setMaxLength(64);
    password = new QLineEdit(loginPage);
    password->setObjectName("deskPassword");
    password->setMaxLength(512);
    password->setPlaceholderText("4 至 256 个字符");
    password->setEchoMode(QLineEdit::Password);
    form->addRow("管理员账号", account);
    form->addRow("密码", password);
    auto *options = new QHBoxLayout;
    remember = new QCheckBox("记住账号", loginPage);
    persist = new QCheckBox("保持登录 7 天", loginPage);
    persist->setToolTip("仅限个人电脑。会话令牌保存在 Windows 凭据管理器中。");
    options->addWidget(remember);
    options->addWidget(persist);
    account->setText(QSettings().value("feedbackAdmin/account").toString());
    remember->setChecked(!account->text().isEmpty());
    form->addRow(options);
    auto *button = new QPushButton("登录", loginPage);
    button->setObjectName("deskLogin");
    form->addRow(button);
    connect(button, &QPushButton::clicked, this, &FeedbackDesk::signIn);
    connect(password, &QLineEdit::returnPressed, this, &FeedbackDesk::signIn);
    connect(this, &QDialog::finished, this, [this] { password->clear(); });
}

void FeedbackDesk::buildWorkspace()
{
    auto *layout = new QVBoxLayout(workspace);
    auto *top = new QHBoxLayout;
    who = new QLabel(workspace);
    counts = new QLabel(workspace);
    top->addWidget(who);
    top->addWidget(counts, 1);
    auto *reload = new QPushButton("刷新", workspace);
    auto *logout = new QPushButton("退出登录", workspace);
    logout->setObjectName("deskLogout");
    top->addWidget(reload);
    top->addWidget(logout);
    layout->addLayout(top);
    auto *body = new QHBoxLayout;
    layout->addLayout(body, 1);
    auto *left = new QVBoxLayout;
    auto *right = new QVBoxLayout;
    body->addLayout(left, 4);
    body->addLayout(right, 5);
    auto *find = new QHBoxLayout;
    search = new QLineEdit(workspace);
    search->setPlaceholderText("编号、标题、用户或消息内容");
    search->setMaxLength(128);
    auto *go = new QPushButton("搜索", workspace);
    find->addWidget(search, 1);
    find->addWidget(go);
    left->addLayout(find);
    auto *filters = new QHBoxLayout;
    filter = new QComboBox(workspace);
    status = new QComboBox(workspace);
    filter->addItem("全部状态", "");
    for (const QString code : QStringList{"received","analysing","needs_input","answered","awaiting_decision",
            "deferred","declined","developing","tracking","awaiting_publish","ready_to_publish","published","resolved","blocked"}) {
        filter->addItem(statusName(code), code);
        status->addItem(statusName(code), code);
    }
    kind = new QComboBox(workspace);
    kind->addItem("全部类型", "");
    kind->addItem("问题", "bug");
    kind->addItem("需求", "feature");
    unread = new QCheckBox("仅未读", workspace);
    filters->addWidget(filter, 1);
    filters->addWidget(kind, 1);
    filters->addWidget(unread);
    left->addLayout(filters);
    reports = new QTreeWidget(workspace);
    reports->setObjectName("deskReports");
    reports->setRootIsDecorated(false);
    reports->setAlternatingRowColors(true);
    reports->setHeaderLabels({"编号 / 标题", "状态"});
    reports->header()->setStretchLastSection(false);
    reports->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    reports->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    left->addWidget(reports, 1);
    auto *pages = new QHBoxLayout;
    back = new QPushButton("上一页", workspace);
    next = new QPushButton("下一页", workspace);
    pageLabel = new QLabel(workspace);
    pages->addWidget(back);
    pages->addWidget(pageLabel, 1, Qt::AlignCenter);
    pages->addWidget(next);
    left->addLayout(pages);
    title = new QLabel(workspace);
    title->setTextFormat(Qt::PlainText);
    title->setTextInteractionFlags(Qt::TextSelectableByMouse);
    title->setWordWrap(true);
    right->addWidget(title);
    auto *tools = new QHBoxLayout;
    manual = new QPushButton("人工接管", workspace);
    manual->setToolTip("给关联 Issue 添加 manual 标签，阻止新的自动分析。不会中止正在运行的任务。");
    github = new QPushButton("打开 GitHub", workspace);
    tools->addWidget(status, 1);
    tools->addWidget(manual);
    tools->addWidget(github);
    right->addLayout(tools);
    thread = new QPlainTextEdit(workspace);
    thread->setReadOnly(true);
    right->addWidget(thread, 1);
    files = new QListWidget(workspace);
    files->setMaximumHeight(85);
    right->addWidget(files);
    replyText = new QPlainTextEdit(workspace);
    replyText->setPlaceholderText("回复用户。单独修改状态时可留空。");
    replyText->setMaximumHeight(105);
    right->addWidget(replyText);
    auto *actions = new QHBoxLayout;
    auto *templates = new QComboBox(workspace);
    templates->addItem("快捷回复");
    templates->addItems({"已收到反馈，正在分析。","请补充问题发生时的截图。","请描述具体的复现步骤。",
        "请提供当前使用的软件版本。","已确认问题，正在安排修复。","已修复，等待发布。",
        "已发布新版本，请更新后验证。"});
    templates->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    templates->setMinimumContentsLength(9);
    send = new QPushButton("发送回复 / 保存状态", workspace);
    send->setObjectName("deskSend");
    actions->addWidget(templates, 1);
    dirty = new QLabel(workspace);
    undo = new QPushButton("撤销修改", workspace);
    undo->setToolTip("清空当前回复并还原工单状态");
    actions->addWidget(dirty);
    actions->addWidget(undo);
    actions->addWidget(send);
    connect(replyText, &QPlainTextEdit::textChanged, this, &FeedbackDesk::updateDirty);
    connect(status, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &FeedbackDesk::updateDirty);
    connect(undo, &QPushButton::clicked, this, [this] {
        replyText->clear();
        status->setCurrentIndex(status->findData(previous));
        drafts.remove(current);
    });
    right->addLayout(actions);
    clearReport();

    auto reset = [this] { page = 0; refresh(); };
    connect(search, &QLineEdit::returnPressed, this, reset);
    connect(go, &QPushButton::clicked, this, reset);
    connect(filter, QOverload<int>::of(&QComboBox::activated), this, reset);
    connect(kind, QOverload<int>::of(&QComboBox::activated), this, reset);
    connect(unread, &QCheckBox::clicked, this, reset);
    connect(back, &QPushButton::clicked, this, [this] { if (page > 0) --page; refresh(); });
    connect(next, &QPushButton::clicked, this, [this] { ++page; refresh(); });
    connect(reload, &QPushButton::clicked, this, [this] {
        if (!current.isEmpty()) load(current, true);
        else refresh();
    });
    connect(logout, &QPushButton::clicked, this, [this] {
        const QJsonObject body;
        request("logout", &body, [this](QJsonObject, QByteArray) { signOut("已退出管理员登录。"); });
    });
    connect(reports, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem *item) {
        load(item->data(0, Qt::UserRole).toString());
    });
    connect(templates, QOverload<int>::of(&QComboBox::activated), this, [this, templates](int i) {
        if (i && !current.isEmpty()) replyText->appendPlainText(templates->itemText(i));
        templates->setCurrentIndex(0);
    });
    connect(send, &QPushButton::clicked, this, &FeedbackDesk::update);
    connect(github, &QPushButton::clicked, this, [this] { if (!issue.isEmpty()) QDesktopServices::openUrl(issue); });
    connect(manual, &QPushButton::clicked, this, [this] {
        const QJsonObject body;
        request("reports/" + current + "/manual", &body, [this](QJsonObject, QByteArray) {
            notice->setText("已标记人工接管。正在执行的任务不受影响。");
        });
    });
    connect(files, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *item) {
        preview(item->data(Qt::UserRole).toString());
    });
}

void FeedbackDesk::switchPage(bool logged)
{
    setWindowTitle(logged ? "反馈管理中心 · 全部反馈" : "管理员登录");
    workspace->setVisible(logged);
    loginPage->setVisible(!logged);
    layout()->activate();
    if (logged) {
        resize(1050, 690);
        timer->start(60000);
    } else {
        timer->stop();
        resize(410, 235);
    }
    notify(logged, unreadCount, {});
}

void FeedbackDesk::openDesk(const QString &id)
{
    showNormal();
    raise();
    activateWindow();
    if (token.isEmpty()) {
        (account->text().isEmpty() ? account : password)->setFocus();
        return;
    }
    if (busy) return;
    const QString selected = id.isEmpty() ? target : id;
    if (!selected.isEmpty()) load(selected, true);
    else refresh();
}

void FeedbackDesk::request(const QString &route, const QJsonObject *payload,
                           std::function<void(QJsonObject, QByteArray)> done, Mode mode, std::function<void()> failed)
{
    const bool background = mode == Summary;
    const bool authenticating = route == "salt" || route == "login";
    if ((busy && mode != Async) || (background && polling) || (!authenticating && token.isEmpty())) return;
    // The admin origin never follows the device's editable feedback URL or HTTP redirects.
    QUrl url = root;
    url.setPath("/v1/desk/" + route);
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!authenticating) req.setRawHeader("Authorization", "Bearer " + token);
    if (background) {
        req.setPriority(QNetworkRequest::LowPriority);
        polling = true;
    } else if (mode == Blocking) {
        busy = true;
        loginPage->setEnabled(false);
        workspace->setEnabled(false);
        notice->setText("正在连接反馈服务…");
    }
    auto *reply = payload ? network.post(req, QJsonDocument(*payload).toJson(QJsonDocument::Compact)) : network.get(req);
    QTimer::singleShot(30000, reply, [reply] { if (!reply->isFinished()) reply->abort(); });
    connect(reply, &QNetworkReply::finished, this, [this, reply, route, background, mode, failed, epoch = generation, done] {
        reply->deleteLater();
        if (epoch != generation) return;
        if (background) polling = false;
        else if (mode == Blocking) {
            busy = false;
            loginPage->setEnabled(true);
            workspace->setEnabled(true);
            notice->clear();
        }
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto bytes = reply->readAll();
        const bool image = route.startsWith("attachments/");
        const auto doc = image ? QJsonDocument() : QJsonDocument::fromJson(bytes);
        if (code == 401 && route != "login" && route != "salt") { signOut("登录已失效，请重新登录。"); return; }
        if (reply->error() != QNetworkReply::NoError || code != 200 || (!image && !doc.isObject())) {
            if (route == "logout") {
                signOut("已清除本机登录信息。服务端未确认注销，会话可能持续到过期。");
                return;
            }
            if (failed) { failed(); return; }
            if (!background || isVisible()) notice->setText(doc.object()["error"].toString("请求失败，请检查网络或服务版本。"));
            return;
        }
        done(doc.object(), bytes);
    });
}

void FeedbackDesk::signIn()
{
    if (busy || !token.isEmpty()) return;
    if (account->text().trimmed().isEmpty() || password->text().isEmpty()) {
        notice->setText("请输入管理员账号和密码。");
        return;
    }
    // 按 Unicode 码点计数，与服务端和账号工具一致。
    const int length = password->text().toUcs4().size();
    if (length < 4 || length > 256) {
        notice->setText("密码长度应为 4 至 256 个字符。");
        password->setFocus();
        return;
    }
    const auto login = account->text().trimmed().toLower();
    const QJsonObject body{{"login", login}};
    auto secret = std::make_shared<QByteArray>(password->text().toUtf8());
    password->clear();
    request("salt", &body, [this, login, secret](QJsonObject data, QByteArray) {
        const QString salt = data["salt"].toString();
        if (!QRegularExpression("^[0-9a-f]{32}$").match(salt).hasMatch()) {
            notice->setText("服务端未返回有效的登录参数。");
            return;
        }
        busy = true;
        loginPage->setEnabled(false);
        notice->setText("正在验证登录信息…");
        auto proof = std::make_shared<QByteArray>();
        // 在后台使用 Windows CNG，保持与开户工具相同的 PBKDF2 参数。
        auto *task = QThread::create([secret, salt, proof] {
#ifdef Q_OS_WIN
            BCRYPT_ALG_HANDLE provider = nullptr;
            if (BCryptOpenAlgorithmProvider(&provider, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) == 0) {
                auto bytes = salt.toLatin1();
                UCHAR result[32] = {};
                if (BCryptDeriveKeyPBKDF2(provider, reinterpret_cast<PUCHAR>(secret->data()), ULONG(secret->size()),
                    reinterpret_cast<PUCHAR>(bytes.data()), ULONG(bytes.size()), 600000, result, sizeof(result), 0) == 0)
                    *proof = QByteArray(reinterpret_cast<const char *>(result), sizeof(result)).toHex();
                SecureZeroMemory(result, sizeof(result));
                BCryptCloseAlgorithmProvider(provider, 0);
            }
            SecureZeroMemory(secret->data(), secret->size());
#endif
        });
        connect(task, &QThread::finished, task, &QObject::deleteLater);
        connect(task, &QThread::finished, this, [this, login, proof, epoch = generation] {
            if (epoch != generation) return;
            busy = false;
            loginPage->setEnabled(true);
            if (proof->size() != 64) {
                notice->setText("当前系统无法完成管理员身份验证。");
                return;
            }
            completeLogin(login, *proof);
            proof->fill(0);
        });
        task->start();
    });
}

void FeedbackDesk::completeLogin(const QString &login, const QByteArray &proof)
{
    const QJsonObject body{{"login", login}, {"proof", QString::fromLatin1(proof)}, {"persist", persist->isChecked()}};
    request("login", &body, [this](QJsonObject data, QByteArray) {
        const auto session = data["session"].toString();
        if (!QRegularExpression("^desk_[0-9a-f]{64}$").match(session).hasMatch()) {
            notice->setText("服务返回的会话无效。");
            return;
        }
        token = session.toLatin1();
#ifndef QT_TESTLIB_LIB
        QSettings().setValue("feedbackAdmin/account", remember->isChecked() ? account->text().trimmed() : QString());
        if (!storeSession(persist->isChecked() ? token : QByteArray())) {
            persist->setChecked(false);
            RoundedMessageBox::warning(this, "管理员登录", "无法更新 Windows 凭据，仅本次登录有效。");
        }
#endif
        who->setText("管理员 · " + data["login"].toString());
        switchPage(true);
        refresh();
    });
}

void FeedbackDesk::signOut(const QString &reason)
{
    ++generation;
    busy = polling = baseline = false;
    token.clear();
    cache.clear();
    drafts.clear();
    reading.clear();
    seenIds.clear();
    loginPage->setEnabled(true);
    workspace->setEnabled(true);
    if (imageDialog) imageDialog->reject();
    QString message = reason;
#ifndef QT_TESTLIB_LIB
    if (!storeSession({})) message += " 请清理 Windows 凭据管理器中的管理员会话。";
#endif
    if (!remember->isChecked()) account->clear();
    password->clear();
    clearReport();
    reports->clear();
    search->clear();
    filter->setCurrentIndex(0);
    kind->setCurrentIndex(0);
    unread->setChecked(false);
    who->clear();
    counts->clear();
    target.clear();
    unreadCount = page = newest = 0;
    switchPage(false);
    notice->setText(message);
}

void FeedbackDesk::summary()
{
    request("summary", nullptr, [this](QJsonObject data, QByteArray) {
        who->setText("管理员 · " + data["login"].toString());
        unreadCount = data["unread"].toInt();
        const qint64 last = qint64(data["newest"].toDouble());
        target = data["target"].toString();
        const bool arrived = baseline && last > newest;
        newest = qMax(newest, last);
        baseline = true;
        int total = 0;
        QStringList lines;
        for (auto value : data["counts"].toArray()) {
            const auto row = value.toObject();
            total += row["n"].toInt();
            lines << QString("%1 %2").arg(statusName(row["status"].toString())).arg(row["n"].toInt());
        }
        counts->setText(QString("共 %1 条   ·   未读 %2   ·   悬停查看分类统计").arg(total).arg(unreadCount));
        counts->setToolTip(lines.join("\n"));
        notify(true, unreadCount, arrived ? target : QString());
        if (arrived && isVisible() && !busy) refresh();
    }, Summary);
}

void FeedbackDesk::refresh()
{
    if (busy) return;
    const QJsonObject body{{"q", search->text()}, {"status", filter->currentData().toString()},
                           {"kind", kind->currentData().toString()}, {"unread", unread->isChecked()}, {"page", page}};
    request("reports", &body, [this](QJsonObject data, QByteArray) {
        reports->clear();
        for (auto value : data["reports"].toArray()) {
            const auto row = value.toObject();
            const auto id = row["id"].toString();
            const auto label = id + "  " + row["title"].toString();
            auto *item = new QTreeWidgetItem(reports, {label, statusName(row["status"].toString())});
            item->setData(0, Qt::UserRole, id);
            item->setData(0, Qt::UserRole + 2, row["updated_at"].toDouble());
            item->setData(0, Qt::UserRole + 1, row["unread"].toInt() != 0);
            if (row["unread"].toInt()) {
                seenIds.remove(id);
                auto font = item->font(0);
                font.setBold(true);
                item->setFont(0, font);
                item->setText(0, "● " + label);
            }
            item->setToolTip(0, (label + "\n" + row["contact"].toString() + "  " +
                QDateTime::fromSecsSinceEpoch(qint64(row["updated_at"].toDouble())).toString("yyyy-MM-dd HH:mm")).toHtmlEscaped());
            if (id == current) reports->setCurrentItem(item);
        }
        pageLabel->setText(QString("第 %1 页 · %2 条").arg(page + 1).arg(reports->topLevelItemCount()));
        next->setEnabled(data["more"].toBool());
        back->setEnabled(page > 0);
        summary();
    });
}

void FeedbackDesk::clearReport()
{
    ++selection;
    loading = false;
    current.clear();
    previous.clear();
    pending = {};
    pendingKey.clear();
    title->setText("选择左侧工单查看会话");
    thread->clear();
    replyText->clear();
    files->clear();
    files->hide();
    issue = QUrl();
    for (auto *button : {github, manual, send}) button->setEnabled(false);
    replyText->setEnabled(false);
    status->setEnabled(false);
    updateDirty();
}

void FeedbackDesk::updateDirty()
{
    const bool changed = !previous.isEmpty() && status->currentData().toString() != previous;
    const bool draft = !replyText->toPlainText().isEmpty();
    dirty->setText(changed ? "状态未保存" : draft ? "回复草稿" : "");
    undo->setEnabled(changed || draft);
}

void FeedbackDesk::load(QString id, bool force)
{
    if (busy || token.isEmpty() || !QRegularExpression("^F-[0-9]+$").match(id).hasMatch()) return;
    if (id == current && (loading || (!force && !previous.isEmpty()))) return;
    if (id != current) {
        if (!current.isEmpty() && !previous.isEmpty()) {
            if (replyText->toPlainText().isEmpty() && pendingKey.isEmpty()) drafts.remove(current);
            else drafts.insert(current, {replyText->toPlainText(), pendingKey, pending});
        }
        clearReport();
        current = id;
        title->setText(id + "  正在加载…");
        if (auto *cached = cache.object(id)) render(*cached);
        for (int i = 0; i < reports->topLevelItemCount(); ++i) {
            auto *row = reports->topLevelItem(i);
            if (row->data(0, Qt::UserRole).toString() == id) reports->setCurrentItem(row);
        }
    }
    loading = true;
    send->setEnabled(false);
    notice->setText(previous.isEmpty() ? "正在加载工单…" : "正在核对最新消息…");
    // A → B → A 时，仅最后一次选择的响应可以更新会话或标记已读。
    const auto serial = ++selection;
    const auto failed = [this, serial] {
        if (serial != selection) return;
        loading = false;
        send->setEnabled(!previous.isEmpty());
        if (previous.isEmpty()) title->setText(current + "  加载失败");
        notice->setText("未能获取最新内容，请点击刷新重试。");
    };
    request("reports/" + id, nullptr, [this, id, serial, failed](QJsonObject data, QByteArray) {
        if (serial != selection) return;
        if (data["id"].toString() != id || status->findData(data["status"].toString()) < 0) {
            failed();
            return;
        }
        loading = false;
        notice->clear();
        auto *old = cache.object(id);
        if (!old || *old != data) {
            render(data);
            cache.insert(id, new QJsonObject(data));
        }
        send->setEnabled(true);
        for (int i = 0; i < reports->topLevelItemCount(); ++i) {
            auto *row = reports->topLevelItem(i);
            if (row->data(0, Qt::UserRole).toString() == id)
                row->setText(1, statusName(previous));
        }
        int seen = 0;
        for (auto value : data["messages"].toArray()) {
            const auto msg = value.toObject();
            if (msg["sender"].toString() == "user") seen = qMax(seen, msg["id"].toInt());
        }
        if (isVisible() && seen) markRead(id, seen);
    }, Async, failed);
}

void FeedbackDesk::render(const QJsonObject &data)
{
    const auto id = current;
    const bool first = previous.isEmpty();
    const auto chosen = status->currentData().toString();
    const bool changed = !first && chosen != previous;
    if (first) {
        const auto draft = drafts.take(id);
        replyText->setPlainText(draft.text);
        pendingKey = draft.key;
        pending = draft.body;
    } else if (previous != data["status"].toString()) {
        notice->setText("服务器状态已变化，请核对后再保存。");
    }
    thread->clear();
    files->clear();
    issue = QUrl();
    previous = data["status"].toString();
    status->setCurrentIndex(status->findData(previous));
    status->setEnabled(true);
    replyText->setEnabled(true);
    send->setEnabled(true);
    const int num = data["issue"].toInt();
    const auto link = data["issue_url"].toString();
    if (num > 0 && QRegularExpression("^https://github\\.com/[a-zA-Z0-9_.-]+/[a-zA-Z0-9_.-]+/issues/[0-9]+$").match(link).hasMatch())
        issue = QUrl(link);
    github->setEnabled(!issue.isEmpty());
    manual->setEnabled(num > 0);
    title->setText(id + "   " + data["title"].toString() + "\n" + data["contact"].toString() +
                   "   ·   版本 " + data["version"].toString() + "   ·   " + statusName(previous));
    QTextCursor cursor(thread->document());
    QTextCharFormat bold;
    bold.setFontWeight(QFont::Bold);
    const auto timeline = FeedbackDialog::formatProgressTimeline(data["progress"].toArray());
    if (!timeline.isEmpty()) cursor.insertText(timeline + "\n\n");
    for (auto value : data["messages"].toArray()) {
        const auto msg = value.toObject();
        const auto sender = msg["sender"].toString();
        const QString role = sender == "user" ? "用户" : sender == "ai" ? "AI 助手" : "维护方";
        cursor.insertText("【" + role + "】  " +
            QDateTime::fromSecsSinceEpoch(qint64(msg["created"].toDouble())).toString("yyyy-MM-dd HH:mm"), bold);
        cursor.insertText("\n" + msg["body"].toString() + "\n\n", QTextCharFormat());
        for (auto attachment : msg["attachments"].toArray()) {
            const auto file = attachment.toObject();
            auto *item = new QListWidgetItem("【" + role + "】双击查看  " + file["name"].toString(), files);
            item->setData(Qt::UserRole, file["id"].toString());
        }
    }
    files->setVisible(files->count() > 0);
    thread->moveCursor(QTextCursor::End);
    if (changed) status->setCurrentIndex(status->findData(chosen));
    updateDirty();
}

void FeedbackDesk::markRead(const QString &id, int seen)
{
    if (seen <= reading.value(id) || seen <= seenIds.value(id)) return;
    // 首次查看以列表未读标记为准。通知直达或出现更新的用户消息时按消息编号确认。
    if (!seenIds.contains(id) && cache.contains(id)) {
        for (int i = 0; i < reports->topLevelItemCount(); ++i) {
            auto *row = reports->topLevelItem(i);
            if (row->data(0, Qt::UserRole).toString() == id &&
                !row->data(0, Qt::UserRole + 1).toBool() && target != id &&
                row->data(0, Qt::UserRole + 2).toDouble() >= cache.object(id)->value("updated").toDouble()) {
                seenIds[id] = seen;
                return;
            }
        }
    }
    reading[id] = seen;
    const QJsonObject body{{"seen", seen}};
    request("reports/" + id + "/read", &body, [this, id, seen](QJsonObject, QByteArray) {
        if (reading.value(id) != seen) return;
        reading.remove(id);
        seenIds[id] = seen;
        for (int i = 0; i < reports->topLevelItemCount(); ++i) {
            auto *row = reports->topLevelItem(i);
            if (row->data(0, Qt::UserRole).toString() != id) continue;
            row->setData(0, Qt::UserRole + 1, false);
            auto font = row->font(0);
            font.setBold(false);
            row->setFont(0, font);
            if (row->text(0).startsWith("● ")) row->setText(0, row->text(0).mid(2));
            break;
        }
        if (unread->isChecked()) refresh();
        else summary();
    }, Async, [this, id, seen] {
        if (reading.value(id) == seen) reading.remove(id);
        if (current == id) notice->setText("未能标记已读，请刷新重试。");
    });
}

void FeedbackDesk::update()
{
    if (busy || loading || previous.isEmpty()) return;
    QJsonObject body{{"status", status->currentData().toString()}, {"previous", previous},
                     {"body", replyText->toPlainText().trimmed()}};
    if (body["body"].toString().isEmpty() && previous == body["status"].toString()) {
        notice->setText("请填写回复或修改工单状态。");
        return;
    }
    if (body != pending) {
        pending = body;
        pendingKey = QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    body["request"] = pendingKey;
    request("reports/" + current + "/update", &body, [this](QJsonObject, QByteArray) {
        const auto id = current;
        cache.remove(id);
        drafts.remove(id);
        clearReport();
        load(id);
        refresh();
    });
}

void FeedbackDesk::preview(const QString &id)
{
    if (!QRegularExpression("^att_[a-f0-9]+$").match(id).hasMatch()) return;
    request("attachments/" + id, nullptr, [this](QJsonObject, QByteArray bytes) {
        if (!isVisible()) return;
        auto result = std::make_shared<QImage>();
        auto *task = QThread::create([bytes, result]() mutable {
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::ReadOnly);
            QImageReader reader(&buffer);
            const auto size = reader.size();
            if (!size.isEmpty() && qint64(size.width()) * size.height() <= 32LL * 1024 * 1024)
                *result = reader.read();
        });
        connect(task, &QThread::finished, task, &QObject::deleteLater);
        connect(task, &QThread::finished, this, [this, result, epoch = generation, report = current] {
            if (!isVisible() || generation != epoch || report != current || imageDialog) return;
            if (result->isNull()) { notice->setText("图片无效或像素过大。"); return; }
            showImage(*result);
        });
        task->start();
    });
}

void FeedbackDesk::showImage(const QImage &image)
{
    RoundedDialog dialog(this);
    imageDialog = &dialog;
    dialog.setProperty("diagnosticsPrivate", true);
    dialog.setWindowTitle("反馈附件");
    dialog.resize(800, 580);
    auto *layout = new QVBoxLayout(&dialog);
    auto *scroll = new QScrollArea(&dialog);
    auto *label = new QLabel;
    scroll->setWidget(label);
    scroll->setAlignment(Qt::AlignCenter);
    layout->addWidget(scroll);
    auto *bar = new QHBoxLayout;
    layout->addLayout(bar);
    auto *zoom = new QPushButton("原始大小", &dialog);
    auto *copy = new QPushButton("复制图片", &dialog);
    auto *save = new QPushButton("保存图片", &dialog);
    bar->addWidget(zoom);
    bar->addWidget(copy);
    bar->addWidget(save);
    zoom->setCheckable(true);
    auto scale = [image, label, zoom](bool full) {
        label->setPixmap(QPixmap::fromImage(full ? image : image.scaled(740, 460, Qt::KeepAspectRatio, Qt::SmoothTransformation)));
        label->adjustSize();
        zoom->setText(full ? "适应窗口" : "原始大小");
    };
    scale(false);
    connect(zoom, &QPushButton::toggled, &dialog, scale);
    connect(copy, &QPushButton::clicked, &dialog, [image] { QApplication::clipboard()->setImage(image); });
    connect(save, &QPushButton::clicked, &dialog, [&dialog, image] {
        const auto file = QFileDialog::getSaveFileName(&dialog, "保存附件", "反馈图片.png", "PNG 图片 (*.png)");
        if (!file.isEmpty() && !image.save(file, "PNG")) RoundedMessageBox::warning(&dialog, "保存失败", "无法写入图片。");
    });
    dialog.exec();
}
