#pragma once

#include <QString>
#include <QStringList>

class QDialog;
class QWidget;

namespace RemoteTroubleshoot {

struct Context
{
    QString id;          // 结构化问题标识，例如 "rpc_firewall_blocked"
    QString server;      // 目标主机名或 IP，例如 "DESKTOP-KSD5IOF"
    QString phase;       // 失败时所处阶段
    QString errorCode;   // 展示用错误码，例如 "0x80070032 (50)"
    QString rawMessage;  // 原始简短报错信息
};

struct Entry
{
    QString id;
    QString title;
    QString where;
    QString summary;
    QStringList steps;
    QString commandLabel;
    QString command;     // 已替换 {{SERVER}} 占位符的纯文本修复命令
    QString note;
};

// 根据脚本返回标识、错误码和消息推断最匹配的问题标识。
QString inferId(const QString &explicitId, qint64 hresult, const QString &message);

// 格式化 HRESULT / Win32 错误码，供界面摘要区显示。
QString formatErrorCode(qint64 hresult);

// 从内置 UTF-8 资源解析指定问题条目（自动填充 {{SERVER}}，未命中时回退 generic_remote_error）。
Entry resolveEntry(const Context &context);

// 仅渲染当前单个问题的离线 HTML（动态内容全部 HTML 转义）。
QString renderHtml(const Entry &entry, const Context &context);

// 创建单问题处理弹窗（RoundedDialog，支持一键复制修复命令）。
QDialog *createDialog(const Context &context, QWidget *parent = nullptr);

// 以模态方式显示单问题处理页。
void show(const Context &context, QWidget *parent = nullptr);

}
