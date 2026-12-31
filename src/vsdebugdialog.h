#pragma once

#include "roundedwindow.h"
#include <QCheckBox>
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
#include <QTableWidget>
#include <QHeaderView>
#include <QTimer>
#include <QElapsedTimer>
#include <QSignalBlocker>
#include <QStylePainter>
#include <QStyleOptionComboBox>

class VsDebugDialog final : public RoundedDialog
{
    friend class SyncTests;
    friend class VsAttachDialog;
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
        auto *deployRow = new QWidget;
        auto *deployLayout = new QHBoxLayout(deployRow);
        deployLayout->setContentsMargins(0, 0, 0, 0);
        deployLayout->setSpacing(8);
        deployCheck.setObjectName("vsDeployCheck");
        deployCheck.setChecked(false);
        const QString deployTip = QStringLiteral(
            "勾选后会改写 VS 项目的「部署目录」，VS 启动调试时会把生成文件复制到该目录，可能与同步工具的拷贝重复；"
            "不勾选则保留项目原有设置（勾选后留空可清空误填的原值）。");
        deployCheck.setToolTip(deployTip);
        deployDir = new QLineEdit;
        deployDir->setObjectName("vsDeployDir");
        deployDir->setPlaceholderText(QStringLiteral("（项目未设置）"));
        deployDir->setReadOnly(true);
        deployDir->setEnabled(false);
        deployDir->setToolTip(deployTip);
        deployLayout->addWidget(&deployCheck);
        deployLayout->addWidget(deployDir, 1);
        params->addRow("部署目录", deployRow);
        connect(&deployCheck, &QCheckBox::toggled, this, [this](bool checked) {
            deployDir->setReadOnly(!checked);
            deployDir->setEnabled(!busyState && checked);
            if (checked) {
                if (deployDir->text().trimmed().isEmpty()) {
                    deployDir->setText(workDir->text());
                }
                deployDir->setFocus();
                deployDir->selectAll();
            } else {
                deployDir->setText(originalDeployDir);
            }
        });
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
        populateSolutions(solutions, items, localDir);
        loadProjects();
    }

    static void populateSolutions(QComboBox &solutions, const QJsonArray &items, const QString &localDir)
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
        originalDeployDir = option.value("deploymentDirectory").toString();
        if (!deployCheck.isChecked()) {
            deployDir->setText(originalDeployDir);
            deployDir->setToolTip(originalDeployDir.isEmpty() ? deployCheck.toolTip() : originalDeployDir);
        }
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
        busyState = busy;
        for (auto *box : {static_cast<QComboBox *>(&solutions), &projects, &configs, &platforms, &connection})
            box->setEnabled(!busy);
        deployCheck.setEnabled(!busy);
        if (deployDir) deployDir->setEnabled(!busy && deployCheck.isChecked());
        refresh.setEnabled(!busy);
        cancel->setEnabled(!writing);
        apply.setEnabled(false);
    }

    static bool startWorker(QProcess &worker, QByteArray &data, bool persistent)
    {
        QFile script(":/vs-debug.ps1");
        if (!script.open(QIODevice::ReadOnly)) return false;
        // 脚本和请求通过标准输入分行传入，避免超过 Windows 命令行长度限制。
        data.prepend(script.readAll().toBase64() + '\n');
        // Qt 5.12 传入 FILE_FLAG_OVERLAPPED 句柄，Console.ReadLine 在等待下一个请求时可能挂起。
        QString command = "$ProgressPreference='SilentlyContinue';"
                          "Add-Type -Name Pipe -Namespace Vs -MemberDefinition '"
                          "[System.Runtime.InteropServices.DllImport(\"kernel32.dll\")] public static extern IntPtr GetStdHandle(int n);';"
                          "$h=[Microsoft.Win32.SafeHandles.SafeFileHandle]::new([Vs.Pipe]::GetStdHandle(-10),$false);"
                          "$f=[IO.FileStream]::new($h,[IO.FileAccess]::Read,4096,$true);"
                          "$reader=[IO.StreamReader]::new($f,[Text.Encoding]::ASCII);"
                          "$s=[scriptblock]::Create([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($reader.ReadLine())));";
        command += persistent ? "while ($null -ne ($line=$reader.ReadLine())) { & $s $line }"
                              : "& $s ($reader.ReadLine())";
        const QByteArray encoded(reinterpret_cast<const char *>(command.utf16()), command.size() * 2);
#ifdef Q_OS_WIN
        worker.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
            args->flags |= CREATE_NO_WINDOW;
        });
#endif
        worker.start(qEnvironmentVariable("SystemRoot") + "/System32/WindowsPowerShell/v1.0/powershell.exe",
                     {"-NoProfile", "-NonInteractive", "-STA", "-EncodedCommand", QString::fromLatin1(encoded.toBase64())});
        return true;
    }

    QJsonObject buildSaveRequest() const
    {
        QJsonObject request = projects.currentData().toJsonObject();
        request.remove("options");
        const auto entry = solutions.currentData().toJsonObject();
        request.insert("instance", entry.value("instance"));
        request.insert("solution", entry.value("solution"));
        request.insert("config", platforms.currentData().toJsonObject().value("name"));
        request.insert("command", command->text());
        request.insert("directory", workDir->text());
        request.insert("server", machine->text());
        request.insert("connection", connection.currentData().toString());
        request.insert("setDeployment", deployCheck.isChecked());
        if (deployCheck.isChecked() && deployDir) {
            request.insert("deploymentDirectory", deployDir->text().trimmed());
        }
        return request;
    }

    void run(bool save)
    {
        if (process.state() != QProcess::NotRunning || (save && !apply.isEnabled())) return;
        QJsonObject request;
        if (save) {
            request = buildSaveRequest();
        }
        payload = QJsonDocument(request).toJson(QJsonDocument::Compact).toBase64() + '\n';
        writing = save;
        setBusy(true);
        setStatus(save ? "正在保存并核对调试属性…" : "正在读取已打开的 VS 解决方案…", "vsBusy");
        timeout.start(30000);
        if (!startWorker(process, payload, false)) finish("无法读取 VS 自动化脚本。");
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
    QCheckBox deployCheck{"设置部署目录"};
    QLineEdit *deployDir = nullptr;
    QString originalDeployDir;
    bool busyState = false;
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

class VsAttachDialog final : public RoundedDialog
{
    friend class SyncTests;
public:
    VsAttachDialog(QWidget *parent, const QString &host, const QString &server,
                   const QString &local, bool quick, bool discover = true,
                   bool enableMemMonByDefault = false)
        : RoundedDialog(parent), machine(server), directory(VsDebugDialog::normalize(local)), automatic(quick)
    {
        setWindowTitle(enableMemMonByDefault ? "快速附加并监控内存" : "附加到远程进程");
        resize(730, 510);
        auto *layout = new QVBoxLayout(this);
        auto *form = new QFormLayout;
        layout->addLayout(form);
        form->addRow("远程主机", VsDebugDialog::readOnly(host + "  ·  " + machine));
        form->addRow("解决方案", &solutions);
        form->addRow("调试方式", new QLabel("本机代码 (Native)  ·  不带身份验证，仅用于可信隔离网络"));
        auto *bar = new QHBoxLayout;
        search.setPlaceholderText("搜索进程名称、路径或 PID");
        bar->addWidget(&search);
        bar->addWidget(&refresh);
        bar->addWidget(&reload);
        bar->addWidget(&stop);
        layout->addLayout(bar);
        table.setColumnCount(3);
        table.setHorizontalHeaderLabels({"进程名称", "PID", "VS 返回的路径或名称"});
        table.setColumnWidth(0, 235);
        table.setColumnWidth(1, 85);
        table.horizontalHeader()->setStretchLastSection(true);
        table.verticalHeader()->hide();
        table.setEditTriggers(QAbstractItemView::NoEditTriggers);
        table.setSelectionBehavior(QAbstractItemView::SelectRows);
        table.setSelectionMode(QAbstractItemView::SingleSelection);
        layout->addWidget(&table);
        status.setWordWrap(true);
        status.setTextFormat(Qt::PlainText);
        layout->addWidget(&status);
        auto *memRow = new QHBoxLayout;
        memMonCheck.setObjectName(QStringLiteral("vsAttachMemMonCheck"));
        memMonCheck.setChecked(enableMemMonByDefault);
        memMonCheck.setToolTip(QStringLiteral(
            "勾选后，VS 远程附加成功的瞬间将自动打开内存监控窗口并直接跟踪该进程，无需再次选择主机和进程。"));
        memMonEngine.setObjectName(QStringLiteral("vsAttachMemMonEngine"));
        memMonEngine.addItem(QStringLiteral("精准定位（64KB 泊松无偏采样 · 推荐）"), 1);
        memMonEngine.addItem(QStringLiteral("零侵入只读（仅曲线与内存构成 · 不注入）"), 0);
        memMonEngine.setEnabled(memMonCheck.isChecked());
        memMonEngine.setToolTip(QStringLiteral(
            "默认推荐「精准定位（64KB 泊松无偏采样）」，同时覆盖小块堆与大块内存，启停时请保持目标进程处于运行态；\n"
            "如仅观察宏观趋势或长时间断在断点上，可选「零侵入只读」。"));
        connect(&memMonCheck, &QCheckBox::toggled, &memMonEngine, &QComboBox::setEnabled);
        memRow->addWidget(&memMonCheck);
        memRow->addWidget(&memMonEngine, 1);
        layout->addLayout(memRow);
        auto *buttons = new QDialogButtonBox;
        buttons->addButton(&attach, QDialogButtonBox::AcceptRole);
        buttons->addButton(QDialogButtonBox::Cancel);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &VsAttachDialog::reject);
        connect(&reload, &QPushButton::clicked, this, [this] { run("discover"); });
        connect(&stop, &QPushButton::clicked, this, [this] {
            if (action != "discover" && action != "list") return;
            cancelled = true;
            process.kill();
        });
        connect(&refresh, &QPushButton::clicked, this, [this] { run("list"); });
        connect(&solutions, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
                [this](int i) {
                    if (i < 0) return;
                    table.setRowCount(0);
                    search.clear();
                    run("list");
                });
        connect(&search, &QLineEdit::textChanged, this, [this] { filter(); });
        connect(&table, &QTableWidget::itemSelectionChanged, this, [this] { updateButtons(); });
        connect(&attach, &QPushButton::clicked, this, [this] { run("attach"); });
        connect(&table, &QTableWidget::cellDoubleClicked, this, [this] { run("attach"); });
        connect(&process, &QProcess::started, this, [this] { process.write(payload); });
        connect(&ticker, &QTimer::timeout, this, [this] {
            status.setText(progress + QString("  %1 秒").arg(elapsed.elapsed() / 1000.0, 0, 'f', 1));
        });
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, this, [this] {
            if (action == "attach") progress = "等待 VS 确认，请检查 VS 中的对话框。";
            else process.kill();
        });
        connect(&process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) finish("无法启动 Windows PowerShell。");
        });
        connect(&process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this, [this] {
            process.readAllStandardOutput();
            if (action.isEmpty()) return;
            if (cancelled) return finish("已取消刷新。");
            finish(action == "attach" ? "附加结果未知，请检查 VS。" : "读取失败或超时，请检查 VS 和远程调试器。");
        });
        connect(&process, &QProcess::readyReadStandardOutput, this, [this] {
            // 每次只允许一个请求。输出可能拆成多个管道数据块，收到换行才解析。
            response += process.readAllStandardOutput();
            if (!response.endsWith('\n') || action.isEmpty() || cancelled) return;
            const auto result = QJsonDocument::fromJson(response).object();
            if (result.isEmpty()) return finish("无法解析 VS 返回的数据。");
            if (result.contains("error")) return finish(result.value("error").toString());
            const auto completed = action;
            action.clear();
            timeout.stop();
            ticker.stop();
            if (completed == "discover") {
                const auto previous = solutions.currentData().toJsonObject();
                const QSignalBlocker block(&solutions);
                VsDebugDialog::populateSolutions(solutions, result.value("solutions").toArray(), directory);
                bool retained = false;
                for (int i = 0; i < solutions.count(); ++i) {
                    const auto entry = solutions.itemData(i).toJsonObject();
                    if (entry.value("instance") == previous.value("instance")
                        && entry.value("solution") == previous.value("solution")) {
                        solutions.setCurrentIndex(i);
                        retained = true;
                        break;
                    }
                }
                if (!retained) {
                    table.setRowCount(0);
                    validList = false;
                    search.clear();
                }
                if (!result.value("issues").toString().isEmpty()) automatic = false;
                if (initial && solutions.currentIndex() >= 0) run("list");
                else if (solutions.currentIndex() >= 0) finish("已更新 VS 实例。点击「刷新进程」重新查询机台。");
                else finish(solutions.count() ? "请选择解决方案。" : "未找到可用 C++ 工程，请检查 VS 权限并刷新。");
            } else if (completed == "list") {
                showProcesses(result.value("rows").toArray(), result.value("target").toString());
            } else if (result.value("attached").toBool()) accept();
            else finish("未确认附加结果，请检查 VS。");
        });
        updateButtons();
        if (discover) {
            initial = true;
            run("discover");
        }
    }

    ~VsAttachDialog() override
    {
        disconnect(&process, nullptr, this, nullptr);
        process.closeWriteChannel();
        if (process.state() != QProcess::NotRunning && !process.waitForFinished(100)) {
            process.kill();
            process.waitForFinished(1000);
        }
    }

    QString attachedProcessName() const { return attachedName; }
    quint32 attachedPid() const { return attachedPidValue; }
    QString attachedProcessPath() const { return attachedPathValue; }
    bool shouldStartMemMonitor() const { return memMonCheck.isChecked(); }
    bool usePoissonHookForMemMonitor() const { return memMonEngine.currentData().toInt() == 1; }

    void reject() override
    {
        if (action == "attach") return;
        if (process.state() != QProcess::NotRunning) {
            disconnect(&process, nullptr, this, nullptr);
            process.kill();
            process.waitForFinished(1000);
        }
        RoundedDialog::reject();
    }

private:
    void updateButtons()
    {
        const bool idle = action.isEmpty();
        solutions.setEnabled(idle);
        reload.setEnabled(idle);
        stop.setVisible(action == "list" || action == "discover");
        refresh.setEnabled(idle && solutions.currentIndex() >= 0);
        table.setEnabled(idle);
        search.setEnabled(idle);
        const int row = table.currentRow();
        attach.setEnabled(idle && validList && solutions.currentIndex() >= 0 && row >= 0 && !table.isRowHidden(row)
                          && table.item(row, 0) && table.item(row, 0)->isSelected());
    }

    void filter()
    {
        const QString needle = search.text().trimmed();
        for (int i = 0; i < table.rowCount(); ++i) {
            const auto row = table.item(i, 0)->data(Qt::UserRole).toJsonObject();
            table.setRowHidden(i, !row.value("path").toString().contains(needle, Qt::CaseInsensitive)
                               && !QString::number(row.value("number").toInt()).contains(needle));
        }
        updateButtons();
    }

    void showProcesses(const QJsonArray &rows, const QString &target)
    {
        validList = true;
        table.setUpdatesEnabled(false);
        table.setRowCount(0);
        int matches = 0;
        for (bool preferred : {true, false}) {
            for (const auto &value : rows) {
                const auto row = value.toObject();
                if (row.value("recommended").toBool() != preferred) continue;
                const int i = table.rowCount();
                table.insertRow(i);
                auto *name = new QTableWidgetItem(row.value("name").toString());
                name->setData(Qt::UserRole, row);
                if (preferred) {
                    ++matches;
                    name->setText("★ " + name->text());
                    auto font = name->font();
                    font.setBold(true);
                    name->setFont(font);
                }
                table.setItem(i, 0, name);
                table.setItem(i, 1, new QTableWidgetItem(QString::number(row.value("number").toInt())));
                const auto path = row.value("path").toString();
                auto *item = new QTableWidgetItem(path);
                item->setToolTip(path);
                table.setItem(i, 2, item);
            }
        }
        filter();
        table.setUpdatesEnabled(true);
        if (matches == 1 && !table.isRowHidden(0)) table.selectRow(0);
        updateButtons();
        if (automatic && matches == 1 && attach.isEnabled()) return run("attach");
        finish(rows.isEmpty() ? "没有可附加的进程。"
               : target.isEmpty() ? "未识别启动项目的 EXE，请手动选择进程。"
               : QString("启动目标 %1，匹配 %2 个进程。%3").arg(target).arg(matches)
                 .arg(matches > 1 ? "请核对 PID 和路径后选择。" : "双击进程即可附加。"));
    }

    void finish(const QString &message)
    {
        automatic = false;
        initial = false;
        action.clear();
        timeout.stop();
        ticker.stop();
        status.setText(message + (!validList && table.rowCount() ? "  列表为上次结果，请重新刷新进程。" : QString()));
        updateButtons();
    }

    void run(const QString &operation)
    {
        if (!action.isEmpty()) return;
        if (operation == "attach" && !attach.isEnabled()) return;
        QJsonObject request{{"action", operation}};
        action = operation;
        response.clear();
        cancelled = false;
        if (operation != "discover") {
            validList = false;
            const auto entry = solutions.currentData().toJsonObject();
            request.insert("instance", entry.value("instance"));
            request.insert("solution", entry.value("solution"));
            request.insert("server", machine);
        }
        if (operation == "attach") {
            const auto row = table.item(table.currentRow(), 0)->data(Qt::UserRole).toJsonObject();
            attachedName = row.value("name").toString();
            attachedPidValue = static_cast<quint32>(row.value("number").toInt());
            attachedPathValue = row.value("path").toString();
            request.insert("number", row.value("number"));
            request.insert("path", row.value("path"));
            request.insert("quick", automatic);
        }
        payload = QJsonDocument(request).toJson(QJsonDocument::Compact).toBase64() + '\n';
        updateButtons();
        progress = operation == "discover" ? "正在读取 VS 解决方案…"
                   : operation == "list" ? "正在连接机台并获取进程…" : "正在核对并附加进程…";
        status.setText(progress);
        elapsed.start();
        ticker.start(200);
        timeout.start(30000);
        if (process.state() == QProcess::Running) process.write(payload);
        else if (!VsDebugDialog::startWorker(process, payload, true)) finish("无法读取 VS 自动化脚本。");
    }

    QString machine, directory, action;
    QString attachedName, attachedPathValue;
    quint32 attachedPidValue = 0;
    QByteArray response;
    QString progress;
    bool initial = false, cancelled = false, validList = false;
    QElapsedTimer elapsed;
    QTimer ticker;
    QPushButton stop{"取消刷新"};
    bool automatic;
    QComboBox solutions;
    QTableWidget table;
    QLineEdit search;
    QLabel status;
    QCheckBox memMonCheck{"附加成功后同步开启内存泄漏监控"};
    QComboBox memMonEngine;
    QPushButton reload{"刷新 VS"}, refresh{"刷新进程"}, attach{"附加"};
    QProcess process;
    QTimer timeout;
    QByteArray payload;
};
