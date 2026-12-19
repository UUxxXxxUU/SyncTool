#pragma once

#include <optional>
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

    bool operator==(const HostEntry &other) const
    {
        return id == other.id
            && name == other.name
            && sharePath == other.sharePath
            && username == other.username
            && password == other.password
            && enabled == other.enabled
            && lastSyncUtc == other.lastSyncUtc;
    }
    bool operator!=(const HostEntry &other) const { return !(*this == other); }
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

// 单个 Release 目录的独立同步配置方案。
struct ReleaseProfile
{
    QString id;
    QString name;
    bool enabled = true;
    QString releaseDir;
    QStringList fileTypes;
    QStringList selectedFileTypes;
    QStringList excludedFilePatterns;
    QVector<SyncRule> syncRules;
    QVector<HostEntry> hosts;
    CopyEngine copyEngine = CopyEngine::Robocopy;
    QStringList testCopyFileTypes;

    bool sameConfiguration(const ReleaseProfile &other) const
    {
        return releaseDir == other.releaseDir
            && fileTypes == other.fileTypes
            && selectedFileTypes == other.selectedFileTypes
            && excludedFilePatterns == other.excludedFilePatterns
            && syncRules == other.syncRules
            && hosts == other.hosts
            && copyEngine == other.copyEngine
            && testCopyFileTypes == other.testCopyFileTypes;
    }

    bool operator==(const ReleaseProfile &other) const
    {
        return id == other.id && name == other.name && enabled == other.enabled && sameConfiguration(other);
    }
    bool operator!=(const ReleaseProfile &other) const { return !(*this == other); }
};

// 应用持久化配置。
struct AppConfig
{
    static constexpr int kCurrentFeatureGuideVersion = 4;

    QString releaseDir;
    QStringList fileTypes;
    QStringList selectedFileTypes;
    QStringList excludedFilePatterns;
    QVector<SyncRule> syncRules;
    bool autoSync = true;
    bool showTaskbarSyncProgress = false;
    bool showStatusBarSyncProgress = false;
    bool startWithSystem = false;
    bool checkUpdatesOnStartup = false;
    bool silentUpdate = false;
    int scanIntervalSeconds = 5;
    int logRetentionDays = 30;
    QVector<HostEntry> hosts;
    QStringList releaseDirHistory;
    QVector<ShortcutBinding> shortcuts;
    bool showShortcutFeedback = true;
    bool feedbackNotifications = true;
    bool feedbackPreview = false;
    CopyEngine copyEngine = CopyEngine::Robocopy;
    QStringList testCopyFileTypes;
    QVector<ReleaseProfile> releaseProfiles;
    QString activeProfileId;
    QVector<int> hostTableColumnWidths;
    int seenFeatureGuideVersion = 0;
    std::optional<ReleaseProfile> loadedActiveProfileSnapshot;

    int activeProfileIndex() const
    {
        if (releaseProfiles.isEmpty()) return -1;
        for (int index = 0; index < releaseProfiles.size(); ++index) {
            if (releaseProfiles.at(index).id == activeProfileId) return index;
        }
        return 0;
    }

    ReleaseProfile topLevelAsProfile() const
    {
        ReleaseProfile profile;
        profile.releaseDir = releaseDir;
        profile.fileTypes = fileTypes;
        profile.selectedFileTypes = selectedFileTypes;
        profile.excludedFilePatterns = excludedFilePatterns;
        profile.syncRules = syncRules;
        profile.hosts = hosts;
        profile.copyEngine = copyEngine;
        profile.testCopyFileTypes = testCopyFileTypes;
        return profile;
    }

    void applyTopLevelToProfile(ReleaseProfile &profile) const
    {
        profile.releaseDir = releaseDir;
        profile.fileTypes = fileTypes;
        profile.selectedFileTypes = selectedFileTypes;
        profile.excludedFilePatterns = excludedFilePatterns;
        profile.syncRules = syncRules;
        profile.hosts = hosts;
        profile.copyEngine = copyEngine;
        profile.testCopyFileTypes = testCopyFileTypes;
    }

    void applyProfileToTopLevel(const ReleaseProfile &profile)
    {
        releaseDir = profile.releaseDir;
        fileTypes = profile.fileTypes;
        selectedFileTypes = profile.selectedFileTypes;
        excludedFilePatterns = profile.excludedFilePatterns;
        syncRules = profile.syncRules;
        hosts = profile.hosts;
        copyEngine = profile.copyEngine;
        testCopyFileTypes = profile.testCopyFileTypes;
    }

    void syncActiveProfileFromTopLevel()
    {
        if (releaseProfiles.isEmpty()) {
            ReleaseProfile profile;
            profile.id = activeProfileId;
            profile.enabled = true;
            applyTopLevelToProfile(profile);
            releaseProfiles.append(profile);
            return;
        }
        const int index = activeProfileIndex();
        applyTopLevelToProfile(releaseProfiles[index]);
        activeProfileId = releaseProfiles.at(index).id;
    }

    void syncTopLevelFromActiveProfile()
    {
        if (releaseProfiles.isEmpty()) return;
        const int index = activeProfileIndex();
        activeProfileId = releaseProfiles.at(index).id;
        applyProfileToTopLevel(releaseProfiles.at(index));
    }
};
