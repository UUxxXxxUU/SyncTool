#pragma once

#include "roundedwindow.h"
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QGuiApplication>
#include <QScreen>
#include <QScrollArea>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSignalBlocker>
#include <QStylePainter>
#include <QStyleOptionComboBox>

class VsDebugDialog final : public RoundedDialog
{
    friend class SyncTests;
public:
    VsDebugDialog(QWidget *parent, const QString &host, const QString &share,
                  const QString &server, const QString &local, bool discover = true)
        : RoundedDialog(parent), localDir(normalize(local))
    {
        setWindowTitle("设置 VS 远程调试");
        setObjectName("vsDebugDialog");
        auto *layout = new QVBoxLayout(this);
        auto *scroll = new QScrollArea;
        scroll->setObjectName("vsDebugScroll");
        scroll->setWidgetResizable(true);
        auto *body = new QWidget;
        body->setObjectName("vsDebugBody");
        auto *content = new QVBoxLayout(body);
        content->setContentsMargins(0, 0, 4, 0);
        content->setSizeConstraint(QLayout::SetMinAndMaxSize);
        scroll->setWidget(body);
        layout->addWidget(scroll, 1);

        const QString directory = QDir::toNativeSeparators(normalize(share));
        auto *summary = new QWidget;
        summary->setObjectName("vsHostSummary");
        auto *summaryLayout = new QVBoxLayout(summary);
        summaryLayout->setSpacing(0);
        auto *hostName = readOnly(host.isEmpty() || host == server ? server : host + "  ·  " + server);
        hostName->setObjectName("vsHostName");
        summaryLayout->addWidget(hostName);
        summaryLayout->addWidget(readOnly(directory));
        content->addWidget(summary);

        auto *target = new QGroupBox("Visual Studio");
        content->addWidget(target);
        auto *form = new QFormLayout(target);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        auto *row = new QHBoxLayout;
        row->addWidget(&solutions, 1);
        row->addWidget(&refresh);
        for (auto *box : {static_cast<QComboBox *>(&solutions), &projects, &configs, &platforms}) {
            box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            box->setMinimumContentsLength(10);
        }
        solutions.setObjectName("vsSolution");
        projects.setObjectName("vsProject");
        form->addRow("解决方案", row);
        form->addRow("目标项目", &projects);
        form->labelForField(row)->setObjectName("vsKeyLabel");
        form->labelForField(&projects)->setObjectName("vsKeyLabel");
        auto *build = new QHBoxLayout;
        build->addWidget(&configs, 1);
        build->addSpacing(12);
        build->addWidget(new QLabel("平台"));
        build->addWidget(&platforms, 1);
        form->addRow("配置", build);
        status.setWordWrap(true);
        status.setTextFormat(Qt::PlainText);
        status.setTextInteractionFlags(Qt::TextSelectableByMouse);
        form->addRow(&status);

        auto *remote = new QGroupBox("远程调试参数");
        content->addWidget(remote);
        auto *params = new QFormLayout(remote);
        params->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        command = readOnly(directory + "\\$(TargetName).exe");
        workDir = readOnly(directory);
        machine = readOnly(server);
        machine->setObjectName("vsServer");
        params->addRow("远程命令", command);
        params->addRow("工作目录", workDir);
        params->addRow("远程服务器名称", machine);
        connection.addItem("不带身份验证的远程访问", "RemoteWithoutAuthentication");
        connection.addItem("带 Windows 身份验证的远程访问", "RemoteWithAuthentication");
        params->addRow("连接", &connection);
        detailsToggle.setCheckable(true);
        content->addWidget(&detailsToggle, 0, Qt::AlignLeft);
        details = new QWidget;
        auto *paths = new QFormLayout(details);
        paths->addRow("本地目录", readOnly(local));
        paths->addRow("方案路径", &solutionPath);
        paths->addRow("输出目录", &output);
        paths->addRow("VS 进程 PID", &pid);
        paths->addRow("调试器", new QLabel("远程 Windows 调试器"));
        solutionPath.setReadOnly(true);
        output.setReadOnly(true);
        content->addWidget(details);
        details->hide();
        content->addStretch();
        connect(&detailsToggle, &QPushButton::toggled, this, [this](bool expanded) {
            detailsToggle.setText(expanded ? "收起详细路径" : "查看详细路径");
            details->setVisible(expanded);
        });
        connect(&detailsToggle, &QPushButton::clicked, this, [this, scroll](bool expanded) {
            // 只在手动展开时滚动，自动提示路径不匹配时保留顶部机台信息。
            if (expanded) QTimer::singleShot(0, this, [this, scroll] {
                if (details->isVisible()) scroll->ensureWidgetVisible(details, 0, 4);
            });
        });
        auto *footer = new QHBoxLayout;
        auto *warning = new QLabel("无身份验证仅适用于可信隔离网络。");
        warning->setObjectName("vsWarning");
        warning->setWordWrap(true);
        footer->addWidget(warning, 1);
        connect(&connection, QOverload<int>::of(&QComboBox::currentIndexChanged),
                warning, [warning](int index) { warning->setVisible(index == 0); });
        apply.setObjectName("vsApplyButton");
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
        buttons->addButton(&apply, QDialogButtonBox::AcceptRole);
        cancel = buttons->button(QDialogButtonBox::Cancel);
        cancel->setText("取消");
        footer->addWidget(buttons);
        layout->addLayout(footer);
        const auto *screen = parent ? QGuiApplication::screenAt(parent->mapToGlobal(parent->rect().center()))
                                    : QGuiApplication::primaryScreen();
        const QSize preferred(680, 650);
        resize(screen ? preferred.boundedTo(screen->availableGeometry().size() - QSize(32, 48)) : preferred);
        connect(buttons, &QDialogButtonBox::rejected, this, &VsDebugDialog::reject);
        connect(&refresh, &QPushButton::clicked, this, [this] { run(false); });
        connect(&apply, &QPushButton::clicked, this, [this] { run(true); });
        const auto changed = QOverload<int>::of(&QComboBox::currentIndexChanged);
        connect(&solutions, changed, this, [this] { loadProjects(); });
        connect(&projects, changed, this, [this] { loadConfigs(); });
        connect(&configs, changed, this, [this] { loadPlatforms(); });
        connect(&platforms, changed, this, [this] { preview(); });
        connect(&process, &QProcess::started, this, [this] {
            process.write(payload);
            process.closeWriteChannel();
        });
        connect(&process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) finish("无法启动 Windows PowerShell。");
        });
        connect(&process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this, [this](int code, QProcess::ExitStatus exitStatus) {
            const auto result = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
            if (code || exitStatus != QProcess::NormalExit || result.isEmpty()) {
                finish(writing ? "写入结果未知，请检查 VS 项目属性。" : "读取失败或超时，请检查 PowerShell 和 VS 状态。");
            } else if (result.contains("error")) {
                finish(result.value("error").toString());
            } else if (writing) {
                if (result.value("applied").toBool()) accept();
                else finish("未确认保存结果，请核对 VS 属性。");
            } else {
                finish(QString());
                issues = result.value("issues").toString();
                loadSolutions(result.value("solutions").toArray());
            }
        });
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, this, [this] {
            // 写入过程中强制结束可能中断回滚，只限制枚举时间。
            if (!writing) process.kill();
            else status.setText("正在等待 VS 响应，请检查 VS 中是否有待处理的对话框。");
        });
        apply.setEnabled(false);
        if (discover) run(false);
    }

    void reject() override
    {
        if (writing) return;
        if (process.state() != QProcess::NotRunning) {
            disconnect(&process, nullptr, this, nullptr);
            process.kill();
            process.waitForFinished(1000);
        }
        RoundedDialog::reject();
    }

private:
    static QLineEdit *readOnly(const QString &text)
    {
        auto *edit = new QLineEdit(text);
        edit->setReadOnly(true);
        edit->setCursorPosition(0);
        edit->setToolTip(text);
        return edit;
    }

    static QString normalize(QString path)
    {
        path = QDir::fromNativeSeparators(path.trimmed());
        return path.isEmpty() ? QString() : QDir::cleanPath(path);
    }

    void loadSolutions(const QJsonArray &items)
    {
        const QSignalBlocker block(&solutions);
        solutions.clear();
        int best = -1, score = 0;
        for (const auto &item : items) {
            const auto entry = item.toObject();
            const QFileInfo file(entry.value("solution").toString());
            const QString instance = entry.value("instance").toString().section('.', -2);
            const QString version = instance.section('.', 0, 0);
            const QString year = version == "17" ? "2022" : version == "18" ? "2026"
                               : version == "16" ? "2019" : version;
            solutions.addItem(QString("%1  ·  VS %2  ·  PID %3  ·  %4")
                              .arg(file.fileName(), year, instance.section(':', -1), file.absolutePath()), entry);
            int rank = 0;
            const QString root = file.absolutePath() + "/";
            if (localDir.startsWith(root, Qt::CaseInsensitive)) rank = root.size();
            // 任一配置输出命中即可定位解决方案，不改变 VS 当前项目配置。
            for (const auto &project : entry.value("projects").toArray()) {
                for (const auto &option : project.toObject().value("options").toArray()) {
                    const auto dir = normalize(option.toObject().value("output").toString());
                    if (!dir.isEmpty() && !dir.compare(localDir, Qt::CaseInsensitive))
                        rank = localDir.size() + 1;
                }
            }
            if (rank > score) {
                best = solutions.count() - 1;
                score = rank;
            } else if (rank == score) {
                best = -1;
            }
        }
        solutions.setCurrentIndex(items.size() == 1 ? 0 : best);
        loadProjects();
    }

    void loadProjects()
    {
        const QSignalBlocker block(&projects);
        projects.clear();
        const auto entry = solutions.currentData().toJsonObject();
        solutionPath.setText(entry.value("solution").toString());
        solutionPath.setToolTip(solutionPath.text());
        pid.setText(entry.value("instance").toString().section(':', -1));
        solutions.setToolTip(solutions.currentText());
        int startup = -1, count = 0;
        for (const auto &item : entry.value("projects").toArray()) {
            const auto project = item.toObject();
            const bool selected = project.value("startup").toBool();
            projects.addItem(project.value("id").toString() + (selected ? "（启动项目）" : ""), project);
            if (selected) {
                startup = projects.count() - 1;
                ++count;
            }
        }
        projects.setCurrentIndex(count == 1 ? startup : -1);
        loadConfigs();
    }

    void loadConfigs()
    {
        const QSignalBlocker block(&configs);
        configs.clear();
        const auto project = projects.currentData().toJsonObject();
        projects.setToolTip(project.value("path").toString());
        const auto options = project.value("options").toArray();
        QString active = project.value("active").toString();
        bool found = false;
        for (const auto &item : options) {
            const auto name = item.toObject().value("name").toString();
            if (name == active) found = true;
            const auto config = name.section('|', 0, 0);
            if (configs.findText(config) < 0) configs.addItem(config);
        }
        if (!found) active = "Release|x64";
        configs.setCurrentText(active.section('|', 0, 0));
        loadPlatforms();
    }

    void loadPlatforms()
    {
        const QSignalBlocker block(&platforms);
        platforms.clear();
        const auto project = projects.currentData().toJsonObject();
        for (const auto &item : project.value("options").toArray()) {
            const auto name = item.toObject().value("name").toString();
            if (name.section('|', 0, 0) == configs.currentText())
                platforms.addItem(name.section('|', 1), item.toObject());
        }
        platforms.setCurrentText("x64");
        platforms.setCurrentText(project.value("active").toString().section('|', 1));
        preview();
    }

    void preview()
    {
        const auto option = platforms.currentData().toJsonObject();
        const QString dir = normalize(option.value("output").toString());
        output.setText(QDir::toNativeSeparators(dir));
        output.setToolTip(output.text());
        const bool matches = !dir.isEmpty() && !dir.compare(localDir, Qt::CaseInsensitive);
        const bool debugRelease = configs.currentText().contains("Debug", Qt::CaseInsensitive)
                               && localDir.contains("Release", Qt::CaseInsensitive);
        QString hint;
        apply.setEnabled(false);
        if (!solutions.count()) hint = "未找到已打开的 C++ 项目，请检查 VS 权限并刷新。";
        else if (solutions.currentIndex() < 0) hint = "无法唯一匹配本地目录，请选择解决方案。";
        else if (projects.currentIndex() < 0) hint = "无法确定唯一启动项目，请选择目标项目。";
        else if (!option.value("exe").toBool()) hint = "请选择有效的可执行程序项目及配置。";
        else if (!workDir->text().startsWith("\\\\" + machine->text() + "\\", Qt::CaseInsensitive)
                 || machine->text().isEmpty() || workDir->text().section('\\', 3, 3).isEmpty())
            hint = "请先设置有效的 UNC 共享目录。";
        else {
            apply.setEnabled(true);
            hint = matches ? "✓ 输出目录与本地同步目录一致。" : "输出目录不一致或无法解析，请核对配置和平台。";
            if (debugRelease) hint += " 当前为 Debug 配置，本地路径包含 Release。";
        }
        detailsToggle.setChecked(!option.isEmpty() && !matches);
        setStatus(issues.isEmpty() ? hint : hint + "\n" + issues,
                  apply.isEnabled() && matches && !debugRelease && issues.isEmpty() ? "vsMatched" : "vsWarning");
    }

    void setStatus(const QString &message, const QString &name)
    {
        status.setObjectName(name);
        status.style()->unpolish(&status);
        status.style()->polish(&status);
        status.setText(message);
    }

    void finish(const QString &message)
    {
        timeout.stop();
        writing = false;
        setBusy(false);
        apply.setEnabled(false);
        setStatus(message, "vsWarning");
    }

    void setBusy(bool busy)
    {
        for (auto *box : {static_cast<QComboBox *>(&solutions), &projects, &configs, &platforms, &connection})
            box->setEnabled(!busy);
        refresh.setEnabled(!busy);
        cancel->setEnabled(!writing);
        apply.setEnabled(false);
    }

    void run(bool save)
    {
        if (process.state() != QProcess::NotRunning || (save && !apply.isEnabled())) return;
        QFile script(":/vs-debug.ps1");
        if (!script.open(QIODevice::ReadOnly)) return finish("无法读取 VS 自动化脚本。");
        const auto source = QString::fromUtf8(script.readAll());
        const QByteArray encoded(reinterpret_cast<const char *>(source.utf16()), source.size() * 2);
        QJsonObject request;
        if (save) {
            request = projects.currentData().toJsonObject();
            request.remove("options");
            const auto entry = solutions.currentData().toJsonObject();
            request.insert("instance", entry.value("instance"));
            request.insert("solution", entry.value("solution"));
            request.insert("config", platforms.currentData().toJsonObject().value("name"));
            request.insert("command", command->text());
            request.insert("directory", workDir->text());
            request.insert("server", machine->text());
            request.insert("connection", connection.currentData().toString());
        }
        payload = QJsonDocument(request).toJson(QJsonDocument::Compact).toBase64() + '\n';
        writing = save;
        setBusy(true);
        setStatus(save ? "正在保存并核对调试属性…" : "正在读取已打开的 VS 解决方案…", "vsBusy");
#ifdef Q_OS_WIN
        process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
            args->flags |= CREATE_NO_WINDOW;
        });
#endif
        timeout.start(30000);
        const auto exe = qEnvironmentVariable("SystemRoot") + "/System32/WindowsPowerShell/v1.0/powershell.exe";
        process.start(exe, {"-NoProfile", "-NonInteractive", "-STA", "-EncodedCommand",
                            QString::fromLatin1(encoded.toBase64())});
    }

    QString localDir, issues;
    class SolutionCombo : public QComboBox
    {
        void paintEvent(QPaintEvent *) override
        {
            // 下拉列表保留 PID 和路径，收起时只显示方案名和 VS 版本。
            QStyleOptionComboBox option;
            initStyleOption(&option);
            option.currentText = option.currentText.section("  ·  PID ", 0, 0);
            QStylePainter painter(this);
            painter.drawComplexControl(QStyle::CC_ComboBox, option);
            painter.drawControl(QStyle::CE_ComboBoxLabel, option);
        }
    };
    SolutionCombo solutions;
    QComboBox projects, configs, platforms, connection;
    QLineEdit solutionPath, output;
    QLineEdit *command, *workDir, *machine;
    QLabel status, pid;
    QWidget *details;
    QPushButton detailsToggle{"查看详细路径"};
    QPushButton refresh{"刷新"}, apply{"应用"};
    QPushButton *cancel;
    QProcess process;
    QTimer timeout;
    QByteArray payload;
    bool writing = false;
};
