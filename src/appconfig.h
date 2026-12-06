#pragma once

#include <QDateTime>
#include <QString>
#include <QStringList>
#include <QVector>

// 远程主机配置项。
struct HostEntry
{
    QString id;
    QString name;
    QString sharePath;
    QString username;
    QString password;
    bool enabled = true;
    QDateTime lastSyncUtc;
};

// 路径同时相对于本地和远端 Release 目录；空类型列表表示全部文件。
struct SyncRule
{
    QString relativePath;
    QStringList fileTypes;
    bool enabled = true;

    bool operator==(const SyncRule &other) const
    {
        return relativePath == other.relativePath && fileTypes == other.fileTypes && enabled == other.enabled;
    }
    bool operator!=(const SyncRule &other) const { return !(*this == other); }
};

struct ShortcutBinding
{
    QString action;
    QString keys;
    bool global = false;
    bool operator==(const ShortcutBinding &other) const
    {
        return action == other.action && keys == other.keys && global == other.global;
    }
};

enum class CopyEngine { Robocopy, Rclone, FastCopy };

// 应用持久化配置。
struct AppConfig
{
    QString releaseDir;
    QStringList fileTypes;
    QStringList selectedFileTypes;
    QStringList excludedFilePatterns;
    QVector<SyncRule> syncRules;
    bool autoSync = true;
    bool startWithSystem = false;
    bool checkUpdatesOnStartup = false;
    bool silentUpdate = false;
    int scanIntervalSeconds = 5;
    int logRetentionDays = 30;
    QVector<HostEntry> hosts;
    QStringList releaseDirHistory;
    QVector<ShortcutBinding> shortcuts;
    bool showShortcutFeedback = true;
    CopyEngine copyEngine = CopyEngine::Robocopy;
    QStringList testCopyFileTypes;
};
