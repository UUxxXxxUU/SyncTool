#pragma execution_character_set("utf-8")
#include "remotetroubleshoot.h"
#include "roundedwindow.h"

#include <QApplication>
#include <QClipboard>
#include <QFile>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QPushButton>
#include <QScreen>
#include <QTextBrowser>
#include <QVBoxLayout>
#include <memory>

namespace RemoteTroubleshoot {

namespace {

QString applyServerPlaceholder(QString text, const QString &server)
{
    const QString replacement = server.trimmed().isEmpty() ? QStringLiteral("<目标主机>") : server.trimmed();
    return text.replace(QStringLiteral("{{SERVER}}"), replacement);
}

QJsonArray loadCatalogItems()
{
    QFile file(QStringLiteral(":/remote-troubleshoot.json"));
    if (!file.open(QIODevice::ReadOnly)) return {};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    return doc.object().value(QStringLiteral("items")).toArray();
}

Entry parseEntry(const QJsonObject &obj, const QString &server)
{
    Entry entry;
    entry.id = obj.value(QStringLiteral("id")).toString();
    entry.title = applyServerPlaceholder(obj.value(QStringLiteral("title")).toString(), server);
    entry.where = applyServerPlaceholder(obj.value(QStringLiteral("where")).toString(), server);
    entry.summary = applyServerPlaceholder(obj.value(QStringLiteral("summary")).toString(), server);
    for (const QJsonValue &step : obj.value(QStringLiteral("steps")).toArray()) {
        const QString text = applyServerPlaceholder(step.toString().trimmed(), server);
        if (!text.isEmpty()) entry.steps.append(text);
    }
    entry.commandLabel = applyServerPlaceholder(obj.value(QStringLiteral("commandLabel")).toString(), server);
    entry.command = applyServerPlaceholder(obj.value(QStringLiteral("command")).toString(), server);
    entry.note = applyServerPlaceholder(obj.value(QStringLiteral("note")).toString(), server);
    return entry;
}

} // namespace

QString formatErrorCode(qint64 hresult)
{
    if (hresult == 0) return {};
    const quint32 raw = static_cast<quint32>(hresult);
    const quint32 win32 = raw & 0xffffu;
    const QString hex = QStringLiteral("0x%1").arg(raw, 8, 16, QLatin1Char('0')).toUpper();
    if (win32 != 0 && (raw & 0xffff0000u) == 0x80070000u) {
        return QStringLiteral("%1 (Win32 %2)").arg(hex).arg(win32);
    }
    return hex;
}

QString inferId(const QString &explicitId, qint64 hresult, const QString &message)
{
    const QString trimmed = explicitId.trimmed();
    if (!trimmed.isEmpty()) return trimmed;

    const quint32 win32 = static_cast<quint32>(hresult) & 0xffffu;
    if (win32 == 50u || win32 == 1722u || message.contains(QStringLiteral("0x80070032"))
        || message.contains(QStringLiteral("0x800706BA"))
        || message.contains(QStringLiteral("不支持该请求"))
        || message.contains(QStringLiteral("RPC 服务器不可用"))) {
        return QStringLiteral("rpc_firewall_blocked");
    }
    if (win32 == 1219u || message.contains(QStringLiteral("1219"))
        || message.contains(QStringLiteral("Multiple connections to a server"))
        || message.contains(QStringLiteral("不允许一个用户使用一个以上用户名"))) {
        return QStringLiteral("credential_conflict_1219");
    }
    if (win32 == 5u || message.contains(QStringLiteral("0x80070005"))
        || message.contains(QStringLiteral("拒绝访问"))) {
        return QStringLiteral("access_denied_uac");
    }
    if (win32 == 1326u || message.contains(QStringLiteral("0x8007052E"))
        || message.contains(QStringLiteral("用户名或密码"))
        || message.contains(QStringLiteral("未知的用户名或错误密码"))) {
        return QStringLiteral("bad_credentials");
    }
    if (win32 == 53u || win32 == 67u || message.contains(QStringLiteral("0x80070035"))
        || message.contains(QStringLiteral("找不到网络路径"))
        || message.contains(QStringLiteral("找不到网络名"))) {
        return QStringLiteral("admin_share_unreachable");
    }
    if (message.contains(QStringLiteral("桌面账号")) || message.contains(QStringLiteral("实际登录 Windows 的用户账号"))) {
        return QStringLiteral("startup_account_invalid");
    }
    if (message.contains(QStringLiteral("旧后台调试器")) || message.contains(QStringLiteral("调试器正在运行"))
        || message.contains(QStringLiteral("已有远程部署任务正在运行"))) {
        return QStringLiteral("debugger_busy_or_port");
    }
    if (message.contains(QStringLiteral("安装包")) || message.contains(QStringLiteral("安装器失败"))
        || message.contains(QStringLiteral("数字签名")) || message.contains(QStringLiteral("相同架构"))
        || message.contains(QStringLiteral("msvsmon.exe"))) {
        return QStringLiteral("installer_or_binary_failed");
    }
    if (message.contains(QStringLiteral("未写入结果")) || message.contains(QStringLiteral("未返回有效结果"))
        || message.contains(QStringLiteral("等待超过 20 分钟"))) {
        return QStringLiteral("remote_task_no_result");
    }
    return QStringLiteral("generic_remote_error");
}

Entry resolveEntry(const Context &context)
{
    const QString targetId = context.id.trimmed().isEmpty()
        ? QStringLiteral("generic_remote_error") : context.id.trimmed();
    const QJsonArray items = loadCatalogItems();
    QJsonObject fallback;
    for (const QJsonValue &val : items) {
        const QJsonObject obj = val.toObject();
        const QString id = obj.value(QStringLiteral("id")).toString();
        if (id == targetId) return parseEntry(obj, context.server);
        if (id == QStringLiteral("generic_remote_error")) fallback = obj;
    }
    if (!fallback.isEmpty()) return parseEntry(fallback, context.server);
    Entry empty;
    empty.id = targetId;
    empty.title = QStringLiteral("远程部署操作失败");
    empty.summary = QStringLiteral("请结合下方错误信息与诊断日志核对远程主机状态。");
    return empty;
}

QString renderHtml(const Entry &entry, const Context &context)
{
    QString html;
    html += QStringLiteral(
        "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"UTF-8\"></head>"
        "<body style=\"font-family:'Microsoft YaHei','Segoe UI',sans-serif;font-size:13.5px;"
        "line-height:1.65;color:#1F2937;margin:8px 10px;\">");
    html += QStringLiteral("<h2 style=\"margin:0 0 8px 0;font-size:16px;color:#0F172A;\">%1</h2>")
        .arg(entry.title.toHtmlEscaped());
    if (!entry.where.isEmpty()) {
        html += QStringLiteral(
            "<p style=\"margin:0 0 10px 0;padding:6px 10px;background:#EFF6FF;"
            "border-left:3px solid #2563EB;color:#1E40AF;font-weight:600;\">%1</p>")
            .arg(entry.where.toHtmlEscaped());
    }

    QStringList metaRows;
    if (!context.server.trimmed().isEmpty()) {
        metaRows << QStringLiteral("<b>目标主机：</b>%1").arg(context.server.trimmed().toHtmlEscaped());
    }
    if (!context.phase.trimmed().isEmpty()) {
        metaRows << QStringLiteral("<b>发生阶段：</b>%1").arg(context.phase.trimmed().toHtmlEscaped());
    }
    if (!context.errorCode.trimmed().isEmpty()) {
        metaRows << QStringLiteral("<b>错误码：</b><code>%1</code>").arg(context.errorCode.trimmed().toHtmlEscaped());
    }
    if (!metaRows.isEmpty()) {
        html += QStringLiteral(
            "<div style=\"margin:0 0 12px 0;padding:8px 10px;background:#F8FAFC;"
            "border:1px solid #E2E8F0;font-size:12.5px;color:#475569;\">%1</div>")
            .arg(metaRows.join(QStringLiteral("<br>")));
    }

    if (!entry.summary.isEmpty()) {
        html += QStringLiteral("<h3 style=\"margin:12px 0 4px 0;font-size:14px;color:#0F172A;\">原因说明</h3>");
        html += QStringLiteral("<p style=\"margin:0 0 10px 0;\">%1</p>").arg(entry.summary.toHtmlEscaped());
    }

    if (!entry.steps.isEmpty()) {
        html += QStringLiteral("<h3 style=\"margin:12px 0 4px 0;font-size:14px;color:#0F172A;\">处理步骤</h3>");
        html += QStringLiteral("<ol style=\"margin:4px 0 10px 18px;padding:0;\">");
        for (const QString &step : entry.steps) {
            html += QStringLiteral("<li style=\"margin:4px 0;\">%1</li>").arg(step.toHtmlEscaped());
        }
        html += QStringLiteral("</ol>");
    }

    if (!entry.command.isEmpty()) {
        if (!entry.commandLabel.isEmpty()) {
            html += QStringLiteral("<h3 style=\"margin:12px 0 4px 0;font-size:14px;color:#0F172A;\">%1</h3>")
                .arg(entry.commandLabel.toHtmlEscaped());
        }
        html += QStringLiteral(
            "<pre style=\"margin:4px 0 10px 0;padding:10px 12px;background:#0F172A;color:#E2E8F0;"
            "font-family:Consolas,'Courier New',monospace;font-size:12px;white-space:pre-wrap;\">%1</pre>")
            .arg(entry.command.toHtmlEscaped());
    }

    if (!entry.note.isEmpty()) {
        html += QStringLiteral("<p style=\"margin:8px 0 0 0;font-size:12.5px;color:#64748B;\">提示：%1</p>")
            .arg(entry.note.toHtmlEscaped());
    }

    if (!context.rawMessage.trimmed().isEmpty()) {
        html += QStringLiteral(
            "<hr style=\"border:none;border-top:1px solid #E2E8F0;margin:14px 0 8px 0;\">"
            "<div style=\"font-size:12px;color:#64748B;\"><b>原始报错：</b>%1</div>")
            .arg(context.rawMessage.trimmed().toHtmlEscaped().replace(QStringLiteral("\n"), QStringLiteral("<br>")));
    }

    html += QStringLiteral("</body></html>");
    return html;
}

QDialog *createDialog(const Context &context, QWidget *parent)
{
    const Entry entry = resolveEntry(context);
    auto *dialog = new RoundedDialog(parent);
    dialog->setObjectName(QStringLiteral("remoteTroubleshootDialog"));
    dialog->setWindowTitle(QStringLiteral("问题处理 — %1").arg(entry.title));
    QSize targetSize(680, entry.command.isEmpty() ? 460 : 560);
    if (QScreen *screen = parent ? QGuiApplication::screenAt(parent->frameGeometry().center())
                                 : QGuiApplication::primaryScreen()) {
        targetSize = targetSize.boundedTo(screen->availableGeometry().size() - QSize(32, 48));
    }
    dialog->resize(targetSize);

    auto *layout = new QVBoxLayout(dialog);
    auto *browser = new QTextBrowser(dialog);
    browser->setObjectName(QStringLiteral("troubleshootBrowser"));
    browser->setOpenExternalLinks(false);
    browser->setHtml(renderHtml(entry, context));
    layout->addWidget(browser, 1);

    auto *footer = new QHBoxLayout;
    auto *copyHint = new QLabel(dialog);
    copyHint->setObjectName(QStringLiteral("troubleshootCopyHint"));
    copyHint->setProperty("role", QStringLiteral("muted"));
    footer->addWidget(copyHint, 1);

    if (!entry.command.isEmpty()) {
        auto *copyButton = new QPushButton(QStringLiteral("复制修复命令"), dialog);
        copyButton->setObjectName(QStringLiteral("copyTroubleshootCommandButton"));
        const QString command = entry.command;
        QObject::connect(copyButton, &QPushButton::clicked, dialog, [command, copyHint]() {
            QApplication::clipboard()->setText(command);
            copyHint->setText(QStringLiteral("已复制修复命令，请按步骤粘贴执行。"));
        });
        footer->addWidget(copyButton);
    }

    auto *closeButton = new QPushButton(QStringLiteral("关闭"), dialog);
    closeButton->setObjectName(QStringLiteral("closeTroubleshootButton"));
    closeButton->setDefault(true);
    QObject::connect(closeButton, &QPushButton::clicked, dialog, &QDialog::accept);
    footer->addWidget(closeButton);
    layout->addLayout(footer);
    return dialog;
}

void show(const Context &context, QWidget *parent)
{
    std::unique_ptr<QDialog> dialog(createDialog(context, parent));
    dialog->exec();
}

} // namespace RemoteTroubleshoot
