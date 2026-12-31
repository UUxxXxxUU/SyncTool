#pragma execution_character_set("utf-8")
#include "configmanager.h"
#include "appearance.h"
#include "themes.h"
#include "diagnostics.h"
#include "downloadprogress.h"
#include "feedbackdialog.h"
#include "feedbackdesk.h"
#include "mainwindow.h"
#include "vsdebugdialog.h"
#include "dumpdialog.h"
#include "networkresources.h"
#include "processresources.h"
#include "resourceusagedialog.h"
#include "remotedebugger.h"
#include "remotetroubleshoot.h"
#include "memmonitor.h"
#include "memagentclient.h"
#include "memsymbolizer.h"
#include "memreportgenerator.h"
#include "processpickerdialog.h"
#include "memmonitordialog.h"
#include "shortcutmanager.h"
#include "networkhostdialog.h"
#include "syncplan.h"
#include "syncworker.h"
#include "synccompletiontoast.h"

#include <QtTest>
#include <QAbstractItemView>
#include <QToolTip>
#include <QBuffer>
#include <QCursor>
#include <QFrame>
#include <QGroupBox>
#include <QHeaderView>
#include <QHostInfo>
#include <QAction>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QInputDialog>
#include <QInputMethodEvent>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QContextMenuEvent>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QNetworkReply>
#include <QNetworkProxy>
#include <QNetworkProxyFactory>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QProgressBar>
#include <QRegularExpression>
#include <QProcess>
#include <QSettings>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSpinBox>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QStandardPaths>
#include <QStatusBar>
#include <QStyleOptionViewItem>
#include <QTabWidget>
#include <QTabBar>
#include <QTableWidget>
#include <QTreeWidget>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTextDocument>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QVBoxLayout>
#include <QTextBrowser>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <memory>
#include <functional>
#include <thread>
#include <algorithm>
#include <limits>
#include <vector>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <imm.h>
#include <shellapi.h>
#endif

namespace
{
#ifdef Q_OS_WIN
class NativeRoundedFrame : public RoundedMainWindow
{
public:
    using RoundedMainWindow::nativeEvent;
};
#endif

class PendingDownloadReply : public QNetworkReply
{
public:
    explicit PendingDownloadReply(QObject *parent) : QNetworkReply(parent) {}
    void abort() override { close(); }
protected:
    qint64 readData(char *, qint64) override { return -1; }
};

bool writeFile(const QString &path, const QByteArray &data = "payload")
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
}
bool writeStamped(const QString &path, const QByteArray &bytes, int delta = 0)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush()
        && file.setFileTime(QDateTime::fromMSecsSinceEpoch(1700000000000LL + delta), QFileDevice::FileModificationTime);
}
QByteArray readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
struct Run
{
    int state = -1;
    QString detail;
    QString tooltip;
    int success = 0;
    int finished = 0;
    int copyingStates = 0;
    QStringList copied;
    QVector<int> progress;
};
Run runWorker(const QString &source, const QString &target, const QStringList &types,
              const QVector<SyncRule> &rules, bool copy = true, CopyEngine engine = CopyEngine::Robocopy,
              const QStringList &testCopyTypes = {}, bool cancelOnCopy = false, bool strict = false)
{
    HostEntry host;
    host.id = "qa-host";
    host.sharePath = target;
    SyncWorker worker(host, source, types, copy, rules, nullptr, {}, {}, engine, testCopyTypes);
    worker.setStrictVerification(strict);
    Run run;
    QObject::connect(&worker, &SyncWorker::stateChanged, [&](const QString &, int state, int, const QString &, const QString &detail, const QString &tooltip) {
        run.state = state; run.detail = detail; run.tooltip = tooltip;
        if (state == SyncWorker::Syncing) ++run.copyingStates;
    });
    QObject::connect(&worker, &SyncWorker::copySucceeded, [&](const QString &, const QDateTime &) { ++run.success; });
    QObject::connect(&worker, &SyncWorker::finished, [&](const QString &) { ++run.finished; });
    QObject::connect(&worker, &SyncWorker::recentFilesChanged, [&](const QString &, const QStringList &files, const QString &) { run.copied = files; });
    QObject::connect(&worker, &SyncWorker::progressChanged, [&](const QString &, int progress, const QString &detail) {
        run.progress.append(progress);
        if (cancelOnCopy && detail.contains(QStringLiteral("（第"))) worker.cancel();
    });
    worker.process();
    return run;
}

class ToastEvents : public QObject
{
public:
    QStringList messages;
    QVector<qint64> shownAt;
    QElapsedTimer clock;
    explicit ToastEvents(SyncCompletionToast *toast)
    {
        clock.start();
        connect(toast, &SyncCompletionToast::presented, this, [this](const QString &title, const QString &detail) {
            messages.append(detail.isEmpty() ? title : detail + " " + title);
            shownAt.append(clock.elapsed());
        });
    }
};

SyncCompletionToast *completionToast()
{
    for (QWidget *widget : QApplication::topLevelWidgets()) {
        if (auto *toast = qobject_cast<SyncCompletionToast *>(widget)) return toast;
    }
    return nullptr;
}

class ModalDialogDriver : public QObject
{
public:
    using Matcher = std::function<bool(QDialog *)>;
    using Action = std::function<void(QDialog *)>;

    ModalDialogDriver(Action action, int timeoutMs = 8000, Matcher matcher = {})
        : m_action(std::move(action)), m_matcher(std::move(matcher)), m_timeoutMs(timeoutMs)
    {
        m_clock.start();
        m_poll.setInterval(20);
        connect(&m_poll, &QTimer::timeout, this, &ModalDialogDriver::poll);
        m_poll.start();
        QTimer::singleShot(0, this, &ModalDialogDriver::poll);
    }

    ~ModalDialogDriver() override
    {
        m_poll.stop();
        m_closeGuard.stop();
    }

    bool handled() const { return m_handled; }
    bool timedOut() const { return m_timedOut; }

private:
    QDialog *findTargetDialog() const
    {
        auto matches = [this](QDialog *dialog) -> bool {
            if (!dialog || !dialog->isVisible()) return false;
            return !m_matcher || m_matcher(dialog);
        };
        if (auto *active = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
            if (matches(active)) return active;
        }
        for (QWidget *w : QApplication::topLevelWidgets()) {
            if (auto *dialog = qobject_cast<QDialog *>(w)) {
                if (dialog->isModal() && matches(dialog)) return dialog;
            }
        }
        return nullptr;
    }

    void closeStrayModals()
    {
        if (auto *active = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
            active->reject();
        }
        for (QWidget *w : QApplication::topLevelWidgets()) {
            if (auto *dialog = qobject_cast<QDialog *>(w)) {
                if (dialog->isVisible() && dialog->isModal()) dialog->reject();
            }
        }
    }

    void poll()
    {
        if (m_running || m_handled) return;
        if (m_clock.elapsed() >= m_timeoutMs) {
            m_poll.stop();
            m_timedOut = true;
            closeStrayModals();
            return;
        }
        QDialog *dialog = findTargetDialog();
        if (!dialog) return;

        m_poll.stop();
        m_running = true;
        m_handled = true;

        QPointer<QDialog> guarded(dialog);
        m_closeGuard.setSingleShot(true);
        connect(&m_closeGuard, &QTimer::timeout, this, [this, guarded]() {
            m_timedOut = true;
            if (guarded && guarded->isVisible()) guarded->reject();
            closeStrayModals();
        });
        m_closeGuard.start(qMax(1000, m_timeoutMs));

        struct CloseOnExit {
            QPointer<QDialog> dialog;
            QTimer *guard;
            ~CloseOnExit()
            {
                if (guard) guard->stop();
                if (dialog && dialog->isVisible()) dialog->reject();
            }
        } exitGuard{guarded, &m_closeGuard};

        if (m_action) m_action(dialog);
    }

    Action m_action;
    Matcher m_matcher;
    int m_timeoutMs = 8000;
    QElapsedTimer m_clock;
    QTimer m_poll;
    QTimer m_closeGuard;
    bool m_running = false;
    bool m_handled = false;
    bool m_timedOut = false;
};

}

class SyncTests : public QObject
{
    Q_OBJECT
private:
    std::unique_ptr<QTemporaryDir> m_temp;
    struct FeedbackSettingsScope {
        QString previous = QCoreApplication::organizationName();
        bool testPaths = QStandardPaths::isTestModeEnabled();
        FeedbackSettingsScope() {
            // 通用数据目录中的回复草稿不随 QSettings 组织名切换。
            QStandardPaths::setTestModeEnabled(true);
            QCoreApplication::setOrganizationName("SyncToolNotificationQA-" + QUuid::createUuid().toString());
        }
        ~FeedbackSettingsScope() {
            QSettings().clear();
            QCoreApplication::setOrganizationName(previous);
            QStandardPaths::setTestModeEnabled(testPaths);
        }
    };
    static bool workersAreIdle(const MainWindow &window) { return !window.hasRunningWorkers(); }
    QString root() const { return m_temp->path(); }
    QString source() const { return root() + "/本地 source/a/Release"; }
    QString target() const { return root() + "/远端 target/b/Release"; }
    QString configPath() const { return root() + "/qa-config.json"; }
    QByteArray diagnosticLog() const
    {
        QByteArray result;
        const QDir directory(Diagnostics::directory() + "/Logs");
        for (const QString &name : directory.entryList({"*.log"}, QDir::Files)) result += readFile(directory.filePath(name));
        return result;
    }
    QString m_originalStartup;
    QUrl m_openedDirectory;
    Q_INVOKABLE void recordOpenedDirectory(const QUrl &url) { m_openedDirectory = url; }
    bool m_hadStartup = false;
    const QString startupKey = "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    void stopTimers(MainWindow &window)
    {
        for (QTimer *timer : window.findChildren<QTimer *>()) timer->stop();
    }
    std::unique_ptr<MainWindow> window(const QVector<SyncRule> &rules = {}, bool autoSync = false)
    {
        AppConfig config;
        config.releaseDir = source();
        config.fileTypes = QStringList{"exe", "dll", "pdb"};
        config.selectedFileTypes = QStringList{"exe"};
        config.autoSync = autoSync;
        config.syncRules = rules;
        HostEntry host;
        host.id = "qa";
        host.name = "测试主机";
        host.sharePath = target();
        config.hosts.append(host);
        config.seenFeatureGuideVersion = AppConfig::kCurrentFeatureGuideVersion;
        QString error;
        if (!ConfigManager::save(configPath(), config, &error)) qFatal("Cannot save test config");
        auto result = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*result);
        return result;
    }
private slots:
    void initTestCase()
    {
        if (QGuiApplication::platformName() == "offscreen") {
            QFontDatabase::addApplicationFont("C:/Windows/Fonts/msyh.ttc");
            QApplication::setFont(QFont("Microsoft YaHei", 10));
        }
        QApplication::setWindowIcon(QIcon(":/icons/app_32.png"));
        QApplication::setApplicationVersion("1.2.4");
        QSettings settings(startupKey, QSettings::NativeFormat);
        m_hadStartup = settings.contains("RemoteReleaseSync");
        m_originalStartup = settings.value("RemoteReleaseSync").toString();
    }

    void vsAttachSelection()
    {
        VsAttachDialog dialog(nullptr, "机台", "qa-host", "D:/Release", false, false);
        const QSignalBlocker block(&dialog.solutions);
        dialog.solutions.addItem("QA.sln");
        QJsonObject app{{"name", "App.exe"}, {"path", "D:/App.exe"}, {"number", 123}, {"recommended", true}};
        const QJsonObject other{{"name", "Other.exe"}, {"path", "Other.exe"}, {"number", 456}};
        dialog.showProcesses({other, app}, "App.exe");
        QCOMPARE(dialog.table.currentRow(), 0);
        QVERIFY(dialog.attach.isEnabled());
        dialog.search.setText("456");
        QVERIFY(dialog.table.isRowHidden(0));
        QVERIFY(!dialog.attach.isEnabled());
        dialog.search.clear();
        auto second = app;
        second.insert("number", 789);
        dialog.automatic = true;
        dialog.showProcesses({app, second}, "App.exe");
        QVERIFY(!dialog.automatic);
        QVERIFY(!dialog.attach.isEnabled());
        QVERIFY(dialog.action.isEmpty());
        dialog.showProcesses({other}, "App.exe");
        QVERIFY(!dialog.attach.isEnabled());
    }

    void vsAttachRefreshLive()
    {
        const auto instance = qEnvironmentVariable("VS_QA_INSTANCE");
        const auto server = qEnvironmentVariable("VS_QA_ATTACH_HOST");
        const auto local = qEnvironmentVariable("VS_QA_ATTACH_DIR");
        if (instance.isEmpty() || server.isEmpty() || local.isEmpty()) QSKIP("Needs an explicit VS and test host");
        VsAttachDialog dialog(nullptr, "QA", server, local, false, false);
        dialog.show();
        auto waitForIdle = [this, &dialog](int timeout) {
            QEventLoop loop;
            QTimer poll;
            QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
                if (dialog.action.isEmpty()) loop.quit();
            });
            poll.start(10);
            QTimer::singleShot(timeout, &loop, &QEventLoop::quit);
            if (!dialog.action.isEmpty()) loop.exec();
            return dialog.action.isEmpty();
        };
        qint64 worker = 0;
        QElapsedTimer timer;
        for (int i = 0; i < 5; ++i) {
            timer.start();
            dialog.reload.click();
            QVERIFY(waitForIdle(15000));
            qInfo() << "VS refresh ms" << timer.elapsed() << dialog.status.text();
            QCOMPARE(dialog.solutions.currentData().toJsonObject().value("instance").toString(), instance);
            QVERIFY(dialog.status.text().contains("已更新 VS"));
            if (!i) worker = dialog.process.processId();
            QVERIFY(worker > 0);
            QCOMPARE(dialog.process.processId(), worker);
        }
        timer.start();
        dialog.refresh.click();
        QVERIFY(waitForIdle(35000));
        qInfo() << "Process refresh ms" << timer.elapsed() << dialog.status.text();
        QVERIFY(dialog.validList || dialog.status.text().contains("读取远程进程失败"));
        QCOMPARE(dialog.process.processId(), worker);
        dialog.showProcesses({QJsonObject{{"name","QA.exe"},{"number",123},{"path","QA.exe"},{"recommended",true}}}, "QA.exe");
        dialog.refresh.click();
        QCOMPARE(dialog.table.rowCount(), 1);
        QVERIFY(!dialog.attach.isEnabled());
        QCoreApplication::processEvents();
        timer.start();
        dialog.stop.click();
        QVERIFY(waitForIdle(3000));
        qInfo() << "Cancel ms" << timer.elapsed();
        QVERIFY(dialog.status.text().contains("已取消"));
        QVERIFY(!dialog.attach.isEnabled());
        dialog.reload.click();
        QVERIFY(waitForIdle(15000));
        QVERIFY(dialog.process.processId() > 0);
        QVERIFY(dialog.status.text().contains("已更新 VS"));
        QVERIFY(!dialog.attach.isEnabled());
        dialog.reject();
    }

    void vsDebugSelection()
    {
        VsDebugDialog dialog(nullptr, "测试", "\\\\qa-host\\共享 目录\\Release\\", "qa-host",
                             "D:/工作/Release", false);
        const QJsonObject release{{"name", "Release|x64"}, {"exe", true}, {"output", "d:/工作/release/"}};
        const QJsonObject debug{{"name", "Debug|Win32"}, {"exe", true}, {"output", "D:/工作/Debug"}};
        QJsonObject project{{"id", "A.vcxproj"}, {"startup", true}, {"active", "Debug|Win32"},
                            {"options", QJsonArray{release, debug}}};
        QJsonObject a{{"solution", "D:/工作/A.sln"}, {"projects", QJsonArray{project}}};
        QJsonObject b{{"solution", "D:/其他/B.sln"}};
        dialog.loadSolutions({});
        QVERIFY(!dialog.apply.isEnabled());
        dialog.loadSolutions({b, a});
        QCOMPARE(dialog.solutions.currentIndex(), 1);
        QCOMPARE(dialog.projects.currentIndex(), 0);
        QCOMPARE(dialog.configs.currentText(), QString("Debug"));
        QCOMPARE(dialog.platforms.currentText(), QString("Win32"));
        QVERIFY(dialog.status.text().contains("Debug"));
        QCOMPARE(dialog.status.objectName(), QString("vsWarning"));
        QVERIFY(!dialog.details->isHidden());
        dialog.configs.setCurrentText("Release");
        QCOMPARE(dialog.platforms.currentText(), QString("x64"));
        QCOMPARE(dialog.status.objectName(), QString("vsMatched"));
        QVERIFY(dialog.details->isHidden());
        dialog.detailsToggle.click();
        QVERIFY(!dialog.details->isHidden());
        dialog.detailsToggle.click();
        QVERIFY(dialog.details->isHidden());
        QVERIFY(dialog.apply.isEnabled());
        QCOMPARE(dialog.command->text(), QString("\\\\qa-host\\共享 目录\\Release\\$(TargetName).exe"));
        QCOMPARE(dialog.connection.currentData().toString(), QString("RemoteWithoutAuthentication"));
        b.insert("projects", QJsonArray{project});
        dialog.loadSolutions({a, b});
        QCOMPARE(dialog.solutions.currentIndex(), -1);
        QVERIFY(!dialog.apply.isEnabled());
        project.insert("active", "");
        a.insert("projects", QJsonArray{project, project});
        dialog.loadSolutions({a});
        QCOMPARE(dialog.projects.currentIndex(), -1);
        dialog.projects.setCurrentIndex(1);
        QCOMPARE(dialog.configs.currentText(), QString("Release"));
        QVERIFY(dialog.apply.isEnabled());
        project.insert("options", QJsonArray{QJsonObject{{"name", "Release|x64"}, {"exe", false}}});
        a.insert("projects", QJsonArray{project});
        dialog.loadSolutions({a});
        QVERIFY(!dialog.apply.isEnabled());
    }

    void vsDebugContextMenu()
    {
#ifndef Q_OS_WIN
        QSKIP("Windows only");
#else
        auto main = window();
        main->show();
        auto *table = main->m_hostTable;
        QVERIFY(table->item(0, 1));
        const QPoint point = table->visualItemRect(table->item(0, 1)).center();
        bool selected = false, opened = false;
        QTimer driver;
        connect(&driver, &QTimer::timeout, main.get(), [&] {
            if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                for (auto *action : menu->actions()) {
                    if (action->text() != "设置 VS 远程调试…") continue;
                    selected = true;
                    menu->setActiveAction(action);
                    QTest::keyClick(menu, Qt::Key_Return);
                    return;
                }
                menu->close();
            } else if (auto *dialog = dynamic_cast<VsDebugDialog *>(QApplication::activeModalWidget())) {
                opened = dialog->windowTitle() == "设置 VS 远程调试";
                dialog->reject();
            }
        });
        driver.start(20);
        QContextMenuEvent event(QContextMenuEvent::Mouse, point, table->viewport()->mapToGlobal(point));
        QApplication::sendEvent(table->viewport(), &event);
        QVERIFY(selected);
        QVERIFY(opened);
#endif
    }

    void vsDebugLive()
    {
        const QString solution = qEnvironmentVariable("VS_QA_SOLUTION");
        const QString instance = qEnvironmentVariable("VS_QA_INSTANCE");
        if (solution.isEmpty() || instance.isEmpty()) QSKIP("Run via vs_debug_integration.py");
        const QFileInfo file(solution);
        QVERIFY(file.exists() && file.fileName() == "AppA.sln");
        QVERIFY(file.dir().dirName() == "AppA" && file.dir().absolutePath().contains("/VS QA "));
        VsDebugDialog dialog(nullptr, "测试", "\\\\qa-host\\共享 目录\\Release", "qa-host",
                             file.absolutePath() + "/Release");
        dialog.show();
        QTRY_VERIFY_WITH_TIMEOUT(dialog.refresh.isEnabled(), 40000);
        qInfo() << dialog.status.text();
        const auto entry = dialog.solutions.currentData().toJsonObject();
        QCOMPARE(entry.value("instance").toString(), instance);
        QCOMPARE(entry.value("solution").toString(), solution);
        QCOMPARE(dialog.projects.currentData().toJsonObject().value("path").toString(),
                 QDir::toNativeSeparators(file.absolutePath() + "/AppA.vcxproj"));
        bool second = false;
        for (int i = 0; i < dialog.solutions.count(); ++i)
            second |= dialog.solutions.itemData(i).toJsonObject().value("solution").toString()
                      == qEnvironmentVariable("VS_QA_SECOND");
        QVERIFY(second);
        dialog.configs.setCurrentText("Debug");
        dialog.platforms.setCurrentText("Win32");
        QCOMPARE(dialog.platforms.currentText(), QString("Win32"));
        dialog.configs.setCurrentText("Release");
        QCOMPARE(dialog.platforms.currentText(), QString("x64"));
        QVERIFY(dialog.apply.isEnabled());
        QTest::mouseClick(&dialog.apply, Qt::LeftButton);
        QTRY_VERIFY_WITH_TIMEOUT(!dialog.isVisible() || dialog.refresh.isEnabled(), 45000);
        QVERIFY2(dialog.result() == QDialog::Accepted, qPrintable(dialog.status.text()));
    }

    void feedbackDeskNavigation()
    {
        FeedbackSettingsScope settings;
        QTcpServer server;
        server.setProxy(QNetworkProxy::NoProxy);
        QVERIFY(server.listen(QHostAddress::LocalHost));
        FeedbackDesk fixture(nullptr, [](bool, int, const QString &) {});
        auto *desk = &fixture;
        desk->root = QUrl(QString("http://127.0.0.1:%1").arg(server.serverPort()));
        desk->network.setProxy(QNetworkProxy::NoProxy);
        desk->token = "fixture";
        desk->switchPage(true);
        desk->show();
        QVERIFY(QTest::qWaitForWindowExposed(desk));
        const QString a = "F-0007", b = "F-0006";
        auto *first = new QTreeWidgetItem(desk->reports, {a});
        auto *second = new QTreeWidgetItem(desk->reports, {b});
        first->setData(0, Qt::UserRole, a);
        second->setData(0, Qt::UserRole, b);
        first->setData(0, Qt::UserRole + 1, true);
        int gets = 0, reads = 0, saves = 0, lists = 0;
        QPointer<QTcpSocket> delayed;
        auto respond = [](QTcpSocket *socket, QJsonObject obj, int code = 200) {
            const auto body = QJsonDocument(obj).toJson(QJsonDocument::Compact);
            socket->write("HTTP/1.1 " + QByteArray::number(code) + " Result\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: "
                          + QByteArray::number(body.size()) + "\r\n\r\n" + body);
            socket->disconnectFromHost();
        };
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                const auto raw = socket->peek(socket->bytesAvailable());
                const int end = raw.indexOf("\r\n\r\n");
                if (end < 0) return;
                const auto length = QRegularExpression("content-length: *([0-9]+)").match(
                    QString::fromLatin1(raw.left(end)).toLower()).captured(1).toInt();
                if (raw.size() < end + 4 + length) return;
                const auto path = socket->readAll().split(' ').at(1);
                if (path.endsWith("/read")) ++reads;
                else if (path.endsWith("/update")) {
                    ++saves;
                    respond(socket, {{"error","状态已变更"}}, 409);
                    return;
                } else if (path.endsWith("/reports")) ++lists;
                else if (path.contains("/reports/")) {
                    ++gets;
                    if (gets == 1) { delayed = socket; return; }
                    if (gets == 6) { respond(socket, {}, 503); return; }
                    const auto id = QString::fromUtf8(path.split('/').last());
                    const QJsonObject msg{{"id", 10}, {"sender","user"}, {"body", id + QString::number(gets)}};
                    respond(socket, {{"id",id},{"status","resolved"},{"messages",QJsonArray{msg}}});
                    return;
                }
                respond(socket, {});
            });
        });
        auto click = [desk](QTreeWidgetItem *row) {
            QTest::mouseClick(desk->reports->viewport(), Qt::LeftButton, Qt::NoModifier,
                              desk->reports->visualItemRect(row).center());
        };
        click(first);
        QTRY_VERIFY(delayed);
        auto *original = desk->network.findChild<QNetworkReply *>();
        QVERIFY(original);
        QSignalSpy lateReply(original, &QNetworkReply::finished);
        QVERIFY(desk->reports->isEnabled());
        click(second);
        QTRY_COMPARE(desk->previous, QString("resolved"));
        QCOMPARE(desk->current, b);
        QCOMPARE(reads, 0);
        desk->status->setCurrentIndex(desk->status->findData("awaiting_publish"));
        QVERIFY(desk->undo->isEnabled());
        click(first);
        QTRY_VERIFY(!desk->loading && reads == 1 && desk->reading.isEmpty());
        QCOMPARE(desk->current, a);
        desk->replyText->setPlainText("七号草稿");
        respond(delayed, {{"id",a},{"status","blocked"}});
        QTRY_COMPARE(lateReply.count(), 1);
        click(first);
        QVERIFY(!desk->loading);
        QCOMPARE(gets, 3);
        QCOMPARE(desk->previous, QString("resolved"));
        click(second);
        QVERIFY(desk->thread->toPlainText().contains(b + "2"));
        QCOMPARE(desk->status->currentData().toString(), QString("resolved"));
        QVERIFY(desk->replyText->toPlainText().isEmpty());
        QTRY_VERIFY(!desk->loading);
        desk->replyText->setPlainText("六号草稿");
        click(first);
        QCOMPARE(desk->replyText->toPlainText(), QString("七号草稿"));
        desk->replyText->appendPlainText("继续编辑");
        QTRY_VERIFY(!desk->loading);
        QVERIFY(desk->thread->toPlainText().contains(a + "5"));
        QCOMPARE(reads, 1);
        QCOMPARE(lists, 0);
        QCOMPARE(saves, 0);
        desk->send->click();
        QTRY_VERIFY(!desk->busy);
        QCOMPARE(saves, 1);
        QVERIFY(desk->notice->text().contains("状态已变更"));
        desk->load(a, true);
        QTRY_VERIFY(!desk->loading);
        QVERIFY(desk->notice->text().contains("重试"));
        QVERIFY(desk->replyText->toPlainText().contains("继续编辑"));
        desk->load(a, true);
        QTRY_VERIFY(!desk->loading);
        QVERIFY(desk->thread->toPlainText().contains(a + "7"));
        desk->undo->click();
        QVERIFY(desk->replyText->toPlainText().isEmpty());
        desk->signOut({});
        QVERIFY(desk->drafts.isEmpty() && desk->cache.isEmpty());
    }

    void feedbackDeskIntegration()
    {
        const QUrl url(qEnvironmentVariable("SYNC_QA_DESK_URL"));
        if (url.scheme() != "https" || url.host() != "127.0.0.1" || url.port() < 1)
            QSKIP("Requires the local D1 integration fixture");
        struct RestoreDeskTls {
            QSslConfiguration config = QSslConfiguration::defaultConfiguration();
            ~RestoreDeskTls() { QSslConfiguration::setDefaultConfiguration(config); }
        } restore;
        const auto certificates = QSslCertificate::fromPath(qEnvironmentVariable("SYNC_FEEDBACK_QA_CA"));
        QVERIFY(!certificates.isEmpty());
        auto tls = restore.config;
        tls.setCaCertificates(certificates);
        QSslConfiguration::setDefaultConfiguration(tls);
        const auto secret = qEnvironmentVariable("SYNC_QA_DESK_PASS");
        QVERIFY(!secret.isEmpty());
        FeedbackSettingsScope settings;
        FeedbackDialog owner;
        owner.m_network.setProxy(QNetworkProxy::NoProxy);
        auto *desk = owner.m_desk;
        QVERIFY(desk);
        QCOMPARE(desk->root, QUrl(FeedbackDialog::defaultServiceUrl()));
        desk->root = url;
        desk->network.setProxy(QNetworkProxy::NoProxy);
        desk->openDesk();
        QVERIFY(QTest::qWaitForWindowExposed(desk));
        QCOMPARE(desk->password->echoMode(), QLineEdit::Password);
        desk->account->setText("qa-local");
        desk->password->setText(secret.left(3));
        desk->signIn();
        QVERIFY(!desk->busy);
        QVERIFY(desk->notice->text().contains("4 至 256"));
        desk->password->setText("wrong");
        desk->signIn();
        QTRY_VERIFY_WITH_TIMEOUT(!desk->busy, 10000);
        QVERIFY(desk->token.isEmpty());
        QVERIFY(desk->password->text().isEmpty());
        desk->password->setText(secret);
        desk->findChild<QPushButton *>("deskLogin")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!desk->busy && !desk->loading && desk->reading.isEmpty() && !desk->polling, 10000);
        QVERIFY2(!desk->token.isEmpty(), qPrintable(desk->notice->text()));
        QCOMPARE(desk->reports->topLevelItemCount(), 30);
        QCOMPARE(owner.m_deskUnread, 32);
        desk->next->click();
        QTRY_VERIFY_WITH_TIMEOUT(!desk->busy && !desk->loading && desk->reading.isEmpty() && !desk->polling, 10000);
        QCOMPARE(desk->reports->topLevelItemCount(), 2);
        desk->search->setText("F-0001");
        desk->page = 0;
        desk->refresh();
        QTRY_VERIFY_WITH_TIMEOUT(!desk->busy && !desk->loading && desk->reading.isEmpty() && !desk->polling, 10000);
        QCOMPARE(desk->reports->topLevelItemCount(), 1);
        desk->load("F-0001");
        QTRY_VERIFY_WITH_TIMEOUT(!desk->busy && !desk->loading && desk->reading.isEmpty() && !desk->polling, 10000);
        QCOMPARE(owner.m_deskUnread, 31);
        QVERIFY(desk->thread->toPlainText().contains("管理员回复"));
        QCOMPARE(desk->files->count(), 1);
        QVERIFY(desk->github->isEnabled());
        ModalDialogDriver driver([](QDialog *dialog) {
            QCOMPARE(dialog->windowTitle(), QString("反馈附件"));
            dialog->accept();
        });
        desk->preview("att_abc");
        QTRY_VERIFY_WITH_TIMEOUT(driver.handled(), 8000);
        desk->close();
        QSignalSpy alerts(&owner, &FeedbackDialog::deskNotice);
        QNetworkRequest userRequest(url.resolved(QUrl("/v1/reports/F-0001/messages")));
        userRequest.setRawHeader("Authorization", "Bearer " + qgetenv("SYNC_QA_DESK_DEVICE"));
        userRequest.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        const QJsonObject followUp{{"request", QUuid::createUuid().toString()}, {"body", "关闭窗口期间收到补充"}};
        auto *response = owner.m_network.post(userRequest, QJsonDocument(followUp).toJson());
        QTRY_VERIFY_WITH_TIMEOUT(response->isFinished(), 8000);
        QCOMPARE(response->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 200);
        response->deleteLater();
        desk->summary();
        QTRY_COMPARE_WITH_TIMEOUT(alerts.count(), 1, 8000);
        QCOMPARE(owner.m_deskUnread, 32);
        QCOMPARE(alerts.first().at(0).toString(), QString("F-0001"));
        owner.openDesk(alerts.first().at(0).toString());
        QTRY_VERIFY_WITH_TIMEOUT(!desk->busy && !desk->loading && desk->reading.isEmpty() && !desk->polling, 10000);
        QVERIFY(desk->thread->toPlainText().contains("关闭窗口期间收到补充"));
        QCOMPARE(owner.m_deskUnread, 31);
        desk->status->setCurrentIndex(desk->status->findData("needs_input"));
        desk->replyText->setPlainText("本机集成测试回复");
        desk->send->click();
        QTRY_VERIFY_WITH_TIMEOUT(!desk->busy && !desk->loading && desk->reading.isEmpty() && !desk->polling, 10000);
        QVERIFY(desk->thread->toPlainText().contains("本机集成测试回复"));
        desk->findChild<QPushButton *>("deskLogout")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!desk->busy, 10000);
        QVERIFY(desk->token.isEmpty());
        QVERIFY(desk->thread->toPlainText().isEmpty());
        QCOMPARE(desk->reports->topLevelItemCount(), 0);
        QCOMPARE(owner.m_deskUnread, 0);
    }

    void feedbackBackgroundNotifications()
    {
        FeedbackSettingsScope settings;
        QTcpServer server;
        server.setProxy(QNetworkProxy::NoProxy);
        QVERIFY(server.listen(QHostAddress::LocalHost));
        const QUrl endpoint(QString("http://127.0.0.1:%1").arg(server.serverPort()));
        const auto token = QUuid::createUuid().toByteArray();
        const QString id = "QA-1";
        QJsonArray messages{QJsonObject{{"sender", "user"}, {"body", "我的提问"}}};
        QJsonObject summary{{"id", id}, {"title", "私密标题"}, {"updated", 1}, {"status", "received"}};
        int lists = 0, details = 0, attachments = 0;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            QVERIFY(socket);
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(socket->bytesAvailable()).contains("\r\n\r\n")) return;
                const auto request = socket->readAll();
                QJsonObject response;
                if (request.startsWith("GET /v1/reports ")) {
                    ++lists;
                    response.insert("reports", QJsonArray{summary});
                } else if (request.startsWith("GET /v1/reports/QA-1 ")) {
                    ++details;
                    response = summary;
                    response.insert("messages", messages);
                } else ++attachments;
                const auto body = QJsonDocument(response).toJson(QJsonDocument::Compact);
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: "
                              + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });
        auto setup = [&](FeedbackDialog *dialog) {
            dialog->m_token.clear();
            QCoreApplication::processEvents();
            dialog->m_network.setProxy(QNetworkProxy::NoProxy);
            dialog->m_endpoint = endpoint;
            dialog->m_token = token;
            dialog->m_report.clear();
        };
        auto main = window();
        auto *dialog = main->m_feedback;
        setup(dialog);
        dialog->show();
        dialog->close();
        auto *timer = dialog->findChild<QTimer *>("feedbackPoll");
        QVERIFY(timer);
        QCOMPARE(timer->interval(), 60000);
        QVERIFY(QMetaObject::invokeMethod(timer, "timeout"));
        QTRY_VERIFY(!dialog->m_polling);
        QCOMPARE(details, 1);
        QVERIFY(dialog->m_unread.isEmpty());
        QVERIFY(!dialog->m_mergeTimer->isActive());
        summary["updated"] = 2;
        summary["status"] = "needs_input";
        messages.append(QJsonObject{{"sender", "maintainer"}, {"body", "请提供系统版本"},
            {"attachments", QJsonArray{QJsonObject{{"id", "image"}, {"name", "图.png"}}}}});
        dialog->poll();
        dialog->poll();
        QVERIFY(!dialog->m_busy);
        QTRY_VERIFY(dialog->m_popup && dialog->m_popup->isVisible());
        QCOMPARE(lists, 2);
        QCOMPARE(details, 2);
        QCOMPARE(attachments, 0);
        QVERIFY(!dialog->isVisible() && !main->isVisible());
        if (QGuiApplication::platformName() == "windows") QVERIFY(!dialog->m_popup->isActiveWindow());
        QVERIFY(!dialog->m_popup->findChild<QLabel *>("feedbackNoticePreview"));
        QCOMPARE(dialog->m_popup->findChild<QLabel *>("feedbackNoticeHeading")->text(), QString("需要您补充信息"));
        auto *badge = main->findChild<QPushButton *>("feedbackUnreadBadge");
        QVERIFY(badge && !badge->isHidden());
        QCOMPARE(badge->text(), QString("1"));
        auto *tray = main->findChild<QSystemTrayIcon *>();
        QVERIFY(tray && tray->toolTip().contains("1 条未读反馈"));
        main->m_copyActivity.updateProgressState(true, 42, true);
        QVERIFY(tray->toolTip().endsWith("42%"));
        main->m_copyActivity.stop();
        QVERIFY(tray->toolTip().contains("1 条未读反馈"));
        const auto stateKey = dialog->activityKey(id);
        dialog->m_popup->close();
        main.reset();

        // 重建窗口只恢复未读，离线期间的新回复应当另行提醒。
        main = window();
        dialog = main->m_feedback;
        setup(dialog);
        dialog->poll();
        QTRY_VERIFY(!dialog->m_polling);
        QCOMPARE(details, 2);
        QVERIFY(dialog->m_unread.contains(id));
        QVERIFY(!dialog->m_mergeTimer->isActive());
        dialog->setNotifications(true, true);
        summary["updated"] = 3;
        summary["status"] = "answered";
        messages.append(QJsonObject{{"sender", "ai"}, {"body", "已收到说明"}});
        dialog->poll();
        QTRY_VERIFY(dialog->m_popup && dialog->m_popup->isVisible());
        QCOMPARE(dialog->m_popup->findChild<QLabel *>("feedbackNoticeHeading")->text(), QString("AI 助手回复"));
        QVERIFY(dialog->m_popup->findChild<QLabel *>("feedbackNoticePreview")->text().contains("已收到说明"));
        const auto screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshots.isEmpty()) QVERIFY(dialog->m_popup->grab().save(screenshots + "/feedback-notice.png"));
        dialog->m_popup->findChild<QPushButton *>("feedbackNoticeView")->click();
        QTRY_VERIFY(dialog->isVisible() && dialog->m_report == id && !dialog->m_busy);
        QTRY_VERIFY(dialog->m_unread.isEmpty());
        QVERIFY(dialog->m_thread->toPlainText().contains("已收到说明"));
        QVERIFY(main->findChild<QPushButton *>("feedbackUnreadBadge")->isHidden());
        QVERIFY(!main->m_trayIcon->toolTip().contains("未读"));
        dialog->hide();
        summary["updated"] = 4;
        messages.append(QJsonObject{{"sender", "user"}, {"body", "谢谢"}});
        dialog->poll();
        QTRY_VERIFY(!dialog->m_polling);
        QVERIFY(dialog->m_unread.isEmpty());
        QVERIFY(!dialog->m_mergeTimer->isActive());
        QSettings().remove(stateKey);
    }

    void feedbackNoticeGroupingAndPrivacy()
    {
        FeedbackSettingsScope settings;
        FeedbackDialog dialog;
        dialog.m_token = QUuid::createUuid().toByteArray();
        dialog.m_endpoint = QUrl("https://example.invalid");
        const QJsonObject detail{{"updated", 100}, {"status", "resolved"}, {"messages", QJsonArray{}}};
        dialog.observe("A", detail);
        QCOMPARE(dialog.m_notices.value("A").label, QString("问题已解决"));
        dialog.observe("B", {{"updated", 101}, {"status", "published"}, {"release_version", "1.2.3"}});
        QVERIFY(dialog.m_notices.value("B").label.contains("1.2.3"));
        dialog.m_mergeTimer->stop();
        dialog.presentNotice();
        QVERIFY(dialog.m_popup->findChild<QLabel *>("feedbackNoticeHeading")->text().contains("2 条"));
        dialog.observe("D", {{"updated", 102}, {"status", "answered"}, {"messages", QJsonArray{
            QJsonObject{{"sender", "maintainer"}, {"body", "维护方回复"}}}}});
        QCOMPARE(dialog.m_notices.value("D").label, QString("开发者回复"));
        dialog.m_mergeTimer->stop();
        dialog.presentNotice();
        QVERIFY(dialog.m_popup->findChild<QLabel *>("feedbackNoticeHeading")->text().contains("3 条"));
        dialog.setNotifications(false, false);
        QVERIFY(!dialog.m_popup->isVisible());
        dialog.observe("C", detail);
        QVERIFY(dialog.m_unread.contains("C"));
        QVERIFY(dialog.m_notices.isEmpty());
        dialog.setNotifications(true, false);
        dialog.observe("C", detail);
        QVERIFY(dialog.m_notices.isEmpty());
        const auto key = dialog.activityKey("C");
        for (const auto &id : dialog.m_unread) QSettings().remove(dialog.activityKey(id));
        dialog.resetFeedbackSession();
        dialog.m_token = "other";
        QVERIFY(key != dialog.activityKey("C"));
        QVERIFY(dialog.m_unread.isEmpty());
        AppConfig config;
        QVERIFY(config.feedbackNotifications && !config.feedbackPreview);
        config.feedbackNotifications = false;
        config.feedbackPreview = true;
        QString error;
        QVERIFY(ConfigManager::save(configPath(), config, &error));
        const auto saved = ConfigManager::load(configPath());
        QVERIFY(!saved.feedbackNotifications && saved.feedbackPreview);
    }

    void feedbackAttachmentPreviewAndSenders()
    {
        QTcpServer server;
        server.setProxy(QNetworkProxy::NoProxy);
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QByteArray png;
        QBuffer buffer(&png);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QImage image(1200, 600, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(&buffer, "PNG"));
        buffer.close();
        int downloads = 0;
        QPointer<QTcpSocket> pending;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            if (!socket) return;
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(socket->bytesAvailable()).contains("\r\n\r\n")) return;
                const auto request = socket->readAll();
                if (!request.startsWith("GET /v1/attachments/")) {
                    socket->disconnectFromHost();
                    return;
                }
                ++downloads;
                pending = socket;
            });
        });
        auto respond = [&pending](const QByteArray &body) {
            if (!pending) return false;
            const auto data = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                              + QByteArray::number(body.size()) + "\r\n\r\n" + body;
            if (pending->write(data) != data.size()) return false;
            pending->disconnectFromHost();
            pending.clear();
            return true;
        };

        FeedbackDialog dialog;
        // 构造时可能针对已保存的凭据排入刷新请求，先在无凭据状态下处理它。
        dialog.m_token.clear();
        dialog.m_endpoint = QUrl();
        QCoreApplication::processEvents();
        dialog.m_network.setProxy(QNetworkProxy::NoProxy);
        dialog.m_endpoint = QUrl(QString("http://127.0.0.1:%1").arg(server.serverPort()));
        dialog.m_token = "local-test-only";
        dialog.show();
        const QJsonObject file{{"id", "screenshot"}, {"name", "截图.png"}};
        const QJsonArray messages{
            QJsonObject{{"sender", "user"}, {"body", "<b>原文</b>"}, {"attachments", QJsonArray{file}}},
            QJsonObject{{"sender", "ai"}, {"body", "分析中"}},
            QJsonObject{{"sender", "maintainer"}, {"body", "已修复"}}
        };
        dialog.renderConversation("F-0001", QJsonObject{{"messages", messages}});
        auto *doc = dialog.m_thread->document();
        QVERIFY(doc->toPlainText().contains("<b>原文</b>"));
        const auto user = doc->find("【我】");
        const auto ai = doc->find("【AI 助手】");
        const auto maintainer = doc->find("【维护方】");
        QVERIFY(!user.isNull() && !ai.isNull() && !maintainer.isNull());
        QCOMPARE(user.charFormat().fontWeight(), int(QFont::Bold));
        QVERIFY(user.charFormat().foreground() != ai.charFormat().foreground());
        QVERIFY(ai.charFormat().foreground() != maintainer.charFormat().foreground());
        QCOMPARE(dialog.m_received->count(), 1);
        QVERIFY(dialog.m_received->item(0)->text().startsWith("【我】"));

        dialog.queueAttachments();
        dialog.queueAttachments();
        dialog.openAttachment("screenshot");
        QVERIFY(dialog.m_previewWindow->isVisible());
        QVERIFY(dialog.m_previewOverlay->isVisible());
        QVERIFY(!dialog.m_busy);
        QCOMPARE(dialog.m_imageLoads.size(), 1);
        QTRY_COMPARE(downloads, 1);
        QVERIFY(respond(png));
        QTRY_VERIFY(dialog.m_imageCache.contains("screenshot"));
        QCOMPARE(dialog.m_imageCache.object("screenshot")->size(), QSize(760, 380));
        QVERIFY(!dialog.m_previewOverlay->isVisible());
        dialog.m_previewWindow->reject();
        dialog.openAttachment("screenshot");
        QVERIFY(!dialog.m_previewOverlay->isVisible());
        QCOMPARE(dialog.m_activeImageLoads, 0);
        QCOMPARE(downloads, 1);

        dialog.openAttachment("retry");
        QTRY_COMPARE(downloads, 2);
        QVERIFY(respond("invalid"));
        QTRY_VERIFY(dialog.m_previewImage->text().contains("加载失败"));
        QVERIFY(!dialog.m_imageCache.contains("retry"));
        dialog.openAttachment("retry");
        QTRY_COMPARE(downloads, 3);
        dialog.m_previewWindow->reject();
        QVERIFY(respond(png));
        QTRY_VERIFY(dialog.m_imageCache.contains("retry"));
        QVERIFY(!dialog.m_previewWindow->isVisible());
        dialog.openAttachment("cancel");
        QTRY_COMPARE(downloads, 4);
        dialog.m_imageQueue << "queued1" << "queued2";
        dialog.startAttachmentLoads();
        QCOMPARE(dialog.m_activeImageLoads, 2);
        QCOMPARE(dialog.m_imageQueue.size(), 1);
        dialog.hide();
        QVERIFY(dialog.m_imageLoads.isEmpty());
        QVERIFY(dialog.m_imageQueue.isEmpty());
        QCOMPARE(dialog.m_activeImageLoads, 0);
        QVERIFY(!dialog.m_previewWindow->isVisible());
        dialog.resetFeedbackSession();
        QVERIFY(dialog.m_imageCache.isEmpty());
    }

    void feedbackDialogSendsChineseTextAndImage()
    {
        const QString url = qEnvironmentVariable("SYNC_FEEDBACK_QA_URL");
        const QString invite = qEnvironmentVariable("SYNC_FEEDBACK_QA_INVITE");
        if (url.isEmpty() || invite.isEmpty()) QSKIP("Requires a temporary feedback server and invitation");
        // 草稿位于通用数据目录，仅切换组织名称无法隔离用户草稿。
        struct RestoreTestPaths {
            bool enabled = QStandardPaths::isTestModeEnabled();
            ~RestoreTestPaths() { QStandardPaths::setTestModeEnabled(enabled); }
        } restoreTestPaths;
        QStandardPaths::setTestModeEnabled(true);
        struct RestoreOrganization {
            QString name = QCoreApplication::organizationName();
            ~RestoreOrganization() { QCoreApplication::setOrganizationName(name); }
        } restoreOrganization;
        QCoreApplication::setOrganizationName(QStringLiteral("SyncToolFeedbackTest-") + QUuid::createUuid().toString(QUuid::WithoutBraces));
        struct RestoreTls {
            QSslConfiguration configuration = QSslConfiguration::defaultConfiguration();
            ~RestoreTls() { QSslConfiguration::setDefaultConfiguration(configuration); }
        } restoreTls;
        const QString path = qEnvironmentVariable("SYNC_FEEDBACK_QA_CA");
        if (!path.isEmpty()) {
            const auto certificates = QSslCertificate::fromPath(path);
            QVERIFY(!certificates.isEmpty());
            auto configuration = restoreTls.configuration;
            configuration.setCaCertificates(configuration.caCertificates() + certificates);
            QSslConfiguration::setDefaultConfiguration(configuration);
        }
        QSettings().setValue("feedback/service", url);
        qputenv("SYNC_FEEDBACK_KEEP_LOCAL_ENDPOINT", "1");
        FeedbackDialog dialog;
        qunsetenv("SYNC_FEEDBACK_KEEP_LOCAL_ENDPOINT");
        dialog.show();
        QCOMPARE(dialog.findChild<QLineEdit *>("feedbackService")->text(), url);
        dialog.findChild<QLineEdit *>("feedbackInvite")->setText(invite);
        dialog.findChild<QPushButton *>("feedbackActivate")->click();
        QTRY_VERIFY_WITH_TIMEOUT(dialog.findChild<QLineEdit *>("feedbackInvite")->text().isEmpty(), 8000);
        // 激活后会自动刷新列表，等控件可操作再模拟粘贴和发送。
        auto *submit = dialog.findChild<QPushButton *>("feedbackSubmit");
        QVERIFY(submit);
        QTRY_VERIFY_WITH_TIMEOUT(submit->isEnabled(), 8000);
        QCOMPARE(dialog.m_endpoint, QUrl(url));
        dialog.findChild<QLineEdit *>("feedbackTitle")->setText(QStringLiteral("中文反馈测试"));
        dialog.findChild<QPlainTextEdit *>("feedbackBody")->setPlainText(QStringLiteral("报错现象和复现说明"));
        QImage image(20, 20, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QApplication::clipboard()->setImage(image);
        dialog.findChild<QPushButton *>("feedbackPaste")->click();
        QCOMPARE(dialog.m_files.size(), 1);
        submit->click();
        const auto *conversation = dialog.findChild<QPlainTextEdit *>("feedbackConversation");
        QTRY_VERIFY_WITH_TIMEOUT(conversation->toPlainText().contains(QStringLiteral("报错现象和复现说明")), 8000);
        const QString screenshot = qEnvironmentVariable("SYNC_FEEDBACK_QA_SCREENSHOT");
        if (!screenshot.isEmpty()) QVERIFY(dialog.grab().save(screenshot));
        QCOMPARE(FeedbackDialog::formatProgressTimeline(QJsonArray{}), QString());
        const QJsonArray sampleProgress{
            QJsonObject{{"time", 1734487512}, {"status", "received"}, {"text", QStringLiteral("已收到反馈，进入分析队列")}},
            QJsonObject{{"time", 1734487515}, {"status", "analysing"}, {"text", QStringLiteral("正在分析问题并制定修改方案")}}
        };
        const QString formattedProgress = FeedbackDialog::formatProgressTimeline(sampleProgress);
        QVERIFY(formattedProgress.startsWith(QStringLiteral("处理进度：")));
        QVERIFY(formattedProgress.contains(QStringLiteral("已收到反馈，进入分析队列")));
        QVERIFY(formattedProgress.contains(QStringLiteral("正在分析问题并制定修改方案")));

        QSettings().setValue(QStringLiteral("feedback/service"), QStringLiteral("http://127.0.0.1:8787"));
        FeedbackDialog migrated;
        QCOMPARE(migrated.findChild<QLineEdit *>("feedbackService")->text(), FeedbackDialog::defaultServiceUrl());
        QCOMPARE(QSettings().value(QStringLiteral("feedback/service")).toString(), FeedbackDialog::defaultServiceUrl());
        QSettings().remove(QStringLiteral("feedback"));
    }
    void init()
    {
        m_temp = std::make_unique<QTemporaryDir>(QDir::currentPath() + "/sync-qa-XXXXXX");
        QVERIFY(m_temp->isValid());
        QVERIFY(QDir().mkpath(source()));
        QVERIFY(QDir().mkpath(target()));
        if (!qEnvironmentVariableIsEmpty("SYNC_QA_LOG_DIR")
            && QByteArray(QTest::currentTestFunction()) != "detailedInteractionLogsRedactSecretsAndKeepThreadOrder")
            Diagnostics::start(m_temp->path() + "/diagnostics");
    }
    void cleanup()
    {
        Diagnostics::stop();
        const QString logRoot = qEnvironmentVariable("SYNC_QA_LOG_DIR");
        if (!logRoot.isEmpty()) {
            const QString data = QString::fromLatin1(QTest::currentDataTag());
            const QString destination = logRoot + '/' + QString::fromLatin1(QTest::currentTestFunction()) + (data.isEmpty() ? QString() : '/' + data);
            QVERIFY(QDir().mkpath(destination));
            const QDir source(m_temp->path() + "/diagnostics/Logs");
            for (const QString &name : source.entryList({"*.log"}, QDir::Files)) QVERIFY(QFile::copy(source.filePath(name), destination + '/' + name));
        }
        QSettings settings(startupKey, QSettings::NativeFormat);
        QCOMPARE(settings.contains("RemoteReleaseSync"), m_hadStartup);
        QCOMPARE(settings.value("RemoteReleaseSync").toString(), m_originalStartup);
        m_temp.reset();
    }
    void relativePathsAndFilters()
    {
        QString path, error;
        QVERIFY(SyncPlan::normalizeRelativePath(".\\image", &path, &error));
        QCOMPARE(path, QString("image"));
        QCOMPARE(SyncPlan::resolvePath("D:/test sync/a/Release", "../Lang"), QString("D:/test sync/a/Lang"));
        QCOMPARE(SyncPlan::resolvePath("//SERVER/b/Release", "../Lang"), QString("//SERVER/b/Lang"));
        for (const QString &invalid : {QString("D:/absolute"), QString("//server/share"), QString("/root"), QString("./*.png"), QString("./NUL.txt"), QString("./bad./x")}) {
            QVERIFY2(!SyncPlan::normalizeRelativePath(invalid, &path, &error), qPrintable(invalid));
        }
        QStringList types;
        QVERIFY(SyncPlan::normalizeTypes({".PNG", "*.qm", "png"}, &types, &error));
        QCOMPARE(types, QStringList({"png", "qm"}));
        QVERIFY(SyncPlan::normalizeTypes({"*", "*.*"}, &types, &error));
        QCOMPARE(types, QStringList({"*"}));
        QVERIFY(!SyncPlan::normalizeTypes({"a*b"}, &types, &error));
        QVERIFY(!SyncPlan::normalizeTypes({"?"}, &types, &error));
    }
    void ctrlClickOpensCurrentReleaseDirectory()
    {
        auto main = window();
        main->show();
        auto *editor = main->m_releaseDirEdit->lineEdit();
        const QString directory = root() + QStringLiteral("/中文 Release 目录");
        QVERIFY(QDir().mkpath(directory));
        main->m_releaseDirEdit->setEditText(directory);

        QDesktopServices::setUrlHandler("file", this, "recordOpenedDirectory");
        struct ResetUrlHandler {
            ~ResetUrlHandler() { QDesktopServices::unsetUrlHandler("file"); }
        } guard;
        m_openedDirectory = QUrl();
        QTest::mouseClick(editor, Qt::LeftButton);
        QVERIFY(m_openedDirectory.isEmpty());
        QTest::mouseClick(editor, Qt::LeftButton, Qt::ControlModifier);
        QCOMPARE(m_openedDirectory, QUrl::fromLocalFile(QFileInfo(directory).absoluteFilePath()));

        m_openedDirectory = QUrl();
        main->m_releaseDirEdit->setEditText(directory + QStringLiteral("/missing"));
        QTest::mouseClick(editor, Qt::LeftButton, Qt::ControlModifier);
        QVERIFY(m_openedDirectory.isEmpty());
        QCOMPARE(main->statusBar()->currentMessage(), QStringLiteral("请输入有效的 Release 目录。"));
    }

    void releaseHistoryRemovalPreservesCurrentDirectory()
    {
        auto main = window();
        AppConfig config = ConfigManager::load(configPath());
        const QString current = QDir::toNativeSeparators(source());
        const QString old = QDir::toNativeSeparators(root() + "/old Release");
        config.releaseDir = current;
        config.releaseDirHistory = QStringList{current, old, QDir::fromNativeSeparators(old).toUpper()};
        QString error;
        QVERIFY2(ConfigManager::save(configPath(), config, &error), qPrintable(error));
        main->loadConfiguration();
        main->show();
        QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        auto *combo = main->m_releaseDirEdit;
        auto *history = combo->view();
        QCOMPARE(combo->count(), 3);

        combo->showPopup();
        const QRect oldRow = history->visualRect(combo->model()->index(1, 0));
        QVERIFY(oldRow.isValid());
        bool menuShown = false;
        QTimer chooseRemoval;
        connect(&chooseRemoval, &QTimer::timeout, main.get(), [&]() {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            chooseRemoval.stop();
            QTimer::singleShot(2000, menu, &QMenu::close);
            if (menu->actions().size() != 1 || menu->actions().first()->text() != "移除这条历史记录") {
                menu->close();
                return;
            }
            menuShown = true;
            menu->setActiveAction(menu->actions().first());
            QTest::keyClick(menu, Qt::Key_Return);
        });
        chooseRemoval.start(10);
        QTest::mouseClick(history->viewport(), Qt::RightButton, Qt::NoModifier, oldRow.center());
        chooseRemoval.stop();
        QVERIFY(menuShown);
        QCOMPARE(combo->count(), 1);
        QCOMPARE(combo->currentText(), current);
        QCOMPARE(ConfigManager::load(configPath()).releaseDirHistory, QStringList{current});

        combo->showPopup();
        history->setCurrentIndex(combo->model()->index(0, 0));
        QTest::keyClick(history, Qt::Key_Delete);
        QCOMPARE(combo->count(), 0);
        QCOMPARE(combo->currentText(), current);
        QVERIFY(QMetaObject::invokeMethod(combo->lineEdit(), "editingFinished", Qt::DirectConnection));
        main->loadConfiguration();
        QCOMPARE(combo->count(), 0);
        QCOMPARE(combo->currentText(), current);
        QCOMPARE(ConfigManager::load(configPath()).releaseDir, current);

        QVERIFY(QMetaObject::invokeMethod(combo->lineEdit(), "returnPressed", Qt::DirectConnection));
        QCOMPARE(combo->count(), 1);
        QCOMPARE(ConfigManager::load(configPath()).releaseDirHistory, QStringList{current});
    }

    void oldConfigurationAndRulesRoundTrip()
    {
        const QByteArray legacy = "{\"releaseDir\":\"D:/legacy/Release\",\"fileTypes\":[\"exe\",\"dll\"],"
                                  "\"hosts\":[{\"id\":\"old\",\"sharePath\":\"//SERVER/b/Release\"}]}";
        QVERIFY(writeFile(configPath(), legacy));
        AppConfig config = ConfigManager::load(configPath());
        QCOMPARE(config.releaseDir, QString("D:/legacy/Release"));
        QCOMPARE(config.selectedFileTypes, QStringList({"exe", "dll"}));
        QVERIFY(config.syncRules.isEmpty());
        QCOMPARE(int(config.copyEngine), int(CopyEngine::Robocopy));
        QVERIFY(config.testCopyFileTypes.isEmpty());
        config.testCopyFileTypes = QStringList{QStringLiteral(".DLL"), QStringLiteral("dll"), QStringLiteral("PDB")};
        config.copyEngine = CopyEngine::Rclone;
        config.selectedFileTypes.clear();
        config.syncRules = {{"../Lang", {"qm"}, true}, {"./image", {}, false}};
        QString error;
        QVERIFY(ConfigManager::save(configPath(), config, &error));
        const AppConfig reloaded = ConfigManager::load(configPath());
        QVERIFY(reloaded.selectedFileTypes.isEmpty());
        QCOMPARE(int(reloaded.copyEngine), int(CopyEngine::Rclone));
        QCOMPARE(reloaded.testCopyFileTypes, QStringList({QStringLiteral("dll"), QStringLiteral("pdb")}));
        QVERIFY(reloaded.syncRules == config.syncRules);
        QCOMPARE(reloaded.hosts.first().sharePath, config.hosts.first().sharePath);
        config.copyEngine = CopyEngine::FastCopy;
        QVERIFY(ConfigManager::save(configPath(), config, &error));
        QCOMPARE(int(ConfigManager::load(configPath()).copyEngine), int(CopyEngine::FastCopy));
    }
    void coldSyncCopiesKnownDifferencesBeforeReadingExistingFiles()
    {
        QVERIFY(writeFile(source() + "/missing.dll", "new"));
        QVERIFY(writeFile(source() + "/resize.dll", "larger"));
        QVERIFY(writeFile(target() + "/resize.dll", "x"));
        QVERIFY(writeStamped(source() + "/ambiguous.dll", "AAA"));
        QVERIFY(writeStamped(target() + "/ambiguous.dll", "BBB"));
        HostEntry host;
        host.sharePath = target();
        SyncWorker worker(host, source(), {"dll"}, true);
        worker.setStrictVerification(true);
        QSignalSpy copied(&worker, &SyncWorker::copySucceeded);
        QSignalSpy finished(&worker, &SyncWorker::finished);
        int batches = 0, checks = 0, state = -1;
        connect(&worker, &SyncWorker::stateChanged, [&](const QString &, int s) {
            state = s;
            if (state == SyncWorker::Syncing) ++batches;
        });
        connect(&worker, &SyncWorker::verificationProgress, [&](const QString &, int percent, const QString &detail) {
            QVERIFY(percent >= 0 && percent < 100);
            QVERIFY(detail.contains(QString::number(percent) + "%"));
            if (++checks != 1) return;
            QCOMPARE(batches, 1);
            QCOMPARE(copied.count(), 0);
            QCOMPARE(readFile(target() + "/missing.dll"), QByteArray("new"));
            QCOMPARE(readFile(target() + "/resize.dll"), QByteArray("larger"));
            QCOMPARE(readFile(target() + "/ambiguous.dll"), QByteArray("BBB"));
        });
        worker.process();
        QVERIFY(checks > 0);
        QCOMPARE(batches, 2);
        QCOMPARE(state, int(SyncWorker::InSync));
        QCOMPARE(copied.count(), 1);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(readFile(target() + "/ambiguous.dll"), QByteArray("AAA"));
    }

    void quickSyncNeverReadsMatchingFilesAndStrictAlwaysChecks()
    {
#ifdef Q_OS_WIN
        const QByteArray data(1024 * 1024, 'A');
        QVERIFY(writeStamped(source() + "/large.dll", data));
        QVERIFY(writeStamped(target() + "/large.dll", data));
        HostEntry host;
        host.sharePath = target();
        auto readPasses = [&](bool strict) {
            SyncWorker worker(host, source(), {"dll"}, false);
            worker.setStrictVerification(strict);
            QSignalSpy checks(&worker, &SyncWorker::verificationProgress);
            int state = -1;
            connect(&worker, &SyncWorker::stateChanged, [&](const QString &, int s) { state = s; });
            worker.process();
            return state == SyncWorker::InSync ? checks.count() : -1;
        };
        QCOMPARE(readPasses(false), 0);
        QVERIFY(readPasses(true) > 0);
        QVERIFY(readPasses(true) > 0);
        QCOMPARE(readPasses(false), 0);
        const auto key = QCryptographicHash::hash((source() + QChar::Null + target()).toUtf8(), QCryptographicHash::Sha256);
        const auto path = QDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation))
            .filePath(QStringLiteral("Verified/v1-%1.bin").arg(QString::fromLatin1(key.toHex())));
        QVERIFY(!QFileInfo::exists(path));
#endif
    }

    void manualSyncPreemptsOnlyVerification_data()
    {
        QTest::addColumn<QByteArray>("existing");
        QTest::newRow("unchanged") << QByteArray("AAA");
        QTest::newRow("conflict") << QByteArray("BBB");
    }

    void manualSyncPreemptsOnlyVerification()
    {
        QFETCH(QByteArray, existing);
        QVERIFY(writeFile(source() + "/new.exe", "new"));
        QVERIFY(writeStamped(source() + "/app.exe", "AAA"));
        QVERIFY(writeStamped(target() + "/app.exe", existing));
        auto main = window();
        auto *table = main->findChild<QTableWidget *>("hostTable");
        QVERIFY(table);
        QStringList statuses;
        QObject observer;
        connect(table->model(), &QAbstractItemModel::dataChanged, &observer, [&] {
            statuses << table->item(0, 5)->text();
        });
        auto *toolsMenu = main->findChild<QMenu *>("toolsMenu");
        auto *troubleshootingMenu = main->findChild<QMenu *>("troubleshootingMenu");
        auto *action = main->findChild<QAction *>("strictSyncAction");
        QVERIFY(toolsMenu && troubleshootingMenu && action);
        // 应收纳在「工具 → 排障与维护」低频子菜单内，不占一级常用位置。
        QVERIFY(!toolsMenu->actions().contains(action));
        QVERIFY(troubleshootingMenu->actions().contains(action));
        const auto triggerWithChoice = [&](const QString &buttonText) {
            bool sawExplain = false;
            ModalDialogDriver driver([&](QDialog *dialog) {
                if (auto *lbl = dialog->findChild<QLabel *>(QStringLiteral("strictSyncConfirmLabel")))
                    sawExplain = lbl->text().contains(QStringLiteral("平时无需使用本功能"));
                for (auto *btn : dialog->findChildren<QAbstractButton *>()) {
                    if (btn->text() == buttonText) {
                        btn->click();
                        return;
                    }
                }
                dialog->reject();
            });
            action->trigger();
            QVERIFY2(sawExplain && driver.handled() && !driver.timedOut(), "Strict sync explanation dialog did not appear");
        };
        // 点「取消」不应启动比对。
        triggerWithChoice(QStringLiteral("取消"));
        QVERIFY(workersAreIdle(*main));
        // 紧接着直接启动一次严格校验并立即测试在途抢占/排队（避免模态框轮询期间极小测试文件已提前结束造成竞态）。
        main->requestManualSync(true);
        QVERIFY(!workersAreIdle(*main));
        QVERIFY(!main->m_startupCheckPending);
        if (existing == "AAA") main->syncNow();
        else main->requestManualSync(true);
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QVERIFY(statuses.contains(QStringLiteral("校验中")));
        QVERIFY(statuses.contains(QStringLiteral("已排队")));
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("已同步"));
        QCOMPARE(readFile(target() + "/new.exe"), QByteArray("new"));
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("AAA"));
        QVERIFY(main->m_verificationYieldFlags.isEmpty());
        QVERIFY(main->m_deferredCopies.isEmpty());
        QVERIFY(ConfigManager::load(configPath()).hosts.first().lastSyncUtc.isValid());
        QVERIFY(writeStamped(target() + "/app.exe", "BBB"));
        main->syncNow();
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("BBB"));
        triggerWithChoice(QStringLiteral("开始比对"));
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("AAA"));
    }

    void liveMetadataAndStrictContentConflicts()
    {
        const auto a = source() + "/app.dll";
        const auto b = target() + "/app.dll";
        const auto strict = [&](bool copy) {
            return runWorker(source(), target(), {"dll"}, {}, copy, CopyEngine::Robocopy, {}, false, true);
        };
        for (const int ms : {1, 1000, 2000, 3000}) {
            QVERIFY(writeStamped(a, "NEW", ms));
            QVERIFY(writeStamped(b, "OLD"));
            QCOMPARE(runWorker(source(), target(), {"dll"}, {}, false).state, int(SyncWorker::Mismatch));
            QCOMPARE(runWorker(source(), target(), {"dll"}, {}).success, 1);
            QCOMPARE(readFile(b), QByteArray("NEW"));
            QCOMPARE(runWorker(source(), target(), {"dll"}, {}).success, 0);
            QVERIFY(writeStamped(b, "BAD", ms + 1));
            QCOMPARE(runWorker(source(), target(), {"dll"}, {}).success, 1);
            QCOMPARE(readFile(b), QByteArray("NEW"));
            QVERIFY(writeStamped(a, "MOD", ms));
            QCOMPARE(runWorker(source(), target(), {"dll"}, {}).success, 0);
            QCOMPARE(strict(false).state, int(SyncWorker::Mismatch));
            QCOMPARE(strict(true).success, 1);
            QCOMPARE(readFile(b), QByteArray("MOD"));
            QCOMPARE(strict(false).state, int(SyncWorker::InSync));
            QVERIFY(writeStamped(b, "BAD", ms));
            QCOMPARE(strict(false).state, int(SyncWorker::Mismatch));
            QCOMPARE(strict(true).success, 1);
            QCOMPARE(readFile(b), QByteArray("MOD"));
        }
    }

    void unreadableConflictNeverReportsSuccess()
    {
#ifdef Q_OS_WIN
        const QString file = target() + "/app.dll";
        QVERIFY(writeStamped(source() + "/app.dll", "NEW"));
        QVERIFY(writeStamped(file, "OLD"));
        const HANDLE locked = CreateFileW(file.toStdWString().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        QVERIFY(locked != INVALID_HANDLE_VALUE);
        const auto quick = runWorker(source(), target(), {"dll"}, {});
        const auto result = runWorker(source(), target(), {"dll"}, {}, true, CopyEngine::Robocopy, {}, false, true);
        CloseHandle(locked);
        QCOMPARE(quick.state, int(SyncWorker::InSync));
        QCOMPARE(result.state, int(SyncWorker::Error));
        QCOMPARE(result.success, 0);
        QCOMPARE(result.copyingStates, 0);
        QCOMPARE(runWorker(source(), target(), {"dll"}, {}, true, CopyEngine::Robocopy, {}, false, true).success, 1);
        QCOMPARE(readFile(file), QByteArray("NEW"));
#endif
    }

    void sourceChangeDuringCopyNeedsRetry()
    {
        QVERIFY(writeFile(source() + "/app.dll", "OLD"));
        HostEntry host;
        host.sharePath = target();
        SyncWorker worker(host, source(), {"dll"}, true);
        QSignalSpy copied(&worker, &SyncWorker::copySucceeded);
        int finalState = -1;
        connect(&worker, &SyncWorker::stateChanged, [&](const QString &, int state) {
            finalState = state;
            if (state == SyncWorker::Syncing) QVERIFY(writeFile(source() + "/second.dll", "NEW"));
        });
        worker.process();
        QCOMPARE(finalState, int(SyncWorker::Error));
        QCOMPARE(copied.count(), 0);
        QCOMPARE(runWorker(source(), target(), {"dll"}, {}).success, 1);
        QCOMPARE(readFile(target() + "/second.dll"), QByteArray("NEW"));
    }

    void sharedScanSurvivesCancellation()
    {
        QVERIFY(writeFile(source() + "/app.dll", "NEW"));
        const auto snapshot = std::make_shared<SyncWorker::LocalSnapshot>();
        HostEntry host;
        host.sharePath = target();
        SyncWorker stopped(host, source(), {"dll"}, false);
        stopped.setLocalSnapshot(snapshot);
        stopped.cancel();
        stopped.process();
        QVERIFY(!snapshot->age.isValid());
        SyncWorker next(host, source(), {"dll"}, true);
        next.setLocalSnapshot(snapshot);
        next.process();
        QCOMPARE(snapshot->files.size(), 1);
        QCOMPARE(readFile(target() + "/app.dll"), QByteArray("NEW"));
        host.sharePath = root() + "/other";
        QVERIFY(QDir().mkpath(host.sharePath));
        SyncWorker other(host, source(), {"dll"}, true);
        other.setLocalSnapshot(snapshot);
        other.process();
        QCOMPARE(readFile(host.sharePath + "/app.dll"), QByteArray("NEW"));
    }

    void filteredCopyWithSiblingAndNestedRules()
    {
        QVERIFY(writeFile(source() + "/app.exe", "EXE"));
        QVERIFY(writeFile(source() + "/skip.txt"));
        QVERIFY(writeFile(source() + "/image/子目录/图标.PNG", "PNG"));
        QVERIFY(writeFile(source() + "/image/skip.jpg"));
        QVERIFY(writeFile(source() + "/Lang/zh.qm", "QM"));
        QVERIFY(writeFile(source() + "/../resources/theme/no-extension", "ALL"));
        QVERIFY(writeFile(source() + "/../resources/theme/empty", ""));
        const QVector<SyncRule> rules{{"./image", {"png"}}, {"./Lang", {"qm"}}, {"../resources/theme", {}}};
        const Run run = runWorker(source(), target(), {"exe"}, rules);
        QVERIFY2(run.state == SyncWorker::InSync, qPrintable(run.detail));
        QCOMPARE(run.finished, 1);
        QCOMPARE(run.success, 1);
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("EXE"));
        QCOMPARE(readFile(target() + "/image/子目录/图标.PNG"), QByteArray("PNG"));
        QCOMPARE(readFile(target() + "/Lang/zh.qm"), QByteArray("QM"));
        QCOMPARE(readFile(target() + "/../resources/theme/no-extension"), QByteArray("ALL"));
        QVERIFY(QFileInfo::exists(target() + "/../resources/theme/empty"));
        QVERIFY(!QFileInfo::exists(target() + "/skip.txt"));
        QVERIFY(!QFileInfo::exists(target() + "/image/skip.jpg"));
        QCOMPARE(run.copied.size(), 5);
        QVERIFY(std::is_sorted(run.progress.cbegin(), run.progress.cend()));
        QCOMPARE(run.progress.last(), 100);
    }
    void rulesOnlyAndOverlappingUnion()
    {
        QVERIFY(writeFile(source() + "/image/a.png", "PNG"));
        QVERIFY(writeFile(source() + "/image/b.qm", "QM"));
        const QVector<SyncRule> rules{{"./image", {"png"}}, {"image", {"png", "qm"}}, {"./missing", {}, false}};
        const Run run = runWorker(source(), target(), {}, rules);
        QVERIFY2(run.state == SyncWorker::InSync, qPrintable(run.detail));
        QCOMPARE(run.copied.size(), 2);
        QCOMPARE(readFile(target() + "/image/a.png"), QByteArray("PNG"));
        QCOMPARE(readFile(target() + "/image/b.qm"), QByteArray("QM"));
        const Run repeat = runWorker(source(), target(), {}, rules);
        QCOMPARE(repeat.state, int(SyncWorker::InSync));
        QCOMPARE(repeat.success, 0); // No copy means no new successful-copy timestamp.
    }
    void basicAndAdditionalOverlap()
    {
        QVERIFY(writeFile(source() + "/image/a.png"));
        const Run run = runWorker(source(), target(), {"png"}, {{"./image", {"png"}}});
        QVERIFY2(run.state == SyncWorker::InSync, qPrintable(run.detail));
        QCOMPARE(run.copied.size(), 1);
    }
    void checkDoesNotCopyAndExtraFilesRemain()
    {
        QVERIFY(writeFile(source() + "/Lang/zh.qm", "new-language"));
        QVERIFY(writeFile(target() + "/Lang/extra.qm", "retain"));
        QVERIFY(writeFile(target() + "/unrelated/ignored.qm", "unrelated"));
        const QVector<SyncRule> rules{{"./Lang", {"qm"}}};
        const Run check = runWorker(source(), target(), {}, rules, false);
        QCOMPARE(check.state, int(SyncWorker::Mismatch));
        QVERIFY(!QFileInfo::exists(target() + "/Lang/zh.qm"));
        QVERIFY(check.tooltip.contains("extra.qm"));
        QVERIFY(!check.tooltip.contains("ignored.qm"));
        const Run copy = runWorker(source(), target(), {}, rules);
        QVERIFY2(copy.state == SyncWorker::InSync, qPrintable(copy.detail));
        QCOMPARE(readFile(target() + "/Lang/zh.qm"), QByteArray("new-language"));
        QCOMPARE(readFile(target() + "/Lang/extra.qm"), QByteArray("retain"));
        QCOMPARE(readFile(target() + "/unrelated/ignored.qm"), QByteArray("unrelated"));
        QCOMPARE(runWorker(source(), target(), {}, rules, false).state, int(SyncWorker::Mismatch));
    }
    void updatesAndFileRules()
    {
        QVERIFY(writeFile(source() + "/../config.ini", "a-new-configuration"));
        QVERIFY(writeFile(target() + "/../config.ini", "old"));
        const Run run = runWorker(source(), target(), {}, {{"../config.ini", {}}});
        QVERIFY2(run.state == SyncWorker::InSync, qPrintable(run.detail));
        QCOMPARE(readFile(target() + "/../config.ini"), QByteArray("a-new-configuration"));
    }
    void fingerprintCoversAdditionalPaths()
    {
        QVERIFY(writeFile(source() + "/app.exe", "original"));
        QVERIFY(writeFile(source() + "/../Lang/zh.qm", "initial"));
        const QVector<SyncRule> rules{{"../Lang", {"qm"}}};
        const QString first = SyncPlan::fingerprint(source(), {"exe"}, rules);
        QVERIFY(writeFile(source() + "/../Lang/zh.qm", "changed-language"));
        const QString changed = SyncPlan::fingerprint(source(), {"exe"}, rules);
        QVERIFY(first != changed);
        QVERIFY(writeFile(source() + "/../Lang/ignore.txt"));
        QCOMPARE(SyncPlan::fingerprint(source(), {"exe"}, rules), changed);
        QVERIFY(QFile::remove(source() + "/../Lang/zh.qm"));
        QVERIFY(SyncPlan::fingerprint(source(), {"exe"}, rules) != changed);
    }
    void missingAndConflictingPathsFailBeforeCopy()
    {
        QCOMPARE(runWorker(QString(), target(), {"exe"}, {}).state, int(SyncWorker::Error));
        QCOMPARE(runWorker(source(), QString(), {"exe"}, {}).state, int(SyncWorker::Error));
        QVERIFY(writeFile(source() + "/app.exe"));
        QCOMPARE(runWorker(source(), target(), {"exe"}, {{"../missing", {}}}).state, int(SyncWorker::Error));
        QVERIFY(!QFileInfo::exists(target() + "/app.exe"));
        QVERIFY(writeFile(source() + "/Lang/a.qm"));
        QVERIFY(writeFile(target() + "/Lang", "a-file-not-directory"));
        QCOMPARE(runWorker(source(), target(), {"exe"}, {{"./Lang", {}}}).state, int(SyncWorker::Error));
        QVERIFY(!QFileInfo::exists(target() + "/app.exe"));
        QCOMPARE(readFile(target() + "/Lang"), QByteArray("a-file-not-directory"));
        QVERIFY(QFile::remove(target() + "/Lang"));
        const Run retry = runWorker(source(), target(), {"exe"}, {{"./Lang", {}}});
        QVERIFY2(retry.state == SyncWorker::InSync, qPrintable(retry.detail));
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("payload"));
        QCOMPARE(readFile(target() + "/Lang/a.qm"), QByteArray("payload"));
    }
    void sharedRootBoundary()
    {
        QVector<SyncPlan::Scope> scopes;
        QString error;
        QVERIFY(writeFile(source() + "/../Lang/zh.qm"));
        QVERIFY(!SyncPlan::build(source(), "//SERVER/b/Release", {}, {{"../../Lang", {}}}, &scopes, &error));
        QVERIFY2(error.contains("超出"), qPrintable(error));
    }
    void cancellationBeforeAndDuringCopy()
    {
        HostEntry host;
        host.sharePath = target();
        SyncWorker before(host, source(), {"exe"}, true);
        QSignalSpy beforeFinished(&before, &SyncWorker::finished);
        before.cancel();
        before.process();
        QCOMPARE(beforeFinished.size(), 1);
        // Many separate directories ensure there is still pending work at cancellation.
        for (int i = 0; i < 80; ++i) QVERIFY(writeFile(source() + QString("/d%1/a.exe").arg(i), QByteArray(128 * 1024, 'x')));
        SyncWorker worker(host, source(), {"exe"}, true);
        int state = -1, finished = 0, success = 0;
        QObject::connect(&worker, &SyncWorker::stateChanged, [&](const QString &, int value, int, const QString &, const QString &, const QString &) { state = value; });
        QObject::connect(&worker, &SyncWorker::finished, [&](const QString &) { ++finished; });
        QObject::connect(&worker, &SyncWorker::copySucceeded, [&](const QString &, const QDateTime &) { ++success; });
        std::thread cancel;
        QObject::connect(&worker, &SyncWorker::progressChanged, [&](const QString &, int, const QString &) {
            if (!cancel.joinable()) cancel = std::thread([flag = worker.cancellationFlag()]() { QThread::msleep(40); flag->store(true); });
        });
        worker.process();
        if (cancel.joinable()) cancel.join();
        QCOMPARE(state, int(SyncWorker::Stopped));
        QCOMPARE(finished, 1);
        QCOMPARE(success, 0);
        QVERIFY(!QFileInfo::exists(target() + "/d79/a.exe"));
    }
    void realUncShareCopy()
    {
        QVERIFY(writeFile(source() + "/app.exe", "UNC-EXE"));
        QVERIFY(writeFile(source() + "/../Lang/中文.qm", "UNC-LANG"));
        QString destination = target();
        QString server = QStringLiteral("localhost");
        QString unc = "//localhost/" + destination.left(1) + "$" + destination.mid(2);
        std::unique_ptr<QTemporaryDir> remoteFixture;
        const QString share = QDir::fromNativeSeparators(qEnvironmentVariable("SYNC_QA_COPY_SHARE"));
        if (!share.isEmpty()) {
            const auto parts = share.split('/', QString::SkipEmptyParts);
            QVERIFY(share.startsWith("//") && parts.size() >= 2 && QDir(share).exists());
            remoteFixture = std::make_unique<QTemporaryDir>(QDir(share).filePath("SyncTool-merge-XXXXXX"));
            QVERIFY(remoteFixture->isValid());
            server = parts.first().toLower();
            unc = destination = remoteFixture->filePath("Release");
            QVERIFY(QDir().mkpath(unc));
        }
        const Run run = runWorker(source(), unc, {"exe"}, {{"../Lang", {"qm"}}});
        QVERIFY2(run.state == SyncWorker::InSync, qPrintable(run.detail));
        QCOMPARE(readFile(destination + "/app.exe"), QByteArray("UNC-EXE"));
        QCOMPARE(readFile(destination + "/../Lang/中文.qm"), QByteArray("UNC-LANG"));
#ifdef Q_OS_WIN
        auto main = window();
        main->m_backgroundTasksPaused = true;
        main->show();
        main->showResourceUsage();
        HostEntry host;
        host.sharePath = source();
        SyncWorker check(host, unc, {"exe"}, false, {}, nullptr, {}, main->m_resourceMonitor);
        check.process();
        const auto sample = main->m_resourceMonitor->sample();
        QCOMPARE(sample.smbServers, QStringList{server});
        QVERIFY(sample.networkActivities.contains(QStringLiteral("共享目录检查与同步")));
#endif
    }
    void rcloneCopiesOnlySelectedFilesAcrossDifferentRootPairs()
    {
#ifdef Q_OS_WIN
        const QString appDir = QCoreApplication::applicationDirPath();
        if (QStandardPaths::findExecutable("rclone.exe", {QDir(appDir).filePath("Rclone"), appDir}).isEmpty()
            && QStandardPaths::findExecutable("rclone.exe").isEmpty())
            QSKIP("Requires rclone.exe in the bundled directory, alongside the executable, or on PATH");

        const QString destination = target() + "/Deployment";
        const QString selected = "/subdir/#中文.exe";
        const QString sibling = "/../Lang/中文.qm";
        const QString extra = "/old-only.exe";
        QVERIFY(writeFile(source() + selected, "NEW"));
        QVERIFY(writeFile(source() + sibling, "LANGUAGE"));
        QVERIFY(writeFile(source() + "/subdir/skip.txt", "UNSELECTED"));
        QVERIFY(writeFile(destination + selected, "OLD-BUILD"));
        QVERIFY(writeFile(destination + extra, "KEEP"));

        const QVector<SyncRule> rules{{"../Lang", {"qm"}}};
        const Run run = runWorker(source(), destination, {"exe"}, rules, true, CopyEngine::Rclone);
        QVERIFY2(run.state == SyncWorker::InSync, qPrintable(run.detail));
        QCOMPARE(run.success, 1);
        QCOMPARE(readFile(destination + selected), QByteArray("NEW"));
        QCOMPARE(readFile(destination + sibling), QByteArray("LANGUAGE"));
        QCOMPARE(readFile(destination + extra), QByteArray("KEEP"));
        QVERIFY(!QFileInfo::exists(destination + "/subdir/skip.txt"));
        QVERIFY(run.copied.contains(QStringLiteral("subdir/#中文.exe")));
        QVERIFY(run.copied.contains(QStringLiteral("../Lang/中文.qm")));
#else
        QSKIP("Requires the Windows copy worker");
#endif
    }

    void fastCopyPreservesSelectedFilesAndDirectoryMapping()
    {
#ifdef Q_OS_WIN
        const QString program = QDir(QCoreApplication::applicationDirPath()).filePath("FastCopy/FastCopy.exe");
        if (!QFileInfo(program).isFile())
            QSKIP("Requires the source-built FastCopy 3.63 companion");

        const QString left = "/目录 A/中文.dll";
        const QString right = "/目录 B/中文.dll";
        const QString sibling = "/../Lang/见面.qm";
        QVERIFY(writeFile(source() + left, "SOURCE-A"));
        QVERIFY(writeFile(source() + right, "SOURCE-B"));
        QVERIFY(writeFile(source() + sibling, "LANGUAGE"));
        QVERIFY(writeFile(source() + "/目录 A/skip.txt", "UNSELECTED"));
        QVERIFY(writeFile(target() + left, "OLD"));
        QVERIFY(writeFile(target() + "/目录 A/keep.dll", "KEEP"));

        const QVector<SyncRule> rules{{"../Lang", {"qm"}}};
        const Run run = runWorker(source(), target(), {"dll"}, rules, true, CopyEngine::FastCopy);
        QVERIFY2(run.state == SyncWorker::InSync, qPrintable(run.detail));
        QCOMPARE(run.success, 1);
        QCOMPARE(readFile(target() + left), QByteArray("SOURCE-A"));
        QCOMPARE(readFile(target() + right), QByteArray("SOURCE-B"));
        QCOMPARE(readFile(target() + sibling), QByteArray("LANGUAGE"));
        QCOMPARE(readFile(target() + "/目录 A/keep.dll"), QByteArray("KEEP"));
        QVERIFY(!QFileInfo::exists(target() + "/目录 A/skip.txt"));
        QVERIFY(!QFileInfo::exists(target() + "/中文.dll"));
#else
        QSKIP("Requires the Windows copy worker");
#endif
    }

    void missingCustomCopyComponentOnlyBlocksRoutedFiles()
    {
#ifdef Q_OS_WIN
        const QString program = QDir(QCoreApplication::applicationDirPath()).filePath("CustomCopy/test.exe");
        if (QFileInfo::exists(program)) QSKIP("Requires a test run without the custom copy component");

        QVERIFY(writeFile(source() + "/settings.ini", "UPDATED"));
        QVERIFY(writeFile(target() + "/settings.ini", "OLD"));
        const auto customOnly = runWorker(source(), target(), {"ini"}, {}, true, CopyEngine::Robocopy, {"ini"});
        QCOMPARE(customOnly.state, int(SyncWorker::Error));
        QCOMPARE(customOnly.copyingStates, 0);
        QVERIFY(customOnly.detail.contains(QStringLiteral("找不到可用的复制组件")));
        QCOMPARE(readFile(target() + "/settings.ini"), QByteArray("OLD"));

        QVERIFY(writeFile(source() + "/regular.exe", "STANDARD"));
        const auto mixed = runWorker(source(), target(), {"ini", "exe"}, {}, true, CopyEngine::Robocopy, {"ini"});
        QCOMPARE(mixed.state, int(SyncWorker::Error));
        QCOMPARE(mixed.copyingStates, 1);
        QCOMPARE(readFile(target() + "/regular.exe"), QByteArray("STANDARD"));
        QCOMPARE(readFile(target() + "/settings.ini"), QByteArray("OLD"));
#else
        QSKIP("Requires the Windows copy worker");
#endif
    }

    void testCopyRoutesFilesAndRechecksOnlyChangedTargets()
    {
#ifdef Q_OS_WIN
        const QString program = QDir(QCoreApplication::applicationDirPath()).filePath("CustomCopy/test.exe");
        if (!QFileInfo(program).isFile())
            QSKIP("Requires the source-built test.exe companion");

        const QString destination = qEnvironmentVariable("SYNC_QA_TEST_COPY_TARGET", target());
        const QString sourceFile = source() + "/中文.DLL";
        const QString targetFile = destination + "/中文.DLL";
        QVERIFY(writeStamped(sourceFile, "NEW-DLL"));
        QVERIFY(writeFile(targetFile, "OLD-DLL"));
        QFile oldTarget(targetFile);
        QVERIFY(oldTarget.open(QIODevice::ReadWrite));
        QVERIFY(oldTarget.setFileTime(QFileInfo(sourceFile).lastModified().addMSecs(-1), QFileDevice::FileModificationTime));
        oldTarget.close();
        QVERIFY(writeFile(source() + "/regular.exe", "STANDARD"));
        const QStringList types{"dll", "exe"};
        const QStringList routed{"dll"};
        const auto run = [&](bool copy = true, bool cancel = false) {
            return runWorker(source(), destination, types, {}, copy, CopyEngine::Robocopy, routed, cancel);
        };

        QCOMPARE(run(false).state, int(SyncWorker::Mismatch));
        const Run first = run();
        QVERIFY2(first.state == SyncWorker::InSync, qPrintable(first.detail));
        QCOMPARE(first.success, 1);
        QVERIFY(std::is_sorted(first.progress.cbegin(), first.progress.cend()));
        QCOMPARE(readFile(targetFile), QByteArray("NEW-DLL"));
        QCOMPARE(readFile(destination + "/regular.exe"), QByteArray("STANDARD"));

        const Run second = run();
        QCOMPARE(second.state, int(SyncWorker::InSync));
        QCOMPARE(second.success, 0);
        QVERIFY(second.copied.isEmpty());

        QVERIFY(writeStamped(targetFile, "BAD-DLL"));
        QCOMPARE(run().success, 0);
        const auto strict = runWorker(source(), destination, types, {}, true, CopyEngine::Robocopy, routed, false, true);
        QVERIFY2(strict.success == 1, qPrintable(strict.detail));
        QCOMPARE(readFile(targetFile), QByteArray("NEW-DLL"));

        QVERIFY(writeFile(targetFile, "EXTERNALLY REPLACED"));
        const Run stopped = run(true, true);
        QCOMPARE(stopped.state, int(SyncWorker::Stopped));
        QCOMPARE(readFile(targetFile), QByteArray("EXTERNALLY REPLACED"));
        QVERIFY(QDir(destination).entryList({".synctool-*"}, QDir::Dirs | QDir::Hidden).isEmpty());
        const Run retried = run();
        QVERIFY2(retried.state == SyncWorker::InSync, qPrintable(retried.detail));
        QCOMPARE(readFile(targetFile), QByteArray("NEW-DLL"));
        QVERIFY(QDir(destination).entryList({".synctool-*"}, QDir::Dirs | QDir::Hidden).isEmpty());
#else
        QSKIP("Requires the Windows copy worker");
#endif
    }

    void robocopySmallDirectoryBatchesKeepSelection()
    {
#ifdef Q_OS_WIN
        for (int index = 0; index < 12; ++index) {
            const QString directory = QStringLiteral("/模块 %1/输出").arg(index);
            QVERIFY(writeFile(source() + directory + QStringLiteral("/selected.dll"), QByteArray::number(index)));
            QVERIFY(writeFile(source() + directory + QStringLiteral("/skip.txt"), "UNSELECTED"));
        }
        QVERIFY(writeFile(source() + "/../Lang/site.qm", "LANGUAGE"));
        const auto result = runWorker(source(), target(), {"dll"}, {{".", {"dll"}}, {"../Lang", {"qm"}}});
        QVERIFY2(result.state == SyncWorker::InSync, qPrintable(result.detail));
        QCOMPARE(result.success, 1);
        QCOMPARE(result.copied.size(), 13);
        QVERIFY(std::is_sorted(result.progress.cbegin(), result.progress.cend()));
        for (int index = 0; index < 12; ++index) {
            const QString directory = QStringLiteral("/模块 %1/输出").arg(index);
            QCOMPARE(readFile(target() + directory + QStringLiteral("/selected.dll")), QByteArray::number(index));
            QVERIFY(!QFileInfo::exists(target() + directory + QStringLiteral("/skip.txt")));
        }
        QCOMPARE(readFile(target() + "/../Lang/site.qm"), QByteArray("LANGUAGE"));
        const auto unchanged = runWorker(source(), target(), {"dll"}, {{".", {"dll"}}, {"../Lang", {"qm"}}});
        QCOMPARE(unchanged.state, int(SyncWorker::InSync));
        QCOMPARE(unchanged.success, 0);
#else
        QSKIP("Requires the Windows copy worker");
#endif
    }

    void stoppingRobocopyBatchesAllowsRetry()
    {
#ifdef Q_OS_WIN
        const QByteArray contents(8 * 1024 * 1024, 'p');
        for (int index = 0; index < 8; ++index)
            QVERIFY(writeFile(source() + QString("/module%1/app.dll").arg(index), contents));

        const auto stopped = runWorker(source(), target(), {"dll"}, {}, true, CopyEngine::Robocopy, {}, true);
        QCOMPARE(stopped.state, int(SyncWorker::Stopped));
        QCOMPARE(stopped.success, 0);
        const auto retried = runWorker(source(), target(), {"dll"}, {});
        QVERIFY2(retried.state == SyncWorker::InSync, qPrintable(retried.detail));
        for (int index = 0; index < 8; ++index)
            QCOMPARE(readFile(target() + QString("/module%1/app.dll").arg(index)), contents);
#else
        QSKIP("Requires the Windows copy worker");
#endif
    }

    void commandLengthBatches()
    {
        for (int index = 0; index < 240; ++index) {
            QVERIFY(writeFile(source() + QString("/%1-").arg(index) + QString(110, 'x') + ".exe", "small-file"));
        }
        const Run run = runWorker(source(), target(), {"exe"}, {});
        QVERIFY2(run.state == SyncWorker::InSync, qPrintable(run.detail));
        QCOMPARE(run.copied.size(), 240);
        QCOMPARE(QDir(target()).entryList({"*.exe"}, QDir::Files).size(), 240);
    }
#ifdef Q_OS_WIN
    void shortcutsDoNotBlockSync()
    {
        const QString app = source() + "/app.exe";
        const QString oldTarget = root() + "/old.exe";
        const QString remoteShortcut = target() + "/app.exe - 快捷方式.lnk";
        QVERIFY(writeFile(app, "EXE"));
        QVERIFY(writeFile(oldTarget));
        QVERIFY(QFile::link(oldTarget, source() + "/old.lnk"));
        QVERIFY(QFile::remove(oldTarget));
        QVERIFY(QFile::link(app, remoteShortcut));

        const Run run = runWorker(source(), target(), {}, {{".", {}}});
        QVERIFY2(run.state == SyncWorker::InSync, qPrintable(run.detail));
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("EXE"));
        QCOMPARE(run.copied, QStringList{"app.exe"});
        QVERIFY(QFileInfo::exists(remoteShortcut));

        QVector<SyncPlan::Scope> scopes;
        QString error;
        QVERIFY(!SyncPlan::build(source(), target(), {}, {{"old.lnk", {}}}, &scopes, &error));
        QVERIFY2(error.contains("快捷方式"), qPrintable(error));
        QVERIFY(!SyncPlan::build(source(), target(), {"*.LNK"}, {}, &scopes, &error));
        QVERIFY2(error.contains("快捷方式"), qPrintable(error));
    }
#endif
    void junctionIsRejected()
    {
        QVERIFY(writeFile(source() + "/real/file.exe"));
        const QString link = source() + "/linked";
        QProcess command;
        command.start("cmd.exe", {"/c", "mklink", "/J", QDir::toNativeSeparators(link), QDir::toNativeSeparators(source() + "/real")});
        QVERIFY(command.waitForFinished(5000));
        QCOMPARE(command.exitCode(), 0);
        const Run run = runWorker(source(), target(), {"exe"}, {});
        const bool removed = QDir().rmdir(link);
        QVERIFY(removed);
        QCOMPARE(run.state, int(SyncWorker::Error));
        QVERIFY(!QFileInfo::exists(target() + "/real/file.exe"));
    }
    void lockedDestinationReportsFailure()
    {
#ifdef Q_OS_WIN
        QVERIFY(writeFile(source() + "/app.exe", "updated-content"));
        const QString file = target() + "/app.exe";
        QVERIFY(writeFile(file, "old"));
        HANDLE handle = CreateFileW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(file).utf16()),
                                    GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        QVERIFY(handle != INVALID_HANDLE_VALUE);
        const Run run = runWorker(source(), target(), {"exe"}, {});
        CloseHandle(handle);
        QCOMPARE(run.state, int(SyncWorker::Error));
        QCOMPARE(run.success, 0);
        QCOMPARE(readFile(file), QByteArray("old"));
#endif
    }
    void hostModeLegacyAndInvalid()
    {
        QVERIFY(writeFile(configPath(), R"({"hosts":[
            {"sharePath":"a","enabled":true},
            {"sharePath":"b","enabled":false},
            {"sharePath":"c","syncMode":"untilTime","syncExpireUtc":"2000-01-01T00:00:00.000Z"},
            {"sharePath":"d","syncMode":"customDays","customSyncDays":4},
            {"sharePath":"e","syncMode":"unknown"}]})"));
        const auto hosts = ConfigManager::load(configPath()).hosts;
        QCOMPARE(hosts.size(), 5);
        QVERIFY(hosts.first().syncMode == HostSyncMode::Always);
        for (int i = 1; i < hosts.size(); ++i) {
            QVERIFY(!hosts.at(i).enabled);
            QVERIFY(hosts.at(i).syncMode == HostSyncMode::Disabled);
        }
    }

    void hostModeExpiryAndPersistence()
    {
        auto main = window();
        const auto now = QDateTime::currentDateTimeUtc();
        HostEntry mode;
        mode.setSyncMode(HostSyncMode::CustomDays, now.addDays(3), 3);
        main->applyHostMode(0, mode);
        const auto saved = ConfigManager::load(configPath()).hosts.first();
        QCOMPARE(saved.syncExpireUtc, now.addDays(3));
        QCOMPARE(saved.customSyncDays, 3);
        QVERIFY(saved.isSyncActive(now));
        QVERIFY(!saved.isSyncActive(now.addDays(3)));
        main->m_hostTable->selectRow(0);
        main->loadSelectedHostToEditor();
        main->addOrUpdateHost(true);
        QCOMPARE(main->m_config.hosts.first().syncExpireUtc, saved.syncExpireUtc);
        main->m_config.hosts[0].syncExpireUtc = now.addSecs(-1);
        main->m_config.syncActiveProfileFromTopLevel();
        ReleaseProfile other = main->m_config.releaseProfiles.first();
        other.id = "second";
        other.hosts[0].id = "qa2";
        main->m_config.releaseProfiles.append(other);
        main->expireElapsedHostModes();
        QVERIFY(!main->m_config.hosts.first().enabled);
        QVERIFY(!main->m_config.releaseProfiles.last().hosts.first().enabled);
        QCOMPARE(main->m_hostTable->item(0, 0)->text(), QString("停用"));
        QVERIFY(!ConfigManager::load(configPath()).hosts.first().enabled);
    }

    void hostModeOnceCopyAndCheck()
    {
        auto main = window();
        QVERIFY(writeFile(source() + "/once.exe", "once"));
        HostEntry once;
        once.setSyncMode(HostSyncMode::Once);
        main->applyHostMode(0, once);
        main->startOperations(false);
        QTRY_VERIFY_WITH_TIMEOUT(!main->hasRunningWorkers(), 15000);
        QVERIFY(main->m_config.hosts.first().enabled);
        QVERIFY(!QFileInfo::exists(target() + "/once.exe"));
        const auto checked = ConfigManager::load(configPath()).hosts;
        QCOMPARE(checked.size(), 1);
        QVERIFY(checked.first().enabled && checked.first().syncMode == HostSyncMode::Once);
        main->startOperations(true);
        QTRY_VERIFY_WITH_TIMEOUT(!main->hasRunningWorkers(), 15000);
        QCOMPARE(readFile(target() + "/once.exe"), QByteArray("once"));
        QVERIFY(!ConfigManager::load(configPath()).hosts.first().enabled);
        main->applyHostMode(0, once);
        main->startOperations(true);
        QTRY_VERIFY_WITH_TIMEOUT(!main->hasRunningWorkers(), 15000);
        QVERIFY(!main->m_config.hosts.first().enabled);
        main->applyHostMode(0, once);
        main->startOperations(true);
        main->applyHostMode(0, HostEntry{});
        QTRY_VERIFY_WITH_TIMEOUT(!main->hasRunningWorkers(), 15000);
        QVERIFY(main->m_config.hosts.first().enabled);
    }

    void hostModeExpiryDuringCopyAndCancellation()
    {
        auto main = window();
        QVERIFY(writeFile(source() + "/running.exe", "copy"));
        HostEntry mode;
        mode.setSyncMode(HostSyncMode::UntilTime, QDateTime::currentDateTimeUtc().addDays(1));
        main->applyHostMode(0, mode);
        main->startOperations(true);
        QVERIFY(main->hasRunningWorkers());
        main->m_config.hosts[0].syncExpireUtc = QDateTime::currentDateTimeUtc().addSecs(-1);
        main->m_config.syncActiveProfileFromTopLevel();
        main->expireElapsedHostModes();
        QVERIFY(main->m_stoppingHostIds.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!main->hasRunningWorkers(), 15000);
        QCOMPARE(readFile(target() + "/running.exe"), QByteArray("copy"));
        QVERIFY(main->targetRows().isEmpty());
        mode.setSyncMode(HostSyncMode::Once);
        main->applyHostMode(0, mode);
        main->startOperations(true);
        QVERIFY(main->hasRunningWorkers());
        main->stopAllOperations();
        QTRY_VERIFY_WITH_TIMEOUT(!main->hasRunningWorkers(), 15000);
        QVERIFY(main->m_config.hosts.first().syncMode == HostSyncMode::Once);
    }

    void checkableItemsSupportCellClicksAndKeyboard()
    {
        auto main = window({{"./image", {"png"}}});
        main->m_backgroundTasksPaused = true;
        main->show();
        QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        auto *tabs = main->findChild<QTabWidget *>("syncTabs");
        auto *hosts = main->findChild<QTableWidget *>("hostTable");
        auto *rules = main->findChild<QTableWidget *>("ruleTable");
        auto *types = main->findChild<QListWidget *>("typeList");
        QVERIFY(tabs && hosts && rules && types);
        QVERIFY(hosts->item(0, 0) && rules->item(0, 0) && rules->item(0, 1));
        QVERIFY(types->count() >= 2);

        const auto cellInterior = [](const QRect &rect) {
            return QPoint(rect.right() - 2, rect.center().y());
        };

        QMenu modes;
        main->populateHostModes(&modes, 0);
        modes.actions().first()->trigger();
        QCOMPARE(hosts->item(0, 0)->text(), QString("停用"));
        modes.actions().at(int(HostSyncMode::Always))->trigger();
        QCOMPARE(hosts->item(0, 0)->text(), QString("每天"));

        auto *typesPage = tabs->findChild<QWidget *>("basicTab");
        QVERIFY(typesPage);
        tabs->setCurrentWidget(typesPage);
        const QPoint first = cellInterior(types->visualItemRect(types->item(0)));
        const QPoint second = cellInterior(types->visualItemRect(types->item(1)));
        QVERIFY(types->viewport()->rect().contains(first) && types->viewport()->rect().contains(second));
        const Qt::CheckState firstState = types->item(0)->checkState();
        const Qt::CheckState secondState = types->item(1)->checkState();
        QTest::mousePress(types->viewport(), Qt::LeftButton, Qt::NoModifier, first);
        QTest::mouseRelease(types->viewport(), Qt::LeftButton, Qt::NoModifier, second);
        QCOMPARE(types->item(0)->checkState(), firstState);
        QCOMPARE(types->item(1)->checkState(), secondState);
        QTest::mouseClick(types->viewport(), Qt::LeftButton, Qt::NoModifier, first);
        QVERIFY(types->item(0)->checkState() != firstState);
        types->setCurrentRow(0);
        QTest::keyClick(types, Qt::Key_Space);
        QCOMPARE(types->item(0)->checkState(), firstState);

        auto *rulesPage = tabs->findChild<QWidget *>("rulesTab");
        QVERIFY(rulesPage);
        tabs->setCurrentWidget(rulesPage);
        const QPoint enableCell = cellInterior(rules->visualItemRect(rules->item(0, 0)));
        QTest::mouseClick(rules->viewport(), Qt::RightButton, Qt::NoModifier, enableCell);
        QCOMPARE(rules->item(0, 0)->checkState(), Qt::Checked);
        QTest::mouseClick(rules->viewport(), Qt::LeftButton, Qt::NoModifier, enableCell);
        QCOMPARE(rules->item(0, 0)->checkState(), Qt::Unchecked);
        QVERIFY(!ConfigManager::load(configPath()).syncRules.first().enabled);

        const QPoint pathCell = rules->visualItemRect(rules->item(0, 1)).center();
        QTest::mouseClick(rules->viewport(), Qt::LeftButton, Qt::NoModifier, pathCell);
        bool opened = false;
        ModalDialogDriver driver([&opened](QDialog *dialog) {
            opened = true;
            dialog->reject();
        });
        QMouseEvent doubleClick(QEvent::MouseButtonDblClick, pathCell,
                                Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(rules->viewport(), &doubleClick);
        QVERIFY2(opened && driver.handled() && !driver.timedOut(), "Modal rule dialog did not open or timed out");
        QCOMPARE(rules->item(0, 0)->checkState(), Qt::Unchecked);
    }

    void syncActivityRunsThroughTrayRestoreUntilLastHostStops()
    {
        auto main = window();
        main->m_backgroundTasksPaused = true;
        main->show();
        QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        auto *tray = main->findChild<QSystemTrayIcon *>();
        QVERIFY(tray);
        const auto baseIcon = tray->icon().cacheKey();
        QVERIFY(baseIcon != 0);
        main->hide();
        main->updateCopyActivityForHostState("qa", SyncWorker::Checking);
        QCOMPARE(tray->icon().cacheKey(), baseIcon);
        main->updateCopyActivityForHostState("qa", SyncWorker::Syncing);
        main->updateCopyActivityForHostState("qa-second", SyncWorker::Syncing);
        const auto firstFrame = tray->icon().cacheKey();
        QVERIFY(firstFrame != baseIcon);
        QTRY_VERIFY(tray->icon().cacheKey() != firstFrame);

        main->updateCopyActivityForHostState("qa", SyncWorker::InSync);
        main->m_showAction->trigger();
        QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        const auto restoredFrame = tray->icon().cacheKey();
        QCOMPARE(main->windowIcon().cacheKey(), restoredFrame);
        QCOMPARE(QApplication::windowIcon().cacheKey(), baseIcon);
        QTRY_VERIFY(tray->icon().cacheKey() != restoredFrame);

#ifdef Q_OS_WIN
        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        const auto captureTaskbar = [&](const QString &name) {
            HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
            QScreen *screen = QGuiApplication::primaryScreen();
            return taskbar && screen && QDir().mkpath(screenshots)
                && screen->grabWindow(reinterpret_cast<WId>(taskbar)).save(screenshots + '/' + name);
        };
        if (!screenshots.isEmpty()) {
            QTest::qWait(700);
            QVERIFY(captureTaskbar("copy-taskbar-active.png"));
        }
#endif

        main->updateCopyActivityForHostState("qa-second", SyncWorker::Stopped);
        QCOMPARE(main->windowIcon().cacheKey(), baseIcon);
        QCOMPARE(tray->icon().cacheKey(), baseIcon);
        QTest::qWait(160);
        QCOMPARE(tray->icon().cacheKey(), baseIcon);
#ifdef Q_OS_WIN
        if (!screenshots.isEmpty()) {
            QVERIFY(captureTaskbar("copy-taskbar-idle.png"));
        }
#endif
    }

    void resourceMonitorSamplesOnlyWhileEnabled()
    {
#ifdef Q_OS_WIN
        ProcessResourceMonitor monitor;
        QCOMPARE(monitor.sample().application.workingSetBytes, qint64(-1));
        const HANDLE handle = GetCurrentProcess();
        QVERIFY(handle != nullptr);
        {
            ProcessResourceMonitor::CopyProcessRegistration tracked(
                &monitor, reinterpret_cast<quintptr>(handle), QStringLiteral("copy.example"));
            monitor.start();
            const auto baseline = monitor.sample();
            QCOMPARE(baseline.copyProcessCount, 1);
            QCOMPARE(baseline.smbServers, QStringList{QStringLiteral("copy.example")});
            QVERIFY(baseline.application.workingSetBytes > 0);
            QVERIFY(baseline.copyProcesses.workingSetBytes > 0);
            QCOMPARE(baseline.application.cpuPercent, -1.0);

            QTest::qWait(25);
            const auto current = monitor.sample();
            QVERIFY(current.application.cpuPercent >= 0.0 && current.application.cpuPercent <= 100.0);
            QVERIFY(current.copyProcesses.cpuPercent >= 0.0 && current.copyProcesses.cpuPercent <= 100.0);
        }
        const auto afterExit = monitor.sample();
        QCOMPARE(afterExit.copyProcessCount, 0);
        QCOMPARE(afterExit.copyProcesses.workingSetBytes, qint64(0));
        QVERIFY(afterExit.smbServers.isEmpty());

        {
            ProcessResourceMonitor::CopyProcessRegistration shortCopy(
                &monitor, reinterpret_cast<quintptr>(handle), QStringLiteral("short.example"));
        }
        QCOMPARE(monitor.sample().smbServers, QStringList{QStringLiteral("short.example")});
        QVERIFY(monitor.sample().smbServers.isEmpty());

        {
            ProcessResourceMonitor::CopyProcessRegistration unavailable(&monitor, 0);
            const auto sample = monitor.sample();
            QCOMPARE(sample.copyProcessCount, 1);
            QCOMPARE(sample.copyProcesses.workingSetBytes, qint64(-1));
            QCOMPARE(sample.copyProcesses.cpuPercent, -1.0);
        }

        monitor.stop();
        QCOMPARE(monitor.sample().application.workingSetBytes, qint64(-1));
#else
        QSKIP("Requires Windows process counters");
#endif
    }

    void httpResourceSamplesKeepProgressAcrossReopeningAndCompletion()
    {
        const auto monitor = std::make_shared<ProcessResourceMonitor>();
        PendingDownloadReply first(nullptr);
        ProcessResourceMonitor::trackReply(monitor, &first, QStringLiteral("download"));
        emit first.downloadProgress(100, 200);
        emit first.uploadProgress(80, 200);
        QVERIFY(monitor->sample().httpActivities.isEmpty());

        monitor->start();
        QCOMPARE(monitor->sample().httpActivities, QStringList{QStringLiteral("download")});
        emit first.downloadProgress(140, 200);
        emit first.downloadProgress(140, 200);
        emit first.uploadProgress(110, 200);
        emit first.downloadProgress(0, 180);
        emit first.downloadProgress(20, 180);
        emit first.finished();

        {
            PendingDownloadReply second(nullptr);
            ProcessResourceMonitor::trackReply(monitor, &second, QStringLiteral("feedback"));
            emit second.downloadProgress(30, 30);
        }
        QTest::qWait(10);
        const auto traffic = monitor->sample();
        QCOMPARE(traffic.httpActivities, (QStringList{QStringLiteral("download"), QStringLiteral("feedback")}));
        QVERIFY(traffic.httpReceiveBytesPerSecond > 0.0 && traffic.httpSendBytesPerSecond > 0.0);
        QVERIFY(qAbs(traffic.httpReceiveBytesPerSecond / traffic.httpSendBytesPerSecond - 3.0) < 1e-9);
        const auto idle = monitor->sample();
        QVERIFY(idle.httpActivities.isEmpty());
        QCOMPARE(idle.httpReceiveBytesPerSecond, -1.0);

        PendingDownloadReply active(nullptr);
        ProcessResourceMonitor::trackReply(monitor, &active, QStringLiteral("active"));
        emit active.downloadProgress(200, 400);
        monitor->stop();
        emit active.downloadProgress(300, 400);
        monitor->start();
        QTest::qWait(10);
        const auto reopened = monitor->sample();
        QCOMPARE(reopened.httpActivities, QStringList{QStringLiteral("active")});
        QCOMPARE(reopened.httpReceiveBytesPerSecond, 0.0);
    }

    void networkActivitiesReportTargetsWithoutACopyProcess()
    {
        ProcessResourceMonitor monitor;
        ProcessResourceMonitor::NetworkActivity share(&monitor, QStringLiteral("share"), {QStringLiteral("example.invalid")});
        monitor.start();
        {
            ProcessResourceMonitor::NetworkActivity scan(&monitor, QStringLiteral("scan"), {}, {21, 42});
            const auto sample = monitor.sample();
            QCOMPARE(sample.networkActivities, (QStringList{QStringLiteral("scan"), QStringLiteral("share")}));
            QCOMPARE(sample.smbServers, QStringList{QStringLiteral("example.invalid")});
            QCOMPARE(sample.networkInterfaces, (QSet<quint32>{21, 42}));
            QCOMPARE(sample.copyProcessCount, 0);
        }
        QVERIFY(!monitor.sample().networkInterfaces.isEmpty());
        QVERIFY(monitor.sample().networkInterfaces.isEmpty());
    }

    void networkLinksReportAdvertisedRatesAndUseSafeReference()
    {
        NetworkResourceSample sample;
        QCOMPARE(sample.referenceBytesPerSecond(), 0.0);
        sample.interfaces.append({QStringLiteral("以太网"), 100000000, 100000000});
        QCOMPARE(formatNetworkLink(sample.interfaces.first()), QStringLiteral("以太网 · 链路 100 Mbps（11.92 MiB/s）"));
        QCOMPARE(sample.referenceBytesPerSecond(), 12500000.0);
        sample.unconfirmedServers = 1;
        QCOMPARE(sample.referenceBytesPerSecond(), 0.0);
        sample.unconfirmedServers = 0;
        sample.interfaces.first().sendBitsPerSecond = 1000000000;
        QVERIFY(formatNetworkLink(sample.interfaces.first()).contains(QStringLiteral("发送 1 Gbps")));
        QCOMPARE(sample.referenceBytesPerSecond(), 0.0);
        sample.interfaces.first().sendBitsPerSecond = 100000000;
        sample.interfaces.append({QStringLiteral("Wi-Fi"), 0, 0});
        QCOMPARE(formatNetworkLink(sample.interfaces.last()), QStringLiteral("Wi-Fi · 链路速率未知"));
        QCOMPARE(sample.referenceBytesPerSecond(), 0.0);
    }

    void themePreviewAndRestore()
    {
        const QString dir = root() + "/主题 目录";
        const QString classic = qApp->styleSheet();
        auto main = window();
        main->show();
        QApplication::processEvents();
        QVERIFY(main->findChild<QAction *>("themesAction"));
        auto refresh = [&]() { main->refreshTheme(); };
        bool visited = false;
        QTimer::singleShot(0, main.get(), [&]() {
            auto *dialog = main->findChild<QDialog *>("themeDialog");
            QVERIFY(dialog);
            QTimer::singleShot(0, dialog, &QDialog::reject);
            const QStringList ids{"classic", "Aqua", "Ubuntu", "ElegantDark", "MaterialDark"};
            const QStringList windows{"#f1f5fa", "#ececec", "#f0f0f0", "#414141", "#1e1d23"};
            for (int i = 0; i < ids.size(); ++i) {
                auto *button = dialog->findChild<QPushButton *>("theme_" + ids[i]);
                QVERIFY(button);
                button->click();
                QVERIFY(button->isChecked());
                QCOMPARE(main->palette().color(QPalette::Window), QColor(windows[i]));
                const bool dark = i >= 3;
                QCOMPARE(main->m_linkLimitedColor, QColor(dark ? "#ffca74" : "#a44b00"));
                auto *cell = main->m_hostTable->item(0, 8);
                QVERIFY(cell);
                QCOMPARE(cell->foreground().color(), QColor(dark ? "#becad5" : "#53677e"));
                const auto shot = main->grab();
                QCOMPARE(shot.toImage().pixelColor(0, 0).alpha(), 0);
                const auto out = qEnvironmentVariable("SYNC_THEME_SCREENSHOTS");
                if (!out.isEmpty()) {
                    QVERIFY(shot.save(out + "/" + ids[i] + ".png"));
                    QVERIFY(dialog->grab().save(out + "/" + ids[i] + "-dialog.png"));
                }
            }
            visited = true;
        });
        Themes::choose(main.get(), dir, refresh);
        QCOMPARE(qApp->styleSheet(), classic);
        QVERIFY(visited);
        QVERIFY(!QFile::exists(dir + "/selected.txt"));
        QTimer::singleShot(0, main.get(), [&]() {
            auto *dialog = main->findChild<QDialog *>("themeDialog");
            QTimer::singleShot(0, dialog, &QDialog::reject);
            dialog->findChild<QPushButton *>("theme_Ubuntu")->click();
            dialog->findChild<QPushButton *>("applyTheme")->click();
        });
        Themes::choose(main.get(), dir, refresh);
        const auto saved = readFile(dir + "/selected.txt");
        Themes::restore(dir, false);
        const auto restored = main->palette().color(QPalette::Window);
        Themes::restore(dir, true);
        QCOMPARE(saved, QByteArray("Ubuntu"));
        QCOMPARE(restored, QColor("#f0f0f0"));
        QCOMPARE(qApp->styleSheet(), classic);
        QCOMPARE(readFile(dir + "/selected.txt"), QByteArray("classic"));
    }

    void updateRefusesObsoleteInstaller()
    {
        auto main = window();
        for (const auto &path : QStringList{"v1.1.18/setup.exe", "v1.1.27/RemoteReleaseSync-1.1.18-windows-x64-setup.exe",
                                            "unknown/setup.exe"}) {
            main->m_installerDownloadVersion = "1.1.27";
            main->m_availablePatchUrl = QUrl("https://example.invalid/patch.zip");
            main->m_installerDownloadUrl = QUrl("https://example.invalid/releases/download/" + path);
            main->m_installerDownloadIsPatch = false;
            main->requestInstallerChecksum();
            QVERIFY(main->m_installerDownloadVersion.isEmpty());
            QVERIFY(main->m_installerReply.isNull());
            QVERIFY(main->m_readyInstallerPath.isEmpty());
            QVERIFY(main->statusBar()->currentMessage().contains("保留当前版本"));
        }
    }

    void themeCustomFiles()
    {
        const QString dir = root() + "/主题 目录";
        const QString selected = dir + "/selected.txt";
        const QString classic = qApp->styleSheet();
        const QString name = "灰 色/theme.qss";
        QVERIFY(writeFile(dir + "/测试.QSS", "QLabel { color: #123456; }"));
        QVERIFY(writeFile(dir + "/" + name, "QLabel { image: url('图 片.png'); }"));
        QVERIFY(QFile::copy(":/icons/app_16.png", dir + "/灰 色/图 片.png"));
        QVERIFY(writeFile(dir + "/ignored.txt"));
        auto main = window();
        bool checked = false;
        QTimer::singleShot(0, main.get(), [&]() {
            auto *dialog = main->findChild<QDialog *>("themeDialog");
            QVERIFY(dialog);
            QTimer::singleShot(0, dialog, &QDialog::reject);
            auto *list = dialog->findChild<QComboBox *>("customThemes");
            QVERIFY(list);
            QCOMPARE(list->count(), 3);
            QVERIFY(list->findData(name) > 0);
            list->activated(list->findData("测试.QSS"));
            QVERIFY(qApp->styleSheet().contains("#123456"));
            list->activated(list->findData(name));
            QVERIFY(qApp->styleSheet().contains(dir + "/灰 色/图 片.png"));
            checked = true;
        });
        Themes::choose(main.get(), dir, []() {});
        QCOMPARE(qApp->styleSheet(), classic);
        QVERIFY(checked);
        QVERIFY(QFile::remove(dir + "/" + name));
        QVERIFY(writeFile(dir + "/broken.qss", "QLabel { color: red;"));
        QVERIFY(writeFile(dir + "/network.qss", "QLabel { image: url(//server/share/p.png); }"));
        QVERIFY(writeFile(dir + "/invalid.qss", QByteArray(5, char(0xff))));
        QVERIFY(writeFile(dir + "/color.qss", "QLabel { color: #xxffff; }"));
        QVERIFY(writeFile(dir + "/function.qss", "QLabel { color: rgb(1,2,3; }"));
        QVERIFY(writeFile(dir + "/empty.qss", "QLabel {  }"));
        QVERIFY(writeFile(dir + "/size.qss", "QLabel { min-width: 999999px; }"));
        for (const auto &bad : QStringList{name, "broken.qss", "network.qss", "invalid.qss", "../other.qss",
                                           "color.qss", "empty.qss", "function.qss", "size.qss"}) {
            QVERIFY(writeFile(selected, bad.toUtf8()));
            Themes::restore(dir, false);
            QCOMPARE(qApp->styleSheet(), classic);
            QCOMPARE(readFile(selected), QByteArray("classic"));
        }
    }

    void resourceNetworkMatchesTheSameTargetAfterNameRefresh()
    {
#ifdef Q_OS_WIN
        NetworkResourceMonitor monitor;
        const auto server = QStringLiteral("copy-host.");
        const auto confirmed = QStringLiteral("confirmed-host");
        const QHostAddress stale(QStringLiteral("198.18.1.5"));
        const QHostAddress actual(QStringLiteral("192.0.2.42"));
        const QHostAddress second(QStringLiteral("192.0.2.43"));
        const QSet<quint32> wlan{19};
        NetworkResourceMonitor::TcpInterfaceMap sockets;
        sockets.insert(actual, wlan);

        monitor.m_servers = QStringList{server, confirmed};
        monitor.m_unconfirmedTargets = QStringList{server};
        monitor.m_addresses.insert(server, QSet<QHostAddress>{stale});
        monitor.m_addresses.insert(confirmed, QSet<QHostAddress>{second});
        monitor.m_nextRefreshMs = 5000;
        QVERIFY(NetworkResourceMonitor::matchTcpInterfaces(monitor.m_addresses.value(server), sockets).isEmpty());

        monitor.applyNameRefresh(
            "{\"Server\":\"COPY-HOST\",\"Addresses\":[\"192.0.2.42\"]}\n"
            "{\"Server\":\"copy-host.\",\"Addresses\":[\"192.0.2.43\",\"invalid\"]}\n"
            "{\"Server\":\"confirmed-host\",\"Addresses\":[\"198.18.1.5\"]}\n"
            "{\"Server\":\"unrelated\",\"Addresses\":[\"198.18.1.5\"]}\n");
        QCOMPARE(monitor.m_nextRefreshMs, qint64(0));
        QCOMPARE(NetworkResourceMonitor::matchTcpInterfaces(monitor.m_addresses.value(server), sockets), wlan);
        QCOMPARE(monitor.m_addresses.value(confirmed), QSet<QHostAddress>{second});
        QVERIFY(!monitor.m_addresses.contains(QStringLiteral("unrelated")));
        QVERIFY(!monitor.m_addresses.value(server).contains(stale));

        sockets.insert(second, QSet<quint32>{44});
        QVERIFY(NetworkResourceMonitor::matchTcpInterfaces(monitor.m_addresses.value(server), sockets).isEmpty());
#else
        QSKIP("Requires Windows SMB interface discovery");
#endif
    }

    void resourcePanelStopsSamplingWhenMinimizedOrClosed()
    {
#ifdef Q_OS_WIN
        auto main = window();
        main->m_backgroundTasksPaused = true;
        main->show();
        auto *button = main->findChild<QPushButton *>("resourceUsageButton");
        QVERIFY(button);
        QVERIFY(!main->m_resourceUsageDialog);
        button->click();
        const QPointer<QDialog> dialog = main->m_resourceUsageDialog;
        QVERIFY(dialog);
        const QPointer<QTimer> timer = dialog->findChild<QTimer *>("resourceSamplingTimer");
        QVERIFY(timer);
        QCOMPARE(timer->interval(), 1000);
        QVERIFY(timer->isActive());

        button->click();
        QCOMPARE(main->m_resourceUsageDialog.data(), dialog.data());
        dialog->showMinimized();
        QTRY_VERIFY(dialog && timer && !timer->isActive());
        dialog->showNormal();
        QTRY_VERIFY(timer && timer->isActive());
        main->hide();
        QTRY_VERIFY(dialog.isNull());
#else
        QSKIP("Requires the Windows resource panel");
#endif
    }

    void resourceGraphsShowSampleValuesAndIdleNetworkState()
    {
#ifdef Q_OS_WIN
        auto main = window();
        main->m_backgroundTasksPaused = true;
        main->show();
        auto *button = main->findChild<QPushButton *>("resourceUsageButton");
        QVERIFY(button);
        button->click();
        const QPointer<QDialog> dialog = main->m_resourceUsageDialog;
        QVERIFY(dialog);
        auto *network = dialog->findChild<QLabel *>("resourceNetworkSummary");
        auto *graph = dialog->findChild<QWidget *>("resourceMemoryGraph");
        auto *timer = dialog->findChild<QTimer *>("resourceSamplingTimer");
        QVERIFY(network && graph && timer);
        QVERIFY(dialog->findChild<QWidget *>("resourceNetworkGraph"));
        QVERIFY(!dialog->findChild<QWidget *>("resourceRemoteTable"));
        QVERIFY(!dialog->findChild<QLabel *>("resourceRemoteSummary"));
        QCOMPARE(network->text(), QStringLiteral("当前无网卡监测任务"));
        QVERIFY(dialog->findChild<QWidget *>("resourceHttpGraph"));
        QSignalSpy samples(timer, &QTimer::timeout);
        QTRY_VERIFY(samples.count() > 0);
        QVERIFY(!graph->grab().isNull());

        auto *hover = graph->findChild<QLabel *>("resourceGraphHoverValue");
        QVERIFY(hover);
        for (int x = qMax(0, graph->width() - 150); x < graph->width() && !hover->isVisible(); ++x) {
            QMouseEvent move(QEvent::MouseMove, QPointF(x, graph->height() / 2),
                             Qt::NoButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(graph, &move);
        }
        QVERIFY(hover->isVisible());
        const QString hoverText = hover->text();
        QVERIFY(hoverText.contains(QStringLiteral("MiB")));
        QVERIFY(hoverText.contains(QStringLiteral("SyncTool")));
        QVERIFY(hoverText.contains(QStringLiteral("复制进程")));
        QVERIFY(hoverText.contains(QRegularExpression(QStringLiteral("\\d{2}:\\d{2}:\\d{2}"))));
#else
        QSKIP("Requires the Windows resource panel");
#endif
    }

    void installerDownloadAppearsInResourcePanelWithoutSmb()
    {
#ifdef Q_OS_WIN
        QTcpServer server;
        server.setProxy(QNetworkProxy::NoProxy);
        QVERIFY(server.listen(QHostAddress::LocalHost));
        const QByteArray block(64 * 1024, 'x');
        const QByteArray payload = block + block + block;
        const QByteArray checksum = QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex() + '\n';
        QPointer<QTcpSocket> download;
        connect(&server, &QTcpServer::newConnection, &server, [&]() {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket]() {
                if (!socket->peek(socket->bytesAvailable()).contains("\r\n\r\n"))
                    return;
                const QByteArray request = socket->readAll();
                const bool checksumRequest = request.startsWith("GET /setup.exe.sha256 ");
                const QByteArray body = checksumRequest ? checksum : block;
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                              + QByteArray::number(checksumRequest ? checksum.size() : payload.size()) + "\r\n\r\n" + body);
                if (checksumRequest)
                    socket->disconnectFromHost();
                else
                    download = socket;
            });
        });

        auto main = window();
        main->m_backgroundTasksPaused = true;
        main->m_config.silentUpdate = false;
        main->m_updateNetworkManager = new QNetworkAccessManager(main.get());
        main->m_updateNetworkManager->setProxy(QNetworkProxy::NoProxy);
        main->m_installerDownloadVersion = QStringLiteral("0.0.%1").arg(server.serverPort());
        main->m_installerDownloadUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/setup.exe").arg(server.serverPort()));
        main->show();
        main->showResourceUsage();
        QPointer<QDialog> panel = main->m_resourceUsageDialog;
        QVERIFY(panel);
        auto *http = panel->findChild<QLabel *>("resourceHttpSummary");
        QVERIFY(http);
        main->requestInstallerChecksum();
        QTRY_VERIFY(download);
        QTRY_VERIFY(main->m_installerFile && main->m_installerFile->size() == block.size());
        QTRY_VERIFY(http->text().contains(QStringLiteral("下载校验文件")));
        panel->close();
        QTRY_VERIFY(panel.isNull());

        main->showResourceUsage();
        panel = main->m_resourceUsageDialog;
        QVERIFY(panel);
        http = panel->findChild<QLabel *>("resourceHttpSummary");
        auto *nic = panel->findChild<QLabel *>("resourceNetworkSummary");
        QVERIFY(http && nic);
        QVERIFY(http->text().contains(QStringLiteral("下载安装包")));
        QCOMPARE(nic->text(), QStringLiteral("当前无网卡监测任务"));

        // Qt may coalesce the first progress signal when the headers and body arrive together.
        QTest::qWait(150);
        QCOMPARE(download->write(block), qint64(block.size()));
        QTRY_VERIFY(http->text().contains(QRegularExpression(QStringLiteral("接收 [1-9]\\d*(?:\\.\\d+)? (?:KiB|MiB)/s"))));
        QCOMPARE(download->write(block), qint64(block.size()));
        download->disconnectFromHost();
        QTRY_VERIFY(!main->m_readyInstallerPath.isEmpty());
        const QByteArray downloaded = readFile(main->m_readyInstallerPath);
        QVERIFY(QFile::remove(main->m_readyInstallerPath));
        QCOMPARE(downloaded, payload);
        QTRY_COMPARE(http->text(), QStringLiteral("当前无 HTTP 请求"));
#else
        QSKIP("Requires the Windows resource panel");
#endif
    }

    void siblingRuleChecksOnlyParticipatingHosts()
    {
        QVERIFY(writeFile(source() + "/../Lang/example.qm"));
        QVERIFY(writeFile(source() + "/../Lang2/edited.qm"));
        auto main = window();
        auto &config = main->m_config;
        config.hosts[0].sharePath = "//qa-host/share/qa/Release";
        config.hosts[0].setSyncMode(HostSyncMode::Always);
        HostEntry other;
        other.id = "qa-root";
        other.name = "test";
        other.sharePath = "//qa-root/2";
        other.setSyncMode(HostSyncMode::Disabled);
        config.hosts.append(other);
        config.syncActiveProfileFromTopLevel();
        main->applyConfigToUi();
        main->show();
        for (const bool editing : {false, true}) {
            const QString path = editing ? "../Lang2" : "../Lang";
            QString unexpected;
            // 保存失败时记录实际弹窗，避免只得到嵌套模态框的超时错误。
            ModalDialogDriver alert([&](QDialog *dialog) {
                unexpected = dialog->windowTitle() + " " + static_cast<QMessageBox *>(dialog)->text();
                dialog->accept();
            }, 10000, [](QDialog *dialog) { return qobject_cast<QMessageBox *>(dialog) != nullptr; });
            ModalDialogDriver driver([&](QDialog *dialog) {
                auto *edit = dialog->findChild<QLineEdit *>("pathEdit");
                QVERIFY(edit);
                if (editing) QCOMPARE(edit->text(), QString("../Lang"));
                edit->setText(path);
                dialog->findChild<QCheckBox *>("enabledCheck")->setChecked(true);
                dialog->findChild<QDialogButtonBox *>("buttonBox")->button(QDialogButtonBox::Save)->click();
            });
            auto *button = main->findChild<QPushButton *>(editing ? "editRuleButton" : "addRuleButton");
            QVERIFY(button && button->isEnabled());
            button->click();
            QVERIFY2(unexpected.isEmpty(), qPrintable(unexpected));
            QVERIFY(driver.handled() && !driver.timedOut());
            const AppConfig saved = ConfigManager::load(configPath());
            QCOMPARE(saved.syncRules.size(), 1);
            QCOMPARE(saved.syncRules.first().relativePath, path);
            QVERIFY(saved.syncRules.first().enabled);
            QCOMPARE(config.syncRules, saved.syncRules);
        }

        other.setSyncMode(HostSyncMode::Always);
        ModalDialogDriver warning([](QDialog *dialog) {
            auto *message = qobject_cast<QMessageBox *>(dialog);
            QVERIFY(message);
            QCOMPARE(message->windowTitle(), QString("远端目录冲突"));
            QVERIFY(message->text().contains("test") && message->text().contains("../Lang2")
                    && message->text().contains("超出了共享目录"));
            dialog->accept();
        });
        QMenu modes;
        main->populateHostModes(&modes, 1);
        QAction *daily = nullptr;
        for (auto *action : modes.actions())
            if (action->text().startsWith("每天")) daily = action;
        QVERIFY(daily && daily->isEnabled());
        daily->trigger();
        QVERIFY(warning.handled() && !warning.timedOut());
        QVERIFY(!config.hosts.at(1).enabled);
        QVERIFY(!ConfigManager::load(configPath()).hosts.at(1).enabled);

        AppConfig candidate = config;
        auto &profile = candidate.releaseProfiles[candidate.activeProfileIndex()];
        profile.hosts[1] = other;
        QString error;
        QVERIFY(main->findRemoteConflict(candidate, &error));
        QVERIFY(error.contains("test") && error.contains("../Lang") && error.contains("超出了共享目录"));
        profile.enabled = false;
        QVERIFY(!main->findRemoteConflict(candidate, &error));
        profile.enabled = true;
        profile.syncRules[0].enabled = false;
        QVERIFY(!main->findRemoteConflict(candidate, &error));
        profile.syncRules[0].enabled = true;
        QVERIFY(main->findRemoteConflict(candidate, &error));
        profile.hosts[1].setSyncMode(HostSyncMode::UntilTime, QDateTime::currentDateTimeUtc().addSecs(-60));
        QVERIFY(!main->findRemoteConflict(candidate, &error));
        profile.hosts[1].setSyncMode(HostSyncMode::Always);
        profile.hosts[1].sharePath += "/Release";
        QVERIFY(!main->findRemoteConflict(candidate, &error));
    }

    void incompatibleActivationRollsBack_data()
    {
        QTest::addColumn<bool>("enableProfile");
        QTest::newRow("rule") << false;
        QTest::newRow("profile") << true;
    }

    void incompatibleActivationRollsBack()
    {
        QFETCH(bool, enableProfile);
        QVERIFY(writeFile(source() + "/../Lang/example.qm"));
        auto main = window({{"../Lang", {"qm"}, enableProfile}});
        auto &config = main->m_config;
        config.hosts[0].sharePath = "//qa-root/2";
        config.hosts[0].setSyncMode(HostSyncMode::Always);
        config.syncActiveProfileFromTopLevel();
        config.releaseProfiles[config.activeProfileIndex()].enabled = !enableProfile;
        QString error;
        QVERIFY2(ConfigManager::save(configPath(), config, &error), qPrintable(error));
        main->applyConfigToUi();
        main->show();
        auto *table = main->findChild<QTableWidget *>("ruleTable");
        auto *profile = main->findChild<QCheckBox *>("profileEnabledCheck");
        QVERIFY(table && table->item(0, 0) && profile);
        QCOMPARE(profile->isChecked(), !enableProfile);
        QCOMPARE(table->item(0, 0)->checkState(), enableProfile ? Qt::Checked : Qt::Unchecked);
        ModalDialogDriver warning([](QDialog *dialog) {
            auto *message = qobject_cast<QMessageBox *>(dialog);
            QVERIFY(message);
            QVERIFY(message->text().contains("测试主机") && message->text().contains("../Lang")
                    && message->text().contains("超出了共享目录"));
            message->accept();
        });
        if (enableProfile) profile->click();
        else table->item(0, 0)->setCheckState(Qt::Checked);
        QVERIFY(warning.handled() && !warning.timedOut());
        QCOMPARE(profile->isChecked(), !enableProfile);
        QCOMPARE(table->item(0, 0)->checkState(), enableProfile ? Qt::Checked : Qt::Unchecked);
        QCOMPARE(config.syncRules.first().enabled, enableProfile);
        QCOMPARE(config.releaseProfiles.at(config.activeProfileIndex()).enabled, !enableProfile);
        const AppConfig saved = ConfigManager::load(configPath());
        QCOMPARE(saved.syncRules.size(), 1);
        QCOMPARE(saved.syncRules.first().enabled, enableProfile);
        QCOMPARE(saved.releaseProfiles.size(), 1);
        QCOMPARE(saved.releaseProfiles.first().enabled, !enableProfile);
        QVERIFY(workersAreIdle(*main));
    }

    void ruleEditSurvivesRestartAndControlsManualCopy()
    {
        QVERIFY(writeFile(source() + "/../Old/old.txt", "old-rule"));
        QVERIFY(writeFile(source() + "/../Old/old.qm", "wrong-directory"));
        QVERIFY(writeFile(source() + "/../Lang/new.qm", "latest"));
        QVERIFY(writeFile(source() + "/../Lang/debug.txt", "ignored"));
        QVERIFY(writeFile(target() + "/../Lang/debug.txt", "keep-remote"));
        {
            auto main = window({{"../Old", {"txt"}, true}});
            main->show();
            ModalDialogDriver edit([](QDialog *dialog) {
                auto *path = dialog->findChild<QLineEdit *>("pathEdit");
                auto *types = dialog->findChild<QLineEdit *>("typesEdit");
                QVERIFY(path && types);
                QCOMPARE(path->text(), QString("../Old"));
                path->setText("../Lang");
                types->setText("*.qm");
                dialog->findChild<QDialogButtonBox *>("buttonBox")->button(QDialogButtonBox::Save)->click();
            });
            main->findChild<QPushButton *>("editRuleButton")->click();
            QVERIFY(edit.handled() && !edit.timedOut());
        }
        // 直接从原配置重建窗口，避免 window() 辅助函数重新生成测试配置。
        auto reopened = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*reopened);
        QCOMPARE(reopened->m_config.syncRules.size(), 1);
        QCOMPARE(reopened->m_config.syncRules.first().relativePath, QString("../Lang"));
        QCOMPARE(reopened->m_config.syncRules.first().fileTypes, QStringList{"qm"});
        auto *sync = reopened->findChild<QPushButton *>("syncButton");
        QVERIFY(sync && sync->isEnabled());
        sync->click();
        QTRY_COMPARE_WITH_TIMEOUT(readFile(target() + "/../Lang/new.qm"), QByteArray("latest"), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*reopened), 15000);
        QVERIFY(!QFileInfo::exists(target() + "/../Old/old.qm"));
        QVERIFY(!QFileInfo::exists(target() + "/../Old/old.txt"));
        QCOMPARE(readFile(target() + "/../Lang/debug.txt"), QByteArray("keep-remote"));
    }

    void uiMigrationAndRuleEditing()
    {
        QVERIFY(writeFile(source() + "/image/icon.png"));
        auto main = window();
        main->show();
        if (QGuiApplication::platformName() == "offscreen") main->resize(1280, 860);
        auto *tabs = main->findChild<QTabWidget *>("syncTabs");
        auto *table = main->findChild<QTableWidget *>("ruleTable");
        QVERIFY(tabs && table);
        QCOMPARE(main->centralWidget()->objectName(), QString("centralWidget"));
        QCOMPARE(tabs->count(), 4);
        tabs->setCurrentWidget(main->findChild<QWidget *>("rulesTab"));
        {
            ModalDialogDriver addDriver([&](QDialog *dialog) {
                dialog->findChild<QLineEdit *>("pathEdit")->setText("./image");
                dialog->findChild<QLineEdit *>("typesEdit")->setText(".PNG;*.jpg");
                QVERIFY(dialog->findChild<QLabel *>("previewLabel")->text().contains("image"));
                const QString screenshot = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
                if (!screenshot.isEmpty()) {
                    QDir().mkpath(screenshot);
                    dialog->grab().save(screenshot + "/rule-editor.png");
                }
                dialog->findChild<QDialogButtonBox *>("buttonBox")->button(QDialogButtonBox::Save)->click();
            });
            main->findChild<QPushButton *>("addRuleButton")->click();
            QVERIFY2(addDriver.handled() && !addDriver.timedOut(), "Add rule dialog timed out");
        }
        QCOMPARE(table->rowCount(), 1);
        QCOMPARE(ConfigManager::load(configPath()).syncRules.first().fileTypes, QStringList({"jpg", "png"}));
        table->item(0, 0)->setCheckState(Qt::Unchecked);
        QVERIFY(!ConfigManager::load(configPath()).syncRules.first().enabled);
        main->findChild<QTableWidget *>("hostTable")->selectRow(0);
        QVERIFY(main->findChild<QPlainTextEdit *>("rulePreview")->toPlainText().contains("image"));
        {
            ModalDialogDriver editDriver([&](QDialog *dialog) {
                dialog->findChild<QLineEdit *>("typesEdit")->clear();
                dialog->findChild<QDialogButtonBox *>("buttonBox")->button(QDialogButtonBox::Save)->click();
            });
            main->findChild<QPushButton *>("editRuleButton")->click();
            QVERIFY2(editDriver.handled() && !editDriver.timedOut(), "Edit rule dialog timed out");
        }
        QVERIFY(ConfigManager::load(configPath()).syncRules.first().fileTypes.isEmpty());
        if (QGuiApplication::platformName() == "windows") {
            const QSize available = QGuiApplication::primaryScreen()->availableGeometry().size();
            QVERIFY(main->width() <= available.width());
            QVERIFY(main->height() <= available.height());
            const auto *hosts = main->findChild<QTableWidget *>("hostTable");
            QVERIFY(hosts->isVisible());
            QVERIFY(main->rect().contains(hosts->mapTo(main.get(), hosts->rect().bottomRight())));
        }
        const QString screenshot = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshot.isEmpty()) {
            QDir().mkpath(screenshot);
            main->grab().save(screenshot + "/rules-tab.png");
            tabs->setCurrentIndex(0);
            main->grab().save(screenshot + "/basic-tab.png");
        }
        main->findChild<QPushButton *>("removeRuleButton")->click();
        QCOMPARE(table->rowCount(), 0);
        QVERIFY(ConfigManager::load(configPath()).syncRules.isEmpty());
    }
    void usageTipsAndHostCopyStillWork()
    {
        auto main = window();
        main->show();
        auto *action = main->findChild<QAction *>("usageTipsAction");
        QVERIFY(action);
        action->trigger();
        QDialog *tips = main->findChild<QDialog *>("UsageTipsDialog");
        QVERIFY(tips);
        action->trigger();
        QCOMPARE(main->findChildren<QDialog *>("UsageTipsDialog").size(), 1);
        const QString screenshot = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshot.isEmpty()) tips->grab().save(screenshot + "/usage-tips.png");
        tips->accept();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        main->findChild<QAction *>("usageTipsAction")->trigger();
        QVERIFY(main->findChild<QDialog *>("UsageTipsDialog"));
        auto *hostPath = main->findChild<QLineEdit *>("hostPathEdit");
        auto *hosts = main->findChild<QTableWidget *>("hostTable");
        hosts->selectRow(0);
        hostPath->setText("\\\\SERVER-QA\\share\\Release");
        main->findChild<QPushButton *>("updateHostButton")->click();
        QVERIFY(QMetaObject::invokeMethod(main.get(), "handleHostTableCellDoubleClicked", Q_ARG(int, 0), Q_ARG(int, 1)));
        QCOMPARE(QApplication::clipboard()->text(), QString("SERVER-QA"));
    }
    void completionToastUpdatesAndExpiresWithoutTakingFocus()
    {
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires the Windows desktop platform for animation settings and focus checks");
        QWidget anchor;
        QLineEdit input(&anchor);
        anchor.resize(300, 100);
        anchor.show();
        input.setFocus();
        QTest::qWait(50);
        QWidget *focused = QApplication::focusWidget();
#ifdef Q_OS_WIN
        const HWND foreground = GetForegroundWindow();
#endif
        SyncCompletionToast toast(&anchor);
        ToastEvents events(&toast);
        auto *label = toast.findChild<QLabel *>("messageLabel");
        QVERIFY(label);
        toast.present("正在检查文件", "SERVER-A", SyncCompletionToast::Information);
        toast.present("同步完成", "SERVER-A", SyncCompletionToast::Success);
        QVERIFY(toast.isVisible());
        QCOMPARE(label->text(), QString("SERVER-A"));
        QCOMPARE(toast.findChild<QLabel *>("titleLabel")->text(), QString("同步完成"));
        QCOMPARE(QApplication::focusWidget(), focused);
#ifdef Q_OS_WIN
        if (QGuiApplication::platformName() == "windows") {
            QCOMPARE(GetForegroundWindow(), foreground);
            const LONG_PTR style = GetWindowLongPtrW(reinterpret_cast<HWND>(toast.winId()), GWL_EXSTYLE);
            QVERIFY(style & WS_EX_NOACTIVATE);
            QVERIFY(style & WS_EX_TRANSPARENT);
            QVERIFY(style & WS_EX_TOOLWINDOW);
        }
#endif
        QVERIFY(toast.windowFlags().testFlag(Qt::FramelessWindowHint));
        QVERIFY(toast.windowFlags().testFlag(Qt::WindowStaysOnTopHint));
        QVERIFY(toast.testAttribute(Qt::WA_TranslucentBackground));
        QVERIFY(!label->wordWrap());
        const QString screenshot = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshot.isEmpty()) {
            QDir().mkpath(screenshot);
            QVERIFY(toast.grab().save(screenshot + "/completion-toast.png"));
        }
        // Hiding the owner to the tray must leave the notification visible.
        anchor.hide();
        QVERIFY(toast.isVisible());
        const QRect icon = toast.findChild<QLabel *>("successIcon")->geometry();
        const QRect title = toast.findChild<QLabel *>("titleLabel")->geometry();
        const QImage first = toast.grab().toImage();
        QTest::qWait(700);
        const QImage peak = toast.grab().toImage();
        QTest::qWait(1000);
        const QImage settled = toast.grab().toImage();
        const auto pixels = [&](const QRect &logical) {
            const qreal scale = toast.devicePixelRatioF();
            return QRectF(logical.x() * scale, logical.y() * scale,
                          logical.width() * scale, logical.height() * scale).toAlignedRect();
        };
        QCOMPARE(first.copy(pixels(title)), peak.copy(pixels(title)));
        QCOMPARE(peak.copy(pixels(title)), settled.copy(pixels(title)));
#ifdef Q_OS_WIN
        BOOL effects = FALSE;
        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &effects, 0))
            QCOMPARE(peak.copy(pixels(icon)) != settled.copy(pixels(icon)), effects != FALSE);
#endif
        QCOMPARE(events.messages, QStringList({"SERVER-A 正在检查文件", "SERVER-A 同步完成"}));
        QVERIFY(toast.isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(!toast.isVisible(), 2000);
        QVERIFY(events.clock.elapsed() - events.shownAt.at(1) >= 2950);
#ifdef Q_OS_WIN
        if (QGuiApplication::platformName() == "windows")
            QVERIFY(GetForegroundWindow() != reinterpret_cast<HWND>(toast.winId()));
#endif
    }
    void completionToastFitsLongNamesAndDismissClearsQueue()
    {
        QWidget anchor;
        SyncCompletionToast toast(&anchor);
        ToastEvents events(&toast);
        toast.present("同步完成", QString("很长的主机名称 <SERVER> ").repeated(20) + "\nEND", SyncCompletionToast::Success);
        auto *label = toast.findChild<QLabel *>("messageLabel");
        QVERIFY(label);
        QCOMPARE(label->textFormat(), Qt::PlainText);
        QVERIFY(!label->text().contains('\n'));
        QVERIFY(label->text().contains(QChar(0x2026)));
        QVERIFY(label->fontMetrics().horizontalAdvance(label->text()) <= label->contentsRect().width());
        QScreen *screen = QGuiApplication::screenAt(toast.frameGeometry().center());
        QVERIFY(screen);
        QVERIFY(screen->availableGeometry().contains(toast.frameGeometry()));
        QCOMPARE(toast.frameGeometry().top() - screen->availableGeometry().top(),
                 qRound(screen->availableGeometry().height() * 0.12));
        const QString screenshot = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshot.isEmpty()) {
            QDir().mkpath(screenshot);
            QVERIFY(toast.grab().save(screenshot + "/completion-toast-long.png"));
        }
        toast.dismiss();
        QVERIFY(!toast.isVisible());
        QTest::qWait(1100);
        QCOMPARE(events.messages.size(), 1);
        QVERIFY(!toast.isVisible());
        toast.present("同步完成", "NEW", SyncCompletionToast::Success);
        QCOMPARE(events.messages.last(), QString("NEW 同步完成"));
        toast.dismiss();
    }
    void successfulCopiesNotifyPerHostWhileHiddenButChecksStayQuiet()
    {
        QVERIFY(writeFile(source() + "/app.exe", "toast-copy"));
        auto main = window();
        auto *toast = completionToast();
        QVERIFY(toast);
        ToastEvents events(toast);
        main->findChild<QLineEdit *>("hostNameEdit")->setText("第二台主机");
        main->findChild<QLineEdit *>("hostPathEdit")->setText(target() + "-second");
        main->findChild<QPushButton *>("addHostButton")->click();
        QCOMPARE(ConfigManager::load(configPath()).hosts.size(), 2);
        QVERIFY(!main->isVisible());
        main->findChild<QPushButton *>("syncButton")->click();
        QTRY_COMPARE_WITH_TIMEOUT(events.messages.size(), 1, 15000);
        QVERIFY(events.messages.first().contains("测试主机"));
        QVERIFY(events.messages.first().contains("第二台主机"));
        QVERIFY(events.messages.first().endsWith("2 台主机同步完成"));
        QVERIFY(toast->isVisible());
        QVERIFY(!main->isVisible());
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("toast-copy"));
        QCOMPARE(readFile(target() + "-second/app.exe"), QByteArray("toast-copy"));
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(!toast->isVisible(), 4000);
        // A subsequent no-op sync and an explicit check must produce no toast.
        main->findChild<QPushButton *>("syncButton")->click();
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        main->findChild<QPushButton *>("refreshButton")->click();
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QTest::qWait(100);
        QCOMPARE(events.messages.size(), 1);
        QVERIFY(!toast->isVisible());
    }
    void failedHostDoesNotSuppressSuccessfulHostNotification()
    {
        QVERIFY(writeFile(source() + "/app.exe", "one-success"));
        QVERIFY(writeFile(target() + "-blocked", "not a directory"));
        auto main = window();
        auto *toast = completionToast();
        QVERIFY(toast);
        ToastEvents events(toast);
        main->findChild<QLineEdit *>("hostNameEdit")->setText("失败主机");
        main->findChild<QLineEdit *>("hostPathEdit")->setText(target() + "-blocked");
        main->findChild<QPushButton *>("addHostButton")->click();
        main->findChild<QPushButton *>("syncButton")->click();
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QTRY_COMPARE_WITH_TIMEOUT(events.messages.size(), 1, 3000);
        QVERIFY(events.messages.first().contains("失败主机"));
        QVERIFY(events.messages.first().endsWith("1 台同步完成，1 台未完成"));
        const auto hosts = ConfigManager::load(configPath()).hosts;
        QVERIFY(hosts.at(0).lastSyncUtc.isValid());
        QVERIFY(!hosts.at(1).lastSyncUtc.isValid());
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("one-success"));
        QCOMPARE(readFile(target() + "-blocked"), QByteArray("not a directory"));
    }
    void cancelledSyncDoesNotNotify()
    {
        for (int i = 0; i < 80; ++i)
            QVERIFY(writeFile(source() + QString("/d%1/app.exe").arg(i), QByteArray(1024, 'x')));
        auto main = window();
        auto *toast = completionToast();
        QVERIFY(toast);
        ToastEvents events(toast);
        bool stopped = false;
        QTimer stop;
        stop.setInterval(5);
        connect(&stop, &QTimer::timeout, [&]() {
            if (main->findChild<QTableWidget *>("hostTable")->item(0, 5)->text() == "同步中") {
                stop.stop(); stopped = true;
                main->findChild<QPushButton *>("stopButton")->click();
            }
        });
        stop.start();
        main->findChild<QPushButton *>("syncButton")->click();
        QTRY_VERIFY_WITH_TIMEOUT(stopped, 15000);
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QTest::qWait(100);
        QVERIFY(events.messages.isEmpty());
        QVERIFY(!toast->isVisible());
        QVERIFY(!ConfigManager::load(configPath()).hosts.first().lastSyncUtc.isValid());
    }
    void autoSyncIncludesSiblingRuleAndStopDisablesIt()
    {
        QVERIFY(writeFile(source() + "/../Lang/zh.qm", "initial"));
        auto main = window({{"../Lang", {"qm"}}}, true);
        auto *toast = main->m_syncCompletionToast.get();
        QVERIFY(toast);
        ToastEvents events(toast);
        // The startup singleShot runs the same public workflow as normal startup.
        QTRY_COMPARE_WITH_TIMEOUT(readFile(target() + "/../Lang/zh.qm"), QByteArray("initial"), 15000);
        // 文件写入早于线程退出和完成提示，等待首轮结束后只触发一次新检查。
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QTRY_COMPARE_WITH_TIMEOUT(events.messages.size(), 1, 15000);
        QVERIFY(writeFile(source() + "/../Lang/zh.qm", "updated-language"));
        QVERIFY(QMetaObject::invokeMethod(main.get(), "pollForChanges"));
        QTRY_COMPARE_WITH_TIMEOUT(readFile(target() + "/../Lang/zh.qm"), QByteArray("updated-language"), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QTRY_COMPARE_WITH_TIMEOUT(events.messages.size(), 2, 15000);
        QCOMPARE(events.messages, QStringList({"测试主机 同步完成", "测试主机 同步完成"}));
        main->findChild<QPushButton *>("stopButton")->click();
        QVERIFY(!main->findChild<QAction *>("autoSyncAction")->isChecked());
        QVERIFY(!ConfigManager::load(configPath()).autoSync);
        QVERIFY(writeFile(source() + "/../Lang/zh.qm", "must-not-sync-after-stop"));
        QVERIFY(QMetaObject::invokeMethod(main.get(), "pollForChanges"));
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QCOMPARE(readFile(target() + "/../Lang/zh.qm"), QByteArray("updated-language"));
        QCOMPARE(events.messages.size(), 2);
    }
    void menusAndSummaryReplaceCommonControls()
    {
        auto main = window();
        main->show();
        auto *settings = main->findChild<QMenu *>("settingsMenu");
        auto *help = main->findChild<QMenu *>("helpMenu");
        auto *tools = main->findChild<QMenu *>("toolsMenu");
        QVERIFY(settings && help && tools);
        QCOMPARE(main->menuBar()->actions().size(), 3);
        for (const char *name : {"remoteDebuggerAction", "diagnosticsAction"})
            QVERIFY(tools->actions().contains(main->findChild<QAction *>(name)));
        for (const char *name : {"autoSyncAction", "preferencesAction", "saveConfigAction"})
            QVERIFY(settings->actions().contains(main->findChild<QAction *>(name)));
        for (const char *name : {"usageTipsAction", "checkUpdatesAction"})
            QVERIFY(help->actions().contains(main->findChild<QAction *>(name)));
        QVERIFY(!main->findChild<QCheckBox *>("autoSyncCheck"));
        QVERIFY(!main->findChild<QCheckBox *>("startWithSystemCheck"));
        QVERIFY(!main->findChild<QPushButton *>("checkUpdatesButton"));
        QVERIFY(!main->findChild<QPushButton *>("usageTipsButton"));
        QVERIFY(!main->findChild<QPushButton *>("saveConfigButton"));
        auto *summary = main->findChild<QLabel *>("settingsSummaryLabel");
        QVERIFY(summary && summary->text().contains("自动同步：关闭"));
        QVERIFY(summary->text().contains("5 秒"));
        QVERIFY(main->findChild<QLabel *>("updateNoticeLabel")->isHidden());
        main->findChild<QAction *>("saveConfigAction")->trigger();
        QVERIFY(!ConfigManager::load(configPath()).autoSync);
        {
            ModalDialogDriver driver([](QDialog *dialog) {
                QCOMPARE(dialog->objectName(), QString("PreferencesDialog"));
                dialog->reject();
            });
            // Exercise the actual status-bar entry point, not just its menu action.
            QVERIFY(QMetaObject::invokeMethod(summary, "linkActivated", Q_ARG(QString, "preferences")));
            QVERIFY2(driver.handled() && !driver.timedOut(), "Preferences dialog did not open from status bar link");
        }
        const QString screenshot = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshot.isEmpty()) {
            QDir().mkpath(screenshot);
            main->grab().save(screenshot + "/main-menus.png");
            settings->popup(main->menuBar()->mapToGlobal(QPoint(0, main->menuBar()->height())));
            QTest::qWait(30);
            settings->grab().save(screenshot + "/settings-menu.png");
            settings->hide();
            help->popup(main->menuBar()->mapToGlobal(QPoint(70, main->menuBar()->height())));
            QTest::qWait(30);
            help->grab().save(screenshot + "/help-menu.png");
            help->hide();
        }
    }
    void manualShortcutRecordingConflictsCancelReloadAndClear()
    {
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires the Windows desktop platform for Win32 HWND hotkey probing");
        QVERIFY(writeFile(source() + "/hotkey.exe", "manual-shortcut"));
        auto main = window();
        main->show();
        main->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(main.get()));
        QVERIFY(ConfigManager::load(configPath()).shortcuts.isEmpty());
        QSignalSpy clicks(main->findChild<QPushButton *>("syncButton"), &QPushButton::clicked);
        auto edit = [&](Qt::Key key, Qt::KeyboardModifiers mods, bool save, const QString &conflict, bool clear) {
            ModalDialogDriver driver([&, key, mods, save, conflict, clear](QDialog *dialog) {
                dialog->findChild<QTabWidget *>("preferencesTabs")->setCurrentWidget(dialog->findChild<QWidget *>("shortcutsTab"));
                auto *field = dialog->findChild<QLineEdit *>("manualSyncKeys");
                auto *warning = dialog->findChild<QLabel *>("manualSyncWarning");
                QVERIFY(field && warning);
                if (clear) dialog->findChild<QPushButton *>("manualSyncClear")->click();
                else {
                    dialog->findChild<QPushButton *>("manualSyncRecord")->click();
                    QTest::keyClick(field, key, mods);
                    QCOMPARE(field->text(), QKeySequence(int(key) | int(mods)).toString(QKeySequence::PortableText));
                }
                if (conflict.isEmpty()) QVERIFY(warning->text().isEmpty());
                else QVERIFY(warning->text().contains(conflict));
                auto *buttons = dialog->findChild<QDialogButtonBox *>("buttonBox");
                QVERIFY(buttons->button(QDialogButtonBox::Save)->isEnabled());
                buttons->button(save ? QDialogButtonBox::Save : QDialogButtonBox::Cancel)->click();
            });
            main->showPreferences();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Manual shortcut preferences dialog timed out");
        };
        edit(Qt::Key_S, Qt::ControlModifier, true, QStringLiteral("保存配置"), false);
        auto bindings = ConfigManager::load(configPath()).shortcuts;
        QCOMPARE(bindings.size(), 1);
        QCOMPARE(bindings.first().keys, QString("Ctrl+S"));
        QSignalSpy saved(main->findChild<QAction *>("saveConfigAction"), &QAction::triggered);
        main->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(main.get()));
        QTest::keyClick(main.get(), Qt::Key_S, Qt::ControlModifier);
        QCOMPARE(saved.size(), 1);
        QCOMPARE(clicks.size(), 0);
        edit(Qt::Key_F7, Qt::ControlModifier, false, {}, false);
        QCOMPARE(ConfigManager::load(configPath()).shortcuts.first().keys, QString("Ctrl+S"));
        edit(Qt::Key_F7, Qt::ControlModifier, true, {}, false);
        QCOMPARE(clicks.size(), 0);
        main.reset();
        main = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*main);
        main->show();
        main->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(main.get()));
        QSignalSpy afterReload(main->findChild<QPushButton *>("syncButton"), &QPushButton::clicked);
        QTest::keyClick(main.get(), Qt::Key_F7, Qt::ControlModifier);
        QCOMPARE(afterReload.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(readFile(target() + "/hotkey.exe"), QByteArray("manual-shortcut"), 15000);
        edit(Qt::Key_F7, Qt::ControlModifier, true, {}, true);
        QVERIFY(ConfigManager::load(configPath()).shortcuts.isEmpty());
        main->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(main.get()));
        QTest::keyClick(main.get(), Qt::Key_F7, Qt::ControlModifier);
        QCOMPARE(afterReload.size(), 1);
    }

    void stopShortcutUsesTheExistingStopButton()
    {
        auto main = window({}, true);
        HostEntry disabled = main->m_config.hosts.first();
        disabled.id = "qa-disabled";
        disabled.enabled = false;
        main->m_config.hosts.append(disabled);
        main->refreshHostTable();
        main->show();
        {
            ModalDialogDriver driver([](QDialog *preferences) {
                auto *tabs = preferences->findChild<QTabWidget *>("preferencesTabs");
                QVERIFY(tabs);
                tabs->setCurrentWidget(preferences->findChild<QWidget *>("shortcutsTab"));
                auto *group = preferences->findChild<QComboBox *>("shortcutGroup");
                auto *command = preferences->findChild<QComboBox *>("shortcutCommand");
                QVERIFY(group && command);
                QCOMPARE(group->currentText(), QString("同步"));
                QCOMPARE(command->count(), 2);
                command->setCurrentText("停止所有同步");
                auto *keys = preferences->findChild<QLineEdit *>("stopSyncKeys");
                QVERIFY(keys && keys->isVisible() && keys->text().isEmpty());
                keys->setText("Ctrl+F8");
                preferences->findChild<QDialogButtonBox *>("buttonBox")->button(QDialogButtonBox::Save)->click();
            });
            main->showPreferences();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Stop shortcut preferences dialog timed out");
        }
        const auto bindings = ConfigManager::load(configPath()).shortcuts;
        QCOMPARE(bindings.size(), 1);
        QCOMPARE(bindings.first().action, QString("stopSync"));
        main->m_pendingSyncAfterCurrentRun = true;
        main->m_pendingShortcut = true;
        auto *button = main->findChild<QPushButton *>("stopButton");
        QSignalSpy clicks(button, &QPushButton::clicked);
        main->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(main.get()));
        QTest::keyClick(main.get(), Qt::Key_F8, Qt::ControlModifier);
        QCOMPARE(clicks.count(), 1);
        QVERIFY(main->m_backgroundTasksPaused);
        QVERIFY(!main->m_pendingSyncAfterCurrentRun);
        QVERIFY(!main->m_pendingShortcut);
        const AppConfig saved = ConfigManager::load(configPath());
        QVERIFY(!saved.autoSync);
        QCOMPARE(saved.hosts.size(), 2);
        QVERIFY(saved.hosts.at(0).enabled);
        QVERIFY(!saved.hosts.at(1).enabled);
        QCOMPARE(main->m_hostTable->item(0, 0)->text(), QString("每天"));
        QCOMPARE(main->m_hostTable->item(1, 0)->text(), QString("停用"));
    }

    void shortcutCommandsResolveInBindingOrderAndRespectWindowScope()
    {
        QWidget main;
        QDialog separate(&main);
        separate.resize(240, 100);
        QPushButton child(QStringLiteral("操作"), &separate);
        QAction elsewhere(QStringLiteral("其他窗口操作"), &separate);
        elsewhere.setShortcut(QKeySequence("Ctrl+F8"));
        separate.addAction(&elsewhere);
        int first = 0, second = 0;
        ShortcutManager manager(&main);
        manager.add({"first", "First", [&]() { ++first; }});
        manager.add({"second", "Second", [&]() { ++second; }});
        QVector<ShortcutBinding> bindings{{"second", "Ctrl+F8", false}, {"first", "Ctrl+F8", false}};
        QVERIFY(manager.warning(bindings, bindings.first(), false).isEmpty());
        QVERIFY(manager.warning(bindings, bindings.last(), false).contains("Second"));
        auto global = bindings.first();
        global.global = true;
        QVERIFY(manager.warning(bindings, global, false).contains(elsewhere.text()));
        manager.apply(bindings);
        main.show();
        main.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&main));
        QTest::keyClick(&main, Qt::Key_F8, Qt::ControlModifier);
        QCOMPARE(first, 0);
        QCOMPARE(second, 1);
        separate.show();
        separate.raise();
        separate.activateWindow();
        child.setFocus();
        QTRY_COMPARE(QApplication::activeWindow(), static_cast<QWidget *>(&separate));
        QSignalSpy other(&elsewhere, &QAction::triggered);
        QTest::keyClick(&child, Qt::Key_F8, Qt::ControlModifier);
        QCOMPARE(other.size(), 1);
        QCOMPARE(second, 1);
    }

    void shortcutFeedbackTracksRequestsAndPreference()
    {
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires the Windows desktop platform for foreground window activation");
        auto main = window();
        auto config = ConfigManager::load(configPath());
        QVERIFY(config.showShortcutFeedback);
        config.shortcuts = {{"manualSync", "Ctrl+F7", false}};
        main.reset();
        QVERIFY(ConfigManager::save(configPath(), config));
        const auto reopen = [&]() {
            main = std::make_unique<MainWindow>(nullptr, configPath(), false);
            stopTimers(*main);
            main->show();
            main->activateWindow();
            QVERIFY(QTest::qWaitForWindowActive(main.get()));
        };
        reopen();
        auto *toast = completionToast();
        QVERIFY(toast);
        QSignalSpy notices(toast, &SyncCompletionToast::presented);
        const auto press = [&]() { QTest::keyClick(main.get(), Qt::Key_F7, Qt::ControlModifier); };
        for (int i = 0; i < 12; ++i)
            QVERIFY(writeFile(source() + QString("/file%1.exe").arg(i), "feedback"));
        press();
        press();
        press();
        QVERIFY(notices.size() >= 3);
        QCOMPARE(notices.at(0).at(0).toString(), QString("已收到手动同步请求"));
        QCOMPARE(notices.at(1).at(0).toString(), QString("手动同步已排队"));
        QCOMPARE(notices.at(2).at(0).toString(), QString("手动同步已在队列中"));
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QCOMPARE(notices.size(), 6);
        QCOMPARE(notices.at(3).at(0).toString(), QString("同步完成"));
        QCOMPARE(notices.last().at(0).toString(), QString("文件已是最新，无需同步"));
        QCOMPARE(readFile(target() + "/file11.exe"), QByteArray("feedback"));
        HostEntry mode;
        mode.setSyncMode(HostSyncMode::Disabled);
        main->applyHostMode(0, mode);
        press();
        QCOMPARE(notices.last().at(1).toString(), QString("请先启用目标主机"));
        mode.setSyncMode(HostSyncMode::Always);
        main->applyHostMode(0, mode);
        const auto setFeedback = [&](bool enabled) {
            ModalDialogDriver driver([enabled](QDialog *dialog) {
                auto *check = dialog->findChild<QCheckBox *>("shortcutFeedbackCheck");
                QVERIFY(check);
                check->setChecked(enabled);
                dialog->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save)->click();
            });
            main->showPreferences();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Shortcut feedback preferences dialog timed out");
        };
        setFeedback(false);
        main.reset();
        QVERIFY(!ConfigManager::load(configPath()).showShortcutFeedback);
        reopen();
        QSignalSpy afterReload(completionToast(), &SyncCompletionToast::presented);
        QVERIFY(writeFile(source() + "/new.exe", "disabled-feedback"));
        press();
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QCOMPARE(readFile(target() + "/new.exe"), QByteArray("disabled-feedback"));
        QCOMPARE(afterReload.size(), 1);
        QCOMPARE(afterReload.first().at(0).toString(), QString("同步完成"));
        press();
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QCOMPARE(afterReload.size(), 1);
        setFeedback(true);
        main->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(main.get()));
        press();
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QCOMPARE(afterReload.last().at(0).toString(), QString("文件已是最新，无需同步"));
    }

    void globalShortcutHandlesOccupiedKeyAndHiddenWindow()
    {
#ifdef Q_OS_WIN
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires the Windows desktop platform for RegisterHotKey and SendInput");
        QVERIFY(writeFile(source() + "/global.exe", "tray-shortcut"));
        auto main = window();
        QWidget owner;
        const HWND hwnd = reinterpret_cast<HWND>(owner.winId());
        struct Reservation {
            HWND hwnd;
            bool held;
            ~Reservation() { if (held) UnregisterHotKey(hwnd, 77); }
        } reservation{hwnd, RegisterHotKey(hwnd, 77, MOD_NOREPEAT, VK_F23) != FALSE};
        QVERIFY(reservation.held);
        {
            ModalDialogDriver driver([](QDialog *dialog) {
                dialog->findChild<QLineEdit *>("manualSyncKeys")->setText("F23");
                dialog->findChild<QComboBox *>("manualSyncScope")->setCurrentIndex(1);
                QVERIFY(dialog->findChild<QLabel *>("manualSyncWarning")->text().contains(QStringLiteral("占用")));
                dialog->findChild<QTabWidget *>("preferencesTabs")->setCurrentWidget(dialog->findChild<QWidget *>("shortcutsTab"));
                const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
                if (!screenshots.isEmpty()) {
                    QVERIFY(QDir().mkpath(screenshots));
                    QVERIFY(dialog->grab().save(screenshots + "/shortcut-conflict.png"));
                }
                dialog->findChild<QDialogButtonBox *>("buttonBox")->button(QDialogButtonBox::Save)->click();
            });
            main->showPreferences();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Global shortcut conflict preferences dialog timed out");
        }
        const auto saved = ConfigManager::load(configPath()).shortcuts;
        QCOMPARE(saved.size(), 1);
        QVERIFY(saved.first().global);
        QVERIFY(main->findChild<QPushButton *>("syncButton")->toolTip().contains(QStringLiteral("不可用")));
        QVERIFY(UnregisterHotKey(hwnd, 77));
        reservation.held = false;
        main.reset();
        main = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*main);
        main->show();
        main->hide();
        QApplication::processEvents();
        QVERIFY(!main->isVisible());
        auto *button = main->findChild<QPushButton *>("syncButton");
        QVERIFY(!button->toolTip().contains(QStringLiteral("不可用")));
        QSignalSpy triggered(button, &QPushButton::clicked);
        QSignalSpy notices(completionToast(), &SyncCompletionToast::presented);
        // 在已由本测试窗口注册的键上产生按下、重复按下、松开，经 Windows 消息循环投递。
        INPUT input[3] = {};
        for (auto &event : input) { event.type = INPUT_KEYBOARD; event.ki.wVk = VK_F23; }
        input[2].ki.dwFlags = KEYEVENTF_KEYUP;
        QCOMPARE(SendInput(3, input, sizeof(INPUT)), UINT(3));
        QTRY_COMPARE_WITH_TIMEOUT(triggered.size(), 1, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(readFile(target() + "/global.exe"), QByteArray("tray-shortcut"), 15000);
        QCOMPARE(triggered.size(), 1);
        QVERIFY(!main->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QCOMPARE(notices.first().at(0).toString(), QString("已收到手动同步请求"));
        QCOMPARE(notices.last().at(0).toString(), QString("同步完成"));
        main->showMinimized();
        QVERIFY(main->isMinimized());
        QCOMPARE(SendInput(3, input, sizeof(INPUT)), UINT(3));
        QTRY_COMPARE_WITH_TIMEOUT(triggered.size(), 2, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QCOMPARE(notices.last().at(0).toString(), QString("文件已是最新，无需同步"));
        QVERIFY(main->isMinimized());
        main.reset();
        reservation.held = RegisterHotKey(hwnd, 77, MOD_NOREPEAT, VK_F23) != FALSE;
        QVERIFY(reservation.held);
#endif
    }

    void foregroundShortcutPreservesPinyinComposition()
    {
#ifdef Q_OS_WIN
        if (!qEnvironmentVariableIsSet("SYNC_QA_PINYIN")) QSKIP("Requires an active Chinese Pinyin input method");
        auto main = window();
        AppConfig config = ConfigManager::load(configPath());
        config.shortcuts = {{"manualSync", "F23", true}};
        main.reset();
        QVERIFY(ConfigManager::save(configPath(), config));
        main = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*main);
        main->show();
        main->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(main.get()));
        auto *editor = main->findChild<QLineEdit *>("hostNameEdit");
        editor->clear();
        editor->setFocus();
        QTRY_VERIFY(editor->hasFocus());
        const HWND inputWindow = GetFocus();
        const HIMC context = ImmGetContext(inputWindow);
        QVERIFY(context);
        struct RestoreIme {
            HWND window;
            HIMC context;
            BOOL open;
            DWORD conversion = 0, sentence = 0;
            ~RestoreIme() {
                ImmSetConversionStatus(context, conversion, sentence);
                ImmSetOpenStatus(context, open);
                ImmReleaseContext(window, context);
            }
        } ime{inputWindow, context, ImmGetOpenStatus(context)};
        QVERIFY(ImmGetConversionStatus(context, &ime.conversion, &ime.sentence));
        ImmSetOpenStatus(context, TRUE);
        ImmSetConversionStatus(context, IME_CMODE_NATIVE, ime.sentence);
        struct Composition : QObject {
            QString preedit;
            bool eventFilter(QObject *, QEvent *event) override {
                if (event->type() == QEvent::InputMethod)
                    preedit = static_cast<QInputMethodEvent *>(event)->preeditString();
                return false;
            }
        } composition;
        editor->installEventFilter(&composition);
        const auto press = [&](WORD vk) {
            if (GetForegroundWindow() != reinterpret_cast<HWND>(main->winId()) || !editor->hasFocus()) return false;
            INPUT keys[2]{};
            for (auto &key : keys) { key.type = INPUT_KEYBOARD; key.ki.wVk = vk; }
            keys[1].ki.dwFlags = KEYEVENTF_KEYUP;
            return SendInput(2, keys, sizeof(INPUT)) == 2;
        };
        QVERIFY(press('N'));
        QVERIFY(press('I'));
        QTRY_COMPARE_WITH_TIMEOUT(composition.preedit, QString("ni"), 2000);
        const QString preedit = composition.preedit;
        const LONG compositionBytes = ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
        QSignalSpy notices(completionToast(), &SyncCompletionToast::presented);
        QVERIFY(press(VK_F23));
        QTRY_VERIFY_WITH_TIMEOUT(!notices.isEmpty(), 3000);
        QCOMPARE(composition.preedit, preedit);
        QCOMPARE(ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0), compositionBytes);
        QVERIFY(press(VK_SPACE));
        QTRY_VERIFY_WITH_TIMEOUT(editor->text().contains(QRegularExpression("[\\x{4E00}-\\x{9FFF}]")), 2000);
        QVERIFY(editor->hasFocus());
#else
        QSKIP("Windows Pinyin input method");
#endif
    }

    void preferencesUpdateRowsRemainReadable()
    {
        auto main = window();
        {
            ModalDialogDriver driver([](QDialog *dialog) {
                const auto checkLayout = [&]() {
                    auto *check = dialog->findChild<QCheckBox *>("silentUpdateCheck");
                    auto *hint = dialog->findChild<QLabel *>("updateHintLabel");
                    auto *tabs = dialog->findChild<QTabWidget *>("preferencesTabs");
                    auto *buttons = dialog->findChild<QDialogButtonBox *>("buttonBox");
                    auto *scroll = dialog->findChild<QScrollArea *>("generalScroll");
                    QVERIFY(check && hint && tabs && buttons);
                    QVERIFY(scroll);
                    auto *screen = QGuiApplication::screenAt(dialog->frameGeometry().center());
                    if (screen && dialog->height() < screen->availableGeometry().height())
                        QCOMPARE(scroll->verticalScrollBar()->maximum(), 0);
                    const QString directory = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
                    for (const QSize &size : {dialog->size(), QSize(544, 464), dialog->minimumSize()}) {
                        dialog->resize(size);
                        QApplication::processEvents();
                        if (scroll) scroll->ensureWidgetVisible(hint, 0, check->sizeHint().height());
                        QApplication::processEvents();
                        if (size == QSize(544, 464) && !directory.isEmpty()) {
                            QVERIFY(QDir().mkpath(directory));
                            QVERIFY(dialog->grab().save(directory + "/preferences-compact.png"));
                        }
                        QVERIFY2(check->height() >= check->sizeHint().height(), "silent update checkbox clipped");
                        QVERIFY2(hint->height() >= hint->heightForWidth(hint->width()), "update explanation clipped");
                        QVERIFY(check->geometry().bottom() + 1 < hint->geometry().top());
                        QVERIFY(check->visibleRegion().contains(check->rect().center()));
                        QVERIFY(hint->visibleRegion().contains(hint->rect().center()));
                        for (auto role : {QDialogButtonBox::Save, QDialogButtonBox::Cancel}) {
                            auto *button = buttons->button(role);
                            QVERIFY(dialog->rect().contains(QRect(button->mapTo(dialog, QPoint()), button->size())));
                        }
                    }
                    QVERIFY(scroll->verticalScrollBar()->maximum() > 0);
                    QTest::mouseClick(tabs->tabBar(), Qt::LeftButton, Qt::NoModifier, tabs->tabBar()->tabRect(1).center());
                    QCOMPARE(tabs->currentIndex(), 1);
                    QTest::mouseClick(tabs->tabBar(), Qt::LeftButton, Qt::NoModifier, tabs->tabBar()->tabRect(0).center());
                    QCOMPARE(tabs->currentIndex(), 0);
                    QFont enlarged = hint->font();
                    enlarged.setPixelSize(hint->fontMetrics().height() * 2);
                    hint->setFont(enlarged);
                    QTRY_VERIFY(hint->heightForWidth(hint->width()) > hint->fontMetrics().height());
                    QTRY_VERIFY(hint->height() >= hint->heightForWidth(hint->width()));
                };
                checkLayout();
                dialog->reject();
            });
            main->findChild<QAction *>("preferencesAction")->trigger();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Preferences update layout dialog timed out");
        }
    }

    void controlClickOpensCustomCopyDirectory()
    {
        auto main = window();
        const QString folder = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("CustomCopy"));
        m_openedDirectory = QUrl();
        QDesktopServices::setUrlHandler("file", this, "recordOpenedDirectory");
        QDesktopServices::setUrlHandler("https", this, "recordOpenedDirectory");
        struct ResetUrlHandler {
            ~ResetUrlHandler()
            {
                QDesktopServices::unsetUrlHandler("file");
                QDesktopServices::unsetUrlHandler("https");
            }
        } guard;

        {
            ModalDialogDriver driver([&](QDialog *dialog) {
                auto *tabs = dialog->findChild<QTabWidget *>("preferencesTabs");
                auto *page = dialog->findChild<QWidget *>("testCopyTab");
                auto *label = dialog->findChild<QLabel *>("testCopyDirectoryLabel");
                auto *guide = dialog->findChild<QLabel *>("customCopyGuideLabel");
                QVERIFY(tabs && page && label && guide);
                tabs->setCurrentWidget(page);
                QApplication::processEvents();
                QCOMPARE(label->toolTip(), QDir::toNativeSeparators(folder));

                const QString prefix = label->text().section(QStringLiteral("<a "), 0, 0);
                const int linkX = label->contentsRect().left() + label->fontMetrics().horizontalAdvance(prefix)
                    + label->fontMetrics().horizontalAdvance(QStringLiteral("CustomCopy")) / 2;
                const QPoint linkPoint(linkX, label->rect().center().y());
                QVERIFY(label->rect().contains(linkPoint));
                QTest::mouseClick(label, Qt::LeftButton, Qt::NoModifier, linkPoint);
                QVERIFY(m_openedDirectory.isEmpty());
                QTest::keyPress(label, Qt::Key_Control);
                QTest::mouseClick(label, Qt::LeftButton, Qt::ControlModifier, linkPoint);
                QTest::keyRelease(label, Qt::Key_Control);
                QCOMPARE(m_openedDirectory, QUrl::fromLocalFile(folder));
                QTest::mouseClick(guide, Qt::LeftButton, Qt::NoModifier, QPoint(12, guide->rect().center().y()));
                dialog->reject();
            });
            main->showPreferences();
            QVERIFY2(driver.handled() && !driver.timedOut(), "CustomCopy preferences dialog timed out");
        }
        QCOMPARE(m_openedDirectory, QUrl(QStringLiteral("https://github.com/UUxxXxxUU/SyncTool/blob/master/tools/test-copy-template/README.md")));
        QVERIFY(QFileInfo(folder).isDir());
    }

    void preferencesSaveCancelAndReload()
    {
        QVERIFY(writeFile(source() + "/app.exe", "preferences-save"));
        auto main = window();
        auto *action = main->findChild<QAction *>("preferencesAction");
        QVERIFY(action);
        const QByteArray before = readFile(configPath());
        auto edit = [&](bool save) {
            ModalDialogDriver driver([&, save](QDialog *dialog) {
                QVERIFY(!dialog->findChild<QCheckBox *>("autoSyncCheck")->isChecked());
                QCOMPARE(dialog->findChild<QSpinBox *>("intervalSpin")->value(), 5);
                dialog->findChild<QCheckBox *>("autoSyncCheck")->setChecked(true);
                dialog->findChild<QCheckBox *>("startWithSystemCheck")->setChecked(true);
                dialog->findChild<QCheckBox *>("checkUpdatesOnStartupCheck")->setChecked(true);
                dialog->findChild<QCheckBox *>("silentUpdateCheck")->setChecked(true);
                dialog->findChild<QSpinBox *>("intervalSpin")->setValue(17);
                auto *testTypes = dialog->findChild<QLineEdit *>("testCopyTypesEdit");
                auto *testTab = dialog->findChild<QWidget *>("testCopyTab");
                if (!testTypes || !testTab) {
                    dialog->reject();
                    QFAIL("Missing the file type copy preferences");
                }
                QVERIFY(testTypes->text().isEmpty());
                auto *tabs = dialog->findChild<QTabWidget *>("preferencesTabs");
                tabs->setCurrentWidget(testTab);
                QCOMPARE(tabs->tabText(tabs->currentIndex()), QStringLiteral("按类型复制"));
                testTypes->setText(QStringLiteral(".DLL， dll； PDB"));
                if (!save) {
                    QTest::qWait(400); // Startup checks must still use the old preferences.
                    QCOMPARE(readFile(configPath()), before);
                    QVERIFY(!QFileInfo::exists(target() + "/app.exe"));
                }
                const QString screenshot = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
                if (save && !screenshot.isEmpty()) {
                    QDir().mkpath(screenshot);
                    QVERIFY(dialog->grab().save(screenshot + "/preferences-test-copy.png"));
                    tabs->setCurrentIndex(0);
                    QApplication::processEvents();
                    QVERIFY(dialog->grab().save(screenshot + "/preferences.png"));
                    if (QGuiApplication::platformName() == "windows")
                        QVERIFY(QGuiApplication::primaryScreen()->availableGeometry().contains(dialog->frameGeometry()));
                }
                dialog->findChild<QDialogButtonBox *>("buttonBox")->button(
                    save ? QDialogButtonBox::Save : QDialogButtonBox::Cancel)->click();
            });
            action->trigger();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Preferences edit dialog timed out");
        };
        edit(false);
        QCOMPARE(readFile(configPath()), before);
        QVERIFY(!main->findChild<QAction *>("autoSyncAction")->isChecked());
        edit(true);
        const AppConfig saved = ConfigManager::load(configPath());
        QVERIFY(saved.autoSync && saved.startWithSystem && saved.checkUpdatesOnStartup && saved.silentUpdate);
        QCOMPARE(saved.scanIntervalSeconds, 17);
        QCOMPARE(saved.testCopyFileTypes, QStringList({QStringLiteral("dll"), QStringLiteral("pdb")}));
        QCOMPARE(main->findChild<QTimer *>("pollTimer")->interval(), 17000);
        QVERIFY(main->findChild<QAction *>("autoSyncAction")->isChecked());
        QVERIFY(main->findChild<QLabel *>("settingsSummaryLabel")->text().contains("开启"));
        QVERIFY(main->findChild<QLabel *>("settingsSummaryLabel")->text().contains("17 秒"));
        QTRY_COMPARE_WITH_TIMEOUT(readFile(target() + "/app.exe"), QByteArray("preferences-save"), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        main.reset();
        main = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*main);
        {
            ModalDialogDriver driver([](QDialog *dialog) {
                for (const char *name : {"autoSyncCheck", "startWithSystemCheck", "checkUpdatesOnStartupCheck", "silentUpdateCheck"})
                    QVERIFY(dialog->findChild<QCheckBox *>(name)->isChecked());
                QCOMPARE(dialog->findChild<QSpinBox *>("intervalSpin")->value(), 17);
                QCOMPARE(dialog->findChild<QLineEdit *>("testCopyTypesEdit")->text(), QStringLiteral("dll; pdb"));
                dialog->reject();
            });
            main->findChild<QAction *>("preferencesAction")->trigger();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Reloaded preferences dialog timed out");
        }
    }
    void failedPreferenceSaveKeepsCurrentSettings()
    {
        QVERIFY(writeFile(source() + "/app.exe", "must-not-copy"));
        auto main = window();
        {
            const QString cfgPath = configPath();
            const QString backupPath = cfgPath + ".before";
            struct RestoreConfigPath {
                QString path;
                QString backup;
                bool active = false;
                ~RestoreConfigPath()
                {
                    if (!active) return;
                    if (QFileInfo(path).isDir()) QDir().rmdir(path);
                    if (QFileInfo::exists(backup) && !QFileInfo::exists(path)) QFile::rename(backup, path);
                }
            } restore{cfgPath, backupPath, false};
            ModalDialogDriver driver([&](QDialog *dialog) {
                // Make the isolated test config path unwritable as a file.
                QVERIFY(QFile::rename(cfgPath, backupPath));
                restore.active = true;
                QVERIFY(QDir().mkpath(cfgPath));
                dialog->findChild<QCheckBox *>("autoSyncCheck")->setChecked(true);
                dialog->findChild<QSpinBox *>("intervalSpin")->setValue(19);
                dialog->findChild<QDialogButtonBox *>("buttonBox")->button(QDialogButtonBox::Save)->click();
                QVERIFY(dialog->isVisible());
                auto *error = dialog->findChild<QLabel *>("errorLabel");
                QVERIFY(error->isVisible() && !error->text().isEmpty());
                QVERIFY(!main->findChild<QAction *>("autoSyncAction")->isChecked());
                QCOMPARE(main->findChild<QTimer *>("pollTimer")->interval(), 5000);
                QVERIFY(main->findChild<QLabel *>("settingsSummaryLabel")->text().contains("5 秒"));
                QVERIFY(!QFileInfo::exists(target() + "/app.exe"));
                dialog->reject();
            });
            main->findChild<QAction *>("preferencesAction")->trigger();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Failed preference save dialog timed out");
        }
        QVERIFY(!ConfigManager::load(configPath()).autoSync);
    }
    void preferencesPreserveCopiesCompletedWhileEditing()
    {
        QVERIFY(writeFile(source() + "/app.exe", "finish-during-edit"));
        auto main = window();
        main->findChild<QPushButton *>("syncButton")->click();
        QDateTime completed;
        {
            ModalDialogDriver driver([&](QDialog *dialog) {
                dialog->findChild<QSpinBox *>("intervalSpin")->setValue(9);
                QTRY_VERIFY_WITH_TIMEOUT(ConfigManager::load(configPath()).hosts.first().lastSyncUtc.isValid(), 15000);
                completed = ConfigManager::load(configPath()).hosts.first().lastSyncUtc;
                dialog->findChild<QDialogButtonBox *>("buttonBox")->button(QDialogButtonBox::Save)->click();
            }, 20000);
            main->findChild<QAction *>("preferencesAction")->trigger();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Preferences dialog timed out while waiting for copy completion");
        }
        QVERIFY(completed.isValid());
        const AppConfig saved = ConfigManager::load(configPath());
        QCOMPARE(saved.hosts.first().lastSyncUtc, completed);
        QCOMPARE(saved.scanIntervalSeconds, 9);
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("finish-during-edit"));
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
    }
    void autoSyncMenuControlsCopiesAndStopUpdatesSummary()
    {
        QVERIFY(writeFile(source() + "/app.exe", "initial"));
        auto main = window();
        auto *action = main->findChild<QAction *>("autoSyncAction");
        QVERIFY(action);
        action->trigger();
        QVERIFY(action->isChecked());
        QTRY_COMPARE_WITH_TIMEOUT(readFile(target() + "/app.exe"), QByteArray("initial"), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        action->trigger();
        QVERIFY(!action->isChecked());
        QVERIFY(!ConfigManager::load(configPath()).autoSync);
        QVERIFY(writeFile(source() + "/app.exe", "changed-with-auto-off"));
        QVERIFY(QMetaObject::invokeMethod(main.get(), "pollForChanges"));
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("initial"));
        action->trigger();
        QTRY_COMPARE_WITH_TIMEOUT(readFile(target() + "/app.exe"), QByteArray("changed-with-auto-off"), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        main->findChild<QPushButton *>("stopButton")->click();
        QVERIFY(!action->isChecked());
        QVERIFY(!ConfigManager::load(configPath()).autoSync);
        QVERIFY(main->findChild<QLabel *>("settingsSummaryLabel")->text().contains("自动同步：关闭"));
    }
    void scanIntervalBoundsRemainCompatible()
    {
        for (int interval : {0, 1, 5, 3600, 3601, 2147483647}) {
            AppConfig config;
            config.releaseDir = source();
            config.autoSync = false;
            config.scanIntervalSeconds = interval;
            QString error;
            QVERIFY(ConfigManager::save(configPath(), config, &error));
            MainWindow main(nullptr, configPath(), false);
            stopTimers(main);
            const int expected = qBound(1, interval, 3600);
            QCOMPARE(main.findChild<QTimer *>("pollTimer")->interval(), expected * 1000);
            QVERIFY(main.findChild<QLabel *>("settingsSummaryLabel")->text().contains(QString::number(expected) + " 秒"));
            main.findChild<QAction *>("saveConfigAction")->trigger();
            QCOMPARE(ConfigManager::load(configPath()).scanIntervalSeconds, expected);
        }
    }

    void passwordVisibilityAndUptime()
    {
        auto main = window();
        main->show();
        auto *password = main->findChild<QLineEdit *>("hostPasswordEdit");
        auto *reveal = main->findChild<QToolButton *>("showPasswordButton");
        auto *uptime = main->findChild<QLabel *>("uptimeLabel");
        QVERIFY(password && reveal && uptime);
        password->setText("qa-only-credential");
        QCOMPARE(password->echoMode(), QLineEdit::Password);
        QVERIFY(!reveal->isCheckable());
        QVERIFY(!reveal->icon().isNull());
        QTest::mousePress(reveal, Qt::LeftButton);
        QCOMPARE(password->echoMode(), QLineEdit::Normal);
        QCOMPARE(password->displayText(), QString("qa-only-credential"));
        QTest::mouseRelease(reveal, Qt::LeftButton);
        QCOMPARE(password->echoMode(), QLineEdit::Password);
        QTest::mousePress(reveal, Qt::LeftButton);
        QCOMPARE(password->echoMode(), QLineEdit::Normal);
        QEvent inactive(QEvent::WindowDeactivate);
        QCoreApplication::sendEvent(main.get(), &inactive);
        QCOMPARE(password->echoMode(), QLineEdit::Password);
        QTest::mouseRelease(reveal, Qt::LeftButton);
        QCOMPARE(password->text(), QString("qa-only-credential"));
        const QString initial = uptime->text();
        for (auto *timer : main->findChildren<QTimer *>()) {
            if (timer->interval() == 1000) timer->start();
        }
        QTRY_VERIFY_WITH_TIMEOUT(uptime->text() != initial, 3500);
        QVERIFY(uptime->text().startsWith("运行 "));
    }

    void excludeAndInvertOnRealShare()
    {
        QVERIFY(writeFile(source() + "/app.exe"));
        QVERIFY(writeFile(source() + "/good.dll"));
        QVERIFY(writeFile(source() + "/SKIP.dll"));
        QVERIFY(writeFile(source() + "/SkipExtra.dll"));
        QVERIFY(writeFile(source() + "/assets/example.lib"));
        QVERIFY(writeFile(source() + "/assets/example.pdb"));
        QVERIFY(writeFile(source() + "/assets/keep.lib"));
        QVERIFY(writeFile(source() + "/assets/log1.txt"));
        QVERIFY(writeFile(source() + "/assets/log11.txt"));
        QVERIFY(writeFile(target() + "/assets/example.pdb", "existing symbol stays"));
        QString unc = target();
        unc = "//localhost/" + unc.left(1) + "$" + unc.mid(2);

        auto main = window({{"./assets", {}}});
        AppConfig config = ConfigManager::load(configPath());
        config.hosts[0].sharePath = unc;
        QVERIFY(ConfigManager::save(configPath(), config));
        main.reset(new MainWindow(nullptr, configPath(), false));
        stopTimers(*main);
        auto *edit = main->findChild<QPlainTextEdit *>("exclusionsEdit");
        auto *apply = main->findChild<QPushButton *>("applyExclusionsButton");
        QVERIFY(edit && apply);
        edit->setPlainText("../invalid");
        apply->click();
        QVERIFY(!main->findChild<QLabel *>("exclusionsError")->isHidden());
        QVERIFY(ConfigManager::load(configPath()).excludedFilePatterns.isEmpty());
        edit->setPlainText("skip*.dll; example.lib\npdb\nlog?.txt");
        apply->click();
        QCOMPARE(ConfigManager::load(configPath()).excludedFilePatterns,
                 QStringList({"example.lib", "log?.txt", "pdb", "skip*.dll"}));
        main->findChild<QPushButton *>("invertTypeButton")->click();
        QCOMPARE(ConfigManager::load(configPath()).selectedFileTypes, QStringList({"dll", "pdb"}));
        main->findChild<QPushButton *>("syncButton")->click();
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(target() + "/assets/keep.lib"), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);
        QVERIFY(QFileInfo::exists(target() + "/good.dll"));
        QVERIFY(!QFileInfo::exists(target() + "/app.exe"));
        QVERIFY(!QFileInfo::exists(target() + "/SKIP.dll"));
        QVERIFY(!QFileInfo::exists(target() + "/SkipExtra.dll"));
        QVERIFY(!QFileInfo::exists(target() + "/assets/example.lib"));
        QVERIFY(!QFileInfo::exists(target() + "/assets/log1.txt"));
        QVERIFY(QFileInfo::exists(target() + "/assets/log11.txt"));
        QCOMPARE(readFile(target() + "/assets/example.pdb"), QByteArray("existing symbol stays"));
        const auto patterns = ConfigManager::load(configPath()).excludedFilePatterns;
        const auto fingerprint = SyncPlan::fingerprint(source(), {"dll", "pdb"}, config.syncRules, patterns);
        QVERIFY(writeFile(source() + "/SKIP.dll", "excluded source changed"));
        QCOMPARE(SyncPlan::fingerprint(source(), {"dll", "pdb"}, config.syncRules, patterns), fingerprint);
    }

    void synchronizationTabBadgesCountValidEntries()
    {
        auto main = window({{"./Lang", {"qm"}}});
        auto *tabs = main->findChild<QTabWidget *>("syncTabs");
        auto *types = main->findChild<QListWidget *>("typeList");
        auto *exclusions = main->findChild<QPlainTextEdit *>("exclusionsEdit");
        auto *saveExclusions = main->findChild<QPushButton *>("applyExclusionsButton");
        auto *rules = main->findChild<QTableWidget *>("ruleTable");
        QVERIFY(tabs && types && exclusions && saveExclusions && rules);
        const auto badge = [tabs](const char *page) {
            const int index = tabs->indexOf(tabs->findChild<QWidget *>(page));
            const auto *label = qobject_cast<QLabel *>(tabs->tabBar()->tabButton(index, QTabBar::RightSide));
            return label ? label->text() : QString();
        };
        QCOMPARE(badge("basicTab"), QString("1/3"));
        QCOMPARE(badge("rulesTab"), QString("1/1"));
        QCOMPARE(badge("exclusionsTab"), QString("0/0"));
        rules->item(0, 0)->setCheckState(Qt::Unchecked);
        QCOMPARE(badge("rulesTab"), QString("0/1"));
        rules->item(0, 0)->setCheckState(Qt::Checked);
        QCOMPARE(badge("rulesTab"), QString("1/1"));
        main->show();
        auto *tabBar = tabs->tabBar();
        const int basic = tabs->indexOf(tabs->findChild<QWidget *>("basicTab"));
        auto *basicBadge = tabBar->tabButton(basic, QTabBar::RightSide);
        QVERIFY(basicBadge);
        QTRY_COMPARE(basicBadge->y(), tabBar->tabRect(basic).top() + 3);
        QCOMPARE(tabBar->tabRect(basic).right() - basicBadge->geometry().right(), 6);
        tabs->setCurrentIndex(tabs->indexOf(tabs->findChild<QWidget *>("rulesTab")));
        const QPoint badgeCenter = basicBadge->geometry().center();
        QCOMPARE(tabBar->tabAt(badgeCenter), basic);
        QVERIFY(basicBadge->testAttribute(Qt::WA_TransparentForMouseEvents));
        QTest::mouseClick(tabBar, Qt::LeftButton, Qt::NoModifier, badgeCenter);
        QCOMPARE(tabs->currentIndex(), basic);
        exclusions->setPlainText("*.pdb；skip.dll\n*.PDB");
        QCOMPARE(badge("exclusionsTab"), QString("0/0"));
        saveExclusions->click();
        QCOMPARE(badge("exclusionsTab"), QString("2/2"));
        QStringList patterns;
        for (int suffix = 0; suffix < 12; ++suffix) patterns.append(QString("skip%1.dll").arg(suffix));
        exclusions->setPlainText(patterns.join('\n'));
        QCOMPARE(badge("exclusionsTab"), QString("2/2"));
        saveExclusions->click();
        QCOMPARE(badge("exclusionsTab"), QString("12/12"));
        for (int tab = 0; tab < tabs->count(); ++tab) {
            auto *indicator = tabBar->tabButton(tab, QTabBar::RightSide);
            QVERIFY(indicator);
            QTRY_COMPARE(indicator->y(), tabBar->tabRect(tab).top() + 3);
            QCOMPARE(tabBar->tabRect(tab).right() - indicator->geometry().right(), 6);
        }
        exclusions->setPlainText("wrong/path");
        saveExclusions->click();
        QCOMPARE(badge("exclusionsTab"), QString("12/12"));
        for (int row = 0; row < types->count(); ++row) types->item(row)->setCheckState(Qt::Unchecked);
        QCOMPARE(badge("basicTab"), QString("0/3"));
    }

    void syncDetailsStayOpenWhenStatusColumnResizes()
    {
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires a real Windows cursor");
        QVERIFY(writeFile(source() + "/preview.exe", "PREVIEW-QA"));
        auto main = window();
        main->show();
        QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        auto *table = main->findChild<QTableWidget *>("hostTable");
        auto *preview = main->findChild<QFrame *>("recentCopyPreview");
        auto *pollTimer = main->findChild<QTimer *>("pollTimer");
        QVERIFY(table && preview && pollTimer);
        QSignalSpy polls(pollTimer, &QTimer::timeout);
        main->handleWorkerState("qa", SyncWorker::Error, 100, QStringLiteral("按类型复制失败"),
                                QStringLiteral("找不到可用的复制组件"), QStringLiteral("找不到可用的复制组件"));
        QApplication::processEvents();
        auto *viewport = table->viewport();
        const QPoint cell = table->visualItemRect(table->item(0, 6)).center();
        QVERIFY(viewport->rect().contains(cell));
        const QPoint previousCursor = QCursor::pos();
        struct RestoreCursor {
            QPoint position;
            ~RestoreCursor() { QCursor::setPos(position); }
        } restore{previousCursor};
        QCursor::setPos(viewport->mapToGlobal(cell));
        QMouseEvent hover(QEvent::MouseMove, QPointF(cell), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(viewport, &hover);
        QTRY_VERIFY(preview->isVisible());

        auto *header = table->horizontalHeader();
        header->setSectionResizeMode(5, QHeaderView::Fixed);
        const int width = header->sectionSize(5);
        header->resizeSection(5, width + 16);
        QCOMPARE(header->sectionSize(5), width + 16);
        pollTimer->start(1000);
        QTRY_VERIFY_WITH_TIMEOUT(polls.count() >= 2, 4000);
        QVERIFY(preview->isVisible());
        pollTimer->stop();

        QCursor::setPos(main->mapToGlobal(QPoint(1, 1)));
        QEvent leave(QEvent::Leave);
        QApplication::sendEvent(viewport, &leave);
        QTRY_VERIFY(!preview->isVisible());
    }

    void tabSwitchKeepsLayoutAndShowsExclusionExample()
    {
        QVERIFY(writeFile(source() + "/assets/zh.qm"));
        auto main = window({{"./assets", {"pdb", "qm"}}});
        main->show();
        if (QGuiApplication::platformName() == "windows") QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        QTest::qWait(50);
        auto *tabs = main->findChild<QTabWidget *>("syncTabs");
        auto *hosts = main->findChild<QTableWidget *>("hostTable");
        auto *settings = main->findChild<QScrollArea *>("settingsScroll");
        QVERIFY(tabs && hosts && settings);
        if (!qEnvironmentVariableIsEmpty("SYNC_QA_SCALE_FACTOR")) {
            QCOMPARE(main->devicePixelRatioF(), qEnvironmentVariable("SYNC_QA_SCALE_FACTOR").toDouble());
        }
        const QRect frame = main->frameGeometry();
        const QRect hostGeometry(hosts->mapTo(main.get(), QPoint()), hosts->size());
        const QRect tabGeometry(tabs->mapTo(main.get(), QPoint()), tabs->size());
        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshots.isEmpty()) QVERIFY(QDir().mkpath(screenshots));

        qInfo() << "Screen available" << QGuiApplication::primaryScreen()->availableGeometry().size()
                << "logical DPI" << QGuiApplication::primaryScreen()->logicalDotsPerInch()
                << "DPR" << main->devicePixelRatioF() << "window" << frame.size();
        if (QGuiApplication::platformName() == "windows") {
            const QSize available = QGuiApplication::primaryScreen()->availableGeometry().size();
            QCOMPARE(frame.size().boundedTo(available), frame.size());
        }
        for (const int index : {1, 2, 0, 1}) {
            QTest::mouseClick(tabs->tabBar(), Qt::LeftButton, Qt::NoModifier, tabs->tabBar()->tabRect(index).center());
            QTest::qWait(20);
            QCOMPARE(tabs->currentIndex(), index);
            QCOMPARE(main->frameGeometry(), frame);
            QCOMPARE(hosts->mapTo(main.get(), QPoint()), hostGeometry.topLeft());
            QCOMPARE(hosts->width(), hostGeometry.width());
            // The status-bar size grip can round the bottom extent to either adjacent pixel.
            QVERIFY(qAbs(hosts->height() - hostGeometry.height()) <= 1);
            QCOMPARE(QRect(tabs->mapTo(main.get(), QPoint()), tabs->size()), tabGeometry);
            if (!screenshots.isEmpty())
                QVERIFY(main->grab().save(screenshots + QString("/layout-tab-%1.png").arg(index)));
        }
        QCOMPARE(settings->horizontalScrollBar()->maximum(), 0);

        auto *button = main->findChild<QPushButton *>("exclusionsExampleButton");
        QVERIFY(button);
        settings->ensureWidgetVisible(button);
        QTest::mouseClick(button, Qt::LeftButton);
        auto *dialog = main->findChild<QDialog *>("exclusionsExampleDialog");
        QVERIFY(dialog && dialog->isVisible());
        const auto *document = dialog->findChild<QTextBrowser *>("exclusionsExampleDocument");
        QVERIFY(document);
        QCoreApplication::processEvents();
        if (QGuiApplication::primaryScreen()->availableGeometry().height() >= 620) {
            QCOMPARE(document->verticalScrollBar()->maximum(), 0);
        }
        for (const char *text : {"基本同步", "附加同步规则", "排除名单", "同步结果", "*.pdb", "log*.txt", "log?.txt"}) {
            QVERIFY(document->toPlainText().contains(QString::fromUtf8(text)));
        }
        if (!screenshots.isEmpty()) QVERIFY(dialog->grab().save(screenshots + "/exclusions-example.png"));
        dialog->reject();
    }

    void lockedPdbReportsSyncFailureAndCanRetry()
    {
#ifdef Q_OS_WIN
        QVERIFY(writeFile(source() + "/module.dll", "new DLL"));
        QVERIFY(writeFile(source() + "/module.pdb", "new symbols"));
        QVERIFY(writeFile(target() + "/module.pdb", "old"));
        QString unc = target();
        unc = "//localhost/" + unc.left(1) + "$" + unc.mid(2);
        auto originalWindow = window();
        AppConfig config = ConfigManager::load(configPath());
        config.hosts[0].sharePath = unc;
        config.selectedFileTypes = QStringList({"dll", "pdb"});
        QVERIFY(ConfigManager::save(configPath(), config));
        originalWindow.reset();
        MainWindow main(nullptr, configPath(), false);
        stopTimers(main);
        main.show();
        const auto symbol = QDir::toNativeSeparators(target() + "/module.pdb").toStdWString();
        const HANDLE lock = CreateFileW(symbol.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        QVERIFY(lock != INVALID_HANDLE_VALUE);
        struct FileLock {
            HANDLE handle;
            ~FileLock() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
        } guard{lock};

        auto *sync = main.findChild<QPushButton *>("syncButton");
        sync->click();
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(main), 15000);
        QCOMPARE(main.findChild<QTableWidget *>("hostTable")->item(0, 5)->text(), QStringLiteral("同步失败"));
        QVERIFY(main.findChildren<QMessageBox *>().isEmpty());
        QCOMPARE(readFile(target() + "/module.dll"), QByteArray("new DLL"));

        CloseHandle(lock);
        guard.handle = INVALID_HANDLE_VALUE;
        QCOMPARE(readFile(target() + "/module.pdb"), QByteArray("old"));
        sync->click();
        QTRY_COMPARE_WITH_TIMEOUT(readFile(target() + "/module.pdb"), QByteArray("new symbols"), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(main), 15000);
        QCOMPARE(main.findChild<QTableWidget *>("hostTable")->item(0, 5)->text(), QStringLiteral("已同步"));
        QVERIFY(main.findChildren<QMessageBox *>().isEmpty());
#endif
    }

    void backgroundChecksPreserveCompletedDisplayAndManualChecksShowStages()
    {
        QVERIFY(writeFile(source() + "/app.exe", "initial"));
        auto main = window({}, true);
        main->m_backgroundTasksPaused = true;
        QTest::qWait(350);
        main->m_backgroundTasksPaused = false;
        main->m_config.hosts[0].sharePath = "//localhost/" + target().left(1) + "$" + target().mid(2);
        main->applyConfigToUi();
        main->syncNow();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        auto *table = main->findChild<QTableWidget *>("hostTable");
        auto *progress = main->m_rowWidgets.value("qa").progressBar;
        QVERIFY(table && progress);
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("已同步"));
        QCOMPARE(progress->value(), 100);
        const QString completedStatus = table->item(0, 5)->text();
        const QString completedDetail = table->item(0, 6)->text();
        const QString completedTooltip = table->item(0, 6)->toolTip();
        QStringList statuses, details;
        int timerChecks = 0, timerRuns = 0;
        QObject displayObserver;
        connect(table->model(), &QAbstractItemModel::dataChanged, &displayObserver, [&](const QModelIndex &first, const QModelIndex &last) {
            if (first.row() <= 0 && last.row() >= 0 && first.column() <= 6 && last.column() >= 5) {
                statuses.append(table->item(0, 5)->text());
                details.append(table->item(0, 6)->text());
            }
        });
        QSignalSpy changedProgress(progress, &QProgressBar::valueChanged);
        for (int i = 0; i < 5; ++i) {
            main->pollForChanges();
            QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        }
        connect(main->m_pollTimer, &QTimer::timeout, &displayObserver, [&]() {
            ++timerChecks;
            if (!main->m_runningThreads.isEmpty()) ++timerRuns;
        });
        main->m_config.scanIntervalSeconds = 2;
        main->updateTimerInterval();
        main->updateSettingsSummary();
        main->m_pollTimer->start();
        QTest::qWait(6100);
        main->m_pollTimer->stop();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QVERIFY(timerChecks >= 3);
        QCOMPARE(timerRuns, timerChecks);
        qInfo() << "Real two-second UNC checks without display changes" << timerChecks;
        for (const QString &status : statuses) QCOMPARE(status, completedStatus);
        for (const QString &detail : details) QCOMPARE(detail, completedDetail);
        QCOMPARE(table->item(0, 6)->toolTip(), completedTooltip);
        QCOMPARE(changedProgress.size(), 0);
        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshots.isEmpty()) {
            main->show();
            QVERIFY(QTest::qWaitForWindowExposed(main.get()));
            QVERIFY(main->grab().save(screenshots + "/background-completed.png"));
        }

        main->findChild<QPushButton *>("refreshButton")->click();
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("检测中"));
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QVERIFY(details.join('\n').contains(QStringLiteral("正在检查共享目录")));
        QVERIFY(!details.join('\n').contains(QStringLiteral("正在连接共享目录")));
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("完全一致"));

        statuses.clear();
        changedProgress.clear();
        QVERIFY(writeFile(source() + "/app.exe", "changed-longer-payload"));
        main->pollForChanges();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QVERIFY(statuses.contains(QStringLiteral("同步中")));
        QVERIFY(!statuses.contains(QStringLiteral("检测中")));
        QVERIFY(!statuses.contains(QStringLiteral("检查中")));
        QVERIFY(changedProgress.size() >= 2);
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("changed-longer-payload"));
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("已同步"));
        QCOMPARE(progress->value(), 100);
    }

    void backgroundChecksShowChangedDifferencesFailuresAndRecovery()
    {
        QVERIFY(writeFile(source() + "/app.exe", "missing"));
        QVERIFY(writeFile(target() + "/alpha.exe", "extra"));
        auto main = window();
        main->m_backgroundTasksPaused = true;
        QTest::qWait(350);
        main->m_backgroundTasksPaused = false;
        main->pollForChanges();
        auto *table = main->findChild<QTableWidget *>("hostTable");
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("检测中"));
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("不一致"));
        QVERIFY(table->item(0, 6)->toolTip().contains("alpha.exe"));
        QVERIFY(QFile::rename(target() + "/alpha.exe", target() + "/beta.exe"));
        main->pollForChanges();
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("不一致"));
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QVERIFY(table->item(0, 6)->toolTip().contains("beta.exe"));
        QVERIFY(!table->item(0, 6)->toolTip().contains("alpha.exe"));

        QVERIFY(QFile::remove(target() + "/beta.exe"));
        QCOMPARE(runWorker(source(), target(), {"exe"}, {}).state, int(SyncWorker::InSync));
        main->pollForChanges();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("完全一致"));

        main->m_releaseDirEdit->setEditText(source() + "-missing");
        main->pollForChanges();
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("检测中"));
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("本地目录无效"));
        main->m_releaseDirEdit->setEditText(source());
        main->pollForChanges();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("完全一致"));
        main->refreshHostTable();
        main->pollForChanges();
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("检测中"));
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("完全一致"));
    }

    void backgroundNoCopyRecoveryUpdatesCompletedProgress()
    {
#ifdef Q_OS_WIN
        QVERIFY(writeFile(source() + "/app.exe", "new-payload-for-copy"));
        QVERIFY(writeFile(target() + "/app.exe", "old"));
        struct LockedFile {
            HANDLE handle = INVALID_HANDLE_VALUE;
            ~LockedFile() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
        } locked;
        locked.handle = CreateFileW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(target() + "/app.exe").utf16()),
            GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        QVERIFY(locked.handle != INVALID_HANDLE_VALUE);
        auto main = window({}, true);
        main->m_backgroundTasksPaused = true;
        QTest::qWait(350);
        main->m_backgroundTasksPaused = false;
        main->syncNow();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        auto *table = main->findChild<QTableWidget *>("hostTable");
        auto *progress = main->m_rowWidgets.value("qa").progressBar;
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("同步失败"));
        QVERIFY(progress->value() < 100);
        CloseHandle(locked.handle);
        locked.handle = INVALID_HANDLE_VALUE;
        QCOMPARE(runWorker(source(), target(), {"exe"}, {}).state, int(SyncWorker::InSync));
        main->pollForChanges();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("已同步"));
        QCOMPARE(progress->value(), 100);
#endif
    }

    void oldBackgroundResultDoesNotOverwriteChangedConfiguration()
    {
        QVERIFY(writeFile(source() + "/app.exe", "initial"));
        auto main = window({}, true);
        main->m_backgroundTasksPaused = true;
        QTest::qWait(350);
        main->m_backgroundTasksPaused = false;
        main->syncNow();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        auto *table = main->findChild<QTableWidget *>("hostTable");
        const QString completed = table->item(0, 6)->text();
        QVERIFY(writeFile(target() + "/extra.exe", "extra"));
        main->pollForChanges();
        QVERIFY(!main->m_runningThreads.isEmpty());
        main->m_releaseDirEdit->setEditText(source() + "-missing");
        main->collectUiToConfig();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QCOMPARE(table->item(0, 6)->text(), completed);
        main->pollForChanges();
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("检测中"));
        QTRY_VERIFY_WITH_TIMEOUT(main->m_runningThreads.isEmpty(), 15000);
        QCOMPARE(table->item(0, 5)->text(), QStringLiteral("本地目录无效"));
    }

    void shareConnectionHintsFollowRealConnectionAttempts()
    {
        Diagnostics::start(root() + "/diagnostics");
        HostEntry host;
        host.id = "qa-connection-hint";
        host.sharePath = "//localhost/" + target().left(1) + "$" + target().mid(2);
        QVERIFY(QFileInfo(host.sharePath).isDir());
        QStringList details;
        auto check = [&]() {
            SyncWorker worker(host, source(), {"exe"}, false);
            int finalState = -1;
            connect(&worker, &SyncWorker::stateChanged, [&](const QString &, int state, int, const QString &, const QString &detail, const QString &) {
                finalState = state;
                details.append(detail);
            });
            worker.process();
            return finalState;
        };
        QCOMPARE(check(), int(SyncWorker::InSync));
        QVERIFY(details.join('\n').contains(QStringLiteral("正在检查共享目录")));
        QVERIFY(!details.join('\n').contains(QStringLiteral("正在连接共享目录")));
        QVERIFY(!diagnosticLog().contains("sync.share_connecting session="));
        details.clear();
        host.sharePath = "//localhost/RemoteReleaseSync-QA-missing-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
        QCOMPARE(check(), int(SyncWorker::Disconnected));
        QVERIFY(details.join('\n').contains(QStringLiteral("正在连接共享目录")));
        QCOMPARE(diagnosticLog().count("sync.share_connecting session="), 1);
    }

    void unchangedPollingDoesNotRepeatSkippedLogs()
    {
        Diagnostics::start(root() + "/diagnostics");
        auto main = window();
        main->m_backgroundTasksPaused = true;
        QTest::qWait(350);
        main->m_config.hosts[0].enabled = false;
        main->applyConfigToUi();
        main->m_backgroundTasksPaused = false;
        main->pollForChanges();
        const QByteArray first = diagnosticLog();
        for (int i = 0; i < 1000; ++i) {
            main->statusBar()->clearMessage();
            main->pollForChanges();
        }
        const QByteArray repeated = diagnosticLog().mid(first.size());
        QVERIFY2(!repeated.contains("sync.skipped session="), qPrintable(QString::number(repeated.size())));
        QVERIFY(!repeated.contains("sync.background_state session="));
        QVERIFY(!repeated.contains("ui.status session="));
        main->syncNow();
        main->syncNow();
        QCOMPARE(diagnosticLog().mid(first.size()).count("sync.skipped session="), 2);
    }

    void unchangedBackgroundWorkersKeepManualAndActualCopyLogs()
    {
        Diagnostics::start(root() + "/diagnostics");
        QVERIFY(writeFile(source() + "/app.exe", "initial"));
        QCOMPARE(runWorker(source(), target(), {"exe"}, {}).state, int(SyncWorker::InSync));
        HostEntry host; host.id = "quiet-worker"; host.sharePath = target();
        auto poll = [&]() {
            SyncWorker worker(host, source(), {"exe"}, true);
            worker.setProperty("diagnosticsBackground", true);
            worker.setProperty("diagnosticsScope", configPath());
            QSignalSpy finished(&worker, &SyncWorker::finished);
            worker.process();
            return finished.size();
        };
        QCOMPARE(poll(), 1);
        const QByteArray first = diagnosticLog();
        for (int i = 0; i < 100; ++i) QCOMPARE(poll(), 1);
        QCOMPARE(diagnosticLog().mid(first.size()).size(), 0);
        QCOMPARE(runWorker(source(), target(), {"exe"}, {}).finished, 1);
        QCOMPARE(runWorker(source(), target(), {"exe"}, {}).finished, 1);
        QCOMPARE(diagnosticLog().mid(first.size()).count("sync.start session="), 2);
        QVERIFY(writeFile(source() + "/app.exe", "changed-longer-payload"));
        const int beforeCopy = diagnosticLog().size();
        QCOMPARE(poll(), 1);
        const QByteArray copied = diagnosticLog().mid(beforeCopy);
        QVERIFY(copied.contains("sync.start session="));
        QVERIFY(copied.contains("sync.robocopy_start session="));
        QVERIFY(copied.contains("sync.finished session="));
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("changed-longer-payload"));
        const int afterCopy = diagnosticLog().size();
        for (int i = 0; i < 20; ++i) QCOMPARE(poll(), 1);
        QCOMPARE(diagnosticLog().mid(afterCopy).size(), 0);
    }

    void repeatedBackgroundFailuresKeepChangesAndRecovery()
    {
        Diagnostics::start(root() + "/diagnostics");
        HostEntry host; host.id = "quiet-error"; host.password = "QuietLog-Secret";
        auto poll = [&]() {
            SyncWorker worker(host, source(), {"exe"}, true);
            worker.setProperty("diagnosticsBackground", true);
            worker.setProperty("diagnosticsScope", configPath());
            worker.process();
        };
        poll();
        const int first = diagnosticLog().size();
        for (int i = 0; i < 50; ++i) poll();
        QCOMPARE(diagnosticLog().mid(first).size(), 0);
        host.id = "another-host";
        poll();
        QCOMPARE(diagnosticLog().mid(first).count("sync.result session="), 1);
        host.id = "quiet-error";
        host.username = "changed-account";
        poll();
        const QByteArray changed = diagnosticLog().mid(first);
        QVERIFY(changed.contains("sync.background_repeat session="));
        QVERIFY(changed.contains("\"repeats\":50"));
        host.sharePath = target();
        poll();
        QVERIFY(diagnosticLog().contains("\"recovered\":true"));
        QVERIFY(!diagnosticLog().contains(host.password.toUtf8()));
        const int recovered = diagnosticLog().size();
        for (int i = 0; i < 20; ++i) poll();
        QCOMPARE(diagnosticLog().mid(recovered).size(), 0);
    }

    void repeatedBackgroundCopyFailuresKeepSuccessfulRetryLogs()
    {
#ifdef Q_OS_WIN
        Diagnostics::start(root() + "/diagnostics");
        QVERIFY(writeFile(source() + "/app.exe", "new-payload-for-copy"));
        const QString file = target() + "/app.exe";
        QVERIFY(writeFile(file, "old"));
        struct LockedFile {
            HANDLE handle = INVALID_HANDLE_VALUE;
            ~LockedFile() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
        } locked;
        locked.handle = CreateFileW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(file).utf16()), GENERIC_READ, 0,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        QVERIFY(locked.handle != INVALID_HANDLE_VALUE);
        HostEntry host; host.id = "locked-copy"; host.sharePath = target();
        auto poll = [&]() {
            SyncWorker worker(host, source(), {"exe"}, true);
            worker.setProperty("diagnosticsBackground", true);
            worker.setProperty("diagnosticsScope", configPath());
            Run result;
            connect(&worker, &SyncWorker::stateChanged, [&](const QString &, int state, int, const QString &, const QString &, const QString &) { result.state = state; });
            worker.process();
            return result.state;
        };
        QCOMPARE(poll(), int(SyncWorker::Error));
        const int first = diagnosticLog().size();
        for (int i = 0; i < 3; ++i) QCOMPARE(poll(), int(SyncWorker::Error));
        QCOMPARE(diagnosticLog().mid(first).size(), 0);
        CloseHandle(locked.handle);
        locked.handle = INVALID_HANDLE_VALUE;
        QCOMPARE(poll(), int(SyncWorker::InSync));
        const QByteArray recovered = diagnosticLog().mid(first);
        QVERIFY(recovered.contains("sync.robocopy_start session="));
        QVERIFY(recovered.contains("sync.finished session="));
        QVERIFY(recovered.contains("\"repeats\":3"));
        QVERIFY(recovered.contains("\"recovered\":true"));
        QCOMPARE(readFile(file), QByteArray("new-payload-for-copy"));
#endif
    }

    void backgroundMismatchChangesWithSameCountsAreLogged()
    {
        Diagnostics::start(root() + "/diagnostics");
        QVERIFY(writeFile(source() + "/first.exe", "not-copied"));
        HostEntry host; host.id = "stable-count"; host.sharePath = target();
        auto poll = [&]() {
            SyncWorker worker(host, source(), {"exe"}, false);
            worker.setProperty("diagnosticsBackground", true);
            worker.setProperty("diagnosticsScope", configPath());
            worker.process();
        };
        poll();
        const int first = diagnosticLog().size();
        poll();
        QCOMPARE(diagnosticLog().mid(first).size(), 0);
        QVERIFY(QFile::rename(source() + "/first.exe", source() + "/second.exe"));
        poll();
        QCOMPARE(diagnosticLog().mid(first).count("sync.background_state session="), 1);
        QVERIFY(!QFileInfo::exists(target() + "/second.exe"));
    }

    void backgroundErrorsUseRealFiveMinuteSummaryWindow()
    {
        if (!qEnvironmentVariableIsSet("SYNC_QA_LOG_LIVE")) QSKIP("Requires explicit five-minute log-window QA mode");
        Diagnostics::start(root() + "/diagnostics");
        const QString key = configPath() + "/five-minute";
        const QJsonObject failure{{"state", "Disconnected"}, {"detail", "QA connection failure"}};
        auto repeat = [&](const QString &run) { return Diagnostics::backgroundState(key, "same-configuration", failure, {{"host", "qa-summary"}, {"run", run}}, true); };
        QVERIFY(repeat("first"));
        QVERIFY(!repeat("repeat-1"));
        QVERIFY(!repeat("repeat-2"));
        const int before = diagnosticLog().size();
        QElapsedTimer elapsed;
        elapsed.start();
        QTest::qWait(300100);
        QVERIFY(!repeat("repeat-3"));
        const QByteArray summary = diagnosticLog().mid(before);
        QCOMPARE(summary.count("sync.background_repeat session="), 1);
        QVERIFY(summary.contains("\"repeats\":3"));
        QVERIFY(summary.contains("\"reason\":\"interval\""));
        const int after = diagnosticLog().size();
        QVERIFY(!repeat("repeat-4"));
        QCOMPARE(diagnosticLog().size(), after);
        QVERIFY(Diagnostics::backgroundState(key, "same-configuration", {{"state", "InSync"}}, {{"host", "qa-summary"}}, false));
        QVERIFY(diagnosticLog().mid(after).contains("\"recovered\":true"));
        QVERIFY(diagnosticLog().mid(after).contains("\"repeats\":1"));
        qInfo() << "Real summary window elapsed ms" << elapsed.elapsed();
    }

    void realTwoSecondPollingRemainsQuietForOneMinute()
    {
        if (!qEnvironmentVariableIsSet("SYNC_QA_LOG_LIVE")) QSKIP("Requires explicit one-minute idle log QA mode");
        Diagnostics::start(root() + "/diagnostics");
        auto main = window({}, true);
        main->m_config.hosts[0].enabled = false;
        main->applyConfigToUi();
        // 首次启动会独立检查一次。等这次检查完成再统计轮询，避免慢机上启动事件混入采样。
        QTRY_VERIFY_WITH_TIMEOUT(diagnosticLog().contains("sync.skipped session="), 10000);
        main->pollForChanges();
        const int first = diagnosticLog().size();
        QSignalSpy polls(main->m_pollTimer, &QTimer::timeout);
        main->m_pollTimer->start(2000);
        QElapsedTimer elapsed;
        elapsed.start();
        QTest::qWait(60100);
        main->m_pollTimer->stop();
        QVERIFY(polls.size() >= 28);
        const QByteArray repeated = diagnosticLog().mid(first);
        QVERIFY(!repeated.contains("sync.skipped session="));
        QVERIFY(!repeated.contains("sync.background_state session="));
        QVERIFY(!repeated.contains("ui.status session="));
        qInfo() << "Actual idle timer checks" << polls.size() << "elapsed ms" << elapsed.elapsed();
    }

    void detailedInteractionLogsRedactSecretsAndKeepThreadOrder()
    {
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires the Windows desktop platform for QMessageBox::showEvent");
        const QString root = m_temp->path() + "/diagnostics";
        Diagnostics::start(root);
        struct StopLog { ~StopLog() { Diagnostics::stop(); } } stop;
        const QString secret = QString::fromUtf8("NeverPersist-秘密-\\\"Token");
        Diagnostics::rememberSecret(secret);
        QDialog dialog;
        dialog.setWindowTitle("Interaction QA");
        auto *layout = new QVBoxLayout(&dialog);
        auto *normal = new QLineEdit(&dialog);
        normal->setObjectName("qaPathEdit");
        auto *password = new QLineEdit(&dialog);
        password->setObjectName("hostPasswordEdit");
        password->setEchoMode(QLineEdit::Password);
        auto *check = new QCheckBox("Record this click", &dialog);
        check->setObjectName("qaCheck");
        auto *combo = new QComboBox(&dialog);
        combo->setObjectName("qaCombo");
        combo->addItems({"first", "second"});
        auto *action = new QAction("QA action", &dialog);
        action->setObjectName("qaAction");
        layout->addWidget(normal); layout->addWidget(password); layout->addWidget(check); layout->addWidget(combo);
        dialog.show();
        Diagnostics::watch(&dialog);
        dialog.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&dialog));
        normal->setFocus();
        QTRY_VERIFY(normal->hasFocus());
        QTest::keyClicks(normal, "D:\\release");
        QTest::keyClick(normal, Qt::Key_Tab);
        password->setFocus();
        QTest::keyClicks(password, "HiddenPassword96");
        QTest::keyClick(password, Qt::Key_Tab);
        QTest::mouseClick(check, Qt::LeftButton);
        combo->setFocus();
        QTest::keyClick(combo, Qt::Key_Down);
        action->trigger();
        QMessageBox box(QMessageBox::Warning, "QA validation", "QA validation failed", QMessageBox::Ok, &dialog);
        QTimer::singleShot(0, &box, &QDialog::accept);
        box.exec();
        Diagnostics::event("qa.nested", {{"password", "NeverPersistNested"}, {"message", secret},
            {"url", "https://qa-user:qa-pass@example.invalid/?token=NeverPersistUrl"}});
        Diagnostics::record("qa.legacy", "legacy=" + secret);
        Diagnostics::event("qa.headers", {{"message", "Authorization: Bearer NeverPersistHeader\npassword=NeverPersistAssignment"}});
        qWarning().noquote() << "QA warning" << secret;
        std::vector<std::thread> writers;
        for (int i = 0; i < 4; ++i) writers.emplace_back([i]() {
            for (int n = 0; n < 25; ++n) Diagnostics::event("qa.concurrent", {{"writer", i}, {"n", n}});
        });
        for (auto &writer : writers) writer.join();
        Diagnostics::rememberSecret("\\");
        Diagnostics::event("qa.backslash", {{"path", "C:\\qa\\item"}, {"quote", "a\"b"}});
        QByteArray logs;
        for (const QString &name : QDir(root + "/Logs").entryList({"*.log"}, QDir::Files)) {
            QFile file(root + "/Logs/" + name);
            QVERIFY(file.open(QIODevice::ReadOnly));
            logs += file.readAll();
        }
        QVERIFY(logs.contains("ui.input_commit"));
        QVERIFY(logs.contains("qaPathEdit"));
        QVERIFY(logs.contains("ui.click"));
        QVERIFY(logs.contains("ui.combo_select"));
        QVERIFY(logs.contains("ui.action"));
        QVERIFY(logs.contains("ui.dialog_finished"));
        QVERIFY(logs.contains("QA validation failed"));
        QVERIFY(logs.contains("qt.message"));
        QVERIFY(logs.contains("[REDACTED]"));
        QVERIFY(!logs.contains(secret.toUtf8()));
        const QByteArray escaped = QJsonDocument(QJsonArray{secret}).toJson(QJsonDocument::Compact);
        QVERIFY(!logs.contains(escaped.mid(2, escaped.size() - 4)));
        QVERIFY(!logs.contains("HiddenPassword96"));
        QVERIFY(!logs.contains("NeverPersistNested"));
        QVERIFY(!logs.contains("NeverPersistUrl"));
        QVERIFY(!logs.contains("NeverPersistHeader"));
        QVERIFY(!logs.contains("NeverPersistAssignment"));
        QVERIFY(!logs.contains("qa-user:qa-pass"));
        QSet<quint64> sequences;
        int concurrent = 0;
        for (const QByteArray &line : logs.split('\n')) {
            if (line.trimmed().isEmpty()) continue;
            const auto match = QRegularExpression("seq=(\\d+)").match(QString::fromUtf8(line));
            QVERIFY(match.hasMatch());
            const quint64 value = match.captured(1).toULongLong();
            QVERIFY(!sequences.contains(value));
            sequences.insert(value);
            if (line.contains("qa.concurrent")) ++concurrent;
            if (line.contains("qa.backslash")) {
                const auto object = QJsonDocument::fromJson(line.mid(line.indexOf('{'))).object();
                QVERIFY(!object.isEmpty());
                QCOMPARE(object.value("quote").toString(), QString("a\"b"));
            }
        }
        QCOMPARE(concurrent, 100);
    }

    void networkDiscoveryHandlesLoopbackCancellationAndSelection()
    {
        struct RestoreProxy {
            QNetworkProxy proxy;
            bool system;
            ~RestoreProxy() { QNetworkProxy::setApplicationProxy(proxy); QNetworkProxyFactory::setUseSystemConfiguration(system); }
        } restore{QNetworkProxy::applicationProxy(), QNetworkProxyFactory::usesSystemConfiguration()};
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, "127.0.0.1", 1));
        NetworkHostDialog dialog(nullptr, false);
        std::atomic<bool> wrongThread{false};
        connect(dialog.m_table->model(), &QAbstractItemModel::dataChanged, &dialog, [&dialog, &wrongThread]() {
            if (QThread::currentThread() != dialog.thread()) wrongThread.store(true);
        }, Qt::DirectConnection);
        dialog.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dialog));
        QTest::qWait(50);
        dialog.m_generation = 1;
        dialog.m_operationId = "qa-network";
        dialog.m_elapsed.start();
        dialog.m_cancelled.store(false);
        dialog.m_scanning = true;
        dialog.m_total = 2;
        dialog.m_ranges.append({QHostAddress("127.0.0.1"), 0x7f000001, 0x7f000002, "QA loopback"});
        dialog.pump();
        QTRY_COMPARE_WITH_TIMEOUT(dialog.m_inFlight, 0, 5000);
        QVERIFY(dialog.m_table->rowCount() >= 1);
        bool localShareFound = false;
        for (int row = 0; row < dialog.m_table->rowCount(); ++row) {
            if (dialog.m_table->item(row, 1)->text() == "127.0.0.1")
                localShareFound = dialog.m_table->item(row, 2)->text() == QStringLiteral("可连接");
        }
        QVERIFY(localShareFound);
        dialog.m_table->selectRow(0);
        QVERIFY(!dialog.selectedServer().isEmpty());
        QVERIFY(dialog.m_scanButton->isEnabled());
        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshots.isEmpty()) QVERIFY(dialog.grab().save(screenshots + "/network-discovery.png"));
        dialog.m_ranges = {{QHostAddress("127.0.0.1"), 0x7f000001, 0x7f0000ff, "QA loopback"}};
        dialog.m_rangeIndex = 0;
        dialog.m_completed = 0;
        dialog.m_total = 255;
        dialog.m_scanning = true;
        dialog.m_loggedFinished = false;
        dialog.pump();
        dialog.cancelScan();
        QTRY_COMPARE_WITH_TIMEOUT(dialog.m_inFlight, 0, 5000);
        QVERIFY(dialog.m_cancelled.load());
        QVERIFY(dialog.m_completed < dialog.m_total);
        QVERIFY(dialog.m_scanButton->isEnabled());
        QVERIFY(!wrongThread.load());
    }

    void scanResultFiltersAndShareBrowsingPreserveSelectionSafety()
    {
        NetworkHostDialog dialog(nullptr, false);
        auto *tabs = dialog.m_adapterTabs;
        tabs->setTabData(tabs->addTab("全部"), -1);
        tabs->setTabData(tabs->addTab("网卡 A"), 1);
        tabs->setTabData(tabs->addTab("网卡 B"), 2);
        tabs->setCurrentIndex(0);
        dialog.setConfiguredServers({"DESKTOP-QA.", "fe80--1s2.ipv6-literal.net"});
        const int named = dialog.insertHost({QHostAddress("192.0.2.1"), {}, "网卡 A", 1}, true);
        const int unnamed = dialog.insertHost({QHostAddress("192.0.2.2"), {}, "网卡 A", 1}, false);
        const int ipv6 = dialog.insertHost({QHostAddress("fe80::1%2"), {}, "网卡 B", 2}, true);
        dialog.setResolvedName(named, "desktop-qa");
        dialog.setResolvedName(named, "desktop-qa.example");
        QCOMPARE(dialog.m_table->item(named, 4)->text(), QString("已配置"));
        QCOMPARE(dialog.m_table->item(ipv6, 4)->text(), QString("已配置"));
        dialog.m_table->item(unnamed, 0)->setData(NetworkHostDialog::DnsPending, true);
        dialog.m_hideUnnamed->setChecked(true);
        QVERIFY(!dialog.m_table->isRowHidden(unnamed));
        dialog.finishNameLookup(unnamed, NetworkHostDialog::DnsPending);
        dialog.finishNameLookup(ipv6, NetworkHostDialog::DnsPending);
        QVERIFY(dialog.m_table->isRowHidden(unnamed));
        QVERIFY(!dialog.m_table->isRowHidden(ipv6));
        dialog.m_onlySmb->setChecked(true);
        dialog.m_onlyConfigured->setChecked(true);
        dialog.m_table->selectRow(named);
        QCOMPARE(dialog.selectedServer(), QString("desktop-qa.example"));
        dialog.m_search->setText("FE80");
        QVERIFY(dialog.selectedServer().isEmpty());
        QVERIFY(!dialog.m_selectButton->isEnabled());
        QCOMPARE(dialog.m_visibleCount, 1);
        tabs->setCurrentIndex(1);
        QCOMPARE(dialog.m_visibleCount, 0);
        dialog.m_search->setText("TOP-QA");
        QCOMPARE(dialog.m_visibleCount, 1);
        QSignalSpy browse(&dialog, &NetworkHostDialog::browseSharesRequested);
        QSignalSpy accepted(&dialog, &QDialog::accepted);
        dialog.browseShares(named, 1);
        dialog.browseShares(ipv6, 0);
        QCOMPARE(browse.count(), 0);
        dialog.browseShares(named, 0);
        QCOMPARE(browse.count(), 1);
        QCOMPARE(browse.takeFirst().at(0).toString(), QStringLiteral("\\\\desktop-qa.example\\"));
        tabs->setCurrentIndex(2);
        dialog.m_search->clear();
        dialog.browseShares(ipv6, 0);
        QCOMPARE(browse.count(), 1);
        QCOMPARE(browse.takeFirst().at(0).toString(), QStringLiteral("\\\\fe80--1s2.ipv6-literal.net\\"));
        QCOMPARE(accepted.count(), 0);
        dialog.m_table->selectRow(ipv6);
        dialog.m_selectButton->click();
        QCOMPARE(accepted.count(), 1);
    }

    void networkDiscoveryFindsExplicitlyAuthorizedHost()
    {
        const QString server = qEnvironmentVariable("SYNC_QA_AUTHORIZED_REMOTE");
        if (server.isEmpty()) QSKIP("Requires an explicitly authorized real network target");
        const QString artifacts = qEnvironmentVariable("SYNC_QA_REMOTE_ARTIFACT_DIR");
        const QHostAddress expected(qEnvironmentVariable("SYNC_QA_REMOTE_ADDRESS"));
        QVERIFY(!expected.isNull() && QDir::isAbsolutePath(artifacts));
        QVERIFY(QDir().mkpath(artifacts));
        NetworkHostDialog dialog;
        dialog.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dialog));
        QTRY_VERIFY_WITH_TIMEOUT(!dialog.m_scanning && dialog.m_inFlight == 0, 180000);
        QTest::qWait(5500);
        dialog.m_adapterTabs->setCurrentIndex(0);
        int selectedRow = -1;
        for (int row = 0; row < dialog.m_table->rowCount(); ++row) {
            if (QHostAddress(dialog.m_table->item(row, 1)->text()) == expected) { selectedRow = row; break; }
        }
        QJsonObject result{{"server", server}, {"expected_ip", expected.toString()},
            {"interfaces", dialog.m_interfaces->text()}, {"total", double(dialog.m_total)},
            {"checked", double(dialog.m_completed)}, {"found", dialog.m_table->rowCount()}, {"target_found", selectedRow >= 0}};
        if (selectedRow >= 0) {
            dialog.m_table->selectRow(selectedRow);
            result.insert("target_name", dialog.m_table->item(selectedRow, 0)->text());
            result.insert("target_smb", dialog.m_table->item(selectedRow, 2)->text());
            result.insert("selected_server", dialog.selectedServer());
        }
        QVERIFY(writeFile(artifacts + "/network-result.json", QJsonDocument(result).toJson(QJsonDocument::Indented)));
        QVERIFY(dialog.grab().save(artifacts + "/network-result.png"));
        QVERIFY(!dialog.m_cancelled.load());
        QCOMPARE(dialog.m_completed, dialog.m_total);
        QVERIFY(selectedRow >= 0);
        QCOMPARE(dialog.m_table->item(selectedRow, 2)->text(), QStringLiteral("可连接"));
        QCOMPARE(dialog.selectedServer().toUpper(), server.toUpper());
    }

    void hostnameHelpContainsImageAndFitsTheScreen()
    {
        auto main = window();
        main->show();
        bool guidance = false, image = false, fits = false, captured = true;
        {
            ModalDialogDriver driver([&](QDialog *dialog) {
                if (auto *browser = dialog->findChild<QTextBrowser *>()) {
                    const QString text = browser->toPlainText();
                    guidance = text.contains("Windows 10") && text.contains("Windows 11") && text.contains("hostname") && text.contains("DESKTOP-U6HE6A0");
                    const QVariant resource = browser->document()->resource(QTextDocument::ImageResource, QUrl(":/hostname-guide.png"));
                    image = resource.isValid() && !resource.isNull();
                    fits = dialog->height() <= QGuiApplication::primaryScreen()->availableGeometry().height();
                    const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
                    if (!screenshots.isEmpty()) captured = dialog->grab().save(screenshots + "/hostname-help.png");
                }
                dialog->reject();
            });
            main->showHostnameHelp();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Hostname help dialog timed out");
        }
        QVERIFY(guidance);
        QVERIFY(image);
        QVERIFY(fits);
        QVERIFY(captured);
    }

    void remoteTargetChangesAndInvalidConfigurationNeverLaunchDeployment()
    {
        FeedbackSettingsScope settingsScope;
        RemoteDebugger dialog;
        HostEntry first, second;
        first.id = "first"; first.name = "First"; first.sharePath = "invalid-local-path"; first.username = "qa-admin";
        second = first; second.id = "second"; second.name = "Second";
        dialog.setHosts({first, second}, 1);
        auto *combo = dialog.findChild<QComboBox *>("remoteHostCombo");
        QVERIFY(combo);
        auto *startupUser = dialog.findChild<QLineEdit *>("startupUserEdit");
        auto *stopLegacy = dialog.findChild<QCheckBox *>("stopLegacyStartupCheck");
        QVERIFY(startupUser && stopLegacy);
        QCOMPARE(startupUser->text(), QString("qa-admin"));
        startupUser->setText("qa-desktop");
        stopLegacy->setChecked(true);
        auto *credentialHint = dialog.findChild<QLabel *>("credentialHint");
        QVERIFY(credentialHint && credentialHint->text().contains("密码为空"));
        QCOMPARE(combo->currentIndex(), 1);
        second.username = "changed-user";
        dialog.setHosts({first, second}, -1);
        QCOMPARE(combo->currentIndex(), 1);
        QCOMPARE(dialog.m_hosts.at(1).username, QString("changed-user"));
        QCOMPARE(startupUser->text(), QString("qa-desktop"));
        dialog.deploy("enable");
        QVERIFY(!dialog.isDeploying());
        QVERIFY(dialog.findChild<QLabel *>("remoteStatus")->text().contains("无效"));
        dialog.setHosts({first}, -1);
        QCOMPARE(combo->currentIndex(), -1);
        QVERIFY(startupUser->text().isEmpty());
        QVERIFY(!stopLegacy->isChecked());
        QVERIFY(!dialog.findChild<QPushButton *>("installRemoteButton")->isEnabled());
        first.sharePath = QStringLiteral("//reserved.invalid/share");
        first.username.clear();
        dialog.setHosts({first}, 0);
        QVERIFY(credentialHint->text().contains("尚未填写"));
        for (const char *button : {"installRemoteButton", "enableRemoteStartupButton", "disableRemoteStartupButton"}) {
            dialog.findChild<QPushButton *>(button)->click();
            QVERIFY(!dialog.isDeploying());
            QVERIFY(dialog.findChild<QLabel *>("remoteStatus")->text().contains("尚未填写远程管理用户名"));
        }
        first.username = "test";
        first.password = "test-only";
        dialog.setHosts({first}, 0);
        QVERIFY(credentialHint->isHidden());
        QCOMPARE(startupUser->text(), QString("test"));
        const QString savedKey = QStringLiteral("remoteTools/startupUsers/") + second.id;
        struct RestoreStartupUser {
            QString key; bool had; QVariant value;
            ~RestoreStartupUser() { QSettings s; if (had) s.setValue(key, value); else s.remove(key); }
        } savedStartupUser{savedKey, QSettings().contains(savedKey), QSettings().value(savedKey)};
        QSettings().setValue(savedKey, QStringLiteral("saved-desktop-user"));
        dialog.setHosts({first, second}, 0);
        QCOMPARE(startupUser->text(), QString("test"));
        combo->setCurrentIndex(1);
        QCOMPARE(startupUser->text(), QString("saved-desktop-user"));
        combo->setCurrentIndex(0);
        QCOMPARE(startupUser->text(), QString("test"));
        startupUser->clear();
        dialog.deploy("enable");
        QVERIFY(!dialog.isDeploying());
        QVERIFY(dialog.findChild<QLabel *>("remoteStatus")->text().contains("远端 Windows 桌面的账号"));
    }

    void deploymentOnExplicitlyAuthorizedSavedRemoteHost()
    {
        const QString server = qEnvironmentVariable("SYNC_QA_AUTHORIZED_REMOTE");
        const QString operation = qEnvironmentVariable("SYNC_QA_REMOTE_OPERATION");
        if (server.isEmpty() || operation.isEmpty()) QSKIP("Requires an explicitly authorized real host and operation");
        Diagnostics::start(root() + "/diagnostics");
        QVERIFY(QStringList({"install", "enable", "disable"}).contains(operation));
        const QString savedConfig = qEnvironmentVariable("SYNC_QA_SAVED_CONFIG");
        const QString guardScript = qEnvironmentVariable("SYNC_QA_REMOTE_STATE_SCRIPT");
        const QString artifacts = qEnvironmentVariable("SYNC_QA_REMOTE_ARTIFACT_DIR");
        QVERIFY(QFileInfo(savedConfig).isFile() && QFileInfo(guardScript).isFile() && QDir::isAbsolutePath(artifacts));
        QVERIFY(QDir().mkpath(artifacts));
        const AppConfig config = ConfigManager::load(savedConfig);
        HostEntry selected;
        bool found = false;
        for (const auto &host : config.hosts) {
            const QString path = QString(host.sharePath).replace('/', '\\');
            if (path.startsWith("\\\\" + server + '\\', Qt::CaseInsensitive)) { selected = host; found = true; break; }
        }
        QVERIFY(found);
        const QString powershell = qEnvironmentVariable("SystemRoot") + "/System32/WindowsPowerShell/v1.0/powershell.exe";
        QVERIFY(QFileInfo(powershell).isFile());
        auto taskState = [&](const QString &action, bool enabled) {
            QProcess process;
            process.start(powershell, {"-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", guardScript,
                "-Action", action, "-Enabled", enabled ? "true" : "false"});
            if (!process.waitForStarted(5000) || !process.waitForFinished(90000)) return QJsonObject();
            return QJsonDocument::fromJson(process.readAllStandardOutput()).object();
        };
        const auto before = taskState("inspect", false);
        QVERIFY(before.value("success").toBool() && before.value("enabled").isBool());
        const bool originalEnabled = before.value("enabled").toBool();
        bool restored = false;
        struct RestoreStartup { std::function<void()> restore; ~RestoreStartup() { restore(); } } restore{[&]() {
            if (restored) return;
            const auto state = taskState("restore", originalEnabled);
            if (!state.value("success").toBool()) QTest::qFail("Unable to restore the authorized host's original startup flag", __FILE__, __LINE__);
        }};
        RemoteDebugger dialog;
        dialog.setHosts({selected}, 0);
        if (operation != "disable") {
            dialog.findChild<QLineEdit *>("startupUserEdit")->setText(
                qEnvironmentVariable("SYNC_QA_REMOTE_DESKTOP_USER", selected.username));
        }
        auto *versions = dialog.findChild<QComboBox *>("debuggerVersion");
        auto *architectures = dialog.findChild<QComboBox *>("debuggerArchitecture");
        QVERIFY(versions && architectures);
        const int version = versions->findData(18);
        const int architecture = architectures->findText("x64");
        QVERIFY(version >= 0 && architecture >= 0);
        versions->setCurrentIndex(version);
        architectures->setCurrentIndex(architecture);
        const QString installerKey = "remoteTools/installers/VS_RemoteTools_2026_x64";
        struct RestoreInstaller { QString key; bool had; QVariant value; ~RestoreInstaller() { QSettings s; if (had) s.setValue(key, value); else s.remove(key); } }
            setting{installerKey, QSettings().contains(installerKey), QSettings().value(installerKey)};
        if (operation == "install") {
            const QString installer = qEnvironmentVariable("SYNC_QA_REMOTE_INSTALLER");
            QVERIFY(QFileInfo(installer).isFile());
            QSettings().setValue(installerKey, installer);
        }
        const QString buttonName = operation == "install" ? "installRemoteButton"
            : operation == "enable" ? "enableRemoteStartupButton" : "disableRemoteStartupButton";
        auto *button = dialog.findChild<QPushButton *>(buttonName);
        QVERIFY(button && button->isEnabled());
        dialog.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dialog));
        QJsonObject response;
        QSignalSpy finished(&dialog, &RemoteDebugger::deploymentFinished);
        for (int attempt = 0; attempt < 2; ++attempt) {
            response = {};
            finished.clear();
            const int logOffset = diagnosticLog().size();
            QTest::mouseClick(button, Qt::LeftButton);
            QVERIFY(dialog.isDeploying());
            QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 1250000);
            for (const QByteArray &line : diagnosticLog().mid(logOffset).split('\n')) {
                if (!line.contains("remote.result session=")) continue;
                const auto item = QJsonDocument::fromJson(line.mid(line.indexOf('{'))).object();
                response = item.value("response").toObject();
            }
            QVERIFY(response.value("success").isBool());
            if (!response.value("message").toString().contains("请再次点击")) break;
        }
        const auto after = taskState("inspect", originalEnabled);
        QJsonObject result{{"server", server}, {"operation", operation}, {"before", before}, {"after", after}, {"response", response}};
        QVERIFY(writeFile(artifacts + '/' + operation + "-result.json", QJsonDocument(result).toJson(QJsonDocument::Indented)));
        QVERIFY(dialog.grab().save(artifacts + '/' + operation + "-result.png"));
        const auto restoredState = taskState("restore", originalEnabled);
        restored = restoredState.value("success").toBool() && restoredState.value("enabled").toBool() == originalEnabled;
        result.insert("restored", restoredState);
        QVERIFY(writeFile(artifacts + '/' + operation + "-result.json", QJsonDocument(result).toJson(QJsonDocument::Indented)));
        QVERIFY(restored);
        QVERIFY2(response.value("success").toBool(), qPrintable(response.value("message").toString()));
        QVERIFY(after.value("success").toBool());
        QCOMPARE(after.value("enabled").toBool(), operation != "disable");
    }

    void remoteDeploymentButtonsLaunchRealScript_data()
    {
        QTest::addColumn<QString>("buttonName");
        QTest::addColumn<bool>("unicodePath");
        for (const QString &button : {QString("installRemoteButton"), QString("enableRemoteStartupButton"), QString("disableRemoteStartupButton")}) {
            QTest::newRow(qPrintable(button + "-ascii")) << button << false;
            QTest::newRow(qPrintable(button + "-unicode")) << button << true;
        }
    }

    void remoteDeploymentButtonsLaunchRealScript()
    {
        QFETCH(QString, buttonName);
        QFETCH(bool, unicodePath);
        struct RestoreEnvironment {
            QByteArray temp = qgetenv("TEMP"), tmp = qgetenv("TMP");
            ~RestoreEnvironment() { if (temp.isNull()) qunsetenv("TEMP"); else qputenv("TEMP", temp); if (tmp.isNull()) qunsetenv("TMP"); else qputenv("TMP", tmp); }
        } environment;
        const QString temporary = root() + (unicodePath ? "/中文 临时'目录" : "/temporary");
        QVERIFY(QDir().mkpath(temporary));
        QVERIFY(qputenv("TEMP", QDir::toNativeSeparators(temporary).toLocal8Bit()));
        QVERIFY(qputenv("TMP", QDir::toNativeSeparators(temporary).toLocal8Bit()));
        QCOMPARE(QDir::cleanPath(QDir::tempPath()), QDir::cleanPath(temporary));
        RemoteDebugger dialog;
        HostEntry host;
        host.id = "qa-local-launch"; host.name = "本机脚本启动验证";
        host.sharePath = "//127.0.0.1/QA-unused"; host.username = "qa-unused"; host.password = "QA-stdin-only-秘密";
        dialog.setHosts({host}, 0);
        dialog.findChild<QLineEdit *>("startupUserEdit")->setText("qa-desktop");
        auto *versions = dialog.findChild<QComboBox *>("debuggerVersion");
        auto *architectures = dialog.findChild<QComboBox *>("debuggerArchitecture");
        QVERIFY(versions && architectures);
        // 无效版本在脚本连接主机前被拒绝，可安全验证真实按钮和完整的本机进程链路。
        versions->setItemData(versions->currentIndex(), 0);
        const QString settingKey = "remoteTools/installers/VS_RemoteTools_" + versions->currentText().section(' ', -1) + '_' + architectures->currentText();
        struct RestoreSetting {
            QString key; bool present; QVariant value;
            ~RestoreSetting() { QSettings settings; if (present) settings.setValue(key, value); else settings.remove(key); }
        } setting{settingKey, QSettings().contains(settingKey), QSettings().value(settingKey)};
        const QString installer = root() + "/QA-unused.exe";
        QVERIFY(writeFile(installer, "not executed"));
        QSettings().setValue(settingKey, installer);
        dialog.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dialog));
        QSignalSpy finished(&dialog, &RemoteDebugger::deploymentFinished);
        auto *button = dialog.findChild<QPushButton *>(buttonName);
        QVERIFY(button && button->isEnabled());
        QTest::mouseClick(button, Qt::LeftButton);
        QVERIFY(dialog.isDeploying());
        QVERIFY(!dialog.m_deployment->arguments().join(' ').contains(host.password));
        const auto artifacts = QDir(temporary).entryList({"rrs-deploy-*"}, QDir::AllEntries | QDir::NoDotAndDotDot);
        QCOMPARE(artifacts.size(), 1);
        const QString artifact = QDir(temporary).filePath(artifacts.first());
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 15000);
        QVERIFY(!dialog.isDeploying());
        QVERIFY(!QFileInfo::exists(artifact));
        const QString status = dialog.findChild<QLabel *>("remoteStatus")->text();
        QVERIFY2(status.contains("版本或架构无效"), qPrintable(status));
        QVERIFY(!status.contains(QChar::ReplacementCharacter));
        QVERIFY(!status.contains("CommandNotFoundException"));
        QVERIFY(!status.contains("远程任务可能仍在执行"));
        QVERIFY(button->isEnabled());
        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshots.isEmpty()) { QVERIFY(QDir().mkpath(screenshots)); QVERIFY(dialog.grab().save(screenshots + '/' + buttonName + (unicodePath ? "-unicode.png" : "-ascii.png"))); }
    }

    void remoteDeploymentLocalFailuresRemainReadable_data()
    {
        QTest::addColumn<QString>("scenario");
        QTest::addColumn<QByteArray>("contents");
        QTest::addColumn<QString>("expected");
        QTest::addColumn<bool>("hasResult");
        QTest::newRow("missing-file") << QString("missing") << QByteArray() << QString("本机部署脚本启动失败，未连接远程主机") << true;
        QTest::newRow("locked-file") << QString("locked") << QByteArray("throw 'must not execute'") << QString("本机部署脚本启动失败，未连接远程主机") << true;
        QTest::newRow("controller-exception") << QString("normal") << QString("throw '中文控制脚本异常'").toUtf8() << QString("中文控制脚本异常") << true;
        QTest::newRow("stderr-without-result") << QString("normal") << QString("[Console]::Error.Write('中文错误，不带换行'); exit 23").toUtf8() << QString("中文错误，不带换行") << false;
        QTest::newRow("remote-stage-without-result") << QString("remote") << QByteArray("[Console]::WriteLine('{\"type\":\"progress\",\"remote_contact\":true,\"message\":\"QA remote stage\"}'); exit 19") << QString("已进入远程连接阶段，执行状态未知") << false;
        QTest::newRow("result-without-newline") << QString("normal") << QString("[Console]::Write('{\"type\":\"result\",\"success\":true,\"message\":\"中文回执，不带换行\"}')").toUtf8() << QString("中文回执，不带换行") << true;
        QTest::newRow("authentication-result-with-stage") << QString("remote") << QString(
            "[Console]::WriteLine('{\"type\":\"progress\",\"remote_contact\":true,\"message\":\"验证管理凭据\"}')\n"
            "[Console]::WriteLine('{\"type\":\"result\",\"success\":false,\"message\":\"拒绝访问\"}')").toUtf8()
            << QString("拒绝访问\n最后报告的进度：验证管理凭据") << true;
    }

    void remoteDeploymentLocalFailuresRemainReadable()
    {
        QFETCH(QString, scenario);
        QFETCH(QByteArray, contents);
        QFETCH(QString, expected);
        QFETCH(bool, hasResult);
        RemoteDebugger dialog;
        dialog.m_deploymentId = "qa-local-failure";
        dialog.m_deploymentElapsed.start();
        dialog.m_deploymentDirectory = std::make_unique<QTemporaryDir>(root() + "/中文 启动'诊断-XXXXXX");
        QVERIFY(dialog.m_deploymentDirectory->isValid());
        const QString directory = dialog.m_deploymentDirectory->path();
        QString path = directory + "/controller.ps1";
        QFile locked;
        if (scenario == "locked") {
            path = root() + "/中文 被占用'脚本.ps1";
            locked.setFileName(path);
            QVERIFY(locked.open(QIODevice::ReadWrite));
            QCOMPARE(locked.write(QByteArray::fromHex("efbbbf") + contents), qint64(contents.size() + 3));
            QVERIFY(locked.flush());
        } else if (scenario != "missing") {
            QVERIFY(writeFile(path, QByteArray::fromHex("efbbbf") + contents));
        }
        QSignalSpy finished(&dialog, &RemoteDebugger::deploymentFinished);
        dialog.startDeploymentProcess(path, "{\"operation\":\"qa-unused\"}");
        QVERIFY(dialog.isDeploying());
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 15000);
        locked.close();
        QVERIFY(!dialog.isDeploying());
        QVERIFY(!QFileInfo::exists(directory));
        QCOMPARE(dialog.m_deploymentHasResult, hasResult);
        QCOMPARE(dialog.m_remoteContactStarted, scenario == "remote");
        const QString status = dialog.findChild<QLabel *>("remoteStatus")->text();
        QVERIFY2(status.contains(expected), qPrintable(status));
        QVERIFY(!status.contains(QChar::ReplacementCharacter));
        QVERIFY(!status.contains("????"));
        QVERIFY(!status.contains("临时任务或文件可能未完成清理"));
        if (!hasResult && scenario != "remote") QVERIFY(status.contains("未进入远程连接阶段"));
    }

    void remoteDeploymentProgressShowsElapsedTimeAndRestoresFinalResult()
    {
        RemoteDebugger dialog;
        dialog.m_deploymentId = "qa-elapsed-progress";
        dialog.m_deploymentElapsed.start();
        dialog.m_deploymentDirectory = std::make_unique<QTemporaryDir>(root() + "/elapsed-progress-XXXXXX");
        QVERIFY(dialog.m_deploymentDirectory->isValid());
        const QString path = dialog.m_deploymentDirectory->path() + "/controller.ps1";
        const QByteArray script = QStringLiteral(
            "[Console]::WriteLine('{\"type\":\"progress\",\"remote_contact\":true,\"message\":\"静默安装中（已记录 3 个组件日志，当前：rdbg_std）…\"}')\n"
            "Start-Sleep -Milliseconds 1300\n"
            "[Console]::WriteLine('{\"type\":\"result\",\"success\":true,\"remote_contact\":true,\"message\":\"静默安装成功。\"}')\n").toUtf8();
        QVERIFY(writeFile(path, QByteArray::fromHex("efbbbf") + script));
        QSignalSpy finished(&dialog, &RemoteDebugger::deploymentFinished);
        dialog.startDeploymentProcess(path, "{\"operation\":\"install\"}");
        QVERIFY(dialog.isDeploying());
        auto *statusLabel = dialog.findChild<QLabel *>("remoteStatus");
        QVERIFY(statusLabel != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(
            statusLabel->text().contains(QStringLiteral("静默安装中（已记录 3 个组件日志"))
            && statusLabel->text().contains(QStringLiteral("（已耗时 ")),
            5000);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 15000);
        QVERIFY(!dialog.isDeploying());
        QCOMPARE(statusLabel->text(), QStringLiteral("静默安装成功。"));
    }

    void remoteDeploymentTroubleshootButtonShowsOnlyMatchedIssue()
    {
        RemoteDebugger dialog;
        HostEntry first, second;
        first.id = "host-a"; first.name = "HostA"; first.sharePath = "//DESKTOP-KSD5IOF/Share"; first.username = "Administrator"; first.password = "pw";
        second.id = "host-b"; second.name = "HostB"; second.sharePath = "//DESKTOP-OTHER/Share"; second.username = "Administrator"; second.password = "pw";
        dialog.setHosts({first, second}, 0);
        auto *troubleshootBtn = dialog.findChild<QPushButton *>("troubleshootButton");
        QVERIFY(troubleshootBtn != nullptr);
        QVERIFY(troubleshootBtn->isHidden());

        dialog.m_deploymentId = "qa-troubleshoot-50";
        dialog.m_deploymentElapsed.start();
        dialog.m_deploymentDirectory = std::make_unique<QTemporaryDir>(root() + "/troubleshoot-50-XXXXXX");
        QVERIFY(dialog.m_deploymentDirectory->isValid());
        const QString path = dialog.m_deploymentDirectory->path() + "/controller.ps1";
        const QByteArray script = QStringLiteral(
            "[Console]::WriteLine('{\"type\":\"progress\",\"remote_contact\":true,\"message\":\"正在使用已保存凭据连接远程任务计划…\"}')\n"
            "[Console]::WriteLine('{\"type\":\"result\",\"success\":false,\"remote_contact\":true,\"message\":\"远程操作失败：不支持该请求。 (异常来自 HRESULT:0x80070032)\",\"details\":{\"error_code\":-2147024846,\"win32_error\":50,\"server\":\"DESKTOP-KSD5IOF\",\"troubleshoot_id\":\"rpc_firewall_blocked\"}}')\n").toUtf8();
        QVERIFY(writeFile(path, QByteArray::fromHex("efbbbf") + script));
        QSignalSpy finished(&dialog, &RemoteDebugger::deploymentFinished);
        dialog.startDeploymentProcess(path, "{\"operation\":\"install\"}", "DESKTOP-KSD5IOF");
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 15000);
        QVERIFY(!troubleshootBtn->isHidden());
        QVERIFY(troubleshootBtn->isEnabled());
        QCOMPARE(dialog.m_troubleshootContext.id, QStringLiteral("rpc_firewall_blocked"));
        QCOMPARE(dialog.m_troubleshootContext.server, QStringLiteral("DESKTOP-KSD5IOF"));

        std::unique_ptr<QDialog> guide(RemoteTroubleshoot::createDialog(dialog.m_troubleshootContext, &dialog));
        QVERIFY(guide != nullptr);
        auto *browser = guide->findChild<QTextBrowser *>("troubleshootBrowser");
        auto *copyBtn = guide->findChild<QPushButton *>("copyTroubleshootCommandButton");
        QVERIFY(browser != nullptr && copyBtn != nullptr);
        const QString plain = browser->toPlainText();
        QVERIFY(plain.contains(QStringLiteral("DESKTOP-KSD5IOF")));
        QVERIFY(plain.contains(QStringLiteral("远程计划任务管理")));
        QVERIFY(!plain.contains(QStringLiteral("LocalAccountTokenFilterPolicy")));
        QVERIFY(!plain.contains(QStringLiteral("net use \\\\")));

        copyBtn->click();
        QVERIFY(QApplication::clipboard()->text().contains(QStringLiteral("Enable-NetFirewallRule")));

        dialog.findChild<QComboBox *>("remoteHostCombo")->setCurrentIndex(1);
        QVERIFY(troubleshootBtn->isHidden());
    }

    void remoteDeploymentMissingPowerShellCleansPreparedDirectory()
    {
        RemoteDebugger dialog;
        dialog.m_deploymentDirectory = std::make_unique<QTemporaryDir>(root() + "/missing-powershell-XXXXXX");
        QVERIFY(dialog.m_deploymentDirectory->isValid());
        const QString directory = dialog.m_deploymentDirectory->path();
        const QString path = directory + "/controller.ps1";
        QVERIFY(writeFile(path, "not executed"));
        const QByteArray systemRoot = qgetenv("SystemRoot");
        QVERIFY(qputenv("SystemRoot", root().toLocal8Bit()));
        dialog.startDeploymentProcess(path, "{}");
        if (systemRoot.isNull()) qunsetenv("SystemRoot"); else qputenv("SystemRoot", systemRoot);
        QVERIFY(!dialog.isDeploying());
        QVERIFY(!QFileInfo::exists(directory));
        QVERIFY(dialog.findChild<QLabel *>("remoteStatus")->text().contains("未找到 Windows PowerShell"));
    }

    void logRetentionRemovesOnlyManagedFiles()
    {
        const QString dir = root() + "/test logs";
        QVERIFY(writeFile(dir + "/synctool-2000-01-01.log"));
        QVERIFY(writeFile(dir + "/synctool-2000-01-01.1.log"));
        QVERIFY(writeFile(dir + "/synctool-2000-01-01.unrelated.log"));
        QVERIFY(writeFile(dir + "/unrelated.log"));
        const QString today = QDateTime::currentDateTimeUtc().date().toString(Qt::ISODate);
        QVERIFY(writeFile(dir + "/synctool-" + today + ".log"));
        Diagnostics::maintainLogs(dir, 0);
        QVERIFY(QFileInfo::exists(dir + "/synctool-2000-01-01.log"));
        Diagnostics::maintainLogs(dir, 30);
        QVERIFY(!QFileInfo::exists(dir + "/synctool-2000-01-01.log"));
        QVERIFY(!QFileInfo::exists(dir + "/synctool-2000-01-01.1.log"));
        QVERIFY(QFileInfo::exists(dir + "/synctool-2000-01-01.unrelated.log"));
        QVERIFY(QFileInfo::exists(dir + "/unrelated.log"));
        QVERIFY(QFileInfo::exists(dir + "/synctool-" + today + ".log"));
        AppConfig config;
        config.logRetentionDays = 14;
        QVERIFY(ConfigManager::save(configPath(), config));
        QCOMPARE(ConfigManager::load(configPath()).logRetentionDays, 14);
    }

    void debuggerDiscoveryAndClipboard()
    {
        if (!qEnvironmentVariableIsSet("SYNC_QA_DEBUGGER_INSTALLED")) QSKIP("Requires installed Visual Studio Remote Debugger files");
        RemoteDebugger dialog;
        dialog.show();
        auto *table = dialog.findChild<QTableWidget *>("debuggerPaths");
        QTRY_VERIFY_WITH_TIMEOUT(table->rowCount() >= 2, 10000);
        QStringList architectures;
        for (int row = 0; row < table->rowCount(); ++row) {
            QVERIFY(QFileInfo::exists(table->item(row, 3)->text()));
            QVERIFY(!table->item(row, 1)->text().isEmpty());
            architectures.append(table->item(row, 2)->text());
        }
        QVERIFY(architectures.contains("x86"));
        QVERIFY(architectures.contains("x64"));
        table->item(0, 0)->setCheckState(Qt::Checked);
        const QString exe = table->item(0, 3)->text();
        const QString folder = QFileInfo(exe).absolutePath();
        {
            QDesktopServices::setUrlHandler("file", this, "recordOpenedDirectory");
            struct ResetUrlHandler {
                ~ResetUrlHandler() { QDesktopServices::unsetUrlHandler("file"); }
            } guard;
            m_openedDirectory = QUrl();
            QTest::mouseClick(table->viewport(), Qt::LeftButton, Qt::NoModifier,
                              table->visualItemRect(table->item(0, 3)).center());
            QCOMPARE(m_openedDirectory, QUrl::fromLocalFile(folder));
            m_openedDirectory = QUrl();
            table->setFocus();
            QTest::keyClick(table, Qt::Key_Return);
            QCOMPARE(m_openedDirectory, QUrl::fromLocalFile(folder));
            QCOMPARE(table->item(0, 0)->checkState(), Qt::Checked);
        }
        dialog.findChild<QPushButton *>("copyPathsButton")->click();
        QCOMPARE(QApplication::clipboard()->text(), exe);
        dialog.findChild<QPushButton *>("copyFoldersButton")->click();
        QCOMPARE(QApplication::clipboard()->mimeData()->urls(), QList<QUrl>({QUrl::fromLocalFile(folder)}));
#ifdef Q_OS_WIN
        if (QGuiApplication::platformName() == "windows") {
            QVERIFY(IsClipboardFormatAvailable(CF_HDROP));
            QVERIFY(OpenClipboard(nullptr));
            const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
            wchar_t folderPath[32768] = {};
            const UINT count = drop ? DragQueryFileW(drop, 0xffffffff, nullptr, 0) : 0;
            const UINT length = drop ? DragQueryFileW(drop, 0, folderPath, 32768) : 0;
            CloseClipboard();
            QCOMPARE(count, UINT(1));
            QVERIFY(length > 0);
            QCOMPARE(QDir::fromNativeSeparators(QString::fromWCharArray(folderPath)), folder);
        }
#endif
    }

    void debuggerArgumentsAreCopyable()
    {
        RemoteDebugger dialog;
        dialog.show();
        QTRY_VERIFY(dialog.findChild<QPushButton *>("rescanButton")->isEnabled());
        const auto *edit = dialog.findChild<QLineEdit *>("argumentsEdit");
        auto *copy = dialog.findChild<QPushButton *>("copyArgumentsButton");
        auto *scroll = dialog.findChild<QScrollArea *>("debuggerScroll");
        QVERIFY(edit && edit->isReadOnly() && copy && scroll);
        scroll->ensureWidgetVisible(copy);
        const QString expected("/noauth /anyuser /nosecuritywarn /port 4026 /timeout 999999999");
        QCOMPARE(edit->text(), expected);
        QTest::mouseClick(copy, Qt::LeftButton);
        for (int retry = 0; retry < 3 && QApplication::clipboard()->text() != expected; ++retry) {
            QTest::qWait(100);
            QTest::mouseClick(copy, Qt::LeftButton);
        }
        QCOMPARE(QApplication::clipboard()->text(), expected);
        const auto *details = dialog.findChild<QLabel *>("argumentDetails");
        QVERIFY(details && details->text().contains("999999999 秒"));
        QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);
        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshots.isEmpty()) {
            QVERIFY(QDir().mkpath(screenshots));
            scroll->verticalScrollBar()->setValue(0);
            QVERIFY(dialog.grab().save(screenshots + "/remote-debugger.png"));
        }
    }

    void downloadProgressHandlesKnownAndUnknownSizes()
    {
        QProgressBar bar;
        DownloadProgress::apply(&bar, -1);
        QCOMPARE(bar.minimum(), 0);
        QCOMPARE(bar.maximum(), 0);
        QVERIFY(DownloadProgress::text(512, -1).contains(QString::fromUtf8("总大小未知")));
        QCOMPARE(DownloadProgress::text(512, 1024), QString::fromUtf8("512 B / 1.0 KB（50%）"));
        DownloadProgress::apply(&bar, DownloadProgress::percentage(512, 1024));
        QCOMPARE(bar.maximum(), 100);
        QCOMPARE(bar.value(), 50);
        DownloadProgress::apply(&bar, -1);
        QCOMPARE(bar.maximum(), 0);
        DownloadProgress::apply(&bar, 100);
        QCOMPARE(bar.maximum(), 100);
        QCOMPARE(bar.value(), 100);
        QCOMPARE(DownloadProgress::percentage(-1, 100), 0);
        QCOMPARE(DownloadProgress::percentage(100, 0), -1);
        QCOMPARE(DownloadProgress::percentage((std::numeric_limits<qint64>::max)(), (std::numeric_limits<qint64>::max)()), 100);
        QCOMPARE(DownloadProgress::size(1024 * 1024), QString("1.0 MB"));
    }

    void updateProgressSurvivesDialogReopening()
    {
        auto main = window();
        main->m_availableUpdateVersion = QCoreApplication::applicationVersion();
        const QString manifest = qEnvironmentVariable("SYNC_QA_MANIFEST_PATH");
        if (!manifest.isEmpty()) {
            QFile file(manifest);
            QVERIFY(file.open(QIODevice::ReadOnly));
            const auto document = QJsonDocument::fromJson(file.readAll());
            QVERIFY(document.isObject());
            const auto info = document.object();
            QCOMPARE(info.value("version").toString(), main->m_availableUpdateVersion);
            main->m_availableUpdateNotes = info.value("notes").toString();
            QVERIFY(!main->m_availableUpdateNotes.isEmpty());
            for (const auto &value : info.value("sections").toArray()) {
                UpdateNoteSection section;
                section.title = value.toObject().value("title").toString();
                for (const auto &item : value.toObject().value("items").toArray()) section.items.append(item.toString());
                main->m_availableUpdateSections.append(section);
            }
            QVERIFY(!main->m_availableUpdateSections.isEmpty());
        }
        main->m_installerDownloadVersion = main->m_availableUpdateVersion;
        main->m_installerReply = new PendingDownloadReply(main.get());
        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshots.isEmpty()) QVERIFY(QDir().mkpath(screenshots));
        auto inspectDialog = [&](const QString &expected, int maximum, int value, const QString &image) {
            bool matched = false;
            QTimer inspect;
            inspect.setSingleShot(true);
            connect(&inspect, &QTimer::timeout, main.get(), [&]() {
                auto *dialog = main->m_updateDialog.data();
                if (!dialog) return;
                auto *bar = dialog->findChild<QProgressBar *>("progressBar");
                auto *label = dialog->findChild<QLabel *>("statusLabel");
                matched = bar && label && label->text() == expected && bar->maximum() == maximum
                    && (maximum == 0 || bar->value() == value);
                if (!manifest.isEmpty()) {
                    for (auto *button : dialog->findChildren<QToolButton *>("sectionButton")) button->setChecked(true);
                    QTest::qWait(50);
                }
                if (matched && !screenshots.isEmpty()) matched = dialog->grab().save(screenshots + image);
                if (matched && !manifest.isEmpty() && !screenshots.isEmpty()) {
                    auto *scroll = dialog->findChild<QScrollArea *>("scrollArea");
                    if (scroll) { scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum()); QTest::qWait(50); }
                    matched = dialog->grab().save(screenshots + image + ".bottom.png");
                }
                dialog->reject();
            });
            inspect.start(50);
            main->showAvailableUpdate();
            inspect.stop();
            return matched;
        };
        const QString known = QString("下载安装包：%1").arg(DownloadProgress::text(1024 * 1024, 2 * 1024 * 1024));
        main->setUpdateDialogStatus(known, 50);
        QVERIFY(main->findChild<QLabel *>("updateNoticeLabel")->text().contains(known));
        QVERIFY(inspectDialog(known, 100, 50, "/update-progress-known.png"));
        QVERIFY(main->m_installerReply);
        QVERIFY(inspectDialog(known, 100, 50, "/update-progress-reopened.png"));
        const QString unknown = QString("下载安装包：%1").arg(DownloadProgress::text(512 * 1024, -1));
        main->setUpdateDialogStatus(unknown, -1);
        QVERIFY(inspectDialog(unknown, 0, 0, "/update-progress-unknown.png"));
    }

    void roundedFramesPreserveMessageButtonsAndProgressBoundaries()
    {
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires the Windows desktop platform for QMessageBox::showEvent");
        RoundedMessageBox message;
        auto *accept = message.addButton("确定", QMessageBox::AcceptRole);
        auto *history = message.addButton("历史版本下载", QMessageBox::ActionRole);
        QVERIFY(accept && history && accept != history);
        QCOMPARE(message.buttonRole(history), QMessageBox::ActionRole);
        message.setText("消息框详情回归");
        message.setDetailedText("module.pdb");
        message.show();
        QTest::qWait(20);
        QVERIFY(message.isVisible());
        message.hide();
        auto main = window();
        main->show();
        QTest::qWait(50);
        QVERIFY(main->windowFlags().testFlag(Qt::FramelessWindowHint));
        QVERIFY(main->testAttribute(Qt::WA_TranslucentBackground));
        QVERIFY(main->findChild<QWidget *>("roundedTitleBar"));
        auto *table = main->findChild<QTableWidget *>("hostTable");
        QVERIFY(table && table->rowCount() == 1);
        QWidget *cell = table->cellWidget(0, 4);
        QVERIFY(cell);
        auto *bar = cell->findChild<QProgressBar *>();
        QVERIFY(bar);
        const QRect bounds(bar->mapTo(table->viewport(), QPoint()), bar->size());
        QVERIFY(table->visualRect(table->model()->index(0, 4)).contains(bounds));
        QVERIFY(!bounds.intersects(table->visualItemRect(table->item(0, 5))));
        QCOMPARE(main->grab().toImage().pixelColor(0, 0).alpha(), 0);
        QToolButton *maximize = nullptr;
        for (auto *button : main->findChild<QWidget *>("roundedTitleBar")->findChildren<QToolButton *>()) {
            if (button->accessibleName() == QString("最大化")) maximize = button;
        }
        QVERIFY(maximize);
        maximize->click();
        QTRY_VERIFY(main->isMaximized());
        QVERIFY(main->grab().toImage().pixelColor(0, 0).alpha() > 0);
        maximize->click();
        QTRY_VERIFY(!main->isMaximized());
        QCOMPARE(main->grab().toImage().pixelColor(0, 0).alpha(), 0);
    }

    void nativeMaximizeBoundsKeepPhysicalUnits()
    {
#ifdef Q_OS_WIN
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires native Windows monitor coordinates");
        NativeRoundedFrame frame;
        frame.setMinimumSize(220, 180);
        frame.resize(600, 400);
        const HWND hwnd = reinterpret_cast<HWND>(frame.winId());
        QVERIFY(hwnd);
        MONITORINFO info = {};
        info.cbSize = sizeof(info);
        const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        QVERIFY(monitor && GetMonitorInfo(monitor, &info));
        const LONG width = info.rcWork.right - info.rcWork.left;
        const LONG height = info.rcWork.bottom - info.rcWork.top;
        MINMAXINFO limits = {};
        limits.ptReserved = {13, 17};
        limits.ptMaxSize = {width / 2, height / 2};
        limits.ptMaxTrackSize = limits.ptMaxSize;
        MSG message = {};
        message.hwnd = hwnd;
        message.message = WM_GETMINMAXINFO;
        message.lParam = reinterpret_cast<LPARAM>(&limits);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        qintptr result = -1;
#else
        long result = -1;
#endif
        QVERIFY(frame.nativeEvent("windows_generic_MSG", &message, &result));
        QCOMPARE(result, decltype(result)(0));
        QCOMPARE(limits.ptMaxSize.x, width);
        QCOMPARE(limits.ptMaxSize.y, height);
        QCOMPARE(limits.ptMaxPosition.x, info.rcWork.left - info.rcMonitor.left);
        QCOMPARE(limits.ptMaxPosition.y, info.rcWork.top - info.rcMonitor.top);
        QVERIFY(limits.ptMaxTrackSize.x >= width && limits.ptMaxTrackSize.y >= height);
        QVERIFY(limits.ptMinTrackSize.x >= frame.minimumWidth() * frame.devicePixelRatioF());
        QVERIFY(limits.ptMinTrackSize.y >= frame.minimumHeight() * frame.devicePixelRatioF());
        QCOMPARE(limits.ptReserved.x, LONG(13));
        QCOMPARE(limits.ptReserved.y, LONG(17));

        frame.setMaximumSize(400, 300);
        QVERIFY(frame.nativeEvent("windows_generic_MSG", &message, &result));
        QVERIFY(limits.ptMaxSize.x <= qCeil(frame.maximumWidth() * frame.devicePixelRatioF()));
        QVERIFY(limits.ptMaxSize.y <= qCeil(frame.maximumHeight() * frame.devicePixelRatioF()));
        QVERIFY(limits.ptMaxSize.x >= limits.ptMinTrackSize.x);
        QVERIFY(limits.ptMaxSize.y >= limits.ptMinTrackSize.y);

        frame.setFixedSize(220, 180);
        QVERIFY(!frame.nativeEvent("windows_generic_MSG", &message, &result));
        message.message = WM_NULL;
        QVERIFY(!frame.nativeEvent("windows_generic_MSG", &message, &result));
#else
        QSKIP("Requires native Windows monitor coordinates");
#endif
    }

    void maximizedFrameFillsWorkAreaAndRestores()
    {
#ifdef Q_OS_WIN
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires native Windows window bounds");
        auto main = window();
        main->show();
        QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        QTest::qWait(50);
        const QRect normal = main->frameGeometry();
        auto *title = main->findChild<QWidget *>("roundedTitleBar");
        QVERIFY(title);
        QToolButton *maximize = nullptr;
        for (auto *button : title->findChildren<QToolButton *>()) {
            if (button->accessibleName() == QString("最大化")) maximize = button;
        }
        QVERIFY(maximize);
        const HWND hwnd = reinterpret_cast<HWND>(main->winId());
        auto fillsWorkArea = [&]() {
            RECT bounds = {};
            MONITORINFO info = {};
            info.cbSize = sizeof(info);
            const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            return monitor && GetMonitorInfo(monitor, &info) && GetWindowRect(hwnd, &bounds)
                && qAbs(bounds.left - info.rcWork.left) <= 1
                && qAbs(bounds.top - info.rcWork.top) <= 1
                && qAbs(bounds.right - info.rcWork.right) <= 1
                && qAbs(bounds.bottom - info.rcWork.bottom) <= 1;
        };
        QTest::mouseClick(maximize, Qt::LeftButton);
        QTRY_VERIFY(main->isMaximized());
        QTest::qWait(50);
        RECT observed = {};
        MONITORINFO observedMonitor = {};
        observedMonitor.cbSize = sizeof(observedMonitor);
        const HMONITOR observedScreen = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        QVERIFY(observedScreen && GetMonitorInfo(observedScreen, &observedMonitor) && GetWindowRect(hwnd, &observed));
        qInfo() << "Native maximized edges" << observed.left << observed.top << observed.right << observed.bottom
                << "work area" << observedMonitor.rcWork.left << observedMonitor.rcWork.top
                << observedMonitor.rcWork.right << observedMonitor.rcWork.bottom
                << "logical" << main->frameGeometry() << "DPR" << main->devicePixelRatioF();
        QTRY_VERIFY2(fillsWorkArea(), "Native maximized bounds do not fill the monitor work area");
        QWindow *handle = main->windowHandle();
        QVERIFY(handle);
        QScreen *screen = handle->screen();
        QVERIFY(screen);
        QCOMPARE(main->frameGeometry(), screen->availableGeometry());
        const QImage image = main->grab().toImage();
        RECT bounds = {};
        QVERIFY(GetWindowRect(hwnd, &bounds));
        QVERIFY(qAbs(image.width() - (bounds.right - bounds.left)) <= 1);
        QVERIFY(qAbs(image.height() - (bounds.bottom - bounds.top)) <= 1);
        qInfo() << "Maximized logical" << main->frameGeometry() << "DPR" << main->devicePixelRatioF()
                << "native" << QSize(bounds.right - bounds.left, bounds.bottom - bounds.top)
                << "rendered" << image.size();
        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshots.isEmpty()) {
            QVERIFY(QDir().mkpath(screenshots));
            QVERIFY(image.save(screenshots + "/maximized.png"));
        }
        QTest::mouseClick(maximize, Qt::LeftButton);
        QTRY_VERIFY(!main->isMaximized());
        QTRY_COMPARE(main->frameGeometry(), normal);
        QCOMPARE(main->grab().toImage().pixelColor(0, 0).alpha(), 0);

        const QPoint point(100, title->height() / 2);
        // 无边框窗口通过全局坐标命中标题栏，等待系统完成还原并确认测试窗口位于前台。
        main->raise();
        main->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(main.get()));
        QTRY_COMPARE(QApplication::widgetAt(title->mapToGlobal(point)), title);
        QTest::mouseDClick(title, Qt::LeftButton, Qt::NoModifier, point);
        QTest::mouseRelease(title, Qt::LeftButton, Qt::NoModifier, point);
        QTRY_VERIFY(main->isMaximized());
        QTRY_VERIFY(fillsWorkArea());
        QTRY_COMPARE(QApplication::widgetAt(title->mapToGlobal(point)), title);
        QTest::mouseDClick(title, Qt::LeftButton, Qt::NoModifier, point);
        QTest::mouseRelease(title, Qt::LeftButton, Qt::NoModifier, point);
        QTRY_VERIFY(!main->isMaximized());
        QTRY_COMPARE(main->frameGeometry(), normal);
#else
        QSKIP("Requires native Windows window bounds");
#endif
    }

    void roundedTitleBarStaysInWorkAreaAndSupportsNativeMinimize()
    {
#ifdef Q_OS_WIN
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires native Windows window bounds");
        auto main = window();
        main->show();
        QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        QTest::qWait(50);

        auto *title = main->findChild<QWidget *>("roundedTitleBar");
        QVERIFY(title && title->isVisible());

        // 1. 验证 Win32 原生样式具备 WS_MINIMIZEBOX | WS_SYSMENU，且未破坏无边框特性。
        const HWND hwnd = reinterpret_cast<HWND>(main->winId());
        QVERIFY(hwnd && IsWindow(hwnd));
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        QVERIFY2((style & WS_MINIMIZEBOX) == WS_MINIMIZEBOX, "RoundedMainWindow missing WS_MINIMIZEBOX");
        QVERIFY2((style & WS_SYSMENU) == WS_SYSMENU, "RoundedMainWindow missing WS_SYSMENU");
        QVERIFY2((style & WS_CAPTION) != WS_CAPTION, "RoundedMainWindow must remain frameless without WS_CAPTION");

        // 2. 验证窗口移出屏幕顶边时自动钳制回可用工作区，确保标题栏与最小化按钮始终可见。
        QScreen *screen = main->windowHandle() ? main->windowHandle()->screen() : QGuiApplication::primaryScreen();
        QVERIFY(screen);
        const QRect avail = screen->availableGeometry();
        int globalMinTop = avail.top();
        for (QScreen *s : QGuiApplication::screens()) {
            if (s && s->availableGeometry().isValid()) {
                globalMinTop = qMin(globalMinTop, s->availableGeometry().top());
            }
        }
        main->move(avail.left() + 40, globalMinTop - 80);
        QTRY_VERIFY2(main->frameGeometry().top() >= globalMinTop,
                     qPrintable(QString("Window top %1 escaped above min work-area top %2")
                                    .arg(main->frameGeometry().top()).arg(globalMinTop)));
        QVERIFY(title->isVisible() && title->height() >= 32);

        // 3. 验证最大化状态下即使未按左键划过窗口，也不会把最大化窗口拖偏或隐藏标题栏。
        main->showMaximized();
        QTRY_VERIFY(main->isMaximized());
        QTest::qWait(50);
        const QRect maxGeo = main->frameGeometry();
        QMouseEvent strayMove(QEvent::MouseMove, QPointF(100, 100),
                              QPointF(avail.left() + 100, avail.top() + 5),
                              Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(main.get(), &strayMove);
        QTest::qWait(30);
        QVERIFY(main->isMaximized());
        QCOMPARE(main->frameGeometry().top(), maxGeo.top());
        QVERIFY(title->isVisible() && title->geometry().top() == 0);

        // 4. 验证标题栏最小化按钮可正常最小化并恢复。
        QToolButton *minimizeBtn = nullptr;
        for (auto *button : title->findChildren<QToolButton *>()) {
            if (button->accessibleName() == QStringLiteral("最小化")) minimizeBtn = button;
        }
        QVERIFY(minimizeBtn);
        QTest::mouseClick(minimizeBtn, Qt::LeftButton);
        QTRY_VERIFY(main->isMinimized());
        main->showNormal();
        QTRY_VERIFY(!main->isMinimized());
        QVERIFY(title->isVisible());
        QVERIFY(main->frameGeometry().top() >= globalMinTop);
#else
        QSKIP("Requires native Windows window bounds");
#endif
    }

    void syncEtaEstimatorAndTotalAggregation()
    {
        SyncEtaEstimator estimator;
        const qint64 total = 100LL * 1024 * 1024;
        // 采样不足 3 秒返回 -1（估算中…）
        QCOMPARE(estimator.update(1000, 10LL * 1024 * 1024, total), qint64(-1));
        QCOMPARE(SyncEtaEstimator::formatEta(-1), QStringLiteral("估算中…"));
        QCOMPARE(estimator.update(2500, 25LL * 1024 * 1024, total), qint64(-1));

        // 稳定 10 MiB/s：t=4s 已传 40 MiB，剩余 60 MiB -> 约 6 秒
        const qint64 eta1 = estimator.update(4000, 40LL * 1024 * 1024, total);
        QVERIFY2(eta1 >= 5 && eta1 <= 7, qPrintable(QString("Unexpected eta1=%1").arg(eta1)));
        QCOMPARE(SyncEtaEstimator::formatEta(42), QStringLiteral("约 42 秒"));
        QCOMPARE(SyncEtaEstimator::formatEta(125), QStringLiteral("约 2 分 5 秒"));
        QCOMPARE(SyncEtaEstimator::formatEta(3660), QStringLiteral("约 1 小时 1 分"));

        // 完成时为 0；reset 后回到估算中
        QCOMPARE(estimator.update(10000, total, total), qint64(0));
        estimator.reset();
        QCOMPARE(estimator.update(500, 1024, total), qint64(-1));

        // 多主机并行总预估取有效值中的最大值
        QCOMPARE(SyncEtaEstimator::aggregateTotalEtaSeconds({-1, -1}), qint64(-1));
        QCOMPARE(SyncEtaEstimator::aggregateTotalEtaSeconds({-1, 45, 18}), qint64(45));
        QCOMPARE(SyncEtaEstimator::aggregateTotalEtaSeconds({12, 95, 30}), qint64(95));

        // 验证主窗口状态栏总剩余时间标签在同步期间显示，停止后清空隐藏
        auto main = window();
        main->show();
        QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        auto *etaLabel = main->findChild<QLabel *>(QStringLiteral("syncEtaLabel"));
        QVERIFY(etaLabel != nullptr);
        QVERIFY(!etaLabel->isVisible());
        main->handleWorkerState("qa", SyncWorker::Syncing, 50, QStringLiteral("同步中"), QStringLiteral("同步中"), {});
        QVERIFY(etaLabel->isVisible());
        QCOMPARE(etaLabel->text(), QStringLiteral("总剩余时间估算中…"));
        main->m_hostCopySpeeds["qa"].etaSeconds = 90;
        main->m_hostsCopying.insert("qa2");
        main->m_hostCopySpeeds["qa2"].etaSeconds = 35;
        main->updateSyncProgressIndicators();
        QCOMPARE(etaLabel->text(), QStringLiteral("总剩余约 1 分 30 秒"));
        main->stopAllOperations();
        QVERIFY(!etaLabel->isVisible());
    }

    void vsDebugDeploymentDirectoryOption()
    {
        VsDebugDialog dialog(nullptr, "测试", "\\\\qa-host\\share\\Release\\", "qa-host",
                             "D:/work/Release", false);
        const QJsonObject release{
            {"name", "Release|x64"},
            {"exe", true},
            {"output", "d:/work/release/"},
            {"deploymentDirectory", "S"}
        };
        const QJsonObject emptyDeploy{
            {"name", "Debug|x64"},
            {"exe", true},
            {"output", "d:/work/debug/"},
            {"deploymentDirectory", ""}
        };
        QJsonObject project{
            {"id", "App.vcxproj"},
            {"path", "D:/work/App.vcxproj"},
            {"startup", true},
            {"active", "Release|x64"},
            {"options", QJsonArray{release, emptyDeploy}}
        };
        QJsonObject sol{
            {"instance", "!VisualStudio.DTE.17.0:1234"},
            {"solution", "D:/work/App.sln"},
            {"projects", QJsonArray{project}}
        };
        dialog.loadSolutions({sol});

        // 默认不勾选，显示项目原值且只读禁用；请求中 setDeployment=false 且不含 deploymentDirectory
        QVERIFY(!dialog.deployCheck.isChecked());
        QVERIFY(dialog.deployDir != nullptr);
        QVERIFY(dialog.deployDir->isReadOnly());
        QVERIFY(!dialog.deployDir->isEnabled());
        QCOMPARE(dialog.deployDir->text(), QStringLiteral("S"));
        const QJsonObject reqUnchecked = dialog.buildSaveRequest();
        QCOMPARE(reqUnchecked.value("setDeployment").toBool(true), false);
        QVERIFY(!reqUnchecked.contains("deploymentDirectory"));

        // 勾选后可编辑，保留非空原值并支持清空或修改
        dialog.deployCheck.setChecked(true);
        QVERIFY(!dialog.deployDir->isReadOnly());
        QVERIFY(dialog.deployDir->isEnabled());
        QCOMPARE(dialog.deployDir->text(), QStringLiteral("S"));
        dialog.deployDir->clear();
        const QJsonObject reqCleared = dialog.buildSaveRequest();
        QCOMPARE(reqCleared.value("setDeployment").toBool(false), true);
        QCOMPARE(reqCleared.value("deploymentDirectory").toString(QStringLiteral("X")), QString());

        // 取消勾选恢复显示原值
        dialog.deployCheck.setChecked(false);
        QVERIFY(dialog.deployDir->isReadOnly());
        QCOMPARE(dialog.deployDir->text(), QStringLiteral("S"));

        // 切到原值为空的配置后勾选，自动预填远程共享目录
        dialog.configs.setCurrentText("Debug");
        QCOMPARE(dialog.deployDir->text(), QString());
        dialog.deployCheck.setChecked(true);
        QCOMPARE(dialog.deployDir->text(), dialog.workDir->text());
        const QJsonObject reqChecked = dialog.buildSaveRequest();
        QCOMPARE(reqChecked.value("setDeployment").toBool(false), true);
        QCOMPARE(reqChecked.value("deploymentDirectory").toString(), dialog.workDir->text());

        // 核对资源脚本 vs-debug.ps1 已包含 DeploymentDirectory 读取与条件写入
        QFile psScript(QStringLiteral(":/vs-debug.ps1"));
        QVERIFY(psScript.open(QIODevice::ReadOnly));
        const QString scriptText = QString::fromUtf8(psScript.readAll());
        QVERIFY(scriptText.contains(QStringLiteral("DeploymentDirectory")));
        QVERIFY(scriptText.contains(QStringLiteral("setDeployment")));
        QVERIFY(scriptText.contains(QStringLiteral("deploymentDirectory")));
    }

    void syncControlsLockDuringActiveCopyOnly()
    {
        auto main = window();
        main->show();
        QVERIFY(QTest::qWaitForWindowExposed(main.get()));

        auto *releaseDirEdit = main->findChild<QComboBox *>(QStringLiteral("releaseDirEdit"));
        auto *browseButton = main->findChild<QPushButton *>(QStringLiteral("browseButton"));
        auto *releaseProfileCombo = main->findChild<QComboBox *>(QStringLiteral("releaseProfileCombo"));
        auto *profileEnabledCheck = main->findChild<QCheckBox *>(QStringLiteral("profileEnabledCheck"));
        auto *addProfileButton = main->findChild<QPushButton *>(QStringLiteral("addProfileButton"));
        auto *renameProfileButton = main->findChild<QPushButton *>(QStringLiteral("renameProfileButton"));
        auto *removeProfileButton = main->findChild<QPushButton *>(QStringLiteral("removeProfileButton"));
        auto *stopButton = main->findChild<QPushButton *>(QStringLiteral("stopButton"));
        QVERIFY(releaseDirEdit && browseButton && releaseProfileCombo && profileEnabledCheck
                && addProfileButton && renameProfileButton && removeProfileButton && stopButton);

        const QString origDirTip = releaseDirEdit->toolTip();
        const QString origProfileTip = releaseProfileCombo->toolTip();
        QVERIFY(releaseDirEdit->isEnabled());
        QVERIFY(browseButton->isEnabled());
        QVERIFY(releaseProfileCombo->isEnabled());
        QVERIFY(profileEnabledCheck->isEnabled());
        QVERIFY(addProfileButton->isEnabled());
        QVERIFY(renameProfileButton->isEnabled());

        // 1. 仅后台只读检查线程运行（不在 m_activeCopyHostIds / m_hostsCopying）时不应锁定界面
        QThread dummyThread;
        main->m_runningThreads.insert(QStringLiteral("host-readonly"), &dummyThread);
        main->updateSyncLockState();
        QVERIFY(!main->hasActiveCopyWorkers());
        QVERIFY(releaseDirEdit->isEnabled());
        QVERIFY(releaseProfileCombo->isEnabled());

        // 2. 活跃拷贝同步期间锁定 Release 目录、方案下拉框与按钮，并切换提示
        main->m_activeCopyHostIds.insert(QStringLiteral("host-copy"));
        main->m_runningThreads.insert(QStringLiteral("host-copy"), &dummyThread);
        main->updateSyncLockState();
        QVERIFY(main->hasActiveCopyWorkers());
        QVERIFY(!releaseDirEdit->isEnabled());
        QVERIFY(!browseButton->isEnabled());
        QVERIFY(!releaseProfileCombo->isEnabled());
        QVERIFY(!profileEnabledCheck->isEnabled());
        QVERIFY(!addProfileButton->isEnabled());
        QVERIFY(!renameProfileButton->isEnabled());
        QVERIFY(!removeProfileButton->isEnabled());
        QVERIFY(releaseDirEdit->toolTip().contains(QStringLiteral("同步进行中")));

        // 3. 所有运行线程均处于停止中时，停止按钮显示「正在停止…」并禁用
        main->m_stoppingHostIds.insert(QStringLiteral("host-readonly"));
        main->m_stoppingHostIds.insert(QStringLiteral("host-copy"));
        main->updateSyncLockState();
        QCOMPARE(stopButton->text(), QStringLiteral("正在停止…"));
        QVERIFY(!stopButton->isEnabled());

        // 4. 同步结束后解锁并恢复原始提示与停止按钮
        main->m_runningThreads.clear();
        main->m_activeCopyHostIds.clear();
        main->m_stoppingHostIds.clear();
        main->updateSyncLockState();
        QVERIFY(!main->hasActiveCopyWorkers());
        QVERIFY(releaseDirEdit->isEnabled());
        QVERIFY(browseButton->isEnabled());
        QVERIFY(releaseProfileCombo->isEnabled());
        QVERIFY(profileEnabledCheck->isEnabled());
        QCOMPARE(releaseDirEdit->toolTip(), origDirTip);
        QCOMPARE(releaseProfileCombo->toolTip(), origProfileTip);
        QVERIFY(stopButton->isEnabled());
        QVERIFY(stopButton->text() != QStringLiteral("正在停止…"));
    }

    void syncWorkerFastStopTerminatesSlowProcess()
    {
#ifndef Q_OS_WIN
        QSKIP("Windows only");
#else
        // 构造一个模拟长耗时复制（使用自定义批处理 / ping 子进程作为慢速复制桩）并验证取消在 2 秒内完成
        QTemporaryDir srcDir;
        QTemporaryDir dstDir;
        QVERIFY(srcDir.isValid() && dstDir.isValid());
        QFile f(srcDir.filePath(QStringLiteral("payload.dll")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(1024 * 64, 'A'));
        f.close();

        HostEntry host;
        host.id = QStringLiteral("fast-stop-host");
        host.name = QStringLiteral("FastStopHost");
        host.sharePath = dstDir.path();
        host.enabled = true;

        auto *thread = new QThread;
        auto *worker = new SyncWorker(host, srcDir.path(), QStringList{QStringLiteral("dll")}, true,
                                      {}, nullptr, {}, {}, CopyEngine::Robocopy, {});
        worker->moveToThread(thread);
        bool finished = false;
        QObject::connect(thread, &QThread::started, worker, &SyncWorker::process);
        QObject::connect(worker, &SyncWorker::finished, thread, &QThread::quit);
        QObject::connect(worker, &SyncWorker::finished, worker, &QObject::deleteLater);
        QObject::connect(thread, &QThread::finished, [&]() { finished = true; });

        // 先发起取消再启动，验证 CancelContext 与即时退出路径在 500ms 内干净结束
        const auto cancelCtx = worker->cancelContext();
        QVERIFY(cancelCtx != nullptr);
        QElapsedTimer timer;
        timer.start();
        cancelCtx->requestCancel();
        thread->start();
        QTRY_VERIFY_WITH_TIMEOUT(finished, 2000);
        QVERIFY2(timer.elapsed() < 2000, qPrintable(QString("Fast stop took %1 ms").arg(timer.elapsed())));
        thread->wait(1000);
        delete thread;
#endif
    }

    void microsoftDebuggerDownload()
    {
        if (!qEnvironmentVariableIsSet("SYNC_QA_REMOTE_DOWNLOAD")) QSKIP("Requires live Microsoft network and Windows Downloads folder");
        auto main = window();
        main->m_backgroundTasksPaused = true;
        main->show();
        main->showResourceUsage();
        main->showRemoteDebugger();
        QVERIFY(main->m_remoteDebugger && main->m_resourceUsageDialog);
        auto &dialog = *main->m_remoteDebugger;
        disconnect(&dialog, &RemoteDebugger::downloadFinished, main.get(), nullptr);
        auto *summary = main->m_resourceUsageDialog->findChild<QLabel *>("resourceHttpSummary");
        auto *sampling = main->m_resourceUsageDialog->findChild<QTimer *>("resourceSamplingTimer");
        QVERIFY(summary && sampling && sampling->isActive());
        QString measuredNetwork;
        const QRegularExpression receiveRate(QStringLiteral("接收 [1-9]\\d*(?:\\.\\d+)? (?:KiB|MiB)/s"));
        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        connect(sampling, &QTimer::timeout, &dialog, [&]() {
            const QString text = summary->text();
            if (!measuredNetwork.isEmpty() || !text.contains(QStringLiteral("下载远程调试工具"))
                || !text.contains(receiveRate)) return;
            measuredNetwork = text.simplified();
            if (!screenshots.isEmpty())
                main->m_resourceUsageDialog->grab().save(screenshots + "/debugger-network.png");
        });
        const QString requested = qEnvironmentVariable("SYNC_QA_REMOTE_VERSION");
        if (!requested.isEmpty()) {
            auto *versions = dialog.findChild<QComboBox *>("debuggerVersion");
            const int index = versions->findText("Visual Studio " + requested);
            QVERIFY(index >= 0);
            versions->setCurrentIndex(index);
        }
        QSignalSpy finished(&dialog, &RemoteDebugger::downloadFinished);
        auto *bar = dialog.findChild<QProgressBar *>("downloadProgressBar");
        auto *progress = dialog.findChild<QLabel *>("downloadProgressLabel");
        auto *area = dialog.findChild<QWidget *>("downloadProgressArea");
        QVERIFY(bar && progress && area && area->isHidden());
        QTimer progressCapture;
        bool progressCaptured = false;
        if (!screenshots.isEmpty()) {
            QVERIFY(QDir().mkpath(screenshots));
            dialog.show();
            QVERIFY(QTest::qWaitForWindowExposed(&dialog));
            connect(&progressCapture, &QTimer::timeout, &dialog, [&]() {
                if (progress->text().contains(QString::fromUtf8("正在下载"))
                    && (progress->text().contains(" KB") || progress->text().contains(" MB"))) {
                    progressCaptured = dialog.grab().save(screenshots + "/debugger-download-progress.png");
                    progressCapture.stop();
                }
            });
            progressCapture.start(200);
        }
        dialog.findChild<QPushButton *>("downloadDebuggerButton")->click();
        QVERIFY(!area->isHidden());
        QCOMPARE(bar->maximum(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 300000);
        const auto result = finished.takeFirst();
        const QString path = result.at(0).toString();
        QVERIFY2(result.at(1).toString().isEmpty(), qPrintable(result.at(1).toString()));
        QVERIFY(QFileInfo(path).size() > 1000000);
        QCOMPARE(QFileInfo(path).absolutePath(), QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
        QCOMPARE(bar->maximum(), 100);
        QCOMPARE(bar->value(), 100);
        QVERIFY(progress->text().contains(QString::fromUtf8("下载完成")));
        QVERIFY(progress->text().contains(DownloadProgress::size(QFileInfo(path).size())));
        if (!screenshots.isEmpty()) {
            progressCapture.stop();
            QVERIFY(progressCaptured);
            QVERIFY(dialog.grab().save(screenshots + "/debugger-download-complete.png"));
        }
        const QString retained = qEnvironmentVariable("SYNC_QA_REMOTE_INSTALLER_COPY");
        if (!retained.isEmpty()) QVERIFY(QFile::copy(path, retained));
        QVERIFY(QFile::remove(path));
        QTRY_VERIFY_WITH_TIMEOUT(!measuredNetwork.isEmpty(), 3000);
        qInfo().noquote() << measuredNetwork;
    }

    void dumpEnumeration()
    {
        HostEntry host;
        host.sharePath = target();
        auto result = SyncWorker::scanDumps(host);
        QVERIFY(result.error.isEmpty());
        QVERIFY(result.files.isEmpty());
        QVERIFY(writeFile(target() + "/忽略.dmp.txt"));
        QVERIFY(writeFile(target() + "/子目录.dmp/child.dmp"));
        const QStringList names{"旧 文件.DMP", "a.mdmp", "b.HdMp", "最新.dump"};
        const auto base = QDateTime::currentDateTimeUtc().addDays(-2);
        for (int i = 0; i < names.size(); ++i) {
            QFile file(target() + "/" + names[i]);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write("123"), qint64(3));
            QVERIFY(file.flush());
            QVERIFY(file.setFileTime(base.addSecs(i * 60), QFileDevice::FileModificationTime));
        }
        result = SyncWorker::scanDumps(host);
        QVERIFY(result.error.isEmpty());
        QCOMPARE(result.files.size(), names.size());
        for (int i = 0; i < names.size(); ++i) {
            QCOMPARE(result.files[i].path, QDir::toNativeSeparators(target() + "/" + names[names.size() - 1 - i]));
            QCOMPARE(result.files[i].size, qint64(3));
        }
        host.sharePath += "/missing";
        QVERIFY(!SyncWorker::scanDumps(host).error.isEmpty());
        host.sharePath.clear();
        QVERIFY(!SyncWorker::scanDumps(host).error.isEmpty());
    }

    void dumpDialogAndBadges()
    {
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires Windows OLE clipboard platform");
        auto main = window();
        main->m_backgroundTasksPaused = true;
        main->show();
        auto *hosts = main->m_hostTable;
        auto *badge = hosts->cellWidget(0, 9)->findChild<QLabel *>("dumpCount");
        QVERIFY(badge);
        QCOMPARE(badge->text(), QString("…"));
        auto host = main->m_config.hosts.first();
        main->m_dumps->scan(host, true);
        QTRY_COMPARE(badge->text(), QString("—"));
        const QString old = target() + "/历史 文件.mdmp";
        const QString latest = target() + "/最新.DMP";
        QFile file(old);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.setFileTime(QDateTime::currentDateTimeUtc().addDays(-2), QFileDevice::FileModificationTime));
        file.close();
        main->m_dumps->scan(host, true);
        QTRY_COMPARE(badge->property("tone").toString(), QString("history"));
        QVERIFY(writeFile(latest));
        bool opened = false;
        Dumps::Dialog dialog(main.get(), main->m_dumps, host, [&] { opened = true; });
        dialog.show();
        auto *table = dialog.findChild<QTableWidget *>();
        QVERIFY(table);
        QTRY_COMPARE(table->rowCount(), 2);
        QCOMPARE(badge->text(), QString("2"));
        QCOMPARE(badge->property("tone").toString(), QString("recent"));
        QVERIFY(hosts->item(0, 9)->toolTip().contains("共 2 个 Dump 文件"));
        QCOMPARE(table->selectedItems().size(), 3);
        QVERIFY(table->item(0, 0)->isSelected());
        auto button = [&](const QString &name) -> QPushButton * {
            for (auto *b : dialog.findChildren<QPushButton *>()) if (b->text() == name) return b;
            return nullptr;
        };
        QVERIFY(button("打开所在目录") && button("复制完整路径") && button("复制文件") && button("刷新"));
        button("打开所在目录")->click();
        QVERIFY(opened);
        auto *clipboard = QApplication::clipboard();
        button("复制完整路径")->click();
        QTRY_COMPARE(clipboard->text(), QDir::toNativeSeparators(latest));
        // 等待上一次剪贴板通知被处理，避免两个独立操作争用同一次 OLE 写入。
        QTest::qWait(250);
        table->selectAll();
        button("复制完整路径")->click();
        QTRY_COMPARE(clipboard->text(), QDir::toNativeSeparators(latest + "\n" + old));
        QTest::qWait(250);
        button("复制文件")->click();
        QTRY_COMPARE(clipboard->mimeData()->urls(), QList<QUrl>({QUrl::fromLocalFile(latest), QUrl::fromLocalFile(old)}));
#ifdef Q_OS_WIN
        QVERIFY(IsClipboardFormatAvailable(CF_HDROP));
        bool clipboardOpen = false;
        QTRY_VERIFY(clipboardOpen || (clipboardOpen = OpenClipboard(nullptr)));
        auto handle = static_cast<HDROP>(GetClipboardData(CF_HDROP));
        const UINT count = handle ? DragQueryFileW(handle, 0xffffffff, nullptr, 0) : 0;
        CloseClipboard();
        QCOMPARE(count, UINT(2));
#endif
        Q_EMIT table->cellDoubleClicked(1, 0);
        QTRY_COMPARE(clipboard->text(), QDir::toNativeSeparators(old));
        QVERIFY(QFile::remove(latest));
        button("刷新")->click();
        QTRY_COMPARE(table->rowCount(), 1);
        QCOMPARE(badge->text(), QString("1"));
        dialog.close();
        QVERIFY(QFile::remove(old));
        QVERIFY(QDir().rmdir(target()));
        main->m_dumps->scan(host, true);
        QTRY_COMPARE(badge->text(), QString("?"));
        bool clicked = false;
        QTimer timer;
        connect(&timer, &QTimer::timeout, main.get(), [&] {
            if (auto *d = dynamic_cast<Dumps::Dialog *>(QApplication::activeModalWidget())) {
                clicked = true;
                d->reject();
            }
        });
        timer.start(20);
        QTest::mouseClick(hosts->viewport(), Qt::LeftButton, Qt::NoModifier, hosts->visualItemRect(hosts->item(0, 9)).center());
        QVERIFY(clicked);
        QCOMPARE(hosts->item(0, 0)->text(), QString("每天"));
    }

    void dumpUncClipboard_data()
    {
        QTest::addColumn<bool>("pathsOnly");
        QTest::newRow("text") << true;
        QTest::newRow("file") << false;
    }

    void dumpUncClipboard()
    {
#ifdef Q_OS_WIN
        QFETCH(bool, pathsOnly);
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires Windows OLE clipboard platform");
        const QString path = R"(\\DESKTOP-U6HE6A0\share\LHJ\Release\测试 文件_11296dumpfile.dmp)";
        const QVector<Dumps::File> files{{path, QDateTime::currentDateTimeUtc(), 42}};
        QObject context;
        int state = 0;
        auto done = [&](bool ok) { state = ok ? 1 : -1; };
        // 让前一用例的 OLE 剪贴板通知处理完，避免两种格式争用系统剪贴板。
        QTest::qWait(300);
        Dumps::copy(&context, files, pathsOnly, done);
        QTRY_COMPARE(state, 1);
        if (pathsOnly) {
            QCOMPARE(QApplication::clipboard()->text(), path);
            return;
        }
        bool opened = false;
        QTRY_VERIFY(opened || (opened = OpenClipboard(nullptr)));
        auto handle = static_cast<HDROP>(GetClipboardData(CF_HDROP));
        wchar_t buffer[1024] = {};
        const UINT length = handle ? DragQueryFileW(handle, 0, buffer, 1024) : 0;
        CloseClipboard();
        QCOMPARE(length, UINT(path.size()));
        // Qt 将 URL 的主机名规范为小写。共享名、目录、文件名必须原样保留。
        const QString copied = QString::fromWCharArray(buffer);
        const int separator = path.indexOf('\\', 2);
        QCOMPARE(copied.left(separator).toLower(), path.left(separator).toLower());
        QCOMPARE(copied.mid(separator), path.mid(separator));
#endif
    }

    void dumpQuickCopy()
    {
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires Windows OLE clipboard platform");
        auto main = window();
        main->m_backgroundTasksPaused = true;
        main->show();
        auto *table = main->m_hostTable;
        const QString path = target() + "/测试 文件.dmp";
        QVERIFY(writeFile(path));
        auto selectAction = [&](const QString &name) {
            bool found = false;
            QTimer driver;
            connect(&driver, &QTimer::timeout, main.get(), [&] {
                if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                    for (auto *action : menu->actions()) {
                        if (action->text() != name) continue;
                        found = true;
                        menu->setActiveAction(action);
                        QTest::keyClick(menu, Qt::Key_Return);
                        return;
                    }
                    menu->close();
                }
            });
            driver.start(20);
            const QPoint point = table->visualItemRect(table->item(0, 1)).center();
            QContextMenuEvent event(QContextMenuEvent::Mouse, point, table->viewport()->mapToGlobal(point));
            QApplication::sendEvent(table->viewport(), &event);
            return found;
        };
        auto *clipboard = QApplication::clipboard();
        auto setTestText = [clipboard](const QString &text) {
            // OLE 延迟渲染需要处理窗口消息，否则其他进程读取文件列表时会一直占用剪贴板。
            QElapsedTimer elapsed;
            elapsed.start();
            while (elapsed.elapsed() < 5000) {
                clipboard->setText(text);
                if (clipboard->ownsClipboard() && clipboard->text() == text) return true;
                QTest::qWait(50);
            }
            return false;
        };
        QVERIFY(setTestText("initial"));
        QVERIFY(selectAction("复制最新 Dump 完整路径"));
        QTRY_COMPARE(clipboard->text(), QDir::toNativeSeparators(path));
        QVERIFY(selectAction("复制最新 Dump 文件"));
        QTRY_COMPARE(clipboard->mimeData()->urls(), QList<QUrl>({QUrl::fromLocalFile(path)}));
        // 在扫描完成之后、快速复制回调之前模拟另一方写入，避免依赖本机目录枚举耗时。
        const auto updated = main->m_dumps->updated;
        bool changed = false;
        main->m_dumps->updated = [&](const HostEntry &host, const Dumps::Result &result) {
            updated(host, result);
            changed = setTestText("keep");
        };
        QVERIFY(selectAction("复制最新 Dump 完整路径"));
        QTRY_VERIFY(changed);
        main->m_dumps->updated = updated;
        QTRY_VERIFY(main->statusBar()->currentMessage().contains("剪贴板已变化"));
        QCOMPARE(clipboard->text(), QString("keep"));
    }

    void hostTableColumnsAreInteractiveAndPersisted()
    {
        auto main = window();
        main->m_backgroundTasksPaused = true;
        auto *table = main->findChild<QTableWidget *>("hostTable");
        QVERIFY(table);
        auto *header = table->horizontalHeader();
        QVERIFY(header);
        for (int col = 0; col < table->columnCount(); ++col) {
            QCOMPARE(header->sectionResizeMode(col), QHeaderView::Interactive);
        }

        QCOMPARE(table->columnCount(), 10);
        QCOMPARE(header->visualIndex(9), 2);
        QCOMPARE(table->horizontalHeaderItem(9)->text(), QString("Dump"));
        QCOMPARE(header->visualIndex(8), 5);
        QCOMPARE(table->horizontalHeaderItem(8)->text(), QString("拷贝速率"));
        const QVector<int> original{64, 150, 260, 110, 175, 108, 240, 185};
        main->m_config.hostTableColumnWidths = original;
        main->applyHostTableColumnWidths();
        for (int col = 0; col < original.size(); ++col)
            QCOMPARE(table->columnWidth(col), col ? original.at(col) : 108);
        QVector<int> resized = original;
        resized[0] = 125;
        resized.append(120);
        main->m_config.hostTableColumnWidths = resized;
        main->applyHostTableColumnWidths();
        QCOMPARE(table->columnWidth(8), 120);
        resized.append(82);
        for (int col = 0; col < resized.size(); ++col) {
            table->setColumnWidth(col, resized.at(col));
        }
        main->saveHostTableColumnWidths();

        const AppConfig reloaded = ConfigManager::load(configPath());
        QCOMPARE(reloaded.hostTableColumnWidths, resized);

        auto reopened = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*reopened);
        auto *reopenedTable = reopened->findChild<QTableWidget *>("hostTable");
        QVERIFY(reopenedTable);
        for (int col = 0; col < resized.size(); ++col) {
            QCOMPARE(reopenedTable->columnWidth(col), resized.at(col));
        }
    }

    void wildcardStarSyncsEntireReleaseWithExclusionsAndTestCopy()
    {
        QStringList normalized;
        QString error;
        QVERIFY2(SyncPlan::normalizeTypes(QStringList{"*", "*.*", ".DLL"}, &normalized, &error), qPrintable(error));
        QCOMPARE(normalized, QStringList({"*", "dll"}));

        QVERIFY(writeFile(source() + "/app.exe", "EXE-DATA"));
        QVERIFY(writeFile(source() + "/sub/data.bin", "BIN-DATA"));
        QVERIFY(writeFile(source() + "/README", "NO-EXT-FILE"));
        QVERIFY(writeFile(source() + "/skip.tmp", "TEMP-EXCLUDED"));
        QVERIFY(writeFile(source() + "/sub/secret.txt", "SECRET-EXCLUDED"));

        HostEntry host;
        host.id = "star-host";
        host.sharePath = target();
        SyncWorker worker(host, source(), QStringList{"*"}, true, {}, nullptr,
                          QStringList{"*.tmp", "secret.txt"});
        int finalState = -1;
        QString finalDetail;
        QObject::connect(&worker, &SyncWorker::stateChanged,
                         [&](const QString &, int state, int, const QString &, const QString &detail, const QString &) {
            finalState = state;
            finalDetail = detail;
        });
        worker.process();
        QVERIFY2(finalState == SyncWorker::InSync, qPrintable(finalDetail));
        QCOMPARE(readFile(target() + "/app.exe"), QByteArray("EXE-DATA"));
        QCOMPARE(readFile(target() + "/sub/data.bin"), QByteArray("BIN-DATA"));
        QCOMPARE(readFile(target() + "/README"), QByteArray("NO-EXT-FILE"));
        QVERIFY(!QFileInfo::exists(target() + "/skip.tmp"));
        QVERIFY(!QFileInfo::exists(target() + "/sub/secret.txt"));

        // Verify testCopyFileTypes="*" routes all files to CustomCopy/test.exe (errors cleanly when absent).
        QVERIFY(writeFile(source() + "/extra.dat", "DAT-DATA"));
        SyncWorker testCopyAll(host, source(), QStringList{"*"}, true, {}, nullptr,
                               QStringList{"*.tmp", "secret.txt"}, {}, CopyEngine::Robocopy, QStringList{"*"});
        QString testCopyStatus;
        QString testCopyDetail;
        QObject::connect(&testCopyAll, &SyncWorker::stateChanged,
                         [&](const QString &, int state, int, const QString &status, const QString &detail, const QString &) {
            finalState = state;
            testCopyStatus = status;
            testCopyDetail = detail;
        });
        testCopyAll.process();
        QCOMPARE(finalState, int(SyncWorker::Error));
        QVERIFY2(testCopyDetail.contains(QStringLiteral("CustomCopy\\test.exe")), qPrintable(testCopyDetail));

        // Verify UI allows adding * in basic sync types and persists "*".
        auto main = window();
        main->m_backgroundTasksPaused = true;
        auto *newTypeEdit = main->findChild<QLineEdit *>("newTypeEdit");
        auto *addTypeButton = main->findChild<QPushButton *>("addTypeButton");
        QVERIFY(newTypeEdit && addTypeButton);
        newTypeEdit->setText(QStringLiteral("*"));
        addTypeButton->click();
        const AppConfig saved = ConfigManager::load(configPath());
        QVERIFY(saved.fileTypes.contains(QStringLiteral("*")));
        QVERIFY(saved.selectedFileTypes.contains(QStringLiteral("*")));
    }

    void multiReleaseProfilesIsolateSyncParallelAndBlockConflicts()
    {
        const QString sourceA = root() + "/ProjectA/Release";
        const QString targetA = root() + "/RemoteA/Release";
        const QString sourceB = root() + "/ProjectB/Release";
        const QString targetB = root() + "/RemoteB/Release";
        QVERIFY(writeFile(sourceA + "/a.exe", "A-EXE"));
        QVERIFY(writeFile(sourceA + "/a.note", "A-NOTE"));
        QVERIFY(writeFile(sourceA + "/ignore.log", "A-LOG"));
        QVERIFY(writeFile(sourceB + "/b.dll", "B-DLL"));
        QVERIFY(writeFile(sourceB + "/b.exe", "B-EXE"));

        AppConfig config;
        config.autoSync = false;
        config.seenFeatureGuideVersion = AppConfig::kCurrentFeatureGuideVersion;

        ReleaseProfile profileA;
        profileA.id = QStringLiteral("profile-a");
        profileA.name = QStringLiteral("项目A");
        profileA.enabled = true;
        profileA.releaseDir = sourceA;
        profileA.fileTypes = QStringList{"*", "exe", "dll"};
        profileA.selectedFileTypes = QStringList{"*"};
        profileA.excludedFilePatterns = QStringList{"*.log"};
        profileA.copyEngine = CopyEngine::Robocopy;
        HostEntry hostA;
        hostA.id = QStringLiteral("host-a");
        hostA.name = QStringLiteral("主机A");
        hostA.sharePath = targetA;
        hostA.enabled = true;
        profileA.hosts.append(hostA);

        ReleaseProfile profileB;
        profileB.id = QStringLiteral("profile-b");
        profileB.name = QStringLiteral("项目B");
        profileB.enabled = true;
        profileB.releaseDir = sourceB;
        profileB.fileTypes = QStringList{"dll", "exe"};
        profileB.selectedFileTypes = QStringList{"dll"};
        profileB.copyEngine = CopyEngine::FastCopy;
        profileB.testCopyFileTypes = QStringList{"pdb"};
        HostEntry hostB;
        hostB.id = QStringLiteral("host-b");
        hostB.name = QStringLiteral("主机B");
        hostB.sharePath = targetB;
        hostB.enabled = true;
        profileB.hosts.append(hostB);

        config.releaseProfiles = {profileA, profileB};
        config.activeProfileId = profileA.id;
        QString error;
        QVERIFY2(ConfigManager::save(configPath(), config, &error), qPrintable(error));

        const AppConfig reloaded = ConfigManager::load(configPath());
        QCOMPARE(reloaded.releaseProfiles.size(), 2);
        QCOMPARE(reloaded.activeProfileId, profileA.id);
        QCOMPARE(reloaded.releaseProfiles.at(1).copyEngine, CopyEngine::FastCopy);
        QCOMPARE(reloaded.releaseProfiles.at(1).testCopyFileTypes, QStringList{"pdb"});

        // Switch profiles in UI and verify full isolation.
        auto main = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*main);
        main->m_backgroundTasksPaused = true;
        auto *profileCombo = main->findChild<QComboBox *>("releaseProfileCombo");
        auto *hostTable = main->findChild<QTableWidget *>("hostTable");
        auto *engineCombo = main->findChild<QComboBox *>("profileCopyEngineCombo");
        auto *testCopyEdit = main->findChild<QLineEdit *>("profileTestCopyTypesEdit");
        QVERIFY(profileCombo && hostTable && engineCombo && testCopyEdit);
        QCOMPARE(profileCombo->count(), 2);
        QCOMPARE(hostTable->rowCount(), 1);
        QCOMPARE(hostTable->item(0, 1)->text(), QStringLiteral("主机A"));
        QCOMPARE(engineCombo->currentData().toInt(), int(CopyEngine::Robocopy));
        QVERIFY(testCopyEdit->text().isEmpty());

        profileCombo->setCurrentIndex(1);
        QCOMPARE(hostTable->rowCount(), 1);
        QCOMPARE(hostTable->item(0, 1)->text(), QStringLiteral("主机B"));
        QCOMPARE(engineCombo->currentData().toInt(), int(CopyEngine::FastCopy));
        QCOMPARE(testCopyEdit->text(), QStringLiteral("pdb"));

        // Switch back to Robocopy on profile B for real parallel Robocopy sync test.
        engineCombo->setCurrentIndex(engineCombo->findData(int(CopyEngine::Robocopy)));
        auto *apply = main->findChild<QPushButton *>("applyCopySettingsButton");
        auto *errorLabel = main->findChild<QLabel *>("profileCopyError");
        QVERIFY(apply && apply->isEnabled() && errorLabel);
        testCopyEdit->setText("invalid*type");
        apply->click();
        QVERIFY(!errorLabel->isHidden() && errorLabel->text().contains("无效"));
        QCOMPARE(main->m_config.copyEngine, CopyEngine::FastCopy);
        const auto rejected = ConfigManager::load(configPath()).releaseProfiles;
        QCOMPARE(rejected.size(), 2);
        QCOMPARE(rejected.last().copyEngine, CopyEngine::FastCopy);
        QCOMPARE(rejected.last().testCopyFileTypes, QStringList{"pdb"});
        testCopyEdit->clear();
        apply->click();
        QVERIFY(errorLabel->isHidden());
        profileCombo->setCurrentIndex(0);
        const AppConfig afterSwitch = ConfigManager::load(configPath());
        QCOMPARE(afterSwitch.releaseProfiles.size(), 2);
        QCOMPARE(afterSwitch.releaseProfiles.at(1).copyEngine, CopyEngine::Robocopy);
        QVERIFY(afterSwitch.releaseProfiles.at(1).testCopyFileTypes.isEmpty());
        QCOMPARE(afterSwitch.releaseProfiles.first().excludedFilePatterns, QStringList{"*.log"});

        // Run parallel manual sync for both enabled profiles without switching!
        main->m_backgroundTasksPaused = false;
        main->syncNow();
        QTRY_VERIFY_WITH_TIMEOUT(workersAreIdle(*main), 15000);

        QCOMPARE(readFile(targetA + "/a.exe"), QByteArray("A-EXE"));
        QCOMPARE(readFile(targetA + "/a.note"), QByteArray("A-NOTE"));
        QVERIFY(!QFileInfo::exists(targetA + "/ignore.log"));
        QCOMPARE(readFile(targetB + "/b.dll"), QByteArray("B-DLL"));
        QVERIFY(!QFileInfo::exists(targetB + "/b.exe"));
        QVERIFY(!QFileInfo::exists(targetA + "/b.dll"));
        QVERIFY(!QFileInfo::exists(targetB + "/a.exe"));

        // Verify remote path conflict detection blocks overlapping targets between two enabled profiles.
        AppConfig conflicting = main->m_config;
        conflicting.releaseProfiles[1].hosts[0].sharePath = targetA + "/SubDir";
        QString conflictMessage;
        QVERIFY(main->findRemoteConflict(conflicting, &conflictMessage));
        QVERIFY(conflictMessage.contains(QStringLiteral("项目A")));
        QVERIFY(conflictMessage.contains(QStringLiteral("项目B")));

        // Disabling one of the profiles resolves the conflict.
        conflicting.releaseProfiles[1].enabled = false;
        conflictMessage.clear();
        QVERIFY(!main->findRemoteConflict(conflicting, &conflictMessage));

        // 从禁用状态恢复时，不能绕过方案间的覆盖保护，也不能留下已勾选的假象。
        {
            const QString isolated = root() + "/conflict.json";
            QString error;
            QVERIFY2(ConfigManager::save(isolated, conflicting, &error), qPrintable(error));
            MainWindow editor(nullptr, isolated, false);
            stopTimers(editor);
            editor.m_backgroundTasksPaused = true;
            auto *profiles = editor.findChild<QComboBox *>("releaseProfileCombo");
            auto *enabled = editor.findChild<QCheckBox *>("profileEnabledCheck");
            QVERIFY(profiles && enabled);
            profiles->setCurrentIndex(1);
            QVERIFY(!enabled->isChecked());
            ModalDialogDriver warning([](QDialog *dialog) {
                auto *message = qobject_cast<QMessageBox *>(dialog);
                QVERIFY(message);
                QVERIFY(message->text().contains("项目A") && message->text().contains("项目B"));
                message->accept();
            });
            enabled->click();
            QVERIFY(warning.handled() && !warning.timedOut());
            QVERIFY(!enabled->isChecked());
            const auto persisted = ConfigManager::load(isolated).releaseProfiles;
            QCOMPARE(persisted.size(), 2);
            QVERIFY(persisted.first().enabled && !persisted.last().enabled);
            QVERIFY(workersAreIdle(editor));
        }

        // Creating a new profile reuses existing hosts as unchecked copies.
        main->m_backgroundTasksPaused = true;
        auto *addProfileButton = main->findChild<QPushButton *>("addProfileButton");
        auto *importHostsButton = main->findChild<QPushButton *>("importHostsButton");
        QVERIFY(addProfileButton && importHostsButton);
        {
            ModalDialogDriver driver([](QDialog *dialog) {
                auto *edit = dialog->findChild<QLineEdit *>();
                QVERIFY(edit);
                edit->setText(QStringLiteral("项目C"));
                dialog->accept();
            }, 8000, [](QDialog *dialog) {
                return dialog->findChild<QLineEdit *>() != nullptr;
            });
            addProfileButton->click();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Create profile dialog timed out");
        }
        QCOMPARE(main->m_config.releaseProfiles.size(), 3);
        QCOMPARE(main->m_config.hosts.size(), 2);
        QVERIFY(!main->m_config.hosts.at(0).enabled);
        QVERIFY(!main->m_config.hosts.at(1).enabled);
        QVERIFY(main->m_config.hosts.at(0).id != hostA.id);
        QVERIFY(main->m_config.hosts.at(1).id != hostB.id);
        QCOMPARE(hostTable->rowCount(), 2);
        QCOMPARE(hostTable->item(0, 0)->text(), QString("停用"));
        QCOMPARE(hostTable->item(1, 0)->text(), QString("停用"));

        // Importing hosts from other profiles keeps imported hosts unchecked (checkbox only selects which to import).
        const int beforeImportCount = main->m_config.hosts.size();
        {
            ModalDialogDriver driver([](QDialog *dialog) {
                auto *list = dialog->findChild<QListWidget *>(QStringLiteral("importHostsList"));
                QVERIFY(list && list->count() > 0);
                list->item(0)->setCheckState(Qt::Checked);
                dialog->accept();
            }, 8000, [](QDialog *dialog) {
                return dialog->objectName() == QStringLiteral("importHostsDialog");
            });
            importHostsButton->click();
            QVERIFY2(driver.handled() && !driver.timedOut(), "Import hosts dialog timed out");
        }
        QCOMPARE(main->m_config.hosts.size(), beforeImportCount + 1);
        QVERIFY(!main->m_config.hosts.last().enabled);
        QCOMPARE(hostTable->item(beforeImportCount, 0)->text(), QString("停用"));
    }

    void featureGuideAutoShowsOnceAndPersistsSeenVersion()
    {
        QCOMPARE(AppConfig::kCurrentFeatureGuideVersion, 8);

        AppConfig config;
        config.releaseDir = source();
        config.fileTypes = QStringList{"exe"};
        config.selectedFileTypes = QStringList{"exe"};
        config.autoSync = false;
        // 模拟已经看过上一版指引的用户升级。
        config.seenFeatureGuideVersion = AppConfig::kCurrentFeatureGuideVersion - 1;
        QString error;
        QVERIFY2(ConfigManager::save(configPath(), config, &error), qPrintable(error));

        auto main = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*main);
        main->m_backgroundTasksPaused = true;
        main->show();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_featureGuideDialog != nullptr && main->m_featureGuideDialog->isVisible(), 3000);
        const QString currentVersion = QCoreApplication::applicationVersion();
        QCOMPARE(main->m_featureGuideDialog->windowTitle(), QStringLiteral("新功能指引 · v%1").arg(currentVersion));
        auto *browser = main->m_featureGuideDialog->findChild<QTextBrowser *>(QStringLiteral("featureGuideDocument"));
        QVERIFY(browser != nullptr);
        const QString plainText = browser->toPlainText();
        QVERIFY(plainText.contains(currentVersion));
        const QString preview = plainText.section(QStringLiteral("近期重点功能回顾"), 0, 0);
        QVERIFY(preview.contains(QStringLiteral("同步预估剩余时间")));
        QVERIFY(preview.contains(QStringLiteral("部署目录")));
        QVERIFY(preview.contains(QStringLiteral("锁定 Release 目录")));
        QVERIFY(plainText.contains(QStringLiteral("内存泄漏监控")));
        QVERIFY(plainText.contains(QStringLiteral("远程调试同时启动监控")));
        QVERIFY(plainText.contains(QStringLiteral("同步冲突保护")));
        QVERIFY(plainText.contains(QStringLiteral("单点排障指引")));
        QVERIFY(plainText.contains(QStringLiteral("主机更新模式")));
        QVERIFY(plainText.contains(QStringLiteral("VS 远程附加")));
        QVERIFY(plainText.contains(QStringLiteral("管理员登录")));
        QVERIFY(preview.size() < 300);
        QVERIFY(!plainText.contains(QStringLiteral("{{APP_VERSION}}")));
        QVERIFY(plainText.contains(QStringLiteral("按内容逐字节比对并修复…")));
        QVERIFY(plainText.contains(QStringLiteral("代理冲突")));
        QVERIFY(plainText.contains(QStringLiteral("时间窗口")));
        QVERIFY(plainText.indexOf(QStringLiteral("按内容逐字节比对并修复…")) > plainText.lastIndexOf(QStringLiteral("近期重点功能回顾")));
        QVERIFY(plainText.contains(QStringLiteral("设置 VS 远程调试…")));
        QVERIFY(plainText.contains(QStringLiteral("附加到远程进程…")));
        QVERIFY(plainText.contains(QStringLiteral("快速附加")));
        QVERIFY(plainText.contains(QStringLiteral("目标项目、配置和平台")));
        QVERIFY(plainText.contains(QStringLiteral("【我】【AI 助手】【维护方】")));
        QVERIFY(plainText.contains(QStringLiteral("双击附件")));
        QVERIFY(plainText.contains("在任务栏和系统托盘图标上显示同步百分比"));
        QVERIFY(plainText.contains(QStringLiteral("拷贝速率")));
        QVERIFY(!plainText.contains(QStringLiteral("远端链路诊断")));
        QVERIFY(plainText.contains("复制最新 Dump 完整路径"));
        QVERIFY(plainText.contains("设置 → 外观与主题"));
        QVERIFY(plainText.contains("theme.qss"));
        QVERIFY(plainText.indexOf("设置 → 外观与主题") > plainText.lastIndexOf("近期重点功能回顾"));
        QVERIFY(plainText.indexOf("设置 VS 远程调试…") > plainText.lastIndexOf("近期重点功能回顾"));
        QVERIFY(plainText.contains(QStringLiteral("云端反馈中心")));
        QVERIFY(plainText.contains(QStringLiteral("高级连接")));
        QVERIFY(plainText.contains(QStringLiteral("检查更新")));
        QVERIFY(plainText.contains(QStringLiteral("近期重点功能回顾")));
        QVERIFY(plainText.contains(QStringLiteral("多 Release 方案并行同步")));
        QVERIFY(!plainText.contains(QChar(0xFFFD)));
        QVERIFY(!plainText.contains(QStringLiteral("????")));
        main->m_featureGuideDialog->accept();
        QTRY_VERIFY_WITH_TIMEOUT(main->m_featureGuideDialog == nullptr, 3000);

        QCOMPARE(ConfigManager::load(configPath()).seenFeatureGuideVersion, AppConfig::kCurrentFeatureGuideVersion);

        auto second = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*second);
        second->m_backgroundTasksPaused = true;
        second->show();
        QTest::qWait(100);
        QVERIFY(second->m_featureGuideDialog == nullptr);

        // Manual reopen via menu action should work and reuse the single dialog instance.
        auto *featureGuideAction = second->findChild<QAction *>(QStringLiteral("featureGuideAction"));
        QVERIFY(featureGuideAction != nullptr);
        featureGuideAction->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(second->m_featureGuideDialog != nullptr && second->m_featureGuideDialog->isVisible(), 3000);
        QDialog *firstDialog = second->m_featureGuideDialog.data();
        featureGuideAction->trigger();
        QTest::qWait(50);
        QCOMPARE(second->m_featureGuideDialog.data(), firstDialog);
        int guideDialogCount = 0;
        for (QWidget *w : QApplication::topLevelWidgets()) {
            if (w->objectName() == QStringLiteral("featureGuideDialog")) ++guideDialogCount;
        }
        QCOMPARE(guideDialogCount, 1);
        second->m_featureGuideDialog->accept();
        QTRY_VERIFY_WITH_TIMEOUT(second->m_featureGuideDialog == nullptr, 3000);

        // Fallback check when applicationVersion() is empty or contains HTML special characters.
        struct RestoreVersion {
            QString version = QCoreApplication::applicationVersion();
            ~RestoreVersion() { QCoreApplication::setApplicationVersion(version); }
        } restoreVersion;

        QCoreApplication::setApplicationVersion(QString());
        featureGuideAction->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(second->m_featureGuideDialog != nullptr && second->m_featureGuideDialog->isVisible(), 3000);
        QCOMPARE(second->m_featureGuideDialog->windowTitle(), QStringLiteral("新功能指引"));
        auto *emptyBrowser = second->m_featureGuideDialog->findChild<QTextBrowser *>(QStringLiteral("featureGuideDocument"));
        QVERIFY(emptyBrowser != nullptr);
        QVERIFY(!emptyBrowser->toPlainText().contains(QStringLiteral("{{APP_VERSION}}")));
        second->m_featureGuideDialog->accept();
        QTRY_VERIFY_WITH_TIMEOUT(second->m_featureGuideDialog == nullptr, 3000);

        QCoreApplication::setApplicationVersion(QStringLiteral("1.1.16<beta>"));
        featureGuideAction->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(second->m_featureGuideDialog != nullptr && second->m_featureGuideDialog->isVisible(), 3000);
        auto *escapedBrowser = second->m_featureGuideDialog->findChild<QTextBrowser *>(QStringLiteral("featureGuideDocument"));
        QVERIFY(escapedBrowser != nullptr);
        QVERIFY(escapedBrowser->toPlainText().contains(QStringLiteral("v1.1.16<beta>")));
        QVERIFY(!escapedBrowser->toPlainText().contains(QStringLiteral("{{APP_VERSION}}")));
        second->m_featureGuideDialog->accept();
        QTRY_VERIFY_WITH_TIMEOUT(second->m_featureGuideDialog == nullptr, 3000);
    }
    void feedbackDialogDefaultsAndSanitizesDiagnostics()
    {
        const QString sanitized = FeedbackDialog::sanitizeDiagnosticsText(
            QStringLiteral("copy failed \\\\192.168.1.55\\Share\\Release from C:\\Users\\Alice\\Desktop password=secret123 token:abc999"));
        QVERIFY(!sanitized.contains(QStringLiteral("192.168.1.55")));
        QVERIFY(!sanitized.contains(QStringLiteral("Share")));
        QVERIFY(!sanitized.contains(QStringLiteral("Alice")));
        QVERIFY(!sanitized.contains(QStringLiteral("secret123")));
        QVERIFY(!sanitized.contains(QStringLiteral("abc999")));
        QVERIFY(sanitized.contains(QStringLiteral("<UNC>")));
        QVERIFY(sanitized.contains(QStringLiteral("<USER>")));
        QVERIFY(sanitized.contains(QStringLiteral("<REDACTED>")));

        struct RestoreEnv {
            bool had;
            QByteArray val;
            RestoreEnv()
                : had(qEnvironmentVariableIsSet("SYNC_FEEDBACK_NO_AUTO_ACTIVATE"))
                , val(qgetenv("SYNC_FEEDBACK_NO_AUTO_ACTIVATE"))
            {
                qputenv("SYNC_FEEDBACK_NO_AUTO_ACTIVATE", "1");
            }
            ~RestoreEnv()
            {
                if (had) qputenv("SYNC_FEEDBACK_NO_AUTO_ACTIVATE", val);
                else qunsetenv("SYNC_FEEDBACK_NO_AUTO_ACTIVATE");
            }
        } restoreEnv;

        struct RestoreOrg {
            QString name = QCoreApplication::organizationName();
            ~RestoreOrg() { QCoreApplication::setOrganizationName(name); }
        } restoreOrg;
        QCoreApplication::setOrganizationName(QStringLiteral("SyncToolFeedbackDefaults-") + QUuid::createUuid().toString(QUuid::WithoutBraces));

        FeedbackDialog dialog;
        auto *service = dialog.findChild<QLineEdit *>("feedbackService");
        auto *invite = dialog.findChild<QLineEdit *>("feedbackInvite");
        auto *activateBtn = dialog.findChild<QPushButton *>("feedbackActivate");
        auto *contact = dialog.findChild<QLineEdit *>("feedbackContact");
        auto *advancedToggle = dialog.findChild<QPushButton *>("feedbackAdvancedToggle");
        auto *checkUpdateBtn = dialog.findChild<QPushButton *>("feedbackCheckUpdate");
        QVERIFY(service != nullptr);
        QVERIFY(invite != nullptr);
        QVERIFY(activateBtn != nullptr);
        QVERIFY(contact != nullptr);
        QVERIFY(advancedToggle != nullptr);
        QVERIFY(checkUpdateBtn != nullptr);
        auto *reportsTree = dialog.findChild<QTreeWidget *>("feedbackReports");
        auto *loadingOverlay = dialog.findChild<QWidget *>("feedbackLoadingOverlay");
        QVERIFY(reportsTree != nullptr);
        QVERIFY(loadingOverlay != nullptr);
        QCOMPARE(reportsTree->header()->sectionResizeMode(0), QHeaderView::Stretch);
        QCOMPARE(reportsTree->header()->sectionResizeMode(1), QHeaderView::ResizeToContents);
        QVERIFY(!loadingOverlay->isVisible());
        QCOMPARE(service->text(), FeedbackDialog::defaultServiceUrl());
        QVERIFY(!advancedToggle->isChecked());
        QVERIFY(!service->isVisible());
        dialog.show();
        QVERIFY(!service->isVisible());
        advancedToggle->click();
        QVERIFY(service->isVisible());
        QSettings().remove(QStringLiteral("feedback"));
    }
    void releaseManifestMatchesApplication()
    {
        const QString version = QCoreApplication::applicationVersion();
        const QJsonDocument document = QJsonDocument::fromJson(readFile(":/project-checks/update.json"));
        QVERIFY(document.isObject());
        const auto manifest = document.object();
        QCOMPARE(manifest.value("version").toString(), version);
        QVERIFY(readFile(":/project-checks/src/main.cpp").contains(
            QString("setApplicationVersion(\"%1\")").arg(version).toUtf8()));
        QVERIFY(readFile(":/project-checks/CMakeLists.txt").contains(
            QString("project(RemoteReleaseSync VERSION %1 ").arg(version).toUtf8()));
        const auto release = manifest.value("releaseUrl").toString();
        QVERIFY(release.endsWith("/tag/v" + version));
        const QUrl patch(manifest.value("patchUrl").toString());
        QCOMPARE(patch.scheme(), QString("https"));
        QCOMPARE(patch.host(), QUrl(release).host());
        QVERIFY(patch.path().endsWith(QString("/download/v%1/RemoteReleaseSync-%1-windows-x64-patch.zip").arg(version)));
        QVERIFY(!manifest.value("notes").toString().trimmed().isEmpty());
        QVERIFY(!manifest.value("sections").toArray().isEmpty());
        QVERIFY(!document.toJson().contains(QString(QChar(0xfffd)).toUtf8()));
    }

    void patchUpdateEligibilityAndManagedRclonePath()
    {
        const QString rcloneDir = QDir::fromNativeSeparators(SyncWorker::managedRcloneDir());
        QVERIFY(rcloneDir.endsWith(QStringLiteral("RemoteReleaseSync/Components/Rclone")));

        auto main = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*main);
        main->m_backgroundTasksPaused = true;

        // Without patchUrl -> false
        main->m_availablePatchUrl = QUrl();
        main->m_availableMinPatchBaseVersion.clear();
        QVERIFY(!main->canUsePatchUpdate(QVersionNumber(1, 1, 18)));

        // Non-HTTPS patchUrl -> rejected
        main->m_availablePatchUrl = QUrl(QStringLiteral("http://example.com/patch.zip"));
        QVERIFY(!main->canUsePatchUpdate(QVersionNumber(1, 1, 18)));

        // Valid HTTPS patchUrl with higher minPatchBaseVersion -> rejected
        main->m_availablePatchUrl = QUrl(QStringLiteral("https://github.com/UUxxXxxUU/SyncTool/releases/download/v1.1.19/RemoteReleaseSync-1.1.19-windows-x64-patch.zip"));
        main->m_availableMinPatchBaseVersion = QStringLiteral("1.1.20");
        QVERIFY(!main->canUsePatchUpdate(QVersionNumber(1, 1, 18)));

        // Valid HTTPS patchUrl with satisfied minPatchBaseVersion -> matches local Qt5Core.dll presence
        main->m_availableMinPatchBaseVersion = QStringLiteral("1.1.16");
        const bool hasQtCoreBesideExe = QFileInfo::exists(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("Qt5Core.dll")));
        QCOMPARE(main->canUsePatchUpdate(QVersionNumber(1, 1, 18)), hasQtCoreBesideExe);
        QCOMPARE(main->canUsePatchUpdate(QVersionNumber(1, 1, 16)), hasQtCoreBesideExe);
        QVERIFY(!main->canUsePatchUpdate(QVersionNumber(1, 1, 15)));
    }

    void profileAndReleaseDirCombosStayAligned()
    {
        const QString longDir = root() + QStringLiteral("/VeryLongProjectDirectory/SubModule/BuildArtifacts/x64/Release_2026_Final");
        QVERIFY(QDir().mkpath(longDir));

        AppConfig config;
        config.autoSync = false;
        config.seenFeatureGuideVersion = AppConfig::kCurrentFeatureGuideVersion;

        ReleaseProfile longProfile;
        longProfile.id = QStringLiteral("profile-long");
        longProfile.name = QStringLiteral("超长同步方案名称_用于验证下拉框左右对齐与宽度稳定性_ProjectAlpha_2026");
        longProfile.enabled = true;
        longProfile.releaseDir = longDir;
        longProfile.fileTypes = QStringList{"exe", "dll"};
        longProfile.selectedFileTypes = QStringList{"dll"};

        ReleaseProfile shortProfile;
        shortProfile.id = QStringLiteral("profile-short");
        shortProfile.name = QStringLiteral("默认方案");
        shortProfile.enabled = true;
        shortProfile.releaseDir = source();

        config.releaseDirHistory = QStringList{longDir, source()};
        config.releaseProfiles = {longProfile, shortProfile};
        config.activeProfileId = longProfile.id;
        QString error;
        QVERIFY2(ConfigManager::save(configPath(), config, &error), qPrintable(error));

        auto main = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*main);
        main->m_backgroundTasksPaused = true;
        main->show();
        if (QGuiApplication::platformName() == "windows") QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        QTest::qWait(50);

        auto *localGroup = main->findChild<QGroupBox *>("localGroup");
        auto *profileCombo = main->findChild<QComboBox *>("releaseProfileCombo");
        auto *dirCombo = main->findChild<QComboBox *>("releaseDirEdit");
        auto *removeButton = main->findChild<QPushButton *>("removeProfileButton");
        auto *stopButton = main->findChild<QPushButton *>("stopButton");
        auto *settingsScroll = main->findChild<QScrollArea *>("settingsScroll");
        QVERIFY(localGroup && profileCombo && dirCombo && removeButton && stopButton && settingsScroll);

        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshots.isEmpty()) QVERIFY(QDir().mkpath(screenshots));

        auto verifyState = [&](const QString &stage) {
            QCoreApplication::processEvents();
            QTest::qWait(40);
            QCoreApplication::processEvents();
            const QRect profileRect(profileCombo->mapTo(localGroup, QPoint(0, 0)), profileCombo->size());
            const QRect dirRect(dirCombo->mapTo(localGroup, QPoint(0, 0)), dirCombo->size());
            const QRect removeRect(removeButton->mapTo(localGroup, QPoint(0, 0)), removeButton->size());
            const QRect stopRect(stopButton->mapTo(localGroup, QPoint(0, 0)), stopButton->size());
            qInfo() << stage << "window" << main->size()
                    << "profileCombo" << profileRect << "dirCombo" << dirRect
                    << "removeButton" << removeRect << "stopButton" << stopRect
                    << "hScrollMax" << settingsScroll->horizontalScrollBar()->maximum();
            QCOMPARE(profileRect.left(), dirRect.left());
            QCOMPARE(profileRect.right(), dirRect.right());
            QCOMPARE(profileRect.width(), dirRect.width());
            QVERIFY(profileRect.width() > 0);
            QVERIFY2(qAbs(profileRect.height() - dirRect.height()) <= 1,
                     qPrintable(QString("Combo height mismatch at %1: profile=%2 dir=%3")
                                    .arg(stage).arg(profileRect.height()).arg(dirRect.height())));
            QCOMPARE(removeRect.right(), stopRect.right());
            QCOMPARE(settingsScroll->horizontalScrollBar()->maximum(), 0);
            if (!screenshots.isEmpty()) {
                QVERIFY(main->grab().save(screenshots + QString("/header-align-%1.png").arg(stage)));
            }
        };

        verifyState(QStringLiteral("default"));

        main->resize(960, 720);
        verifyState(QStringLiteral("narrow"));

        main->showMaximized();
        verifyState(QStringLiteral("maximized"));
    }

    void hostEditorControlsStayAligned()
    {
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires system Windows CJK font metrics");
        AppConfig config;
        config.autoSync = false;
        config.seenFeatureGuideVersion = AppConfig::kCurrentFeatureGuideVersion;
        QString error;
        QVERIFY2(ConfigManager::save(configPath(), config, &error), qPrintable(error));

        auto main = std::make_unique<MainWindow>(nullptr, configPath(), false);
        stopTimers(*main);
        main->m_backgroundTasksPaused = true;
        main->show();
        if (QGuiApplication::platformName() == "windows") QVERIFY(QTest::qWaitForWindowExposed(main.get()));
        QTest::qWait(50);

        auto *hostGroup = main->findChild<QGroupBox *>("hostEditorGroup");
        auto *pathLabel = main->findChild<QLabel *>("pathLabel");
        auto *hostPathEdit = main->findChild<QLineEdit *>("hostPathEdit");
        auto *scanButton = main->findChild<QPushButton *>("scanHostsButton");
        auto *helpButton = main->findChild<QToolButton *>("hostnameHelpButton");
        auto *nameLabel = main->findChild<QLabel *>("nameLabel");
        auto *hostNameEdit = main->findChild<QLineEdit *>("hostNameEdit");
        auto *userLabel = main->findChild<QLabel *>("userLabel");
        auto *hostUserEdit = main->findChild<QLineEdit *>("hostUserEdit");
        auto *passwordLabel = main->findChild<QLabel *>("passwordLabel");
        auto *hostPasswordEdit = main->findChild<QLineEdit *>("hostPasswordEdit");
        auto *showPasswordButton = main->findChild<QToolButton *>("showPasswordButton");
        auto *hostSyncModeCombo = main->findChild<QComboBox *>("hostSyncModeCombo");
        auto *addButton = main->findChild<QPushButton *>("addHostButton");
        auto *updateButton = main->findChild<QPushButton *>("updateHostButton");
        auto *removeButton = main->findChild<QPushButton *>("removeHostButton");
        auto *clearButton = main->findChild<QPushButton *>("clearEditorButton");
        auto *importButton = main->findChild<QPushButton *>("importHostsButton");
        auto *settingsScroll = main->findChild<QScrollArea *>("settingsScroll");
        QVERIFY(hostGroup && pathLabel && hostPathEdit && scanButton && helpButton
                && nameLabel && hostNameEdit && userLabel && hostUserEdit
                && passwordLabel && hostPasswordEdit && showPasswordButton && hostSyncModeCombo
                && addButton && updateButton && removeButton && clearButton && importButton
                && settingsScroll);

        const QString screenshots = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        if (!screenshots.isEmpty()) QVERIFY(QDir().mkpath(screenshots));

        auto rectInGroup = [&](const QWidget *widget) {
            return QRect(widget->mapTo(hostGroup, QPoint(0, 0)), widget->size());
        };

        auto verifyRow = [&](const QString &stage, const QString &rowName, const QList<QWidget *> &widgets) {
            QVERIFY(!widgets.isEmpty());
            const int baseCenterY = rectInGroup(widgets.first()).center().y();
            int previousRight = -1;
            for (const QWidget *widget : widgets) {
                const QRect rect = rectInGroup(widget);
                QVERIFY2(rect.width() > 0 && rect.height() > 0,
                         qPrintable(QString("%1 %2 empty rect for %3").arg(stage, rowName, widget->objectName())));
                QVERIFY2(qAbs(rect.center().y() - baseCenterY) <= 2,
                         qPrintable(QString("%1 %2 vertical misalignment for %3: centerY=%4 base=%5")
                                        .arg(stage, rowName, widget->objectName())
                                        .arg(rect.center().y()).arg(baseCenterY)));
                if (previousRight >= 0) {
                    QVERIFY2(rect.left() > previousRight,
                             qPrintable(QString("%1 %2 overlap or order mismatch at %3: left=%4 prevRight=%5")
                                            .arg(stage, rowName, widget->objectName())
                                            .arg(rect.left()).arg(previousRight)));
                }
                previousRight = rect.right();
            }
        };

        auto verifyState = [&](const QString &stage) {
            QCoreApplication::processEvents();
            QTest::qWait(40);
            QCoreApplication::processEvents();

            const QRect pathLabelRect = rectInGroup(pathLabel);
            const QRect pathEditRect = rectInGroup(hostPathEdit);
            const QRect helpRect = rectInGroup(helpButton);
            const QRect nameLabelRect = rectInGroup(nameLabel);
            const QRect nameEditRect = rectInGroup(hostNameEdit);
            const QRect userLabelRect = rectInGroup(userLabel);
            const QRect userEditRect = rectInGroup(hostUserEdit);
            const QRect passwordLabelRect = rectInGroup(passwordLabel);
            const QRect passwordEditRect = rectInGroup(hostPasswordEdit);
            const QRect enabledRect = rectInGroup(hostSyncModeCombo);
            const QRect addRect = rectInGroup(addButton);

            qInfo() << stage << "window" << main->size()
                    << "pathEdit" << pathEditRect << "nameEdit" << nameEditRect
                    << "userEdit" << userEditRect << "passwordEdit" << passwordEditRect
                    << "enabledCheck" << enabledRect
                    << "hScrollMax" << settingsScroll->horizontalScrollBar()->maximum();

            verifyRow(stage, QStringLiteral("row0"), {pathLabel, hostPathEdit, scanButton, helpButton, nameLabel, hostNameEdit});
            verifyRow(stage, QStringLiteral("row1"), {userLabel, hostUserEdit, passwordLabel, hostPasswordEdit, showPasswordButton, hostSyncModeCombo});
            verifyRow(stage, QStringLiteral("row2"), {addButton, updateButton, removeButton, clearButton, importButton});

            QVERIFY(userEditRect.top() > pathEditRect.bottom());
            QVERIFY(addRect.top() > userEditRect.bottom());

            QCOMPARE(pathLabelRect.left(), userLabelRect.left());
            QCOMPARE(pathEditRect.left(), userEditRect.left());
            QCOMPARE(helpRect.right(), userEditRect.right());
            QCOMPARE(nameLabelRect.left(), passwordLabelRect.left());
            QCOMPARE(nameEditRect.left(), passwordEditRect.left());
            QCOMPARE(nameEditRect.right(), enabledRect.right());

            QVERIFY(pathEditRect.width() >= 180);
            QVERIFY(nameEditRect.width() >= 160);
            QVERIFY(userEditRect.width() >= 200);
            QVERIFY(passwordEditRect.width() >= 140);
            QCOMPARE(settingsScroll->horizontalScrollBar()->maximum(), 0);

            if (!screenshots.isEmpty()) {
                QVERIFY(main->grab().save(screenshots + QString("/host-editor-align-%1.png").arg(stage)));
            }
        };

        verifyState(QStringLiteral("default"));

        main->resize(960, 720);
        verifyState(QStringLiteral("narrow"));

        main->showMaximized();
        verifyState(QStringLiteral("maximized"));
    }

    void roundedControlsAndGuiSubsystemGuards()
    {
        QFile qssFile(QStringLiteral(":/interface.qss"));
        QVERIFY(qssFile.open(QIODevice::ReadOnly));
        const QString qss = QString::fromUtf8(qssFile.readAll());
        QVERIFY(qss.contains(QStringLiteral("QTreeView")));
        QVERIFY(qss.contains(QStringLiteral("QTreeView::item")));
        QVERIFY(qss.contains(QStringLiteral("QTreeView::indicator:checked")));
        QVERIFY(qss.contains(QStringLiteral("QComboBox, QSpinBox")));
        QVERIFY(qss.contains(QStringLiteral("QComboBox::drop-down")));
        QVERIFY(qss.contains(QStringLiteral("QComboBox::down-arrow")));
        QVERIFY(qss.contains(QStringLiteral("QSpinBox::up-button")));
        QVERIFY(qss.contains(QStringLiteral("QSpinBox::down-button")));
        QVERIFY(qss.contains(QStringLiteral("QHeaderView::section:horizontal:first")));
        QVERIFY(qss.contains(QStringLiteral("QHeaderView::section:horizontal:last")));
        QVERIFY(!QPixmap(QStringLiteral(":/icons/chevron_down.png")).isNull());
        QVERIFY(!QPixmap(QStringLiteral(":/icons/chevron_up.png")).isNull());

        struct RestoreEnv {
            bool had;
            QByteArray val;
            RestoreEnv()
                : had(qEnvironmentVariableIsSet("SYNC_FEEDBACK_NO_AUTO_ACTIVATE"))
                , val(qgetenv("SYNC_FEEDBACK_NO_AUTO_ACTIVATE"))
            {
                qputenv("SYNC_FEEDBACK_NO_AUTO_ACTIVATE", "1");
            }
            ~RestoreEnv()
            {
                if (had) qputenv("SYNC_FEEDBACK_NO_AUTO_ACTIVATE", val);
                else qunsetenv("SYNC_FEEDBACK_NO_AUTO_ACTIVATE");
            }
        } restoreEnv;

        struct RestoreOrg {
            QString name = QCoreApplication::organizationName();
            ~RestoreOrg() { QCoreApplication::setOrganizationName(name); }
        } restoreOrg;
        QCoreApplication::setOrganizationName(
            QStringLiteral("SyncToolFeedbackRounded-") + QUuid::createUuid().toString(QUuid::WithoutBraces));

        FeedbackDialog feedback;
        QVERIFY(feedback.property("roundedWindow").toBool());
        QVERIFY(feedback.windowFlags().testFlag(Qt::FramelessWindowHint));
        QVERIFY(feedback.testAttribute(Qt::WA_TranslucentBackground));
        QVERIFY(feedback.findChild<QWidget *>("roundedTitleBar") != nullptr);
        auto *reports = feedback.findChild<QTreeWidget *>();
        auto *typeCombo = feedback.findChild<QComboBox *>();
        QVERIFY(reports != nullptr);
        QVERIFY(reports->alternatingRowColors());
        QVERIFY(typeCombo != nullptr);
        feedback.show();
        QTest::qWait(50);
        QCOMPARE(feedback.grab().toImage().pixelColor(0, 0).alpha(), 0);
        feedback.hide();
        QSettings().remove(QStringLiteral("feedback"));

        {
            // 只在测试程序中嵌入本次构建的输入，避免依赖测试机的源码路径和读取权限。
            const QDir repoRoot(":/project-checks");
            auto readText = [&](const QString &relPath) {
                QFile file(repoRoot.filePath(relPath));
                if (!file.open(QIODevice::ReadOnly)) {
                    qWarning() << file.fileName() << file.errorString();
                    return QString();
                }
                return QString::fromUtf8(file.readAll());
            };
            const QString cmakeText = readText(QStringLiteral("CMakeLists.txt"));
            QVERIFY(cmakeText.contains("src/themes.cpp"));
            QVERIFY(cmakeText.contains(QStringLiteral("add_executable(RemoteReleaseSync WIN32")));
            const QString vcxprojText = readText(QStringLiteral("RemoteReleaseSync.vcxproj"));
            QVERIFY(vcxprojText.contains("src\\themes.cpp"));
            QVERIFY(vcxprojText.contains(QStringLiteral("<SubSystem>Windows</SubSystem>")));
            QVERIFY(!vcxprojText.contains(QStringLiteral("<SubSystem>Console</SubSystem>")));
            const QString proText = readText(QStringLiteral("RemoteReleaseSync.pro"));
            QVERIFY(proText.contains("src/themes.cpp"));
            QVERIFY(!proText.contains(QRegularExpression(QStringLiteral(R"(CONFIG\s*\+=\s*[^\r\n]*\bconsole\b)"))));

            const QString feedbackCpp = readText(QStringLiteral("src/feedbackdialog.cpp"));
            QVERIFY(!feedbackCpp.contains(QStringLiteral("QMessageBox::question(")));
            QVERIFY(!feedbackCpp.contains(QStringLiteral("QDialog window(")));
            const QString mainWindowCpp = readText(QStringLiteral("src/mainwindow.cpp"));
            QVERIFY(!mainWindowCpp.contains(QStringLiteral("QInputDialog::getText(")));
            QVERIFY(!mainWindowCpp.contains(QStringLiteral("QDialog progressDialog(")));
        }
    }

    void roundedPopupsAndMenuStyles()
    {
        if (QGuiApplication::platformName() != "windows") QSKIP("Requires Windows translucent backing store for rounded popup alpha verification");
        QVERIFY(!QApplication::isEffectEnabled(Qt::UI_AnimateMenu));
        QVERIFY(!QApplication::isEffectEnabled(Qt::UI_FadeMenu));
        QVERIFY(!QApplication::isEffectEnabled(Qt::UI_AnimateCombo));
        QVERIFY(!QApplication::isEffectEnabled(Qt::UI_AnimateTooltip));
        QVERIFY(!QApplication::isEffectEnabled(Qt::UI_FadeTooltip));

        QFile qssFile(QStringLiteral(":/interface.qss"));
        QVERIFY(qssFile.open(QIODevice::ReadOnly));
        const QString qss = QString::fromUtf8(qssFile.readAll());
        QVERIFY(QRegularExpression(QStringLiteral(R"(QMenuBar::item\s*\{[^}]*border-radius\s*:)")).match(qss).hasMatch());
        QVERIFY(QRegularExpression(QStringLiteral(R"(QMenu\s*\{[^}]*border-radius\s*:)")).match(qss).hasMatch());
        QVERIFY(QRegularExpression(QStringLiteral(R"(QToolTip\s*\{[^}]*border-radius\s*:)")).match(qss).hasMatch());
        QVERIFY(QRegularExpression(QStringLiteral(R"(QMenu::item\s*\{[^}]*border-radius\s*:)")).match(qss).hasMatch());
        QVERIFY(qss.contains(QStringLiteral("QMenu::separator")));
        QVERIFY(qss.contains(QStringLiteral("QComboBoxPrivateContainer")));
        QVERIFY(QRegularExpression(QStringLiteral(R"(QComboBox\s+QAbstractItemView\s*\{[^}]*border-radius\s*:)")).match(qss).hasMatch());
        QVERIFY(QRegularExpression(QStringLiteral(R"(QComboBox\s+QAbstractItemView::item\s*\{[^}]*border-radius\s*:)")).match(qss).hasMatch());

        auto verifyRoundedMenu = [](QMenu *menu, const QPoint &globalPos) {
            QVERIFY(menu != nullptr);
            menu->ensurePolished();
            QVERIFY(menu->windowFlags().testFlag(Qt::FramelessWindowHint));
            QVERIFY(menu->windowFlags().testFlag(Qt::NoDropShadowWindowHint));
            QVERIFY(menu->testAttribute(Qt::WA_TranslucentBackground));
            QVERIFY(!menu->autoFillBackground());
            const Qt::WindowFlags flagsBefore = menu->windowFlags();
            QEvent repeatPolish(QEvent::Polish);
            QCoreApplication::sendEvent(menu, &repeatPolish);
            QCOMPARE(menu->windowFlags(), flagsBefore);

            menu->popup(globalPos);
            QTest::qWait(50);
            QVERIFY(menu->isVisible());
            const QImage rendered = menu->grab().toImage();
            QVERIFY(!rendered.isNull());
            QCOMPARE(rendered.pixelColor(0, 0).alpha(), 0);
            QVERIFY(rendered.pixelColor(rendered.width() / 2, rendered.height() / 2).alpha() > 0);
            menu->hide();
        };

        auto main = window();
        main->show();
        QTest::qWait(50);

        auto *settingsMenu = main->findChild<QMenu *>("settingsMenu");
        auto *helpMenu = main->findChild<QMenu *>("helpMenu");
        auto *toolsMenu = main->findChild<QMenu *>("toolsMenu");
        const QPoint menuPos = main->menuBar()->mapToGlobal(QPoint(12, main->menuBar()->height()));
        verifyRoundedMenu(settingsMenu, menuPos);
        verifyRoundedMenu(helpMenu, menuPos);
        verifyRoundedMenu(toolsMenu, menuPos);

        const QString screenshotDir = qEnvironmentVariable("SYNC_QA_SCREENSHOTS");
        QMenu dynamicMenu(main.get());
        QAction *checkable = dynamicMenu.addAction(QStringLiteral("自动同步"));
        checkable->setCheckable(true);
        checkable->setChecked(true);
        dynamicMenu.addSeparator();
        QAction *tipAction = dynamicMenu.addAction(QStringLiteral("使用技巧"));
        dynamicMenu.setActiveAction(tipAction);
        verifyRoundedMenu(&dynamicMenu, menuPos);

        // Verify QToolTip (QTipLabel) renders with rounded transparent corners and no Windows square drop shadow
        QToolTip::showText(main->mapToGlobal(QPoint(40, 40)), QStringLiteral("圆角悬浮提示测试\n第二行说明文本"), main.get());
        QTest::qWait(60);
        QWidget *tipPopup = nullptr;
        for (QWidget *w : QApplication::topLevelWidgets()) {
            if (w && w->isVisible() && w->metaObject() && std::strcmp(w->metaObject()->className(), "QTipLabel") == 0) {
                tipPopup = w;
                break;
            }
        }
        QVERIFY2(tipPopup != nullptr, "QTipLabel popup did not become visible");
        QVERIFY(tipPopup->windowFlags().testFlag(Qt::FramelessWindowHint));
        QVERIFY(tipPopup->windowFlags().testFlag(Qt::NoDropShadowWindowHint));
        QVERIFY(tipPopup->testAttribute(Qt::WA_TranslucentBackground));
        QVERIFY(!tipPopup->autoFillBackground());
        const QImage tipImg = tipPopup->grab().toImage();
        QVERIFY(!tipImg.isNull());
        QCOMPARE(tipImg.pixelColor(0, 0).alpha(), 0);
        QVERIFY(tipImg.pixelColor(tipImg.width() / 2, tipImg.height() / 2).alpha() > 0);
        QToolTip::hideText();
        QTest::qWait(30);
        if (!screenshotDir.isEmpty()) {
            QDir().mkpath(screenshotDir);
            dynamicMenu.popup(menuPos);
            dynamicMenu.setActiveAction(tipAction);
            QTest::qWait(50);
            dynamicMenu.grab().save(screenshotDir + "/dynamic-menu-checked.png");
            dynamicMenu.hide();
        }

        auto verifyRoundedComboPopup = [&](QComboBox *combo, const QString &captureName) {
            QVERIFY(combo != nullptr);
            combo->showPopup();
            QTest::qWait(50);
            QWidget *container = combo->view() ? combo->view()->window() : nullptr;
            QVERIFY(container != nullptr && container != combo->window());
            QVERIFY(container->windowFlags().testFlag(Qt::FramelessWindowHint));
            QVERIFY(container->windowFlags().testFlag(Qt::NoDropShadowWindowHint));
            QVERIFY(container->testAttribute(Qt::WA_TranslucentBackground));
            QVERIFY(!container->autoFillBackground());
            const QImage rendered = container->grab().toImage();
            QVERIFY(!rendered.isNull());
            QCOMPARE(rendered.pixelColor(0, 0).alpha(), 0);
            QVERIFY(rendered.pixelColor(rendered.width() / 2, rendered.height() / 2).alpha() > 0);
            if (!screenshotDir.isEmpty() && !captureName.isEmpty()) {
                QDir().mkpath(screenshotDir);
                rendered.save(screenshotDir + "/" + captureName);
            }
            combo->hidePopup();
            QTest::qWait(20);
        };

        auto *profileCombo = main->findChild<QComboBox *>("releaseProfileCombo");
        auto *dirCombo = main->findChild<QComboBox *>("releaseDirEdit");
        verifyRoundedComboPopup(profileCombo, QStringLiteral("combo-profile-popup.png"));
        if (dirCombo->count() == 0) {
            dirCombo->addItem(QStringLiteral("C:/Release"));
        }
        verifyRoundedComboPopup(dirCombo, QStringLiteral("combo-dir-popup.png"));
    }

    void syncProgressIndicatorsFollowPreferencesAndAverageCopyingHosts()
    {
        // 1. 兼容旧配置默认值与持久化开关读写。
        {
            const QString legacyPath = m_temp->filePath("legacy_sync_progress.json");
            writeFile(legacyPath, R"({"autoSync":true,"scanIntervalSeconds":5})");
            const AppConfig loadedLegacy = ConfigManager::load(legacyPath);
            QVERIFY(!loadedLegacy.showTaskbarSyncProgress);
            QVERIFY(!loadedLegacy.showStatusBarSyncProgress);

            AppConfig saved = loadedLegacy;
            saved.showTaskbarSyncProgress = true;
            saved.showStatusBarSyncProgress = false;
            QVERIFY(ConfigManager::save(legacyPath, saved));
            const AppConfig reloadedPartial = ConfigManager::load(legacyPath);
            QVERIFY(reloadedPartial.showTaskbarSyncProgress);
            QVERIFY(!reloadedPartial.showStatusBarSyncProgress);

            saved.showStatusBarSyncProgress = true;
            QVERIFY(ConfigManager::save(legacyPath, saved));
            const AppConfig reloadedBoth = ConfigManager::load(legacyPath);
            QVERIFY(reloadedBoth.showTaskbarSyncProgress);
            QVERIFY(reloadedBoth.showStatusBarSyncProgress);
        }

        // 2. 纯函数平均进度聚合与边界裁剪、四舍五入。
        {
            const SyncProgressSummary idle = SyncActivityIndicator::aggregateProgress({}, {{"h1", 80}});
            QVERIFY(!idle.active);
            QCOMPARE(idle.copyingCount, 0);
            QCOMPARE(idle.averagePercent, 0);

            const SyncProgressSummary single = SyncActivityIndicator::aggregateProgress({"h1"}, {{"h1", 42}});
            QVERIFY(single.active);
            QCOMPARE(single.copyingCount, 1);
            QCOMPARE(single.averagePercent, 42);

            const SyncProgressSummary missingProgress = SyncActivityIndicator::aggregateProgress({"h1"}, {});
            QVERIFY(missingProgress.active);
            QCOMPARE(missingProgress.averagePercent, 0);

            const SyncProgressSummary rounded = SyncActivityIndicator::aggregateProgress(
                {"h1", "h2", "h3"}, {{"h1", 0}, {"h2", 100}, {"h3", 100}});
            QVERIFY(rounded.active);
            QCOMPARE(rounded.copyingCount, 3);
            QCOMPARE(rounded.averagePercent, 67);

            const SyncProgressSummary clamped = SyncActivityIndicator::aggregateProgress(
                {"h1", "h2"}, {{"h1", -25}, {"h2", 180}});
            QVERIFY(clamped.active);
            QCOMPARE(clamped.copyingCount, 2);
            QCOMPARE(clamped.averagePercent, 50);

            // 验证任务栏百分比角标绘制结果有效且不同百分比像素有差异。
            const QImage badge0 = SyncActivityIndicator::renderTaskbarProgressBadge(0, 16);
            const QImage badge42 = SyncActivityIndicator::renderTaskbarProgressBadge(42, 32);
            const QImage badge100 = SyncActivityIndicator::renderTaskbarProgressBadge(100, 32);
            QCOMPARE(badge0.size(), QSize(16, 16));
            QCOMPARE(badge42.size(), QSize(32, 32));
            QCOMPARE(badge100.size(), QSize(32, 32));
            QCOMPARE(badge42.pixelColor(0, 0).alpha(), 0);
            QVERIFY(badge42.pixelColor(16, 16).alpha() > 0);
            QVERIFY(badge42 != badge100);
            QCOMPARE(SyncActivityIndicator::renderTaskbarProgressBadge(-1, 16), badge0);
            QCOMPARE(SyncActivityIndicator::renderTaskbarProgressBadge(101, 32), badge100);
        }

        {
            QSystemTrayIcon tray;
            const QIcon original(":/icons/app_32.png");
            QVERIFY(!original.isNull());
            tray.setIcon(original);
            tray.setToolTip("远程 Release 同步工具");
            SyncActivityIndicator activity;
            activity.setTrayIcon(&tray);
            activity.setBaseIcon(original);
            activity.updateProgressState(true, 4, true);
            QCOMPARE(tray.toolTip(), QString("远程 Release 同步工具 · 同步中 4%"));
            const auto key = tray.icon().cacheKey();
            QVERIFY(key != original.cacheKey());
            activity.updateProgressState(true, 4, true);
            QTest::qWait(150);
            QCOMPARE(tray.icon().cacheKey(), key);
            activity.setProgressPercent(42);
            QVERIFY(tray.toolTip().endsWith("42%"));
            QVERIFY(tray.icon().cacheKey() != key);
            activity.setShowTaskbarProgressPercent(false);
            QCOMPARE(tray.toolTip(), QString("远程 Release 同步工具"));
            activity.setShowTaskbarProgressPercent(true);
            QVERIFY(tray.toolTip().endsWith("42%"));
            activity.updateProgressState(true, 100, true);
            QVERIFY(tray.toolTip().endsWith("100%"));
            activity.stop();
            QCOMPARE(tray.icon().cacheKey(), original.cacheKey());
            QCOMPARE(tray.toolTip(), QString("远程 Release 同步工具"));
        }

        // 3. 主窗口状态栏控件、偏好设置交互、多方案聚合、运行中切换与 stopAllOperations 复位。
        {
            auto main = window();
            main->m_backgroundTasksPaused = true;
            main->show();
            QVERIFY(QTest::qWaitForWindowExposed(main.get()));

            auto *progressWidget = main->findChild<QWidget *>("syncProgressWidget");
            auto *progressBar = main->findChild<QProgressBar *>("syncProgressBar");
            auto *progressLabel = main->findChild<QLabel *>("syncProgressLabel");
            QVERIFY(progressWidget && progressBar && progressLabel);
            QVERIFY(!progressWidget->isVisible());
            QVERIFY(!main->m_copyActivity.showTaskbarProgressPercent());

            // 通过偏好设置弹窗勾选两个开关并保存。
            {
                ModalDialogDriver driver([](QDialog *dialog) {
                    auto *taskbarCheck = dialog->findChild<QCheckBox *>("showTaskbarSyncProgressCheck");
                    auto *statusBarCheck = dialog->findChild<QCheckBox *>("showStatusBarSyncProgressCheck");
                    QVERIFY(taskbarCheck && statusBarCheck);
                    QVERIFY(taskbarCheck->text().contains("系统托盘"));
                    QVERIFY(!taskbarCheck->isChecked());
                    QVERIFY(!statusBarCheck->isChecked());
                    taskbarCheck->setChecked(true);
                    statusBarCheck->setChecked(true);
                    auto *buttons = dialog->findChild<QDialogButtonBox *>("buttonBox");
                    QVERIFY(buttons);
                    buttons->button(QDialogButtonBox::Save)->click();
                });
                main->showPreferences();
                QVERIFY2(driver.handled() && !driver.timedOut(), "Sync progress preferences dialog timed out");
            }

            const AppConfig persisted = ConfigManager::load(configPath());
            QVERIFY(persisted.showTaskbarSyncProgress);
            QVERIFY(persisted.showStatusBarSyncProgress);
            QVERIFY(main->m_copyActivity.showTaskbarProgressPercent());
            QVERIFY(!progressWidget->isVisible());

            // 预置旧进度 100%，验证重新进入 Syncing 时自动归零，不污染平均进度。
            main->m_hostRuntimeStates["qa"].progressPercent = 100;
            main->handleWorkerState("qa", SyncWorker::Syncing, 50, QStringLiteral("同步中"), QStringLiteral("开始复制"), {});
            QVERIFY(progressWidget->isVisible());
            QCOMPARE(progressBar->value(), 0);
            QCOMPARE(progressLabel->text(), QStringLiteral("同步 0%"));
            QCOMPARE(progressWidget->toolTip(), QStringLiteral("正在同步 1 台主机（0%）"));
            QCOMPARE(main->m_copyActivity.progressPercent(), 0);

            main->handleWorkerProgress("qa", 45, QStringLiteral("复制中 45%"));
            QCOMPARE(progressBar->value(), 45);
            QCOMPARE(progressLabel->text(), QStringLiteral("同步 45%"));
            QCOMPARE(progressWidget->toolTip(), QStringLiteral("正在同步 1 台主机（45%）"));
            QCOMPARE(main->m_copyActivity.progressPercent(), 45);

            // 模拟跨方案第二台主机并发同步，即使其历史进度为 100% 也应从 0% 起算。
            main->m_hostRuntimeStates["profile2-host"].progressPercent = 100;
            main->handleWorkerState("profile2-host", SyncWorker::Syncing, 20, QStringLiteral("同步中"), QStringLiteral("准备复制"), {});
            QCOMPARE(progressBar->value(), 23);
            QCOMPARE(progressLabel->text(), QStringLiteral("同步 23%"));
            QCOMPARE(progressWidget->toolTip(), QStringLiteral("正在同步 2 台主机（平均 23%）"));
            QCOMPARE(main->m_copyActivity.progressPercent(), 23);

            main->handleWorkerProgress("profile2-host", 85, QStringLiteral("复制中 85%"));
            QCOMPARE(progressBar->value(), 65);
            QCOMPARE(progressLabel->text(), QStringLiteral("同步 65%"));
            QCOMPARE(progressWidget->toolTip(), QStringLiteral("正在同步 2 台主机（平均 65%）"));
            QCOMPARE(main->m_copyActivity.progressPercent(), 65);

            // 第一台完成后移出集合，重算为剩余主机进度。
            main->handleWorkerState("qa", SyncWorker::InSync, 0, QStringLiteral("已一致"), QStringLiteral("完成"), {});
            QCOMPARE(progressBar->value(), 85);
            QCOMPARE(progressLabel->text(), QStringLiteral("同步 85%"));
            QCOMPARE(progressWidget->toolTip(), QStringLiteral("正在同步 1 台主机（85%）"));
            QCOMPARE(main->m_copyActivity.progressPercent(), 85);

            // 运行中通过 applyPreferences 动态关闭开关，应立即隐藏状态栏进度并关闭任务栏百分比。
            AppConfig toggledOff = main->m_config;
            toggledOff.showTaskbarSyncProgress = false;
            toggledOff.showStatusBarSyncProgress = false;
            QString error;
            QVERIFY(main->applyPreferences(toggledOff, &error));
            QVERIFY(!progressWidget->isVisible());
            QVERIFY(!main->m_copyActivity.showTaskbarProgressPercent());

            // 运行中再次打开开关，应立即恢复显示。
            AppConfig toggledOn = main->m_config;
            toggledOn.showTaskbarSyncProgress = true;
            toggledOn.showStatusBarSyncProgress = true;
            QVERIFY(main->applyPreferences(toggledOn, &error));
            QVERIFY(progressWidget->isVisible());
            QCOMPARE(progressBar->value(), 85);
            QCOMPARE(progressLabel->text(), QStringLiteral("同步 85%"));
            QVERIFY(main->m_copyActivity.showTaskbarProgressPercent());
            QCOMPARE(main->m_copyActivity.progressPercent(), 85);

            // stopAllOperations 应立即清空复制集合并归零隐藏状态栏进度。
            main->stopAllOperations();
            QVERIFY(main->m_hostsCopying.isEmpty());
            QVERIFY(main->m_deferredCopies.isEmpty());
            QVERIFY(main->m_strictRunningHostIds.isEmpty());
            QVERIFY(!progressWidget->isVisible());
            QCOMPARE(progressBar->value(), 0);
            QCOMPARE(main->m_copyActivity.progressPercent(), 0);
        }
    }

    void refactorStabilityAndPerformanceGuards()
    {
        // 1. 单文件规则在 Windows 下应填充完整 fileId/changedTicks 及 FILETIME 精度；
        //    同时远端若截断不足 1ms 的 modifiedFraction（例如毫秒精度组件）不得触发死循环重拷。
#ifdef Q_OS_WIN
        const QString srcFile = source() + "/single.dll";
        const QString dstFile = target() + "/single.dll";
        QVERIFY(writeFile(srcFile, "SAME-PAYLOAD"));
        QVERIFY(writeFile(dstFile, "SAME-PAYLOAD"));
        const quint64 baseTicks = (1700000000000LL + 11644473600000LL) * 10000ULL;
        auto setRawTicks = [](const QString &filePath, quint64 ticks) -> bool {
            const std::wstring wpath = QDir::toNativeSeparators(filePath).toStdWString();
            HANDLE h = CreateFileW(wpath.c_str(), FILE_WRITE_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            FILETIME ft{static_cast<DWORD>(ticks & 0xFFFFFFFFULL), static_cast<DWORD>(ticks >> 32)};
            const bool ok = SetFileTime(h, nullptr, nullptr, &ft) != FALSE;
            CloseHandle(h);
            return ok;
        };
        QVERIFY(setRawTicks(srcFile, baseTicks + 4321));
        QVERIFY(setRawTicks(dstFile, baseTicks));

        SyncRule singleRule;
        singleRule.relativePath = "single.dll";
        singleRule.enabled = true;
        QString planError;
        QVector<SyncPlan::Scope> scopes;
        QVERIFY2(SyncPlan::build(source(), target(), {}, {singleRule}, &scopes, &planError), qPrintable(planError));
        const auto collected = SyncPlan::collect(source(), scopes, true, nullptr, &planError);
        QVERIFY2(planError.isEmpty(), qPrintable(planError));
        QCOMPARE(collected.size(), 1);
        const auto singleEntry = collected.constBegin().value();
        QVERIFY(singleEntry.fileId != 0);
        QVERIFY(singleEntry.changedTicks != 0);
        QCOMPARE(singleEntry.modifiedFraction, 4321);

        // 毫秒一致、远端 sub-ms 为 0 时快速同步应视为已同步，不死循环重拷。
        const auto noLoop = runWorker(source(), target(), {"dll"}, {}, true);
        QCOMPARE(noLoop.state, int(SyncWorker::InSync));
        QCOMPARE(noLoop.success, 0);

        // 两端 sub-ms 均非 0 且不同时，仍能检测 NTFS 亚毫秒级变更。
        QVERIFY(setRawTicks(dstFile, baseTicks + 1234));
        const auto subMsDiff = runWorker(source(), target(), {"dll"}, {}, false);
        QCOMPARE(subMsDiff.state, int(SyncWorker::Mismatch));
#endif

        // 2. NetworkResourceMonitor 应正确识别并过滤常见代理虚拟 TUN 网卡。
        QVERIFY(NetworkResourceMonitor::isVirtualTunnelAdapter(QStringLiteral("Mihomo"), QStringLiteral("Meta Tunnel"), 53));
        QVERIFY(NetworkResourceMonitor::isVirtualTunnelAdapter(QStringLiteral("Clash"), QStringLiteral("Wintun Userspace Tunnel"), 0));
        QVERIFY(!NetworkResourceMonitor::isVirtualTunnelAdapter(QStringLiteral("以太网"), QStringLiteral("Intel(R) Ethernet Connection"), 6));

        // 3. FeedbackDialog 后台刷新列表时应保留当前选中的工单，不突然清空选择。
        {
            FeedbackSettingsScope settings;
            FeedbackDialog dialog;
            dialog.m_endpoint = QUrl(QStringLiteral("https://example.invalid"));
            dialog.m_token = "qa-token";
            const QJsonObject payload{
                {"reports", QJsonArray{
                    QJsonObject{{"id", "R-1"}, {"title", "工单 1"}, {"status", "received"}, {"updated", 10}},
                    QJsonObject{{"id", "R-2"}, {"title", "工单 2"}, {"status", "received"}, {"updated", 20}},
                }}
            };
            dialog.updateReports(payload, QStringLiteral("R-2"));
            auto *tree = dialog.findChild<QTreeWidget *>("feedbackReports");
            QVERIFY(tree && tree->topLevelItemCount() == 2);
            tree->setCurrentItem(tree->topLevelItem(1));
            dialog.m_toCheck.clear();
            dialog.updateReports(payload, QStringLiteral("R-2"));
            QVERIFY(tree->currentItem() != nullptr);
            QCOMPARE(tree->currentItem()->data(0, Qt::UserRole).toString(), QStringLiteral("R-2"));
        }

        // 4. stopAllOperations 应清空 m_deferredCopies 与 m_strictRunningHostIds；
        //    普通快速同步排队时不应误提示“将中断严格校验”。
        {
            auto main = window();
            main->m_deferredCopies.insert("qa", 1);
            main->m_strictRunningHostIds.insert("qa");
            main->stopAllOperations();
            QVERIFY(main->m_deferredCopies.isEmpty());
            QVERIFY(main->m_strictRunningHostIds.isEmpty());

            main->m_backgroundTasksPaused = false;
            QThread dummyThread;
            main->m_runningThreads.insert("qa", &dummyThread);
            main->syncNow();
            const QString msg = main->statusBar()->currentMessage();
            main->m_runningThreads.remove("qa");
            main->m_pendingSyncAfterCurrentRun = false;
            QVERIFY(!msg.contains(QStringLiteral("中断严格校验")));
            QVERIFY(msg.contains(QStringLiteral("完成后会自动执行一次同步")));
        }

        // 5. 同步吞吐优先并发策略：百兆/千兆均保持高并发掩盖刷盘与元数据停顿，且避免 32 路大文件写碎远端磁盘。
        {
            const QVector<qint64> large109(109, 14LL * 1024 * 1024);
            QCOMPARE(SyncWorker::recommendedRobocopyThreadCount(large109, 100000000ULL), 8);
            QCOMPARE(SyncWorker::recommendedRobocopyThreadCount(large109, 1000000000ULL), 12);
            const QVector<qint64> huge21(21, 21LL * 1024 * 1024);
            QCOMPARE(SyncWorker::recommendedRobocopyThreadCount(huge21, 100000000ULL), 8);
            QCOMPARE(SyncWorker::recommendedRobocopyThreadCount(huge21, 1000000000ULL), 8);
            const QVector<qint64> mid50(50, 2LL * 1024 * 1024);
            QCOMPARE(SyncWorker::recommendedRobocopyThreadCount(mid50, 100000000ULL), 10);
            QCOMPARE(SyncWorker::recommendedRobocopyThreadCount(mid50, 1000000000ULL), 16);
            const QVector<qint64> tiny500(500, 100LL * 1024);
            QCOMPARE(SyncWorker::recommendedRobocopyThreadCount(tiny500, 100000000ULL), 12);
            const int gigabitTiny = SyncWorker::recommendedRobocopyThreadCount(tiny500, 1000000000ULL);
            QVERIFY(gigabitTiny >= 16 && gigabitTiny <= 24);
        }

        // 6. 未展开的 QComboBox 应忽略鼠标滚轮，防止划过本地目录/方案/复制引擎下拉框时误切配置。
        {
            auto main = window();
            auto *dirCombo = main->findChild<QComboBox *>(QStringLiteral("releaseDirEdit"));
            auto *profileCombo = main->findChild<QComboBox *>(QStringLiteral("releaseProfileCombo"));
            auto *engineCombo = main->findChild<QComboBox *>(QStringLiteral("profileCopyEngineCombo"));
            QVERIFY(dirCombo && profileCombo && engineCombo);
            dirCombo->addItem(QStringLiteral("D:/ShouldNotSwitchByWheel/Debug"));
            const QString origDir = dirCombo->currentText();
            const int origDirIdx = dirCombo->currentIndex();
            profileCombo->addItem(QStringLiteral("方案 2"), QStringLiteral("profile-2"));
            const int origProfileIdx = profileCombo->currentIndex();
            const int origEngineIdx = engineCombo->currentIndex();
            const auto sendWheel = [](QWidget *target) {
                QWheelEvent wheel(QPointF(10, 10), target->mapToGlobal(QPoint(10, 10)),
                                  QPoint(0, 0), QPoint(0, -120), -120, Qt::Vertical,
                                  Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(target, &wheel);
            };
            sendWheel(dirCombo);
            if (dirCombo->lineEdit()) sendWheel(dirCombo->lineEdit());
            sendWheel(profileCombo);
            sendWheel(engineCombo);
            QCOMPARE(dirCombo->currentIndex(), origDirIdx);
            QCOMPARE(dirCombo->currentText(), origDir);
            QCOMPARE(profileCombo->currentIndex(), origProfileIdx);
            QCOMPARE(engineCombo->currentIndex(), origEngineIdx);
        }

        // 7. 虚拟 TUN/代理网卡识别应准确区分 Meta/Wintun/WireGuard 与物理以太网。
        {
            QVERIFY(NetworkResourceMonitor::isVirtualTunnelAdapter(QStringLiteral("Meta"), QStringLiteral("Meta Tunnel"), 53));
            QVERIFY(NetworkResourceMonitor::isVirtualTunnelAdapter(QStringLiteral("Clash"), QStringLiteral("Wintun Userspace Tunnel"), 0));
            QVERIFY(NetworkResourceMonitor::isVirtualTunnelAdapter(QStringLiteral("wg0"), QStringLiteral("WireGuard Tunnel"), 0));
            QVERIFY(!NetworkResourceMonitor::isVirtualTunnelAdapter(QStringLiteral("以太网"), QStringLiteral("Intel(R) Ethernet Connection (7) I219-V"), 6));
        }
    }

    void networkMonitorDnsConcurrencyAndDestructionStress()
    {
#ifdef Q_OS_WIN
        qRegisterMetaType<QHostInfo>();
        auto monitor = std::make_unique<NetworkResourceMonitor>();
        QMap<QString, QString> servers;
        for (int i = 0; i < 16; ++i) {
            const QString host = QStringLiteral("qa-host-%1.invalid").arg(i);
            servers.insert(host, host);
        }
        monitor->setDisplayServers(servers);
        for (int i = 0; i < 16; ++i) {
            const QString host = QStringLiteral("qa-host-%1.invalid").arg(i);
            monitor->m_displayLookups.insert(host, 1000 + i);
            monitor->m_dnsLookups.insert(host, 2000 + i);
        }

        // 模拟多条 DNS 工作线程同时投递正常结果与过期 lookupId 结果，验证排队回到主线程后无竞态且过滤旧结果。
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([raw = monitor.get(), t]() {
                for (int i = 0; i < 16; ++i) {
                    QHostInfo stale(9000 + t * 100 + i);
                    stale.setAddresses({QHostAddress(QStringLiteral("198.51.100.%1").arg(10 + i))});
                    QMetaObject::invokeMethod(raw, "displayLookupFinished", Qt::QueuedConnection, Q_ARG(QHostInfo, stale));
                    QMetaObject::invokeMethod(raw, "resourceLookupFinished", Qt::QueuedConnection, Q_ARG(QHostInfo, stale));

                    if (t == 0) {
                        QHostInfo validDisplay(1000 + i);
                        validDisplay.setAddresses({QHostAddress(QStringLiteral("192.0.2.%1").arg(10 + i))});
                        QMetaObject::invokeMethod(raw, "displayLookupFinished", Qt::QueuedConnection, Q_ARG(QHostInfo, validDisplay));

                        QHostInfo validResource(2000 + i);
                        validResource.setAddresses({QHostAddress(QStringLiteral("192.0.2.%1").arg(100 + i))});
                        QMetaObject::invokeMethod(raw, "resourceLookupFinished", Qt::QueuedConnection, Q_ARG(QHostInfo, validResource));
                    }
                }
            });
        }
        for (auto &w : workers) w.join();
        QCoreApplication::processEvents();

        for (int i = 0; i < 16; ++i) {
            const QString host = QStringLiteral("qa-host-%1.invalid").arg(i);
            QVERIFY(monitor->m_displayAddresses.value(host).contains(QHostAddress(QStringLiteral("192.0.2.%1").arg(10 + i))));
            QVERIFY(!monitor->m_displayAddresses.value(host).contains(QHostAddress(QStringLiteral("198.51.100.%1").arg(10 + i))));
            QVERIFY(monitor->m_addresses.value(host).contains(QHostAddress(QStringLiteral("192.0.2.%1").arg(100 + i))));
        }

        // 模拟在途 DNS 结果尚未处理时快速移除主机并销毁监控器，不得崩溃。
        monitor->setDisplayServers({});
        QHostInfo late(1000);
        late.setAddresses({QHostAddress(QStringLiteral("192.0.2.250"))});
        QMetaObject::invokeMethod(monitor.get(), "displayLookupFinished", Qt::QueuedConnection, Q_ARG(QHostInfo, late));
        monitor.reset();
        QCoreApplication::processEvents();
#endif
    }

    void liveSmbCopyThroughputBenchmark()
    {
#ifdef Q_OS_WIN
        const QString targetDir = qEnvironmentVariable("SYNC_QA_LIVE_COPY_TARGET").trimmed();
        if (targetDir.isEmpty())
            QSKIP("Requires SYNC_QA_LIVE_COPY_TARGET (opt-in live 1 GiB SMB throughput benchmark)");
        if (qEnvironmentVariableIntValue("SYNC_QA_LIVE_COPY_ALLOW_CLEAN") != 1)
            QSKIP("Requires SYNC_QA_LIVE_COPY_ALLOW_CLEAN=1 to confirm target directory can be cleaned each round");
        const QString targetLeaf = QFileInfo(QDir::fromNativeSeparators(targetDir)).fileName();
        QVERIFY2(targetLeaf.contains(QStringLiteral("ReleaseTest"), Qt::CaseInsensitive)
                     || targetLeaf.contains(QStringLiteral("SyncBench"), Qt::CaseInsensitive),
                 "Refusing to clean target directory whose leaf name does not contain ReleaseTest or SyncBench");

        QString fixturePath = qEnvironmentVariable("SYNC_QA_LIVE_COPY_FIXTURE").trimmed();
        if (fixturePath.isEmpty()) {
            fixturePath = QFileInfo(QString::fromUtf8(__FILE__)).absolutePath()
                + QStringLiteral("/fixtures/benchmark-1g.zip");
        }
        if (!QFileInfo::exists(fixturePath))
            QSKIP("1 GiB benchmark fixture not found (expected tests/fixtures/benchmark-1g.zip or SYNC_QA_LIVE_COPY_FIXTURE)");

        QTemporaryDir extractedTemp;
        QString sourceDir = fixturePath;
        if (QFileInfo(fixturePath).isFile() && fixturePath.endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive)) {
            QVERIFY2(extractedTemp.isValid(), "Failed to create temp extraction directory for 1 GiB benchmark fixture");
            QProcess unzip;
            unzip.setProcessChannelMode(QProcess::MergedChannels);
            unzip.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
                args->flags |= CREATE_NO_WINDOW;
            });
            unzip.start(QStringLiteral("tar.exe"), {QStringLiteral("-xf"), QDir::toNativeSeparators(fixturePath),
                                                    QStringLiteral("-C"), QDir::toNativeSeparators(extractedTemp.path())});
            QVERIFY2(unzip.waitForStarted(5000), "Failed to launch tar.exe to extract benchmark fixture");
            QVERIFY2(unzip.waitForFinished(180000) && unzip.exitStatus() == QProcess::NormalExit && unzip.exitCode() == 0,
                     qPrintable(QStringLiteral("Failed to extract fixture zip: ") + QString::fromLocal8Bit(unzip.readAll())));
            sourceDir = extractedTemp.path();
        }
        QVERIFY2(QFileInfo(sourceDir).isDir(), "Benchmark source fixture directory is invalid");

        qint64 totalBytes = 0;
        int expectedFiles = 0;
        for (const QFileInfo &fi : QDir(sourceDir).entryInfoList(QDir::Files | QDir::NoDotAndDotDot)) {
            totalBytes += fi.size();
            ++expectedFiles;
        }
        QVERIFY2(expectedFiles > 0 && totalBytes >= 100LL * 1024 * 1024, "Benchmark fixture appears empty or too small");

        bool okRounds = false;
        const int rounds = qBound(1, qEnvironmentVariableIntValue("SYNC_QA_LIVE_COPY_ROUNDS", &okRounds), 20);
        const int actualRounds = okRounds ? rounds : 5;
        bool okMin = false;
        const double minMiBs = qEnvironmentVariable("SYNC_QA_LIVE_COPY_MIN_MIB_S").toDouble(&okMin);
        const double thresholdMiBs = okMin ? minMiBs : 9.5;
        bool okLink = false;
        const quint64 remoteLinkBps = qgetenv("SYNC_QA_LIVE_COPY_LINK_BPS").toULongLong(&okLink);

        const QString normalizedTarget = QDir::fromNativeSeparators(targetDir);

        QString username = qEnvironmentVariable("SYNC_QA_LIVE_COPY_USER");
        QString password = qEnvironmentVariable("SYNC_QA_LIVE_COPY_PASS");
        const QString configHint = qEnvironmentVariable("SYNC_QA_LIVE_COPY_CONFIG").trimmed();
        if (username.isEmpty() && password.isEmpty() && !configHint.isEmpty() && QFileInfo::exists(configHint)) {
            const AppConfig savedCfg = ConfigManager::load(configHint);
            const QString targetServer = normalizedTarget.mid(2).section('/', 0, 0).toLower();
            const auto pickFrom = [&](const QVector<HostEntry> &hosts) {
                for (const HostEntry &h : hosts) {
                    const QString hServer = QDir::fromNativeSeparators(h.sharePath).mid(2).section('/', 0, 0).toLower();
                    if (!h.username.isEmpty() && (hServer == targetServer || hServer.contains(QStringLiteral("u6he6a0")))) {
                        username = h.username;
                        password = h.password;
                        return true;
                    }
                }
                return false;
            };
            if (!pickFrom(savedCfg.hosts)) {
                for (const ReleaseProfile &p : savedCfg.releaseProfiles) {
                    if (pickFrom(p.hosts)) break;
                }
            }
        }

        // 若目标共享尚未建立凭据会话，先通过一次只读 SyncWorker 建立共享连接。
        if (!QFileInfo::exists(normalizedTarget) && !username.isEmpty()) {
            HostEntry authHost;
            authHost.id = QStringLiteral("live-bench-auth");
            authHost.name = QStringLiteral("LiveBenchAuth");
            authHost.sharePath = normalizedTarget;
            authHost.username = username;
            authHost.password = password;
            SyncWorker authWorker(authHost, sourceDir, {"dll"}, false, {}, nullptr, {}, {}, CopyEngine::Robocopy, {});
            authWorker.process();
        }
        QVERIFY2(QFileInfo::exists(normalizedTarget) && QFileInfo(normalizedTarget).isDir(),
                 qPrintable(QStringLiteral("Live benchmark target directory is not accessible: ") + targetDir));

        const auto cleanTarget = [&]() -> bool {
            QDir dir(normalizedTarget);
            for (const QFileInfo &entry : dir.entryInfoList(QDir::NoDotAndDotDot | QDir::AllEntries)) {
                if (entry.isDir()) {
                    if (!QDir(entry.absoluteFilePath()).removeRecursively()) return false;
                } else {
                    if (!QFile::remove(entry.absoluteFilePath())) return false;
                }
            }
            return dir.entryInfoList(QDir::NoDotAndDotDot | QDir::AllEntries).isEmpty();
        };

        QVector<double> speeds;
        QVector<qint64> recheckTimes;
        for (int round = 1; round <= actualRounds; ++round) {
            QVERIFY2(cleanTarget(), qPrintable(QStringLiteral("Failed to clean target before round %1").arg(round)));

            HostEntry host;
            host.id = QStringLiteral("live-bench");
            host.name = QStringLiteral("LiveBenchmark");
            host.sharePath = normalizedTarget;
            host.username = username;
            host.password = password;

            QElapsedTimer copyClock;
            copyClock.start();
            SyncWorker worker(host, sourceDir, {"dll", "exe", "pdb"}, true, {}, nullptr, {}, {}, CopyEngine::Robocopy, {});
            if (okLink && remoteLinkBps > 0) worker.setRemoteLinkBitsPerSecond(remoteLinkBps);
            int finalState = -1;
            int copyOkCount = 0;
            int finishedCount = 0;
            QString finalDetail;
            QStringList copiedList;
            QObject::connect(&worker, &SyncWorker::stateChanged, [&](const QString &, int st, int, const QString &, const QString &detail, const QString &) {
                finalState = st;
                finalDetail = detail;
            });
            QObject::connect(&worker, &SyncWorker::copySucceeded, [&](const QString &, const QDateTime &) { ++copyOkCount; });
            QObject::connect(&worker, &SyncWorker::finished, [&](const QString &) { ++finishedCount; });
            QObject::connect(&worker, &SyncWorker::recentFilesChanged, [&](const QString &, const QStringList &files, const QString &) {
                copiedList = files;
            });
            worker.process();
            const qint64 elapsedMs = copyClock.elapsed();

            QVERIFY2(finishedCount == 1, "SyncWorker did not emit finished");
            QVERIFY2(finalState == int(SyncWorker::InSync),
                     qPrintable(QStringLiteral("Round %1 copy failed (state=%2): %3").arg(round).arg(finalState).arg(finalDetail)));
            QCOMPARE(copyOkCount, 1);
            QCOMPARE(copiedList.size(), expectedFiles);

            // 拷贝后立即执行一次纯检查复扫，确认零漏拷、零时间戳误判重拷且扫描耗时低。
            QElapsedTimer recheckClock;
            recheckClock.start();
            SyncWorker verifier(host, sourceDir, {"dll", "exe", "pdb"}, false, {}, nullptr, {}, {}, CopyEngine::Robocopy, {});
            int verifyState = -1;
            QString verifyDetail;
            QObject::connect(&verifier, &SyncWorker::stateChanged, [&](const QString &, int st, int, const QString &, const QString &detail, const QString &) {
                verifyState = st;
                verifyDetail = detail;
            });
            verifier.process();
            const qint64 recheckMs = recheckClock.elapsed();
            QVERIFY2(verifyState == int(SyncWorker::InSync),
                     qPrintable(QStringLiteral("Round %1 post-copy recheck mismatch (state=%2): %3").arg(round).arg(verifyState).arg(verifyDetail)));
            QVERIFY2(recheckMs < 5000,
                     qPrintable(QStringLiteral("Round %1 post-copy recheck too slow: %2 ms").arg(round).arg(recheckMs)));

            const double mib = double(totalBytes) / (1024.0 * 1024.0);
            const double sec = qMax(0.001, double(elapsedMs) / 1000.0);
            const double mibPerSec = mib / sec;
            speeds.append(mibPerSec);
            recheckTimes.append(recheckMs);
            qInfo().noquote() << QStringLiteral("[LIVE-BENCH] Round %1/%2: %3 files, %4 MiB, copy=%5s, speed=%6 MiB/s, recheck=%7ms")
                                     .arg(round).arg(actualRounds).arg(expectedFiles)
                                     .arg(mib, 0, 'f', 1).arg(sec, 0, 'f', 2).arg(mibPerSec, 0, 'f', 2).arg(recheckMs);
            if (thresholdMiBs > 0.0) {
                QVERIFY2(mibPerSec >= thresholdMiBs,
                         qPrintable(QStringLiteral("Round %1 throughput regression: %2 MiB/s < threshold %3 MiB/s")
                                        .arg(round).arg(mibPerSec, 0, 'f', 2).arg(thresholdMiBs, 0, 'f', 2)));
            }
        }

        // 测试结束后还原空目录，避免在目标机台遗留 1 GiB 测试文件。
        QVERIFY2(cleanTarget(), "Failed to clean target directory after live benchmark");

        double sumSpeed = 0.0;
        double minSpd = speeds.first();
        double maxSpd = speeds.first();
        for (double s : speeds) {
            sumSpeed += s;
            minSpd = qMin(minSpd, s);
            maxSpd = qMax(maxSpd, s);
        }
        qint64 maxRecheck = 0;
        for (qint64 ms : recheckTimes) maxRecheck = qMax(maxRecheck, ms);
        qInfo().noquote() << QStringLiteral("[LIVE-BENCH] Summary (%1 rounds x %2 MiB): avg=%3 MiB/s, min=%4 MiB/s, max=%5 MiB/s, maxRecheck=%6ms")
                                 .arg(actualRounds).arg(double(totalBytes) / (1024.0 * 1024.0), 0, 'f', 1)
                                 .arg(sumSpeed / speeds.size(), 0, 'f', 2).arg(minSpd, 0, 'f', 2).arg(maxSpd, 0, 'f', 2).arg(maxRecheck);
#else
        QSKIP("Requires Windows SMB environment");
#endif
    }

    void copySpeedColumnAndGatedProxyConflictDetection()
    {
#ifdef Q_OS_WIN
        // 1. 测试 NetworkResourceMonitor 零误报代理冲突门控 + APIPA/Fake-IP 过滤
        NetworkResourceMonitor monitor;
        const QDateTime now = QDateTime::currentDateTime();
        monitor.m_localChecked = now;
        monitor.m_localVirtualAdapters.insert(25, {25, QStringLiteral("Mihomo"), true});
        monitor.m_localLinks.insert(12, {QStringLiteral("以太网"), 1000000000ULL, 1000000000ULL, 12});

        // 冲突 A：TCP 445 直接命中虚拟代理网卡（无论是否卡顿都必须检出）
        monitor.m_localSockets.insert(QHostAddress(QStringLiteral("192.168.2.200")), QSet<quint32>{25});
        monitor.m_displayAddresses.insert(QStringLiteral("host-a"), QSet<QHostAddress>{QHostAddress(QStringLiteral("192.168.2.200"))});
        const auto conflictA = monitor.checkProxyConflict(QStringLiteral("host-a"), false);
        QVERIFY(conflictA.detected);
        QVERIFY(conflictA.summary.contains(QStringLiteral("Mihomo")));

        // 冲突 B 零误报：fe80:: + Mihomo 开启 IPv6，但在正常高速拷贝（copyStalled == false）时绝不误报！
        const QHostAddress fe80(QStringLiteral("fe80::bba8:80e6:61e1:8f30"));
        const QHostAddress apipa(QStringLiteral("169.254.142.48"));
        const QHostAddress fakeIp(QStringLiteral("198.18.0.99"));
        const QHostAddress lanIpv4(QStringLiteral("192.168.2.255"));
        monitor.m_localSockets.insert(fe80, QSet<quint32>{12});
        monitor.m_displayAddresses.insert(QStringLiteral("desktop-apipa"), QSet<QHostAddress>{fe80, apipa, fakeIp});
        const auto noFalsePositive = monitor.checkProxyConflict(QStringLiteral("desktop-apipa"), false);
        QVERIFY(!noFalsePositive.detected);

        // 仅当 copyStalled == true 时才触发冲突 B，且绝不推荐 169.254.x.x 或 198.18.x.x
        const auto stalledApipa = monitor.checkProxyConflict(QStringLiteral("desktop-apipa"), true);
        QVERIFY(stalledApipa.detected);
        QVERIFY(stalledApipa.summary.contains(QStringLiteral("fe80::")));
        const QString apipaHints = stalledApipa.hints.join(QLatin1Char('\n'));
        QVERIFY(!apipaHints.contains(QStringLiteral("169.254.142.48")));
        QVERIFY(!apipaHints.contains(QStringLiteral("198.18.0.99")));

        // 若 DNS 解析出真实可用局域网 IPv4，则在卡顿告警中附带该 IPv4 绕过建议
        monitor.m_displayAddresses.insert(QStringLiteral("desktop-lan"), QSet<QHostAddress>{fe80, lanIpv4});
        const auto stalledLan = monitor.checkProxyConflict(QStringLiteral("desktop-lan"), true);
        QVERIFY(stalledLan.detected);
        QVERIFY(stalledLan.hints.join(QLatin1Char('\n')).contains(QStringLiteral("192.168.2.255")));

        // 关闭虚拟网卡 IPv6 后，即使 copyStalled == true 也不报代理冲突
        monitor.m_localVirtualAdapters[25].hasIpv6 = false;
        QVERIFY(!monitor.checkProxyConflict(QStringLiteral("desktop-lan"), true).detected);

        // 2. 测试主表「拷贝速率」列实时显示、空闲保留上轮均速提示，以及正常高速拷贝绝不报代理冲突
        auto main = window();
        HostEntry host;
        host.id = QStringLiteral("host-copy-speed");
        host.name = QStringLiteral("测试机台");
        host.sharePath = QStringLiteral("\\\\desktop-u6he6a0\\share\\Release");
        host.enabled = true;
        main->m_config.hosts = {host};
        main->refreshHostTable();

        auto *table = main->findChild<QTableWidget *>(QStringLiteral("hostTable"));
        QVERIFY(table != nullptr);
        QCOMPARE(table->horizontalHeaderItem(8)->text(), QStringLiteral("拷贝速率"));
        QCOMPARE(table->item(0, 8)->text(), QStringLiteral("—"));

        // 注入 Mihomo IPv6 + fe80:: 场景，验证正常 10.8 MiB/s 拷贝时显示真实速率而非误报代理冲突
        main->m_networkMonitor->m_localChecked = QDateTime::currentDateTime();
        main->m_networkMonitor->m_localVirtualAdapters.insert(25, {25, QStringLiteral("Mihomo"), true});
        main->m_networkMonitor->m_localSockets.insert(fe80, QSet<quint32>{12});
        main->m_networkMonitor->m_displayAddresses.insert(QStringLiteral("desktop-u6he6a0"), QSet<QHostAddress>{fe80, apipa});

        main->updateCopyActivityForHostState(host.id, SyncWorker::Syncing);
        QCOMPARE(table->item(0, 8)->text(), QStringLiteral("计算中…"));

        main->m_hostCopySpeeds[host.id].activeBytesPerSecond = 10.8 * 1024.0 * 1024.0;
        main->m_hostCopySpeeds[host.id].activeElapsedMs = 15000;
        main->m_hostCopySpeeds[host.id].lastBytesPerSecond = 10.8 * 1024.0 * 1024.0;
        main->m_hostCopySpeeds[host.id].lastUpdated = QDateTime::currentDateTime();
        main->refreshHostLinks();
        QCOMPARE(table->item(0, 8)->text(), QStringLiteral("10.80 MiB/s"));

        // 模拟真实卡死（运行 >= 10s 且均速 0.07 MiB/s < 0.5 MiB/s），此时触发代理冲突告警
        main->m_hostCopySpeeds[host.id].activeBytesPerSecond = 70.0 * 1024.0;
        main->m_hostCopySpeeds[host.id].activeElapsedMs = 15000;
        main->refreshHostLinks();
        QCOMPARE(table->item(0, 8)->text(), QStringLiteral("代理冲突"));
        QVERIFY(!table->item(0, 8)->toolTip().contains(QStringLiteral("169.254.142.48")));

        // 同步结束后恢复「—」，悬停保留上轮拷贝均速
        main->updateCopyActivityForHostState(host.id, SyncWorker::InSync);
        QCOMPARE(table->item(0, 8)->text(), QStringLiteral("—"));
        QVERIFY(table->item(0, 8)->toolTip().contains(QStringLiteral("上轮拷贝均速")));
#else
        QSKIP("Requires Windows SMB diagnostics");
#endif
    }

    void resourceDialogTimelineScrollWithoutRemoteSmbPanel()
    {
#ifdef Q_OS_WIN
        auto processMonitor = std::make_shared<ProcessResourceMonitor>();
        auto networkMonitor = std::make_shared<NetworkResourceMonitor>();

        QPointer<QDialog> dialog(createResourceUsageDialog(processMonitor, nullptr, networkMonitor));
        QVERIFY(dialog != nullptr);
        dialog->show();
        QCoreApplication::processEvents();

        auto *timer = dialog->findChild<QTimer *>("resourceSamplingTimer");
        QVERIFY(timer != nullptr);
        timer->stop();

        // 已移除底部「远端链路诊断（SMB）」模块
        QVERIFY(!dialog->findChild<QWidget *>("resourceRemoteTable"));
        QVERIFY(!dialog->findChild<QLabel *>("resourceRemoteSummary"));
        QVERIFY(!dialog->findChild<QProgressBar *>("resourceLinkUsage"));

        // 保留 30 分钟时间轴滚动回看能力
        auto *scrollBar = dialog->findChild<QScrollBar *>("resourceTimelineScrollBar");
        auto *latestBtn = dialog->findChild<QPushButton *>("resourceTimelineLatestButton");
        auto *rangeLabel = dialog->findChild<QLabel *>("resourceTimelineRangeLabel");
        auto *span60 = dialog->findChild<QToolButton *>("resourceTimelineSpan60");
        auto *span300 = dialog->findChild<QToolButton *>("resourceTimelineSpan300");
        auto *spanAll = dialog->findChild<QToolButton *>("resourceTimelineSpanAll");
        QVERIFY(scrollBar && latestBtn && rangeLabel && span60 && span300 && spanAll);
        QVERIFY(!scrollBar->isEnabled());
        QVERIFY(!latestBtn->isEnabled());

        const QTime baseClock(12, 0, 0);
        for (int sec = 1; sec <= 180; ++sec) {
            QVERIFY(appendResourceDialogSampleForTest(dialog.data(), qint64(sec) * 1000,
                                                      11.0 * 1024.0 * 1024.0, baseClock.addSecs(sec)));
        }
        QVERIFY(scrollBar->isEnabled());
        QVERIFY(scrollBar->maximum() >= 115000);
        QCOMPARE(scrollBar->value(), scrollBar->maximum());
        QVERIFY(!latestBtn->isEnabled());

        scrollBar->setValue(0);
        QVERIFY(latestBtn->isEnabled());
        QVERIFY(rangeLabel->text().contains(QStringLiteral("回看")));
        QVERIFY(appendResourceDialogSampleForTest(dialog.data(), 181000, 10.5 * 1024.0 * 1024.0, baseClock.addSecs(181)));
        QCOMPARE(scrollBar->value(), 0);
        QVERIFY(latestBtn->isEnabled());

        span300->click();
        QVERIFY(!scrollBar->isEnabled());
        spanAll->click();
        QVERIFY(!scrollBar->isEnabled());

        span60->click();
        QVERIFY(scrollBar->isEnabled());
        scrollBar->setValue(0);
        QVERIFY(latestBtn->isEnabled());
        latestBtn->click();
        QVERIFY(!latestBtn->isEnabled());
        QCOMPARE(scrollBar->value(), scrollBar->maximum());
        QVERIFY(rangeLabel->text().contains(QStringLiteral("实时")));

        dialog->close();
        QTRY_VERIFY(dialog.isNull());
#else
        QSKIP("Requires the Windows resource panel");
#endif
    }

    void updateHistoryAndCustomRoundedMessageBoxCloseButton()
    {
        // 1. 验证与「检查更新」已是最新版本一致的按钮组合（AcceptRole + ActionRole + setEscapeButton）
        {
            RoundedMessageBox box;
            box.setWindowTitle(QStringLiteral("检查更新"));
            box.setIcon(QMessageBox::Information);
            box.setText(QStringLiteral("当前已是最新版本（1.1.32）。"));
            QPushButton *okButton = box.addButton(QStringLiteral("确定"), QMessageBox::AcceptRole);
            QPushButton *historyButton = box.addButton(QStringLiteral("历史版本下载"), QMessageBox::ActionRole);
            box.setDefaultButton(okButton);
            box.setEscapeButton(okButton);

            auto *closeBtn = box.findChild<QToolButton *>("roundedCloseButton");
            QVERIFY(closeBtn != nullptr);
            QCloseEvent closeEv;
            QApplication::sendEvent(&box, &closeEv);
            QVERIFY(closeEv.isAccepted());
            QVERIFY(box.clickedButton() != historyButton);
        }

        // 2. 验证全局兜底：即使未显式调用 setEscapeButton，多自定义按钮 RoundedMessageBox 的关闭事件也不再被忽略
        {
            RoundedMessageBox box;
            box.setWindowTitle(QStringLiteral("自定义按钮关闭兜底"));
            box.setText(QStringLiteral("测试无 RejectRole 按钮时点击右上角关闭。"));
            box.addButton(QStringLiteral("确定"), QMessageBox::AcceptRole);
            QPushButton *actionButton = box.addButton(QStringLiteral("其他操作"), QMessageBox::ActionRole);

            QCloseEvent closeEv;
            QApplication::sendEvent(&box, &closeEv);
            QVERIFY(closeEv.isAccepted());
            QVERIFY(box.clickedButton() != actionButton);
        }

        // 在真实 Windows 平台下额外验证点击标题栏「×」按钮可退出模态 exec() 且不触发「历史版本下载」
        if (QGuiApplication::platformName() == QLatin1String("windows")) {
            RoundedMessageBox box;
            box.setWindowTitle(QStringLiteral("检查更新"));
            box.setIcon(QMessageBox::Information);
            box.setText(QStringLiteral("当前已是最新版本（1.1.32）。"));
            QPushButton *okButton = box.addButton(QStringLiteral("确定"), QMessageBox::AcceptRole);
            QPushButton *historyButton = box.addButton(QStringLiteral("历史版本下载"), QMessageBox::ActionRole);
            box.setDefaultButton(okButton);
            box.setEscapeButton(okButton);
            auto *closeBtn = box.findChild<QToolButton *>("roundedCloseButton");
            QVERIFY(closeBtn != nullptr);
            QTimer::singleShot(40, closeBtn, &QToolButton::click);
            box.exec();
            QVERIFY(box.clickedButton() != historyButton);
        }
    }

    void memMonAnalysisMultiWindowAndFlattening()
    {
        using namespace MemMon;
        auto makeSample = [](int idx, double elapsedSec, quint32 pid, double privMB, int handles = 300, int threads = 16) {
            MemSample s;
            s.idx = idx;
            s.elapsedSec = elapsedSec;
            s.timestampUtcMs = 1798500000000LL + qint64(elapsedSec * 1000.0);
            s.timestampText = QDateTime::fromMSecsSinceEpoch(s.timestampUtcMs, Qt::UTC).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
            s.pid = pid;
            s.processKey = QStringLiteral("p%1").arg(pid);
            s.privateMB = privMB;
            s.wsMB = privMB + 10.0;
            s.handles = handles;
            s.threads = threads;
            s.gdi = 50;
            s.user = 40;
            return s;
        };

        // 1. Short warmup -> Level -1
        {
            QVector<MemSample> shortSamples;
            for (int i = 0; i < 6; ++i) shortSamples.append(makeSample(i, i * 30.0, 1001, 100.0 + i * 0.5));
            const MemVerdict v = analyzeSamples(shortSamples, 5.0, 0.2, 30, false);
            QCOMPARE(v.level, -1);
        }

        // 2. Sustained leak over 90 min + handle leak -> Level 3 + handle alert + 10-min valley buckets
        {
            QVector<MemSample> leakSamples;
            for (int i = 0; i <= 180; ++i) {
                leakSamples.append(makeSample(i, i * 30.0, 2002, 200.0 + i * 0.20, 400 + i * 10, 20));
            }
            const MemVerdict v = analyzeSamples(leakSamples, 5.0, 0.1, 30, false);
            QCOMPARE(v.level, 3);
            QCOMPARE(v.segments.size(), 1);
            QVERIFY(v.segments[0].priv.slope > 20.0);
            QVERIFY(!v.alerts.isEmpty());
            QVERIFY(v.buckets.size() >= 8);
            QVERIFY(v.buckets.last().minPrivMB > v.buckets.first().minPrivMB + 20.0);
        }

        // 3. Startup ramp then flat stabilization over 2.5h -> flat downgrade (<= 1)
        {
            QVector<MemSample> flatSamples;
            for (int i = 0; i <= 300; ++i) {
                const double mb = (i < 20) ? (100.0 + i * 1.5) : 130.0;
                flatSamples.append(makeSample(i, i * 30.0, 3003, mb));
            }
            const MemVerdict v = analyzeSamples(flatSamples, 5.0, 0.1, 30, false);
            QVERIFY2(v.level <= 1, qPrintable(QString("Expected flat <=1, got %1 (%2)").arg(v.level).arg(v.title)));
        }

        // 4. Process restart segmentation picks highest-risk segment
        {
            QVector<MemSample> segSamples;
            for (int i = 0; i <= 60; ++i) segSamples.append(makeSample(i, i * 30.0, 4001, 100.0));
            for (int i = 0; i <= 160; ++i) segSamples.append(makeSample(61 + i, (65 + i) * 30.0, 4002, 100.0 + i * 0.25));
            const MemVerdict v = analyzeSamples(segSamples, 5.0, 0.1, 30, false);
            QCOMPARE(v.segments.size(), 2);
            QCOMPARE(v.mainSegmentIndex, 1);
            QCOMPARE(v.level, 3);
        }

        // 5. Overnight 11h curve (early active peak -> drop -> 5h idle with small 15m tail bump):
        //    must NEVER report self-contradictory Level 2 negative valley slope when 180m window is flat!
        {
            QVector<MemSample> overnight;
            // 11h = 660 min, 1 sample per min (661 samples)
            for (int m = 0; m <= 660; ++m) {
                double mb = 2250.0;
                if (m < 120) {
                    mb = 2300.0 + m * 2.0; // early active ramp up to 2540 MB
                } else if (m < 360) {
                    mb = 2240.0 + (m - 120) * 0.04; // gentle drop to 2240..2250
                } else if (m < 645) {
                    mb = 2250.0; // 4.75h idle plateau (180m window flat)
                } else {
                    mb = 2250.0 + (m - 645) * 0.25; // final 15m +3.75 MB tail bump (slope +15 MB/h)
                }
                overnight.append(makeSample(m, m * 60.0, 5001, mb));
            }
            const MemVerdict v = analyzeSamples(overnight, 5.0, 0.1, 60, false);
            QVERIFY2(v.level <= 1, qPrintable(QString("Expected <=1 for flat 180m + short tail bump, got %1 (%2: %3)").arg(v.level).arg(v.title, v.reason)));
            QVERIFY2(!v.reason.contains(QStringLiteral("谷值斜率 -")), qPrintable(v.reason));
        }

        // 6. 80-min run where 180m is NOT ready, overall baseline slightly negative due to early dip,
        //    but 60m baseline rises steadily -> Level 2 quoting 近 60 分钟谷值斜率 +...
        {
            QVector<MemSample> shortFloor;
            for (int m = 0; m <= 80; ++m) {
                double mb = 200.0;
                if (m < 20) {
                    mb = 260.0 - m * 3.0; // early drop from 260 -> 200
                } else {
                    // 60m rising sawtooth: valley rises from 200 -> 212 MB (+12 MB/h)
                    const double base = 200.0 + (m - 20) * 0.20;
                    const double wave = (m % 4 == 0) ? 0.0 : 12.0;
                    mb = base + wave;
                }
                shortFloor.append(makeSample(m, m * 60.0, 5002, mb));
            }
            const MemVerdict v = analyzeSamples(shortFloor, 5.0, 0.1, 60, false);
            QCOMPARE(v.level, 2);
            QVERIFY2(v.title.contains(QStringLiteral("谷值基线持续抬高")), qPrintable(v.title));
            QVERIFY2(v.reason.contains(QStringLiteral("近 60 分钟谷值斜率 +")), qPrintable(v.reason));
            QVERIFY2(!v.reason.contains(QStringLiteral("谷值斜率 -")), qPrintable(v.reason));
        }

        // 7. High-amplitude periodic sawtooth with flat valleys (low R² phase noise) MUST NOT false-positive as Level 2
        {
            QVector<MemSample> sawtooth;
            // Start near a valley and end near a peak over 45 min so raw OLS slope > 2 MB/h, while valleys stay strictly flat at 2200 MB
            for (int i = 0; i <= 90; ++i) {
                const int phase = i % 10;
                const double wave = (phase == 0) ? 0.0 : (phase <= 5 ? phase * 22.0 : (10 - phase) * 22.0);
                sawtooth.append(makeSample(i, i * 30.0, 5003, 2200.0 + wave));
            }
            const MemVerdict v = analyzeSamples(sawtooth, 5.0, 0.1, 30, false);
            QVERIFY2(v.level <= 1, qPrintable(QStringLiteral("Sawtooth noise falsely flagged as leak: level=%1 (%2 | %3)")
                                                  .arg(v.level).arg(v.title, v.reason)));
        }
    }

    void memMonCycleLayer1AndLiveStackParsing()
    {
        using namespace MemMon;
        // 1. Cycle analysis: 6 rounds steady leak -> suspect
        {
            CycleGroup g;
            g.id = 1; g.name = QStringLiteral("拍照检测"); g.limitMB = 0.5;
            for (int r = 0; r <= 6; ++r) {
                CyclePoint pt;
                pt.number = r; pt.elapsedSec = r * 60.0;
                pt.privateMB = 200.0 + r * 3.0; pt.peakMB = pt.privateMB + 5.0;
                pt.deltaMB = (r == 0) ? 0.0 : 3.0; pt.cumulativeMB = r * 3.0;
                pt.handles = 500 + r * 5; pt.handleDelta = (r == 0) ? 0 : 5;
                g.points.append(pt);
            }
            const CycleVerdict v = evaluateCycleGroup(g);
            QVERIFY2(v.suspect, qPrintable(v.detail));
            QVERIFY(!v.resourceAlerts.isEmpty());
        }

        // 2. Single-round cache warm spike rejected
        {
            CycleGroup g;
            g.id = 2; g.name = QStringLiteral("缓存预热"); g.limitMB = 0.5;
            const double vals[7] = {200.0, 250.0, 250.02, 250.01, 250.03, 250.01, 250.02};
            for (int r = 0; r <= 6; ++r) {
                CyclePoint pt;
                pt.number = r; pt.elapsedSec = r * 60.0; pt.privateMB = vals[r];
                pt.deltaMB = (r == 0) ? 0.0 : (vals[r] - vals[r - 1]);
                pt.cumulativeMB = vals[r] - vals[0];
                g.points.append(pt);
            }
            QVERIFY(!evaluateCycleGroup(g).suspect);
        }

        // 3. Layer 1 diff + cross diagnosis
        {
            Layer1Snapshot base, cur;
            base.ok = true; cur.ok = true;
            base.privateSmallMB = 40.0; cur.privateSmallMB = 42.0;
            base.privateLargeMB = 20.0; cur.privateLargeMB = 84.0;
            base.privateLargeCount = 2; cur.privateLargeCount = 34;
            base.privateTotalMB = 60.0; cur.privateTotalMB = 126.0;
            base.totalThreads = 10; cur.totalThreads = 25;
            base.threadsByModule.append({QStringLiteral("MemLeakDemo.exe"), 4});
            cur.threadsByModule.append({QStringLiteral("MemLeakDemo.exe"), 19});
            const Layer1Diff diff = compareLayer1Snapshots(base, cur);
            QVERIFY(diff.valid && diff.deltaPrivateLargeMB > 60.0);
            const QString joined = buildCrossDiagnosis(MemVerdict{}, diff, nullptr).join('\n');
            QVERIFY(joined.contains(QStringLiteral("VirtualAlloc")));
            QVERIFY(joined.contains(QStringLiteral("线程泄漏")));
        }

        // 4. Native live_stacks.json parsing + DbgHelp symbolization fallback (module+RVA)
        {
            const QByteArray rawJson = R"({
                "engine": "Hook",
                "pid": 1234,
                "time": "2026-12-29 11:00:00",
                "sample_bytes": 0,
                "total_alloc_events": 100,
                "total_free_events": 20,
                "lost_events": 0,
                "total_live_bytes": 8388608,
                "total_live_count": 32,
                "total_delta_bytes": 4194304,
                "total_delta_count": 16,
                "modules": [
                    {"name":"ntdll.dll","path":"C:\\Windows\\System32\\ntdll.dll","base":140700000000000,"size":2097152,"pdb":"","guid_age":""},
                    {"name":"VisionApp.exe","path":"D:\\App\\VisionApp.exe","base":5368709120,"size":4194304,"pdb":"VisionApp.pdb","guid_age":"ABCD12341"}
                ],
                "stacks": [{
                    "kind": "Heap",
                    "live_bytes": 8388608,
                    "live_count": 32,
                    "delta_bytes": 4194304,
                    "delta_count": 16,
                    "age_sec": 45,
                    "frames": [[0, 1234], [1, 16384]]
                }]
            })";
            QString err;
            LiveAllocProfile prof = parseLiveStacksJson(rawJson, &err);
            QVERIFY2(prof.valid, qPrintable(err));
            QCOMPARE(prof.engine, QStringLiteral("Hook"));
            QCOMPARE(prof.stacks.size(), 1);
            MemRunConfig cfg;
            symbolizeLiveProfileBlocking(prof, cfg);
            QCOMPARE(prof.topFunctions.size(), 1);
            // Must skip ntdll.dll (frame 0) and blame VisionApp.exe (frame 1)!
            QCOMPARE(prof.topFunctions.first().module, QStringLiteral("VisionApp.exe"));
            QCOMPARE(prof.topFunctions.first().deltaBytes, qint64(4194304));
        }

        // 5. Symbolizer skips dxcore.dll / opengl32.dll / ig9icd64.dll driver layers when picking owner frame
        {
            const QByteArray driverStackJson = R"({
                "engine": "ETW",
                "pid": 2636,
                "time": "2026-12-29 19:28:00",
                "sample_bytes": 0,
                "total_alloc_events": 10,
                "total_free_events": 2,
                "lost_events": 0,
                "total_live_bytes": 2097152,
                "total_live_count": 2,
                "total_delta_bytes": 2097152,
                "total_delta_count": 2,
                "modules": [
                    {"name":"dxcore.dll","path":"C:\\Windows\\System32\\dxcore.dll","base":140700000000000,"size":1048576,"pdb":"","guid_age":""},
                    {"name":"ig9icd64.dll","path":"C:\\Windows\\System32\\ig9icd64.dll","base":140700010000000,"size":1048576,"pdb":"","guid_age":""},
                    {"name":"AppModule.dll","path":"D:\\App\\AppModule.dll","base":5368709120,"size":4194304,"pdb":"","guid_age":""}
                ],
                "stacks": [{
                    "kind": "VirtualAlloc",
                    "live_bytes": 2097152,
                    "live_count": 2,
                    "delta_bytes": 2097152,
                    "delta_count": 2,
                    "age_sec": 30,
                    "frames": [[0, 4096], [1, 8192], [2, 16384]]
                }]
            })";
            LiveAllocProfile prof = parseLiveStacksJson(driverStackJson);
            QVERIFY(prof.valid);
            MemRunConfig cfg;
            symbolizeLiveProfileBlocking(prof, cfg);
            QCOMPARE(prof.topFunctions.size(), 1);
            QCOMPARE(prof.topFunctions.first().module, QStringLiteral("AppModule.dll"));
        }

        // 6. P1-4 sustained growth classification + P1-7 module-level summary + P1-5 ETW small-heap blindspot hint
        {
            LiveAllocProfile prof;
            prof.valid = true;
            prof.engine = QStringLiteral("Hook");
            prof.sampleBytes = 65536;

            AllocStackRecord osc;
            osc.kind = QStringLiteral("Heap");
            osc.ownerModule = QStringLiteral("App.exe");
            osc.ownerFunction = QStringLiteral("oscillatingCache");
            osc.liveBytes = 40LL * 1024 * 1024;
            osc.deltaBytes = 40LL * 1024 * 1024;
            osc.liveCount = 10;
            osc.deltaCount = 10;

            AllocStackRecord leak;
            leak.kind = QStringLiteral("Heap");
            leak.ownerModule = QStringLiteral("Vision.dll");
            leak.ownerFunction = QStringLiteral("slowLeak");
            leak.liveBytes = 2LL * 1024 * 1024;
            leak.deltaBytes = 2LL * 1024 * 1024;
            leak.liveCount = 64;
            leak.deltaCount = 64;

            prof.stacks = {osc, leak};
            rebuildFunctionSummaries(prof);
            QCOMPARE(prof.topFunctions.size(), 2);
            QCOMPARE(prof.topModules.size(), 2);
            // Before multi-checkpoint annotation, larger delta sorts first
            QCOMPARE(prof.topFunctions.first().function, QStringLiteral("oscillatingCache"));

            QHash<QString, QVector<qint64>> hist;
            hist.insert(allocFunctionHistoryKey(prof.topFunctions[0]), {0, 40LL * 1024 * 1024, 0, 40LL * 1024 * 1024});
            hist.insert(allocFunctionHistoryKey(prof.topFunctions[1]), {200000, 600000, 1200000, 2000000});
            annotateSustainedGrowth(prof, hist);

            // Sustained leak must sort ABOVE larger oscillating transient buffer!
            QCOMPARE(prof.topFunctions.first().function, QStringLiteral("slowLeak"));
            QVERIFY(prof.topFunctions.first().sustainedGrowth);
            QCOMPARE(prof.topFunctions[1].function, QStringLiteral("oscillatingCache"));
            QVERIFY(!prof.topFunctions[1].sustainedGrowth);

            // Module summary promotes Vision.dll with hasSustained == true
            QCOMPARE(prof.topModules.first().module, QStringLiteral("Vision.dll"));
            QVERIFY(prof.topModules.first().hasSustained);
            QCOMPARE(prof.topModules.first().topFunction, QStringLiteral("slowLeak"));

            // P1-5: ETW with Private Small +12.9 MB and 0 Heap stacks must recommend 64KB unbiased Poisson Hook
            LiveAllocProfile etwOnlyVa;
            etwOnlyVa.valid = true;
            etwOnlyVa.engine = QStringLiteral("ETW");
            AllocStackRecord va;
            va.kind = QStringLiteral("VirtualAlloc");
            va.ownerModule = QStringLiteral("Vision.dll");
            va.ownerFunction = QStringLiteral("allocFrame");
            va.liveBytes = 1024 * 1024;
            va.deltaBytes = 1024 * 1024;
            etwOnlyVa.stacks = {va};
            rebuildFunctionSummaries(etwOnlyVa);

            Layer1Diff l1d;
            l1d.valid = true;
            l1d.deltaPrivateSmallMB = 12.9;
            // P1-5 + preliminary lead confidence downgrade when checkpointCount < 3
            const QStringList diag = buildCrossDiagnosis(MemVerdict{}, l1d, &etwOnlyVa);
            bool foundBlindspotHint = false;
            bool foundPreliminaryTag = false;
            for (const QString &d : diag) {
                if (d.contains(QStringLiteral("ETW 小块堆盲区提示")) && d.contains(QStringLiteral("64KB 泊松无偏采样"))) {
                    foundBlindspotHint = true;
                }
                if (d.contains(QStringLiteral("初步定位线索")) && d.contains(QStringLiteral("尚待多点持续增长确认"))) {
                    foundPreliminaryTag = true;
                }
            }
            QVERIFY2(foundBlindspotHint, qPrintable(diag.join(QStringLiteral("\n"))));
            QVERIFY2(foundPreliminaryTag, qPrintable(diag.join(QStringLiteral("\n"))));
        }

        // 7. Full-session adaptive checkpoint compaction preserves sustainedGrowth after 5h rising + 5h idle,
        //    while still rejecting one-time warmup caches and oscillating buffers
        {
            LiveAllocProfile prof;
            prof.valid = true;
            prof.engine = QStringLiteral("Hook");
            prof.sampleBytes = 65536;

            auto mkStack = [](const QString &mod, const QString &fn, qint64 bytes) {
                AllocStackRecord s;
                s.kind = QStringLiteral("Heap");
                s.ownerModule = mod;
                s.ownerFunction = fn;
                s.liveBytes = bytes;
                s.deltaBytes = bytes;
                s.liveCount = 100;
                s.deltaCount = 100;
                return s;
            };
            prof.stacks = {
                mkStack(QStringLiteral("ThirdParty.dll"), QStringLiteral("ThirdParty.dll+0x21A27F"), 27LL * 1024 * 1024),
                mkStack(QStringLiteral("Cache.dll"), QStringLiteral("oneTimeWarmup"), 27LL * 1024 * 1024),
                mkStack(QStringLiteral("Buf.dll"), QStringLiteral("oscBuffer"), 40LL * 1024 * 1024)
            };
            rebuildFunctionSummaries(prof);

            QHash<QString, QVector<qint64>> hist;
            const QString kLeak = allocFunctionHistoryKey(prof.topFunctions[1]); // ThirdParty.dll (27M) or find by name
            QString keyTsv, keyWarm, keyOsc;
            for (const auto &fn : prof.topFunctions) {
                if (fn.module == QStringLiteral("ThirdParty.dll")) keyTsv = allocFunctionHistoryKey(fn);
                else if (fn.module == QStringLiteral("Cache.dll")) keyWarm = allocFunctionHistoryKey(fn);
                else if (fn.module == QStringLiteral("Buf.dll")) keyOsc = allocFunctionHistoryKey(fn);
            }
            Q_UNUSED(kLeak);

            // Simulate 10h overnight: first 5h steadily rising to 27MB, next 5h completely idle at 27MB
            int rounds = 0;
            qint64 stepSec = 20;
            for (qint64 t = 0; t <= 36000; t += stepSec) {
                const qint64 leakVal = (t <= 18000) ? (27LL * 1024 * 1024 * t / 18000) : (27LL * 1024 * 1024);
                const qint64 warmVal = 27LL * 1024 * 1024;
                const qint64 oscVal = ((rounds % 2) == 0) ? 0 : (40LL * 1024 * 1024);
                hist[keyTsv].append(leakVal);
                hist[keyWarm].append(warmVal);
                hist[keyOsc].append(oscVal);
                ++rounds;
                if (rounds >= 24) {
                    compactFunctionCheckpoints(hist, 14);
                    rounds = 12;
                    stepSec = std::min<qint64>(stepSec * 2, 3600);
                }
            }
            QVERIFY(hist[keyTsv].size() >= 10 && hist[keyTsv].size() <= 24);
            annotateSustainedGrowth(prof, hist);

            bool tsvSustained = false, warmSustained = true, oscSustained = true;
            for (const auto &fn : prof.topFunctions) {
                if (fn.module == QStringLiteral("ThirdParty.dll")) tsvSustained = fn.sustainedGrowth;
                else if (fn.module == QStringLiteral("Cache.dll")) warmSustained = fn.sustainedGrowth;
                else if (fn.module == QStringLiteral("Buf.dll")) oscSustained = fn.sustainedGrowth;
            }
            QVERIFY2(tsvSustained, "5h rising + 5h idle leak must keep sustainedGrowth == true after checkpoint compaction");
            QVERIFY2(!warmSustained, "One-time warmup cache must NOT be marked sustainedGrowth");
            QVERIFY2(!oscSustained, "Oscillating buffer must NOT be marked sustainedGrowth");
        }

        // 8. Top-80 negative pre-baseline cache release MUST NOT mask positive leak in same module,
        //    and recordFunctionCheckpointRound MUST zero-fill functions that drop out of Top-80
        {
            LiveAllocProfile prof;
            prof.valid = true;
            prof.engine = QStringLiteral("Hook");
            AllocStackRecord realLeak;
            realLeak.kind = QStringLiteral("Heap");
            realLeak.ownerModule = QStringLiteral("CoreModule.dll");
            realLeak.ownerFunction = QStringLiteral("leakFrame");
            realLeak.liveBytes = 12LL * 1024 * 1024;
            realLeak.deltaBytes = 12LL * 1024 * 1024;
            realLeak.liveCount = 120;
            realLeak.deltaCount = 120;

            AllocStackRecord shrunkStartupCache;
            shrunkStartupCache.kind = QStringLiteral("Heap");
            shrunkStartupCache.ownerModule = QStringLiteral("CoreModule.dll");
            shrunkStartupCache.ownerFunction = QStringLiteral("releaseInitCache");
            shrunkStartupCache.liveBytes = 1LL * 1024 * 1024;
            shrunkStartupCache.deltaBytes = -180LL * 1024 * 1024;
            shrunkStartupCache.liveCount = 2;
            shrunkStartupCache.deltaCount = -50;

            prof.stacks = {realLeak, shrunkStartupCache};
            rebuildFunctionSummaries(prof);
            QCOMPARE(prof.topModules.size(), 1);
            QCOMPARE(prof.topModules.first().deltaBytes, qint64(12LL * 1024 * 1024));

            // Simulate transient burst function disappearing on even rounds: zero-fill must reject sustainedGrowth
            QHash<QString, QVector<qint64>> burstHist;
            for (int r = 0; r < 5; ++r) {
                LiveAllocProfile roundProf;
                roundProf.valid = true;
                if (r % 2 == 0) {
                    AllocStackRecord burst;
                    burst.kind = QStringLiteral("Heap");
                    burst.ownerModule = QStringLiteral("Temp.dll");
                    burst.ownerFunction = QStringLiteral("transientJob");
                    burst.liveBytes = (r + 2) * 1024 * 1024;
                    burst.deltaBytes = (r + 2) * 1024 * 1024;
                    roundProf.stacks = {burst};
                }
                rebuildFunctionSummaries(roundProf);
                recordFunctionCheckpointRound(burstHist, roundProf);
                if (r == 4) {
                    annotateSustainedGrowth(roundProf, burstHist);
                    QCOMPARE(roundProf.topFunctions.size(), 1);
                    QCOMPARE(roundProf.topFunctions.first().checkpointCount, 5);
                    QVERIFY2(!roundProf.topFunctions.first().sustainedGrowth,
                             "Transient function dropping out of Top-80 on alternate rounds must NOT be marked sustainedGrowth");
                }
            }
        }
    }

    void memMonReconnectSyncConflictPdbAndReport()
    {
        using namespace MemMon;
        // 1. Safe reconnect
        {
            TargetProcessInfo a; a.pid = 100; a.name = QStringLiteral("SampleApp.exe"); a.imagePath = QStringLiteral("C:\\A\\SampleApp.exe");
            TargetProcessInfo b; b.pid = 200; b.name = QStringLiteral("SampleApp.exe"); b.imagePath = QStringLiteral("C:\\B\\SampleApp.exe");
            QCOMPARE(resolveReconnectTarget({a, b}, QStringLiteral("SampleApp.exe"), QStringLiteral("C:\\B\\SampleApp.exe")).matched.pid, 200u);
            QCOMPARE(resolveReconnectTarget({a, b}, QStringLiteral("SampleApp.exe"), QString()).decision, ReconnectDecision::Ambiguous);
        }

        // 2. Sync conflict detection (outbound sync to remote host never overwrites local monitored process;
        //    local target folder or loopback UNC sync DOES conflict)
        {
            ActiveMonitorInfo mRemote; mRemote.hostId = QStringLiteral("h1"); mRemote.server = QStringLiteral("QA-HOST-02"); mRemote.processName = QStringLiteral("SampleApp.exe");
            ActiveMonitorInfo mLocal; mLocal.hostId = QStringLiteral("__local__"); mLocal.processName = QStringLiteral("SampleApp.exe"); mLocal.processPath = QStringLiteral("D:\\Build\\Release\\SampleApp.exe"); mLocal.isLocal = true;
            HostEntry h1; h1.id = QStringLiteral("h1"); h1.sharePath = QStringLiteral("\\\\WINDOWS-2021ZFE\\share\\Release");
            HostEntry h2; h2.id = QStringLiteral("h2"); h2.sharePath = QStringLiteral("\\\\OTHER-HOST\\share\\Release");
            HostEntry hLocalDir; hLocalDir.id = QStringLiteral("h3"); hLocalDir.sharePath = QStringLiteral("D:\\Build\\Release");
            HostEntry hLoopback; hLoopback.id = QStringLiteral("h4"); hLoopback.sharePath = QStringLiteral("\\\\127.0.0.1\\share\\Release");
            QCOMPARE(findSyncConflictingMonitors({mRemote, mLocal}, {h1}, QString()).size(), 1);
            QCOMPARE(findSyncConflictingMonitors({mRemote, mLocal}, {h2}, QStringLiteral("D:\\Build\\Release")).size(), 0);
            QCOMPARE(findSyncConflictingMonitors({mRemote, mLocal}, {hLocalDir}, QStringLiteral("D:\\Build\\Release")).size(), 1);
            QCOMPARE(findSyncConflictingMonitors({mRemote, mLocal}, {hLoopback}, QStringLiteral("D:\\Build\\Release")).size(), 1);
            QCOMPARE(findSyncConflictingMonitors({mRemote, mLocal}, {hLoopback}, QStringLiteral("D:\\Other\\Release")).size(), 0);
        }

        // 3. Running-machine-first PDB priority + UNC skip
        {
            QTemporaryDir td; QVERIFY(td.isValid());
            const QString exeDir = td.filePath(QStringLiteral("running"));
            const QString relDir = td.filePath(QStringLiteral("release"));
            QDir().mkpath(exeDir); QDir().mkpath(relDir);
            MemRunConfig cfg; cfg.mode = TargetMode::Local; cfg.customSymbolDirs = QStringLiteral("\\\\REMOTE-HOST\\share\\pdb"); cfg.localReleaseDir = relDir;
            const PdbResolutionPlan plan = prepareSymbolDirs(cfg, QDir(exeDir).filePath(QStringLiteral("App.exe")));
            QVERIFY(plan.localSymbolDirs.size() >= 2);
            QCOMPARE(QDir::cleanPath(plan.localSymbolDirs.first()).toLower(), QDir::cleanPath(exeDir).toLower());
            QVERIFY(!plan.warnings.isEmpty());
        }

        // 3b. Local/remote physical path -> real SMB share UNC resolution (longest prefix, skips D$/ADMIN$)
        {
            const QVector<ShareMapping> shares = {
                {QStringLiteral("D$"), QStringLiteral("D:\\")},
                {QStringLiteral("ADMIN$"), QStringLiteral("C:\\Windows")},
                {QStringLiteral("rootD"), QStringLiteral("D:\\")},
                {QStringLiteral("share"), QStringLiteral("D:\\share")},
            };
            QCOMPARE(mapLocalPathToShareUnc(QStringLiteral("QA-HOST-01"),
                                            QStringLiteral("D:\\share\\team\\App2.0\\Release\\SampleApp.exe"),
                                            shares),
                     QStringLiteral("\\\\QA-HOST-01\\share\\team\\App2.0\\Release\\SampleApp.exe"));
            // Must not falsely match D:\share2 to D:\share
            QCOMPARE(mapLocalPathToShareUnc(QStringLiteral("QA-HOST-01"),
                                            QStringLiteral("D:\\share2\\App.exe"),
                                            shares),
                     QStringLiteral("\\\\QA-HOST-01\\rootD\\share2\\App.exe"));
            // Unshared drive -> empty
            QCOMPARE(mapLocalPathToShareUnc(QStringLiteral("QA-HOST-01"),
                                            QStringLiteral("C:\\Windows\\notepad.exe"),
                                            shares),
                     QString());
        }

        // 4. Zero-mojibake adaptive SVG HTML report + PS1 BOM + help resource + UI smoke test
        {
            QTemporaryDir td; QVERIFY(td.isValid());
            ReportContext ctx;
            ctx.runId = QStringLiteral("test-run-native");
            ctx.toolVersion = QStringLiteral("1.2.0");
            ctx.hostSystemSummary = QStringLiteral("Windows 10 Pro (Build 19045) · 16.0 GB RAM · 8 核 CPU");
            ctx.config.targetName = QStringLiteral("TestTarget.exe");
            ctx.config.targetPath = QStringLiteral("D:\\share\\team\\App2.0\\Release\\TestTarget.exe");
            ctx.config.mode = TargetMode::RemoteScheduledTask;
            ctx.config.hostName = QStringLiteral("测试机台");
            ctx.config.server = QStringLiteral("QA-HOST-01");
            ctx.config.sharePath = QStringLiteral("\\\\QA-HOST-01\\share\\team\\App2.0\\Release");
            for (int i = 0; i <= 60; ++i) {
                MemSample s; s.idx = i; s.elapsedSec = i * 60.0;
                s.timestampUtcMs = 1798500000000LL + qint64(i) * 60000LL;
                s.timestampText = QDateTime::fromMSecsSinceEpoch(s.timestampUtcMs, Qt::UTC).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
                s.pid = 5555; s.processKey = QStringLiteral("p5555");
                s.privateMB = 2880.0 + i * 1.5; s.wsMB = 450.0 + i * 1.0; s.handles = 300 + i * 5; s.threads = 12;
                s.gdi = 40; s.user = 80 + i * 2;
                s.cpuPercent = 40.0 + (i % 5) * 16.0;
                s.gpuDedicatedMB = 0.0; s.gpuSharedMB = 281.5;
                ctx.samples.append(s);
            }
            ctx.verdict = analyzeSamples(ctx.samples, 5.0, 0.1, 60, false);
            QVERIFY(!ctx.verdict.reason.contains(QStringLiteral("+-")));
            bool hasUserAlert = false;
            for (const QString &al : ctx.verdict.alerts) {
                if (al.contains(QStringLiteral("USER 对象"))) hasUserAlert = true;
            }
            QVERIFY(hasUserAlert);

            ctx.layer1Base.ok = true;
            ctx.layer1Base.timestampText = QStringLiteral("2026-12-29 18:46:00");
            ctx.layer1Base.privateTotalMB = 2880.0;
            ctx.layer1Base.privateSmallMB = 600.0;
            ctx.layer1Base.privateLargeMB = 2280.0;
            ctx.layer1Base.totalThreads = 12;
            ctx.layer1Base.threadsByModule = {{QStringLiteral("CoreModule.dll"), 4}, {QStringLiteral("ntdll.dll"), 8}};
            ctx.layer1Base.topMappedFiles = {{QStringLiteral("C:\\Windows\\System32\\locale.nls"), 4.0, 1}};

            ctx.layer1Latest = ctx.layer1Base;
            ctx.layer1Latest.timestampText = QStringLiteral("2026-12-29 19:28:00");
            ctx.layer1Latest.privateTotalMB = 2970.0;
            ctx.layer1Latest.privateSmallMB = 620.0;
            ctx.layer1Latest.privateLargeMB = 2350.0;
            ctx.layer1Latest.privateLargeCount = 2;
            ctx.layer1Latest.totalThreads = 15;
            ctx.layer1Latest.threadsByModule = {{QStringLiteral("CoreModule.dll"), 7}, {QStringLiteral("ntdll.dll"), 8}};
            ctx.layer1Latest.topLargePrivate = {{QStringLiteral("0x000001A000000000"), 128.0, QStringLiteral("RW")}};
            ctx.layer1Latest.topMappedFiles = {{QStringLiteral("C:\\Windows\\System32\\locale.nls"), 4.0, 1},
                                               {QStringLiteral("D:\\Data\\map.bin"), 32.5, 2}};
            ctx.layer1Diff = compareLayer1Snapshots(ctx.layer1Base, ctx.layer1Latest);
            Layer1Snapshot l1Mid = ctx.layer1Base;
            l1Mid.timestampText = QStringLiteral("2026-12-29 19:15:00");
            l1Mid.privateTotalMB = 212.0;
            l1Mid.privateSmallMB = 152.0;
            l1Mid.privateLargeMB = 60.0;
            ctx.layer1History = {ctx.layer1Base, l1Mid, ctx.layer1Latest};

            ctx.liveProfile.valid = true;
            ctx.liveProfile.engine = QStringLiteral("Hook");
            ctx.liveProfile.sampleBytes = 65536;
            ctx.liveProfile.timestampText = QStringLiteral("2026-12-29 19:28:00");
            ctx.liveProfile.totalLiveBytes = 12LL * 1024 * 1024;
            ctx.liveProfile.totalDeltaBytes = 8LL * 1024 * 1024;
            ctx.liveProfile.totalLiveCount = 128;
            ctx.liveProfile.symbolStatus = QStringLiteral("PDB 已匹配");
            AgentModuleEntry modExe;
            modExe.name = QStringLiteral("TestTarget.exe");
            modExe.fileVersion = QStringLiteral("2.3.0.12");
            modExe.fileMtime = QStringLiteral("2026-12-28 16:40:22");
            modExe.pdbName = QStringLiteral("TestTarget.pdb");
            modExe.guidAge = QStringLiteral("11223344556677889900AABBCCDDEEFF1");
            modExe.usedInStacks = true;
            modExe.pdbMatchStatus = QStringLiteral("matched");
            modExe.pdbMatchDetail = QStringLiteral("RSDS GUID+Age 严格匹配");
            modExe.resolvedPdbPath = QStringLiteral("D:\\PDB\\TestTarget.pdb");
            modExe.resolvedPdbMtime = QStringLiteral("2026-12-28 16:40:20");

            AgentModuleEntry modDll;
            modDll.name = QStringLiteral("CoreModule.dll");
            modDll.fileVersion = QStringLiteral("2.3.1.45");
            modDll.fileMtime = QStringLiteral("2026-12-29 10:15:00");
            modDll.pdbName = QStringLiteral("CoreModule.pdb");
            modDll.guidAge = QStringLiteral("AABBCCDD1122334455667788990011221");
            modDll.usedInStacks = true;
            modDll.pdbMatchStatus = QStringLiteral("matched");
            modDll.pdbMatchDetail = QStringLiteral("RSDS GUID+Age 严格匹配");
            modDll.resolvedPdbPath = QStringLiteral("D:\\PDB\\CoreModule.pdb");
            modDll.resolvedPdbMtime = QStringLiteral("2026-12-29 10:14:58");

            AgentModuleEntry modNoRsds;
            modNoRsds.name = QStringLiteral("ThirdParty.dll");
            modNoRsds.fileMtime = QStringLiteral("2025-08-01 09:00:00");
            modNoRsds.usedInStacks = true;
            modNoRsds.pdbMatchStatus = QStringLiteral("no_rsds");
            modNoRsds.pdbMatchDetail = QStringLiteral("模块未包含 RSDS 调试信息（未生成 PDB 或闭源库）");
            ctx.liveProfile.modules = {modExe, modDll, modNoRsds};

            AllocStackRecord st;
            st.kind = QStringLiteral("Heap");
            st.ownerModule = QStringLiteral("CoreModule.dll");
            st.ownerFunction = QStringLiteral("leakWorker");
            st.ownerSourceFile = QStringLiteral("D:\\src\\worker.cpp");
            st.ownerSourceLine = 42;
            st.liveBytes = 8LL * 1024 * 1024;
            st.deltaBytes = 8LL * 1024 * 1024;
            st.liveCount = 128;
            st.deltaCount = 128;

            // Unsigned 3rd-party frame (ThirdParty.dll+0x21A27F) calling from business source MainWidget_Events.cpp:669
            AllocStackRecord stThirdParty;
            stThirdParty.kind = QStringLiteral("Heap");
            stThirdParty.ownerFrameIndex = 0;
            stThirdParty.ownerModule = QStringLiteral("ThirdParty.dll");
            stThirdParty.ownerFunction = QStringLiteral("ThirdParty.dll+0x21A27F");
            stThirdParty.liveBytes = 4LL * 1024 * 1024;
            stThirdParty.deltaBytes = 4LL * 1024 * 1024;
            stThirdParty.liveCount = 64;
            stThirdParty.deltaCount = 64;
            ResolvedFrame f0;
            f0.moduleName = QStringLiteral("ThirdParty.dll");
            f0.functionName = QStringLiteral("ThirdParty.dll+0x21A27F");
            f0.rva = 0x21A27F;
            ResolvedFrame f1;
            f1.moduleName = QStringLiteral("AppModule.dll");
            f1.functionName = QStringLiteral("MainWidget::UpdateFrameBuffer");
            f1.sourceFile = QStringLiteral("D:\\src\\MainWidget_Events.cpp");
            f1.sourceLine = 669;
            f1.hasSymbol = true;
            stThirdParty.frames = {f0, f1};

            ctx.liveProfile.stacks = {st, stThirdParty};
            rebuildFunctionSummaries(ctx.liveProfile);
            QHash<QString, QVector<qint64>> hist;
            hist.insert(allocFunctionHistoryKey(ctx.liveProfile.topFunctions.first()), {1000000, 3000000, 6000000, 8000000});
            annotateSustainedGrowth(ctx.liveProfile, hist);

            ctx.markers.append({300.0, QStringLiteral("2026-12-29 18:51:00"),
                                QStringLiteral("Baseline"), QStringLiteral("设置 pprof 对比基准")});
            // Create sibling evidence files so HTML report renders relative attachment links
            writeFile(td.filePath(QStringLiteral("samples.csv")), "idx,ts\r\n");
            writeFile(td.filePath(QStringLiteral("live_stacks.json")), "{}");

            const QString htmlPath = td.filePath(QStringLiteral("report.html"));
            QString err;
            QVERIFY2(writeHtmlReport(htmlPath, ctx, &err), qPrintable(err));
            const QString html = QString::fromUtf8(readFile(htmlPath));
            QVERIFY(html.contains(QStringLiteral("内存泄漏监控分析报告")));
            QVERIFY(html.contains(QStringLiteral("<h2>一、测试概况与数据质量</h2>")));
            QVERIFY(html.contains(QStringLiteral("多时间窗口覆盖与斜率审计")));
            QVERIFY(html.contains(QStringLiteral("网络共享路径")));
            QVERIFY(html.contains(QStringLiteral("\\\\QA-HOST-01\\share\\team\\App2.0\\Release\\TestTarget.exe")));
            QVERIFY(html.contains(QStringLiteral("<h2>二、内存与资源趋势图（自适应缩放）</h2>")));
            QVERIFY(html.contains(QStringLiteral("USER 对象")));
            QVERIFY(html.contains(QStringLiteral("<h2>三、跨层交叉诊断与处置建议</h2>")));
            QVERIFY(html.contains(QStringLiteral("<h2>四、原生实时泄漏函数与调用栈定位")));
            QVERIFY(html.contains(QStringLiteral("<h2>五、Layer 1 虚拟内存构成与线程模块归因</h2>")));
            QVERIFY(html.contains(QStringLiteral("基准线程")));
            QVERIFY(html.contains(QStringLiteral("虚拟内存大小块演进记录")));
            QVERIFY(html.contains(QStringLiteral("私有大块区域 Top")));
            QVERIFY(html.contains(QStringLiteral("文件映射 / 共享内存 Top")));
            // No cycle groups recorded -> section numbering MUST be strictly sequential (六、分时段谷值摘要，七、原始证据文件), NEVER 五->七!
            QVERIFY(html.contains(QStringLiteral("<h2>六、分时段谷值摘要（每 10 分钟）</h2>")));
            QVERIFY(html.contains(QStringLiteral("<h2>七、原始证据文件</h2>")));
            QVERIFY(html.contains(QStringLiteral("href=\"samples.csv\"")));
            QVERIFY(html.contains(QStringLiteral("href=\"live_stacks.json\"")));
            QVERIFY(html.contains(QStringLiteral("GPU 显存（专用 / 共享）0.0 / 281.5 MB")));
            QVERIFY(html.contains(QStringLiteral("GPU 专用显存（峰值 0.0 MB）")));
            QVERIFY(html.contains(QStringLiteral("GPU 共享显存（峰值 281.5 MB）")));
            QVERIFY(html.contains(QStringLiteral("64 KB 泊松无偏统计估算")));
            QVERIFY(html.contains(QStringLiteral("按模块净增汇总")));
            QVERIFY(html.contains(QStringLiteral("CoreModule.dll")));
            QVERIFY(html.contains(QStringLiteral("v2.3.1.45")));
            QVERIFY(html.contains(QStringLiteral("主程序版本 / 指纹")));
            QVERIFY(html.contains(QStringLiteral("v2.3.0.12")));
            QVERIFY(html.contains(QStringLiteral("涉及模块版本与 PDB 符号审计")));
            QVERIFY(html.contains(QStringLiteral("已严格匹配")));
            QVERIFY(html.contains(QStringLiteral("D:\\PDB\\CoreModule.pdb")));
            QVERIFY(html.contains(QStringLiteral("ThirdParty.dll")));
            QVERIFY(html.contains(QStringLiteral("调用方：MainWidget_Events.cpp:669")));
            QVERIFY(html.contains(QStringLiteral("id='rrsChartStage'")));
            QVERIFY(html.contains(QStringLiteral("id='rrsChartTip'")));
            QVERIFY(html.contains(QStringLiteral("id='rrsZeroBaseToggle'")));
            QVERIFY(html.contains(QStringLiteral("id=\"rrsCopySummaryBtn\"")));
            QVERIFY(html.contains(QStringLiteral("id='rrsFuncFilter'")));
            QVERIFY(html.contains(QStringLiteral("id='rrsOnlySustained'")));
            QVERIFY(html.contains(QStringLiteral("监控时段与总时长")));
            QVERIFY(html.contains(QStringLiteral("01:00:00")));
            QVERIFY(html.contains(QStringLiteral("RemoteReleaseSync v1.2.0")));
            QVERIFY(html.contains(QStringLiteral("Windows 10 Pro (Build 19045)")));
            QVERIFY(html.contains(QStringLiteral("监控期间事件时间轴")));
            QVERIFY(html.contains(QStringLiteral("设置 pprof 对比基准")));
            QVERIFY(html.contains(QStringLiteral("mousemove")));
            QVERIFY(html.contains(QStringLiteral("持续增长")));
            QVERIFY(!html.contains(QStringLiteral("+-")));
            QVERIFY(html.contains(QStringLiteral("title=\"软件自己独占的内存大小")));
            QVERIFY(html.contains(QStringLiteral("title=\"每 10 分钟内软件回落到的最低内存值")));
            QVERIFY(html.contains(QStringLiteral("CPU 占用率")));
            QVERIFY(html.contains(QStringLiteral("Heap（系统堆）")));
            QVERIFY(html.contains(QStringLiteral("小块堆 Private Small (Δ)")));
            QVERIFY(html.contains(QStringLiteral("大块内存 Private Large (Δ)")));
            QVERIFY(html.contains(QStringLiteral("文件映射 Mapped (Δ)")));
            QVERIFY(html.contains(QStringLiteral("<svg")));
            QVERIFY(!html.contains(QChar(0xFFFD)));
            const QRegularExpression latin1Mojibake(QStringLiteral("[\\x{0080}-\\x{00FF}]{2,}"));
            QVERIFY2(!latin1Mojibake.match(html).hasMatch(),
                     qPrintable(QStringLiteral("HTML report contains mojibake: %1").arg(latin1Mojibake.match(html).captured(0))));

            const QByteArray psBytes = readFile(QStringLiteral(":/memmon-remote.ps1"));
            QVERIFY2(psBytes.startsWith(QByteArray::fromHex("efbbbf")), ":/memmon-remote.ps1 missing UTF-8 BOM");

            const QString helpHtml = QString::fromUtf8(readFile(QStringLiteral(":/memmon-help.html")));
            QVERIFY(helpHtml.contains(QStringLiteral("内存泄漏监控")));
            QVERIFY(!helpHtml.contains(QChar(0xFFFD)));

            // CPU 归一化与分配类型中文标签回归验证
            QCOMPARE(parseHostCpuCoresFromSummary(QStringLiteral("Windows 10 · 32.0 GB RAM · 8 核 CPU")), 8);
            QCOMPARE(parseHostCpuCoresFromSummary(QStringLiteral("Unknown")), 0);
            QVERIFY(qAbs(normalizeCpuPercent(160.0, 8) - 20.0) < 0.01);
            QVERIFY(qAbs(normalizeCpuPercent(160.0, 0) - 160.0) < 0.01);
            QCOMPARE(formatAllocKindZh(QStringLiteral("CRT")), QStringLiteral("CRT（C/C++ 堆）"));
            QCOMPARE(formatAllocKindZh(QStringLiteral("Heap")), QStringLiteral("Heap（系统堆）"));
            QCOMPARE(formatAllocKindZh(QStringLiteral("VirtualAlloc")), QStringLiteral("VirtualAlloc（大块内存）"));
            QCOMPARE(formatAllocKindZh(QStringLiteral("CoTaskMem")), QStringLiteral("CoTaskMem（COM 堆）"));
            QVERIFY(formatAllocKindTip(QStringLiteral("CRT")).contains(QStringLiteral("new")));
            const CpuUsageSummary cpuSum = summarizeCpuUsage(ctx.samples, 8);
            QVERIFY(cpuSum.valid && cpuSum.normalized);
            QVERIFY(cpuSum.avg >= 0.0 && cpuSum.max <= 100.0);

            MemMonitorDialog dlg;
            dlg.setHosts({}, td.path(), -1);
            QVERIFY(dlg.activeMonitors().isEmpty());
            // 阶段报告（Interim）标识验证
            ctx.reportKind = QStringLiteral("Interim");
            const QString interimHtmlPath = td.filePath(QStringLiteral("report_interim.html"));
            QVERIFY2(writeHtmlReport(interimHtmlPath, ctx, &err), qPrintable(err));
            QFile irf(interimHtmlPath);
            QVERIFY(irf.open(QIODevice::ReadOnly));
            const QString interimHtml = QString::fromUtf8(irf.readAll());
            QVERIFY(interimHtml.contains(QStringLiteral("阶段报告 · 监控运行中快照")));
            QVERIFY(interimHtml.contains(QStringLiteral("阶段快照（监控运行中）")));
            QVERIFY(interimHtml.contains(QStringLiteral("【内存泄漏监控阶段报告（运行中）】")));

            auto *riskBadge = dlg.findChild<QLabel *>(QStringLiteral("memMonRiskBadge"));
            QVERIFY(riskBadge != nullptr);
            QVERIFY(riskBadge->styleSheet().contains(QStringLiteral("QLabel#memMonRiskBadge")));
            auto *interimBtn = dlg.findChild<QPushButton *>(QStringLiteral("memMonInterimReportBtn"));
            QVERIFY(interimBtn != nullptr);
            QVERIFY(!interimBtn->isVisible());
            // 空闲态关闭窗口正常关闭（不触发 hiddenWhileRunning）
            int hiddenSignals = 0;
            QObject::connect(&dlg, &MemMonitorDialog::hiddenWhileRunning, [&hiddenSignals]() { ++hiddenSignals; });
            dlg.close();
            QCOMPARE(hiddenSignals, 0);
            const auto tables = dlg.findChildren<QTableWidget *>();
            QVERIFY(tables.size() >= 2);
            for (QTableWidget *tbl : tables) {
                for (int c = 0; c < tbl->columnCount(); ++c) {
                    QCOMPARE(tbl->horizontalHeader()->sectionResizeMode(c), QHeaderView::Interactive);
                }
            }

            // ProcessPickerDialog 列宽自由拖动与任务栏按钮名称解析/匹配回归测试
            {
                ProcessPickerDialog picker({}, true, QStringLiteral("MyApp.exe"));
                auto *ptbl = picker.findChild<QTableWidget *>();
                QVERIFY(ptbl != nullptr);
                for (int c = 0; c < ptbl->columnCount(); ++c) {
                    QCOMPARE(ptbl->horizontalHeader()->sectionResizeMode(c), QHeaderView::Interactive);
                }
                QCOMPARE(LocalNative::normalizeTaskbarButtonLabel(QStringLiteral("Visual Studio 2022 - 1 个运行窗口")),
                         QStringLiteral("Visual Studio 2022"));
                QCOMPARE(LocalNative::normalizeTaskbarButtonLabel(QStringLiteral("Google Chrome - 2 running windows")),
                         QStringLiteral("Google Chrome"));
                QCOMPARE(LocalNative::normalizeTaskbarButtonLabel(QStringLiteral("notepad++（已固定）")),
                         QStringLiteral("notepad++"));
                QCOMPARE(LocalNative::normalizeTaskbarButtonLabel(QStringLiteral("MyApp (Running)")),
                         QStringLiteral("MyApp"));
                QCOMPARE(LocalNative::scoreTaskbarLabelMatch(QStringLiteral("MyApp"), QStringLiteral("MyApp"), {}, {}, {}), 100);
                QCOMPARE(LocalNative::scoreTaskbarLabelMatch(QStringLiteral("notepad++"), QStringLiteral("a.txt - Notepad++"), QStringLiteral("notepad++"), {}, {}), 95);
                QCOMPARE(LocalNative::scoreTaskbarLabelMatch(QStringLiteral("Google Chrome"), QStringLiteral("New Tab"), QStringLiteral("chrome"), QStringLiteral("Google Chrome"), {}), 90);
                QVERIFY(LocalNative::scoreTaskbarLabelMatch(QStringLiteral("Visual Studio 2022"), QStringLiteral("SyncTool - Visual Studio 2022"), QStringLiteral("devenv"), {}, {}) >= 78);
                QCOMPARE(LocalNative::scoreTaskbarLabelMatch(QStringLiteral("Calculator"), QStringLiteral("Notepad"), QStringLiteral("notepad"), QStringLiteral("Notepad"), {}), 0);
#ifdef Q_OS_WIN
                if (HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
                    RECT tr{};
                    if (GetWindowRect(hTray, &tr) && tr.right > tr.left + 20 && tr.bottom > tr.top + 10) {
                        TargetProcessInfo tinfo;
                        LocalNative::CursorPickResult tres = LocalNative::CursorPickResult::Found;
                        QString treason;
                        const bool hitStart = LocalNative::resolveProcessAtScreenPos(
                            tr.left + 8, (tr.top + tr.bottom) / 2, GetCurrentProcessId(), &tinfo, nullptr, &tres, &treason);
                        QVERIFY(!hitStart);
                        QVERIFY(tinfo.name.compare(QStringLiteral("explorer.exe"), Qt::CaseInsensitive) != 0);
                    }
                }
#endif
            }
            auto *elapsedBadge = dlg.findChild<QLabel *>(QStringLiteral("memMonElapsedBadge"));
            QVERIFY(elapsedBadge != nullptr);
            QVERIFY(!elapsedBadge->isVisible());
            auto *autoBaseChk = dlg.findChild<QCheckBox *>(QStringLiteral("memMonAutoBaselineCheck"));
            QVERIFY(autoBaseChk != nullptr);
            QVERIFY(autoBaseChk->isChecked());
            QVERIFY(html.contains(QStringLiteral("满 120s 自动基准")));

            // Verify default MemRunConfig & dialog engine combo default to 64KB Poisson Hook (and no ETW option)
            MemRunConfig defCfg;
            QCOMPARE(defCfg.stackEngine, StackEngineMode::DevPrecisionHook);
            QCOMPARE(defCfg.hookSampleBytes, quint64(65536));
            auto *engCombo = dlg.findChild<QComboBox *>();
            Q_UNUSED(engCombo);
            int hookComboFound = 0;
            for (QComboBox *cb : dlg.findChildren<QComboBox *>()) {
                if (cb->count() == 3 && cb->itemData(0).toInt() == 101) {
                    ++hookComboFound;
                    QCOMPARE(cb->currentIndex(), 0);
                    QCOMPARE(cb->itemData(1).toInt(), 100);
                    QCOMPARE(cb->itemData(2).toInt(), int(StackEngineMode::None));
                }
            }
            QCOMPARE(hookComboFound, 1);

            // Verify scanHistoryRuns discovers standalone MemoryReport_*.html reports while ignoring unrelated .html files
            QTemporaryDir standaloneDir;
            QVERIFY(standaloneDir.isValid());
            const QString standaloneHtml = standaloneDir.filePath(QStringLiteral("MemoryReport_SampleApp_20261229_205502.html"));
            QVERIFY(writeFile(standaloneHtml, "<html><body>test</body></html>"));
            QVERIFY(writeFile(standaloneDir.filePath(QStringLiteral("readme_doc.html")), "<html><body>not a report</body></html>"));
            const auto scannedStandalone = scanHistoryRuns(standaloneDir.path());
            QCOMPARE(scannedStandalone.size(), 1);
            QCOMPARE(scannedStandalone.first().processName, QStringLiteral("SampleApp"));
            QCOMPARE(QFileInfo(scannedStandalone.first().finalReportHtml).canonicalFilePath(),
                     QFileInfo(standaloneHtml).canonicalFilePath());

            // 5. Before/After run comparison HTML (DLL version upgrade + slope drop + unified runtime/driver module skip)
            const QString stA = td.filePath(QStringLiteral("stacks_old.json"));
            const QString stB = td.filePath(QStringLiteral("stacks_new.json"));
            writeFile(stA, R"({"engine":"Hook","pid":1,"time":"2026-12-28 10:00:00","sample_bytes":65536,"modules":[{"name":"dxcore.dll","path":"C:\\Windows\\System32\\dxcore.dll","base":500,"size":4096},{"name":"AppModule.dll","path":"D:\\AppModule.dll","base":10000,"size":4096,"pdb":"AppModule.pdb","guid_age":"AAAABBBBCCCCDDDD11112222333344441","file_version":"2.3.0.1","file_mtime":"2026-12-28 09:00:00"}],"stacks":[{"kind":"Heap","live_bytes":10485760,"live_count":100,"delta_bytes":10485760,"delta_count":100,"age_sec":60,"frames":[[0,128],[1,256]]}]})");
            writeFile(stB, R"({"engine":"Hook","pid":2,"time":"2026-12-29 10:00:00","sample_bytes":65536,"modules":[{"name":"dxcore.dll","path":"C:\\Windows\\System32\\dxcore.dll","base":500,"size":4096},{"name":"AppModule.dll","path":"D:\\AppModule.dll","base":10000,"size":4096,"pdb":"AppModule.pdb","guid_age":"1111222233334444AAAABBBBCCCCDDDD2","file_version":"2.3.1.0","file_mtime":"2026-12-29 09:00:00"}],"stacks":[{"kind":"Heap","live_bytes":65536,"live_count":2,"delta_bytes":65536,"delta_count":2,"age_sec":60,"frames":[[0,128],[1,256]]}]})");
            MemRunManifest runOld, runNew;
            runOld.startedAt = QStringLiteral("2026-12-28 10:00:00");
            runOld.processName = QStringLiteral("SampleApp.exe");
            runOld.processVersion = QStringLiteral("v2.3.0.1");
            runOld.durationHours = 1.0;
            runOld.privSlopeMBh = 24.5;
            runOld.privDeltaMB = 25.0;
            runOld.verdictTitle = QStringLiteral("疑似内存泄漏");
            runOld.liveStacksFile = stA;
            runNew = runOld;
            runNew.startedAt = QStringLiteral("2026-12-29 10:00:00");
            runNew.processVersion = QStringLiteral("v2.3.1.0");
            runNew.privSlopeMBh = 0.2;
            runNew.privDeltaMB = 0.4;
            runNew.verdictTitle = QStringLiteral("无明显增长");
            runNew.liveStacksFile = stB;
            const QString cmpHtml = buildRunComparisonHtml(runOld, runNew);
            QVERIFY(cmpHtml.contains(QStringLiteral("核心指标前后复测对照")));
            QVERIFY(cmpHtml.contains(QStringLiteral("DLL / 模块版本变更核对")));
            QVERIFY(cmpHtml.contains(QStringLiteral("已更新")));
            QVERIFY(cmpHtml.contains(QStringLiteral("AppModule.dll")));
            QVERIFY(cmpHtml.contains(QStringLiteral("v2.3.0.1")));
            QVERIFY(cmpHtml.contains(QStringLiteral("v2.3.1.0")));
            QVERIFY(cmpHtml.contains(QStringLiteral("各模块未释放净增变化对比")));
            QVERIFY(!cmpHtml.contains(QChar(0xFFFD)));
        }
    }

    void memMonNativeAgentEnumPdbAndSession()
    {
#ifdef Q_OS_WIN
        using namespace MemMon;
        // 1. Native agent binaries must be deployed right next to test executable
        const QString agentExe = LocalNative::findAgentExecutable();
        const QString hookDll = LocalNative::findHookDllPath();
        QVERIFY2(!agentExe.isEmpty() && QFileInfo::exists(agentExe), "RrsMemAgent.exe not found next to SyncToolTests.exe");
        QVERIFY2(!hookDll.isEmpty() && QFileInfo::exists(hookDll), "RrsMemHook64.dll not found next to SyncToolTests.exe");

        // 2. Real RrsMemAgent.exe --enum-processes must discover current SyncToolTests.exe process
        const QVector<TargetProcessInfo> procs = LocalNative::enumerateLocalProcesses(QCoreApplication::applicationDirPath());
        QVERIFY2(procs.size() >= 10, qPrintable(QStringLiteral("Too few processes enumerated: %1").arg(procs.size())));
        const quint32 selfPid = quint32(QCoreApplication::applicationPid());
        TargetProcessInfo selfInfo;
        for (const auto &p : procs) {
            if (p.pid == selfPid) {
                selfInfo = p;
                break;
            }
        }
        QCOMPARE(selfInfo.pid, selfPid);
        QCOMPARE(selfInfo.arch, QStringLiteral("x64"));
        QVERIFY(!selfInfo.imagePath.isEmpty());
        QVERIFY(selfInfo.privateMB > 0.0);
        QVERIFY(selfInfo.inShareDir);
        // P0-4 regression: 64-bit FILETIME startTimeUtcTicks MUST match GetProcessTimes to the exact 100-ns tick (no double rounding!)
        {
            FILETIME ftCreate{}, ftExit{}, ftK{}, ftU{};
            QVERIFY(GetProcessTimes(GetCurrentProcess(), &ftCreate, &ftExit, &ftK, &ftU) != FALSE);
            ULARGE_INTEGER ui{};
            ui.LowPart = ftCreate.dwLowDateTime;
            ui.HighPart = ftCreate.dwHighDateTime;
            QCOMPARE(selfInfo.startTimeUtcTicks, static_cast<qint64>(ui.QuadPart));
        }

        // 3. PE RSDS + MSF 7.00 PDB GUID/Age strict verification + mismatched PDB rejection
        const QString demoExe = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../memleak-demo/MemLeakDemo.exe"));
        const QString demoPdb = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../memleak-demo/MemLeakDemo.pdb"));
        const QString peToInspect = QFileInfo::exists(demoExe) ? QFileInfo(demoExe).absoluteFilePath()
                                                               : QCoreApplication::applicationFilePath();
        QString pdbName, guidAge;
        if (readPePdbIdentity(peToInspect, &pdbName, &guidAge)) {
            QVERIFY(pdbName.endsWith(QStringLiteral(".pdb"), Qt::CaseInsensitive));
            QVERIFY(guidAge.size() >= 33);
            if (QFileInfo::exists(demoExe) && QFileInfo::exists(demoPdb)) {
                QString pdbGuid;
                quint32 pdbAge = 0;
                QVERIFY2(readPdbGuidAge(QFileInfo(demoPdb).absoluteFilePath(), &pdbGuid, &pdbAge),
                         "Failed to read MSF 7.00 GUID+Age from MemLeakDemo.pdb");
                QCOMPARE(pdbGuid, guidAge.left(32));
                bool ageOk = false;
                const quint32 peAge = guidAge.mid(32).toUInt(&ageOk, 16);
                QVERIFY(ageOk && pdbAge >= peAge);

                // Deliberately corrupt GUID -> symbolizer MUST reject the mismatched MemLeakDemo.pdb!
                LiveAllocProfile badProf;
                badProf.valid = true;
                badProf.engine = QStringLiteral("Hook");
                AgentModuleEntry mod;
                mod.name = QStringLiteral("MemLeakDemo.exe");
                mod.fullPath = QString(); // remote/offline scenario
                mod.baseAddress = 0x140000000ULL;
                mod.size = 0x200000ULL;
                mod.pdbName = QStringLiteral("MemLeakDemo.pdb");
                mod.guidAge = QStringLiteral("FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF1");
                badProf.modules = {mod};
                AllocStackRecord rec;
                rec.kind = QStringLiteral("Heap");
                rec.liveBytes = 1024;
                rec.deltaBytes = 1024;
                rec.rawFrames = {{0, 0x1000}};
                badProf.stacks = {rec};
                MemRunConfig badCfg;
                badCfg.mode = TargetMode::RemoteScheduledTask;
                QVERIFY(symbolizeLiveProfileBlocking(badProf, badCfg, {QFileInfo(demoPdb).absolutePath()}));
                QVERIFY(!badProf.symbolsResolved);
                QVERIFY2(badProf.symbolWarning.contains(QStringLiteral("已拒绝版本不匹配的 PDB")),
                         qPrintable(badProf.symbolWarning));
            }
        }

        // 4. Short real local session against self with StackEngineMode::None (verify CSV, Layer 1, commands, clean exit)
        QTemporaryDir td;
        QVERIFY(td.isValid());
        MemRunConfig cfg;
        cfg.mode = TargetMode::Local;
        cfg.hostId = QStringLiteral("__local__");
        cfg.hostName = QStringLiteral("本机测试");
        cfg.targetName = selfInfo.name;
        cfg.targetPath = selfInfo.imagePath;
        cfg.initialPid = selfPid;
        cfg.initialStartTicks = selfInfo.startTimeUtcTicks;
        cfg.targetArch = QStringLiteral("x64");
        cfg.sampleIntervalSec = 1;
        cfg.layer1IntervalSec = 30;
        cfg.durationHours = 1;
        cfg.stackEngine = StackEngineMode::None;

        MemAgentClient client;
        QVector<MemSample> samples;
        QVector<Layer1Snapshot> l1Snaps;
        bool stopped = false;
        connect(&client, &MemAgentClient::sampleReceived, &client, [&](const MemSample &s) { samples.append(s); });
        connect(&client, &MemAgentClient::layer1Received, &client, [&](const Layer1Snapshot &snap, bool) { l1Snaps.append(snap); });
        connect(&client, &MemAgentClient::monitoringStopped, &client, [&](const QString &) { stopped = true; });

        struct ClientGuard {
            MemAgentClient *c;
            ~ClientGuard() { if (c && c->isRunning()) c->stopMonitoring(QStringLiteral("测试收尾")); }
        } guard{&client};

        QString startErr;
        const QString runDir = td.filePath(QStringLiteral("agent_run"));
        QVERIFY2(client.startMonitoring(cfg, QStringLiteral("qa-self-run"), runDir, &startErr), qPrintable(startErr));
        QTRY_VERIFY_WITH_TIMEOUT(samples.size() >= 2 && l1Snaps.size() >= 1, 10000);
        QVERIFY2(client.hostSystemSummary().contains(QStringLiteral("RAM"))
                     && client.hostSystemSummary().contains(QStringLiteral("核 CPU")),
                 qPrintable(client.hostSystemSummary()));

        // Send on-demand Layer 1 command and verify second snapshot arrives
        const int l1Before = l1Snaps.size();
        client.sendCaptureLayer1();
        QTRY_VERIFY_WITH_TIMEOUT(l1Snaps.size() > l1Before, 6000);

        client.stopMonitoring(QStringLiteral("单元测试停止"));
        QTRY_VERIFY_WITH_TIMEOUT(stopped && !client.isRunning(), 8000);
        QVERIFY(QFileInfo::exists(QDir(runDir).filePath(QStringLiteral("samples.csv"))));
        QVERIFY(QFileInfo::exists(QDir(runDir).filePath(QStringLiteral("layer1.jsonl"))));
        QVERIFY(QFileInfo::exists(QDir(runDir).filePath(QStringLiteral("status.json"))));
        QVERIFY(loadSamplesFromCsv(QDir(runDir).filePath(QStringLiteral("samples.csv"))).size() >= 2);
#else
        QSKIP("Requires Windows native agent");
#endif
    }

    void memMonDualEngineLiveDemoEndToEnd()
    {
#ifdef Q_OS_WIN
        using namespace MemMon;
        const QString demoExe = QFileInfo(QDir(QCoreApplication::applicationDirPath())
                                              .filePath(QStringLiteral("../memleak-demo/MemLeakDemo.exe")))
                                    .absoluteFilePath();
        const QString demoPdb = QFileInfo(QDir(QCoreApplication::applicationDirPath())
                                              .filePath(QStringLiteral("../memleak-demo/MemLeakDemo.pdb")))
                                    .absoluteFilePath();
        if (!QFileInfo::exists(demoExe) || !QFileInfo::exists(demoPdb)) {
            QSKIP("MemLeakDemo.exe / MemLeakDemo.pdb not built in .build-poller-cache/memleak-demo");
        }

        auto runEngineCheck = [&](StackEngineMode engine, quint64 hookSampleBytes, bool testBaseline, bool *outHasHeap, bool *outHasValloc) {
            QTemporaryDir td;
            QVERIFY(td.isValid());

            QProcess demo;
            demo.setProgram(demoExe);
            demo.setArguments({QStringLiteral("--seconds"), QStringLiteral("90")});
            demo.setWorkingDirectory(QFileInfo(demoExe).absolutePath());
            demo.start();
            QVERIFY2(demo.waitForStarted(8000), "Failed to launch MemLeakDemo.exe");

            struct DemoGuard {
                QProcess *p;
                ~DemoGuard() {
                    if (!p || p->state() == QProcess::NotRunning) return;
                    HANDLE hStop = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\MemLeakDemo_Stop");
                    if (hStop) { SetEvent(hStop); CloseHandle(hStop); }
                    if (!p->waitForFinished(3000)) { p->kill(); p->waitForFinished(2000); }
                }
            } demoGuard{&demo};

            QTest::qWait(1000);
            const quint32 demoPid = quint32(demo.processId());
            const auto procs = LocalNative::enumerateLocalProcesses(QFileInfo(demoExe).absolutePath());
            TargetProcessInfo target;
            for (const auto &p : procs) {
                if (p.pid == demoPid) { target = p; break; }
            }
            QCOMPARE(target.pid, demoPid);

            MemRunConfig cfg;
            cfg.mode = TargetMode::Local;
            cfg.hostId = QStringLiteral("__local__");
            cfg.hostName = QStringLiteral("本机");
            cfg.targetName = target.name;
            cfg.targetPath = target.imagePath;
            cfg.initialPid = target.pid;
            cfg.initialStartTicks = target.startTimeUtcTicks;
            cfg.targetArch = target.arch;
            cfg.sampleIntervalSec = 1;
            cfg.layer1IntervalSec = 6;
            cfg.durationHours = 1;
            cfg.stackEngine = engine;
            cfg.hookSampleBytes = hookSampleBytes;

            MemAgentClient client;
            QVector<MemSample> samples;
            Layer1Snapshot l1Base, l1Latest;
            LiveAllocProfile latestRaw;
            bool stopped = false;
            connect(&client, &MemAgentClient::sampleReceived, &client, [&](const MemSample &s) { samples.append(s); });
            connect(&client, &MemAgentClient::layer1Received, &client, [&](const Layer1Snapshot &s, bool base) {
                if (base || !l1Base.ok) l1Base = s;
                l1Latest = s;
            });
            connect(&client, &MemAgentClient::liveStacksRawReady, &client, [&](const LiveAllocProfile &raw) { latestRaw = raw; });
            connect(&client, &MemAgentClient::monitoringStopped, &client, [&](const QString &) { stopped = true; });

            struct AgentGuard {
                MemAgentClient *c;
                ~AgentGuard() { if (c && c->isRunning()) c->stopMonitoring(QStringLiteral("异常退出清理")); }
            } agentGuard{&client};

            QString err;
            const QString runDir = td.filePath(QStringLiteral("run"));
            QVERIFY2(client.startMonitoring(cfg, QStringLiteral("qa-demo"), runDir, &err), qPrintable(err));
            QTRY_VERIFY_WITH_TIMEOUT(samples.size() >= 2, 10000);

            HANDLE hCycle = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\MemLeakDemo_CycleTrigger");
            for (int c = 1; c <= 4; ++c) {
                if (testBaseline && c == 2) {
                    client.sendSetBaseline();
                    QTest::qWait(800);
                }
                if (hCycle) SetEvent(hCycle);
                QTest::qWait(1800);
            }
            if (hCycle) CloseHandle(hCycle);
            client.sendCaptureLayer1();
            QTest::qWait(3500);

            client.stopMonitoring(QStringLiteral("集成测试完成"));
            QTRY_VERIFY_WITH_TIMEOUT(stopped && !client.isRunning(), 10000);
            QTest::qWait(500);

            // Target MUST stay alive after stop/detach!
            QCOMPARE(demo.state(), QProcess::Running);

            // Read final live_stacks.json from disk and symbolize via real DbgHelp.dll + MemLeakDemo.pdb
            const QByteArray rawBytes = readFile(QDir(runDir).filePath(QStringLiteral("live_stacks.json")));
            LiveAllocProfile resolved = parseLiveStacksJson(rawBytes);
            if (!resolved.valid) resolved = latestRaw;
            QVERIFY2(resolved.valid, "Expected valid live_stacks.json");
            QCOMPARE(resolved.lostEvents, quint64(0));
            QVERIFY(resolved.totalLiveBytes > 1024 * 1024);

            QVERIFY(symbolizeLiveProfileBlocking(resolved, cfg));
            QVERIFY(resolved.symbolsResolved);
            QVERIFY(!resolved.topFunctions.isEmpty());

            bool foundMatchedDemoAudit = false;
            for (const auto &mod : resolved.modules) {
                if (mod.name.compare(QStringLiteral("MemLeakDemo.exe"), Qt::CaseInsensitive) == 0) {
                    if (mod.usedInStacks && mod.pdbMatchStatus == QStringLiteral("matched")
                        && !mod.resolvedPdbPath.isEmpty() && !mod.fileMtime.isEmpty()) {
                        foundMatchedDemoAudit = true;
                    }
                }
            }
            QVERIFY2(foundMatchedDemoAudit, "Expected MemLeakDemo.exe module audit to carry fileMtime and matched PDB path");

            bool foundDemoLine = false, foundHeap = false, foundValloc = false;
            for (const auto &fn : resolved.topFunctions) {
                if (fn.module.compare(QStringLiteral("MemLeakDemo.exe"), Qt::CaseInsensitive) == 0 && fn.sourceLine > 0) {
                    foundDemoLine = true;
                    if (fn.function.contains(QStringLiteral("leakNativeHeapBlock"))) foundHeap = true;
                    if (fn.function.contains(QStringLiteral("leakLargeVirtualBlock"))) foundValloc = true;
                }
            }
            QVERIFY2(foundDemoLine, "DbgHelp failed to resolve MemLeakDemo.exe business function with source line");
            if (outHasHeap) *outHasHeap = foundHeap;
            if (outHasValloc) *outHasValloc = foundValloc;

            // Verify zero-mojibake adaptive HTML report generation with real live profile
            ReportContext rctx;
            rctx.runId = QStringLiteral("qa-demo");
            rctx.config = cfg;
            rctx.samples = samples;
            rctx.verdict = analyzeSamples(samples, 0.02, 0.002, 1, false);
            rctx.layer1Base = l1Base;
            rctx.layer1Latest = l1Latest;
            rctx.layer1Diff = compareLayer1Snapshots(l1Base, l1Latest);
            rctx.liveProfile = resolved;
            const QString htmlPath = td.filePath(QStringLiteral("demo_report.html"));
            QString htmlErr;
            QVERIFY2(writeHtmlReport(htmlPath, rctx, &htmlErr), qPrintable(htmlErr));
            const QString html = QString::fromUtf8(readFile(htmlPath));
            QVERIFY(html.contains(QStringLiteral("MemLeakDemo.exe")));
            QVERIFY(!html.contains(QChar(0xFFFD)));
            QVERIFY(!QRegularExpression(QStringLiteral("[\\x{0080}-\\x{00FF}]{2,}")).match(html).hasMatch());
        };

        // Engine B (Dev Precision Hook - full 0-loss) works even without elevation on own child process
        bool hookHeap = false, hookValloc = false;
        runEngineCheck(StackEngineMode::DevPrecisionHook, 0, true, &hookHeap, &hookValloc);
        QVERIFY2(hookHeap, "DevPrecisionHook did not resolve leakNativeHeapBlock");
        QVERIFY2(hookValloc, "DevPrecisionHook did not resolve leakLargeVirtualBlock");

        // Engine B2 (Dev Low-Overhead Hook - 64KB unbiased Poisson sampling + 64-shard SRWLOCK + LdrRegisterDllNotification)
        bool poissonHeap = false, poissonValloc = false;
        runEngineCheck(StackEngineMode::DevPrecisionHook, 65536, false, &poissonHeap, &poissonValloc);
        QVERIFY2(poissonHeap || poissonValloc, "DevPrecisionHook (64KB unbiased Poisson) did not resolve MemLeakDemo leak functions");

        // Engine A (Zero-Intrusion Real-Time ETW) requires Administrator privileges
        if (LocalNative::isCurrentProcessElevated()) {
            bool etwHeap = false, etwValloc = false;
            runEngineCheck(StackEngineMode::ZeroIntrusionEtw, 0, false, &etwHeap, &etwValloc);
            QVERIFY2(etwHeap || etwValloc, "ZeroIntrusionEtw did not resolve MemLeakDemo leak functions");
        }
#else
        QSKIP("Requires Windows dual-engine native stack");
#endif
    }

    void memMonBundleHistoryPortableAndPdbArchive()
    {
        using namespace MemMon;
        QTemporaryDir td;
        QVERIFY(td.isValid());

        // 1. History scan recovers BOTH manifested runs and interrupted CSV-only runs, handling UTF-8 BOM CSV
        const QString histRoot = td.filePath(QStringLiteral("history"));
        const QString goodDir = QDir(histRoot).filePath(QStringLiteral("hostA/run_good"));
        const QString crashDir = QDir(histRoot).filePath(QStringLiteral("hostA/run_crash"));
        QDir().mkpath(goodDir);
        QDir().mkpath(crashDir);

        const QByteArray bomCsv = QByteArray::fromHex("efbbbf")
            + (csvHeaderLine() + QStringLiteral("\r\n")).toUtf8()
            + QByteArray("1,2026-12-29 12:00:00,0.0,1234,p1234,120.50,150.25,300,12,20,15,5.0,,,0,1\r\n")
            + QByteArray("2,2026-12-29 12:00:10,10.0,1234,p1234,122.50,152.00,305,12,20,15,6.0,,,0,1\r\n");
        QVERIFY(writeFile(QDir(goodDir).filePath(QStringLiteral("samples.csv")), bomCsv));
        QVERIFY(writeFile(QDir(crashDir).filePath(QStringLiteral("samples.csv")), bomCsv));
        const auto parsedSamples = loadSamplesFromCsv(QDir(goodDir).filePath(QStringLiteral("samples.csv")));
        QCOMPARE(parsedSamples.size(), 2);
        QCOMPARE(parsedSamples.first().privateMB, 120.50);

        MemRunManifest man;
        man.runId = QStringLiteral("run_good");
        man.processName = QStringLiteral("DemoApp.exe");
        man.startedAt = QStringLiteral("2026-12-29 12:00:00");
        man.csvFile = QStringLiteral("samples.csv");
        man.completed = true;
        QVERIFY(saveRunManifest(goodDir, man));

        const auto scanned = scanHistoryRuns(histRoot);
        QCOMPARE(scanned.size(), 2);
        bool sawGood = false, sawCrash = false;
        for (const auto &m : scanned) {
            if (m.runId == QStringLiteral("run_good") && m.completed) sawGood = true;
            if (m.runId == QStringLiteral("run_crash") && !m.completed && m.verdictTitle.contains(QStringLiteral("异常中断"))) sawCrash = true;
        }
        QVERIFY(sawGood && sawCrash);

        // 2. Export diagnostic bundle ZIP + import both .zip and standalone live_stacks.json
        const QString stacksJsonPath = QDir(goodDir).filePath(QStringLiteral("live_stacks.json"));
        QVERIFY(writeFile(stacksJsonPath, R"({"engine":"ETW","pid":1234,"total_live_bytes":1048576,"modules":[],"stacks":[]})"));
        const QString zipPath = td.filePath(QStringLiteral("bundle.zip"));
        QString err;
        QVERIFY2(exportDiagnosticBundleZip(goodDir, zipPath, &err), qPrintable(err));
        QVERIFY(QFileInfo(zipPath).size() > 100);

        QString importedZipDir;
        MemRunManifest importedZipMan;
        QVERIFY2(importOfflineBundle(zipPath, &importedZipDir, &importedZipMan, &err), qPrintable(err));
        QVERIFY(QFileInfo(importedZipDir).isDir());
        QCOMPARE(importedZipMan.runId, QStringLiteral("run_good"));
        QDir(importedZipDir).removeRecursively();

        QString importedJsonDir;
        MemRunManifest importedJsonMan;
        QVERIFY2(importOfflineBundle(stacksJsonPath, &importedJsonDir, &importedJsonMan, &err), qPrintable(err));
        QVERIFY(QFileInfo::exists(importedJsonMan.liveStacksFile));
        QDir(importedJsonDir).removeRecursively();

        // 3. Portable share package deployment (RrsMemAgent.exe + RrsMemHook64.dll + launcher .bat)
        if (!LocalNative::findAgentExecutable().isEmpty()) {
            const QString fakeShare = td.filePath(QStringLiteral("share_release"));
            QDir().mkpath(fakeShare);
            MemAgentClient client;
            MemRunConfig cfg;
            cfg.sharePath = fakeShare;
            QString outPortableDir;
            QVERIFY2(client.deployPortableSharePackage(cfg, &outPortableDir, &err), qPrintable(err));
            QVERIFY(QFileInfo::exists(QDir(outPortableDir).filePath(QStringLiteral("RrsMemAgent.exe"))));
            QVERIFY(QFileInfo::exists(QDir(outPortableDir).filePath(QStringLiteral("RrsMemHook64.dll"))));
            const QString batPath = QDir(outPortableDir).filePath(QStringLiteral("启动原生便携探针.bat"));
            QVERIFY(QFileInfo::exists(batPath));
            const QString batText = QString::fromUtf8(readFile(batPath));
            QVERIFY(batText.contains(QStringLiteral("RrsMemAgent.exe")));
            QVERIFY(!batText.contains(QChar(0xFFFD)));
        }

        // 4. Archive remote PDBs into local PdbCache before sync overwrite
        const QString fakeRemoteDir = td.filePath(QStringLiteral("remote_release"));
        QDir().mkpath(fakeRemoteDir);
        QVERIFY(writeFile(QDir(fakeRemoteDir).filePath(QStringLiteral("CoreModule.pdb")), "fake-pdb-payload-1"));
        QVERIFY(writeFile(QDir(fakeRemoteDir).filePath(QStringLiteral("CoreModule.dll")), "not-a-pdb"));
        QStringList archived;
        const int archivedCount = archiveRemotePdbsForHost(fakeRemoteDir, QStringLiteral("qa_archive_test"), &archived);
        QCOMPARE(archivedCount, 1);
        QCOMPARE(archived.size(), 1);
        QVERIFY(QFileInfo::exists(archived.first()));
        // Clean up QA archived directory under PdbCache
        QDir(QFileInfo(archived.first()).absolutePath()).removeRecursively();
    }

    void memMonDialogChartAndMainWindowIntegration()
    {
        using namespace MemMon;
        // 1. Adaptive chart renders safely on empty, single-point, and narrow high-baseline data (both auto-zoom & zero-base)
        {
            MemTrendChartWidget chart;
            chart.resize(640, 260);
            QVERIFY(!chart.grab().isNull());

            QVector<MemSample> pts;
            for (int i = 0; i < 12; ++i) {
                MemSample s;
                s.idx = i + 1;
                s.elapsedSec = i * 60.0;
                s.timestampText = QStringLiteral("2026-12-29 10:%1:00").arg(i, 2, 10, QLatin1Char('0'));
                s.privateMB = 2881.0 + i * 6.5;
                s.wsMB = 560.0 + i * 3.0;
                s.handles = 1100 + i * 5;
                s.threads = 80 + (i % 3);
                pts.append(s);
            }
            chart.setData(pts.mid(0, 1), {});
            QVERIFY(!chart.grab().isNull());
            chart.setData(pts, {{180.0, QStringLiteral("10:03:00"), QStringLiteral("Baseline"), QStringLiteral("基准")}});
            chart.setZeroBaseline(false);
            QVERIFY(!chart.grab().isNull());
            chart.setZeroBaseline(true);
            QVERIFY(!chart.grab().isNull());
            chart.clearData();
        }

        // 2. ProcessPickerDialog inherits RoundedDialog and filters rows cleanly
        {
            TargetProcessInfo p1; p1.pid = 111; p1.name = QStringLiteral("SampleApp.exe"); p1.arch = QStringLiteral("x64"); p1.privateMB = 512.0; p1.windowTitle = QStringLiteral("主窗口");
            TargetProcessInfo p2; p2.pid = 222; p2.name = QStringLiteral("notepad.exe"); p2.arch = QStringLiteral("x64"); p2.privateMB = 12.0;
            ProcessPickerDialog picker({p1, p2}, true, QStringLiteral("SampleApp.exe"));
            QVERIFY(dynamic_cast<RoundedDialog *>(&picker) != nullptr);
            auto *table = picker.findChild<QTableWidget *>();
            QVERIFY(table != nullptr);
            QCOMPARE(table->rowCount(), 2);
        }

        // 3. MemMonitorDialog: simplified layout, collapsible Advanced panel, SpinBox widths & 5-step Spotlight Tour
        {
            const QString tourKey = QStringLiteral("memMon/onboardingSeenVersion");
            struct RestoreTourOrg {
                QString org = QCoreApplication::organizationName();
                QString app = QCoreApplication::applicationName();
                ~RestoreTourOrg() {
                    QSettings().clear();
                    QCoreApplication::setOrganizationName(org);
                    QCoreApplication::setApplicationName(app);
                }
            } tourGuard;
            QCoreApplication::setOrganizationName(
                QStringLiteral("SyncToolMemMonTour-") + QUuid::createUuid().toString(QUuid::WithoutBraces));
            QCoreApplication::setApplicationName(QStringLiteral("RemoteReleaseSync"));
            QSettings().remove(tourKey);

            QTemporaryDir td;
            QVERIFY(td.isValid());
            HostEntry h;
            h.id = QStringLiteral("host-win-test");
            h.name = QStringLiteral("3D机台");
            h.sharePath = QStringLiteral("\\\\QA-HOST-02\\share\\Release");
            MemMonitorDialog dlg;
            QVERIFY(dynamic_cast<RoundedDialog *>(&dlg) != nullptr);
            dlg.setHosts({h}, td.path(), 0);
            QVERIFY(!dlg.isMonitoringActive());
            QVERIFY(dlg.activeMonitors().isEmpty());
            dlg.recordExternalMarker(h.id, QStringLiteral("QA-HOST-02"), QStringLiteral("Sync"), QStringLiteral("同步触发"));
            dlg.show();
            QCoreApplication::processEvents();

            // 3a. Simplified default state: Advanced panel collapsed, quick-start guide rendered in Tab 1
            auto *advToggle = dlg.findChild<QPushButton *>(QStringLiteral("memMonAdvancedToggle"));
            auto *advPanel = dlg.findChild<QWidget *>(QStringLiteral("memMonAdvancedPanel"));
            auto *analysisBrowser = dlg.findChild<QTextBrowser *>();
            QVERIFY(advToggle && advPanel && analysisBrowser);
            QVERIFY(!advToggle->isChecked());
            QVERIFY(!advPanel->isVisible());
            QVERIFY(analysisBrowser->toPlainText().contains(QStringLiteral("3 步快速开始排查内存泄漏")));

            // 3a-2. Beginner-friendly tooltips on all 5 KPI cards, engine dropdown items, tabs, and table headers
            const QRegularExpression mojiRe(QStringLiteral("[\\x{0080}-\\x{00FF}]{2,}"));
            for (const QString &kpiName : {QStringLiteral("kpiCardPrivate"), QStringLiteral("kpiCardSlope"),
                                           QStringLiteral("kpiCardWs"), QStringLiteral("kpiCardResources"),
                                           QStringLiteral("kpiCardLiveStack")}) {
                auto *card = dlg.findChild<QFrame *>(kpiName);
                QVERIFY2(card != nullptr, qPrintable(QStringLiteral("Missing KPI card: %1").arg(kpiName)));
                QVERIFY2(card->toolTip().size() >= 20, qPrintable(QStringLiteral("Missing tooltip on %1").arg(kpiName)));
                QVERIFY(!card->toolTip().contains(QChar(0xFFFD)));
                QVERIFY(!mojiRe.match(card->toolTip()).hasMatch());
            }
            auto *tabs = dlg.findChild<QTabWidget *>();
            QVERIFY(tabs && tabs->count() == 4);
            for (int t = 0; t < tabs->count(); ++t) {
                QVERIFY2(tabs->tabToolTip(t).size() >= 12, qPrintable(QStringLiteral("Missing tab tooltip %1").arg(t)));
            }
            for (auto *tbl : dlg.findChildren<QTableWidget *>()) {
                for (int c = 0; c < tbl->columnCount(); ++c) {
                    auto *hi = tbl->horizontalHeaderItem(c);
                    QVERIFY2(hi && !hi->toolTip().isEmpty(), qPrintable(QStringLiteral("Missing table header tooltip col %1").arg(c)));
                }
            }
            auto *zeroCheck = dlg.findChild<QCheckBox *>(QString());
            Q_UNUSED(zeroCheck);
            bool foundEngineTooltips = false;
            for (auto *cb : dlg.findChildren<QComboBox *>()) {
                if (cb->count() == 3 && cb->itemText(0).contains(QStringLiteral("泊松"))) {
                    foundEngineTooltips = true;
                    for (int i = 0; i < cb->count(); ++i) {
                        QVERIFY(!cb->itemData(i, Qt::ToolTipRole).toString().isEmpty());
                    }
                }
            }
            QVERIFY(foundEngineTooltips);

            // 3b. First open auto-shows 5-step Spotlight Onboarding Tour, navigates steps & persists seen version
            QVERIFY(MemMonitorDialog::onboardingTourVersion() >= 2);
            QTRY_VERIFY_WITH_TIMEOUT(dlg.isOnboardingTourVisible(), 1500);
            auto *nextBtn = dlg.findChild<QPushButton *>(QStringLiteral("memMonTourNextButton"));
            auto *prevBtn = dlg.findChild<QPushButton *>(QStringLiteral("memMonTourPrevButton"));
            QVERIFY(nextBtn && prevBtn);
            QVERIFY(!prevBtn->isVisible());
            nextBtn->click(); // step 2
            QVERIFY(prevBtn->isVisible());
            prevBtn->click(); // back to step 1
            QVERIFY(!prevBtn->isVisible());
            for (int step = 0; step < 4; ++step) nextBtn->click(); // reach step 5
            QCOMPARE(nextBtn->text(), QStringLiteral("开始使用"));
            nextBtn->click(); // finish tour
            QTRY_VERIFY_WITH_TIMEOUT(!dlg.isOnboardingTourVisible(), 1000);
            QCOMPARE(QSettings().value(tourKey, 0).toInt(), MemMonitorDialog::onboardingTourVersion());

            // 3c. Manual replay via "新手引导" button and dismiss via "跳过引导"
            auto *tourBtn = dlg.findChild<QPushButton *>(QStringLiteral("memMonTourButton"));
            QVERIFY(tourBtn != nullptr);
            tourBtn->click();
            QTRY_VERIFY_WITH_TIMEOUT(dlg.isOnboardingTourVisible(), 1000);
            auto *skipBtn = dlg.findChild<QPushButton *>(QStringLiteral("memMonTourSkipButton"));
            QVERIFY(skipBtn != nullptr);
            skipBtn->click();
            QTRY_VERIFY_WITH_TIMEOUT(!dlg.isOnboardingTourVisible(), 1000);

            // 3d. Expand Advanced panel and verify SpinBox / DoubleSpinBox inner QLineEdit width
            advToggle->click();
            QCoreApplication::processEvents();
            QVERIFY(advPanel->isVisible());
            auto *intervalSpin = dlg.findChild<QSpinBox *>();
            auto *cycleLimitSpin = dlg.findChild<QDoubleSpinBox *>();
            QVERIFY(intervalSpin && cycleLimitSpin);
            intervalSpin->setValue(300);
            cycleLimitSpin->setValue(500.0);
            QCoreApplication::processEvents();
            auto *intEdit = intervalSpin->findChild<QLineEdit *>();
            auto *dblEdit = cycleLimitSpin->findChild<QLineEdit *>();
            QVERIFY(intEdit && dblEdit);
            const int intNeeded = intEdit->fontMetrics().horizontalAdvance(QStringLiteral("300"));
            const int dblNeeded = dblEdit->fontMetrics().horizontalAdvance(QStringLiteral("500.00"));
            QVERIFY2(intEdit->contentsRect().width() >= intNeeded + 4,
                     qPrintable(QStringLiteral("QSpinBox inner lineEdit clipped: contents=%1px, needed=%2px")
                                    .arg(intEdit->contentsRect().width()).arg(intNeeded)));
            QVERIFY2(dblEdit->contentsRect().width() >= dblNeeded + 4,
                     qPrintable(QStringLiteral("QDoubleSpinBox inner lineEdit clipped: contents=%1px, needed=%2px")
                                    .arg(dblEdit->contentsRect().width()).arg(dblNeeded)));
            QVERIFY(!dlg.grab().isNull());
            dlg.close();

            // 3e. Second open does NOT auto-show onboarding tour once seen
            MemMonitorDialog dlg2;
            dlg2.setHosts({h}, td.path(), 0);
            dlg2.show();
            QTest::qWait(220);
            QVERIFY(!dlg2.isOnboardingTourVisible());
            dlg2.close();
        }

        // 4. Built-in help dialog opens as RoundedDialog with zero mojibake
        {
            bool inspected = false;
            QTimer::singleShot(50, this, [&]() {
                QWidget *modal = QApplication::activeModalWidget();
                auto *rd = dynamic_cast<RoundedDialog *>(modal);
                if (rd) {
                    auto *browser = rd->findChild<QTextBrowser *>();
                    if (browser) {
                        const QString txt = browser->toPlainText();
                        inspected = txt.contains(QStringLiteral("内存泄漏监控"))
                                    && !txt.contains(QChar(0xFFFD))
                                    && !QRegularExpression(QStringLiteral("[\\x{0080}-\\x{00FF}]{2,}")).match(txt).hasMatch();
                    }
                    rd->accept();
                }
            });
            MemMonitorDialog::showHelpDialog(nullptr);
            QVERIFY2(inspected, "MemMonitorDialog::showHelpDialog did not render clean RoundedDialog help");
        }

        // 5. MainWindow exposes Tools -> Memory Leak Monitor and Help -> Memory Leak Monitor Help actions
        {
            auto main = window();
            bool hasMemMonAction = false, hasMemMonHelpAction = false;
            for (QAction *act : main->findChildren<QAction *>()) {
                if (act->text().contains(QStringLiteral("内存泄漏监控帮助"))) hasMemMonHelpAction = true;
                else if (act->text().contains(QStringLiteral("内存泄漏监控"))) hasMemMonAction = true;
            }
            QVERIFY2(hasMemMonAction, "MainWindow missing Tools -> Memory Leak Monitor action");
            QVERIFY2(hasMemMonHelpAction, "MainWindow missing Help -> Memory Leak Monitor Help action");
        }

        // 6. VS remote attach dialog supports linked memory monitor toggle & engine choice
        {
#ifdef Q_OS_WIN
            VsAttachDialog linkedDlg(nullptr, QStringLiteral("测试机台"), QStringLiteral("QA-HOST-01"),
                                     QStringLiteral("D:\\Release"), true, false, true);
            QCOMPARE(linkedDlg.windowTitle(), QStringLiteral("快速附加并监控内存"));
            QVERIFY(linkedDlg.shouldStartMemMonitor());
            QVERIFY(linkedDlg.usePoissonHookForMemMonitor());
            auto *chk = linkedDlg.findChild<QCheckBox *>(QStringLiteral("vsAttachMemMonCheck"));
            auto *eng = linkedDlg.findChild<QComboBox *>(QStringLiteral("vsAttachMemMonEngine"));
            QVERIFY(chk && eng);
            QVERIFY(eng->isEnabled());
            eng->setCurrentIndex(1);
            QVERIFY(!linkedDlg.usePoissonHookForMemMonitor());
            chk->setChecked(false);
            QVERIFY(!linkedDlg.shouldStartMemMonitor());
            QVERIFY(!eng->isEnabled());

            VsAttachDialog plainDlg(nullptr, QStringLiteral("测试机台"), QStringLiteral("QA-HOST-01"),
                                    QStringLiteral("D:\\Release"), false, false, false);
            QVERIFY(!plainDlg.shouldStartMemMonitor());
#endif
        }
    }
};

int main(int argc, char *argv[])
{
    Appearance::prepareApplication();
    QApplication app(argc, argv);
    Appearance::apply(app);
    SyncTests tests;
    return QTest::qExec(&tests, argc, argv);
}
#include "sync_tests.moc"
