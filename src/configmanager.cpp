#pragma execution_character_set("utf-8")

#include "configmanager.h"
#include "diagnostics.h"
#include "syncplan.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSaveFile>
#include <QSet>
#include <QUuid>

namespace
{
const QStringList hostModeKeys{"disabled", "once", "today", "sevenDays", "always", "customDays", "untilTime"};
QString ensureUniqueId(const QString &value, QSet<QString> &usedIds)
{
    QString id = value.trimmed();
    if (id.isEmpty() || usedIds.contains(id)) {
        do {
            id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        } while (usedIds.contains(id));
    }
    usedIds.insert(id);
    return id;
}

QStringList defaultTypes()
{
    return QStringList() << "dll" << "exe" << "pdb";
}

QString normalizeStoredType(const QString &value)
{
    const QString trimmed = value.trimmed().toLower();
    if (trimmed == QLatin1String("*") || trimmed == QLatin1String("*.*")) {
        return QStringLiteral("*");
    }
    return trimmed;
}

QString defaultProfileName(const QString &releaseDir, int index)
{
    const QString cleaned = QDir::cleanPath(QDir::fromNativeSeparators(releaseDir.trimmed()));
    if (!cleaned.isEmpty()) {
        const QFileInfo info(cleaned);
        const QString base = info.fileName();
        const QString parent = QFileInfo(info.path()).fileName();
        if (!base.isEmpty() && !parent.isEmpty() && parent != base) {
            return QStringLiteral("%1/%2").arg(parent, base);
        }
        if (!base.isEmpty()) {
            return base;
        }
    }
    return index == 0 ? QStringLiteral("默认方案") : QStringLiteral("方案 %1").arg(index + 1);
}

CopyEngine copyEngineFromString(const QString &value)
{
    if (value == QStringLiteral("rclone")) return CopyEngine::Rclone;
    if (value == QStringLiteral("fastcopy")) return CopyEngine::FastCopy;
    return CopyEngine::Robocopy;
}

QString copyEngineToString(CopyEngine engine)
{
    if (engine == CopyEngine::FastCopy) return QStringLiteral("fastcopy");
    if (engine == CopyEngine::Rclone) return QStringLiteral("rclone");
    return QStringLiteral("robocopy");
}

ReleaseProfile loadProfileObject(const QJsonObject &root, int index, QSet<QString> &usedProfileIds, QSet<QString> &usedHostIds)
{
    ReleaseProfile profile;
    profile.id = ensureUniqueId(root.value("id").toString(), usedProfileIds);
    profile.releaseDir = root.value("releaseDir").toString().trimmed();
    const QString rawName = root.value("name").toString().trimmed();
    profile.name = rawName.isEmpty() ? defaultProfileName(profile.releaseDir, index) : rawName;
    profile.enabled = root.value("enabled").toBool(true);
    profile.copyEngine = copyEngineFromString(root.value("copyEngine").toString());

    QStringList testCopyTypes;
    for (const QJsonValue &value : root.value("testCopyFileTypes").toArray()) {
        QStringList type;
        if (value.isString() && SyncPlan::normalizeTypes(QStringList{value.toString()}, &type)) {
            testCopyTypes.append(type);
        }
    }
    SyncPlan::normalizeTypes(testCopyTypes, &profile.testCopyFileTypes);

    for (const QJsonValue &entry : root.value("excludedFilePatterns").toArray()) {
        if (entry.isString()) profile.excludedFilePatterns.append(entry.toString());
    }

    const QJsonArray typesArray = root.value("fileTypes").toArray();
    if (!typesArray.isEmpty()) {
        for (const QJsonValue &value : typesArray) {
            const QString type = normalizeStoredType(value.toString());
            if (!type.isEmpty() && !profile.fileTypes.contains(type)) {
                profile.fileTypes.append(type);
            }
        }
    }
    if (profile.fileTypes.isEmpty()) {
        profile.fileTypes = defaultTypes();
    }

    const QJsonArray selectedTypesArray = root.value("selectedFileTypes").toArray();
    if (root.contains("selectedFileTypes")) {
        for (const QJsonValue &value : selectedTypesArray) {
            const QString type = normalizeStoredType(value.toString());
            if (!type.isEmpty() && !profile.selectedFileTypes.contains(type)) {
                profile.selectedFileTypes.append(type);
            }
        }
    } else {
        profile.selectedFileTypes = profile.fileTypes;
    }

    for (const QString &type : profile.selectedFileTypes) {
        if (!profile.fileTypes.contains(type)) {
            profile.fileTypes.append(type);
        }
    }

    for (const QJsonValue &value : root.value("syncRules").toArray()) {
        if (!value.isObject()) continue;
        const QJsonObject item = value.toObject();
        SyncRule rule;
        rule.relativePath = item.value("relativePath").toString().trimmed();
        rule.enabled = item.value("enabled").toBool(true);
        for (const QJsonValue &type : item.value("fileTypes").toArray()) {
            rule.fileTypes.append(type.toString());
        }
        profile.syncRules.append(rule);
    }

    const QJsonArray hostsArray = root.value("hosts").toArray();
    for (const QJsonValue &value : hostsArray) {
        if (!value.isObject()) continue;
        const QJsonObject item = value.toObject();
        HostEntry host;
        host.id = ensureUniqueId(item.value("id").toString(), usedHostIds);
        host.name = item.value("name").toString().trimmed();
        host.sharePath = item.value("sharePath").toString().trimmed();
        host.username = item.value("username").toString().trimmed();
        host.password = item.value("password").toString();
        Diagnostics::rememberSecret(host.password);
        const int mode = hostModeKeys.indexOf(item.contains("syncMode") ? item.value("syncMode").toString() : "always");
        host.setSyncMode(item.value("enabled").toBool(true) && mode >= 0
                             ? static_cast<HostSyncMode>(mode) : HostSyncMode::Disabled,
                         QDateTime::fromString(item.value("syncExpireUtc").toString(), Qt::ISODateWithMs),
                         item.value("customSyncDays").toInt());
        if (!host.isSyncActive()) host.setSyncMode(HostSyncMode::Disabled);
        host.lastSyncUtc = QDateTime::fromString(item.value("lastSyncUtc").toString(), Qt::ISODateWithMs).toUTC();
        if (!host.sharePath.isEmpty()) {
            profile.hosts.push_back(host);
        }
    }

    return profile;
}

bool writeProfileFields(const ReleaseProfile &profile, QJsonObject *target, QString *errorMessage, bool includeMetadata)
{
    if (includeMetadata) {
        target->insert("id", profile.id);
        target->insert("name", profile.name);
        target->insert("enabled", profile.enabled);
    }
    target->insert("releaseDir", profile.releaseDir);
    target->insert("copyEngine", copyEngineToString(profile.copyEngine));
    QStringList testCopyTypes;
    if (!SyncPlan::normalizeTypes(profile.testCopyFileTypes, &testCopyTypes, errorMessage)) return false;
    target->insert("testCopyFileTypes", QJsonArray::fromStringList(testCopyTypes));
    target->insert("excludedFilePatterns", QJsonArray::fromStringList(profile.excludedFilePatterns));

    QJsonArray typesArray;
    QStringList uniqueTypes;
    for (const QString &type : profile.fileTypes) {
        const QString normalized = normalizeStoredType(type);
        if (!normalized.isEmpty() && !uniqueTypes.contains(normalized)) {
            uniqueTypes.append(normalized);
            typesArray.append(normalized);
        }
    }
    target->insert("fileTypes", typesArray);

    QJsonArray selectedTypesArray;
    QStringList uniqueSelected;
    for (const QString &type : profile.selectedFileTypes) {
        const QString normalized = normalizeStoredType(type);
        if (!normalized.isEmpty() && !uniqueSelected.contains(normalized)) {
            uniqueSelected.append(normalized);
            selectedTypesArray.append(normalized);
        }
    }
    target->insert("selectedFileTypes", selectedTypesArray);

    QJsonArray rulesArray;
    for (const SyncRule &rule : profile.syncRules) {
        QJsonObject item;
        item.insert("relativePath", rule.relativePath);
        item.insert("enabled", rule.enabled);
        QJsonArray types;
        for (const QString &type : rule.fileTypes) types.append(type);
        item.insert("fileTypes", types);
        rulesArray.append(item);
    }
    target->insert("syncRules", rulesArray);

    QJsonArray hostsArray;
    for (const HostEntry &host : profile.hosts) {
        Diagnostics::rememberSecret(host.password);
        if (host.sharePath.trimmed().isEmpty()) continue;
        QJsonObject item;
        item.insert("id", host.id);
        item.insert("name", host.name.trimmed());
        item.insert("sharePath", host.sharePath.trimmed());
        item.insert("username", host.username.trimmed());
        item.insert("password", host.password);
        const bool active = host.isSyncActive();
        item.insert("enabled", active);
        item.insert("syncMode", hostModeKeys.value(active ? int(host.syncMode) : 0, "disabled"));
        if (active && host.syncExpireUtc.isValid())
            item.insert("syncExpireUtc", host.syncExpireUtc.toUTC().toString(Qt::ISODateWithMs));
        if (active && host.customSyncDays) item.insert("customSyncDays", host.customSyncDays);
        if (host.lastSyncUtc.isValid()) {
            item.insert("lastSyncUtc", host.lastSyncUtc.toUTC().toString(Qt::ISODateWithMs));
        }
        hostsArray.append(item);
    }
    target->insert("hosts", hostsArray);
    return true;
}

void ensureDefaultProfile(AppConfig &config)
{
    QSet<QString> usedProfileIds;
    QSet<QString> usedHostIds;
    if (config.releaseProfiles.isEmpty()) {
        ReleaseProfile profile;
        profile.id = ensureUniqueId(config.activeProfileId, usedProfileIds);
        profile.releaseDir = config.releaseDir.trimmed();
        profile.name = defaultProfileName(profile.releaseDir, 0);
        profile.enabled = true;
        profile.fileTypes = config.fileTypes.isEmpty() ? defaultTypes() : config.fileTypes;
        profile.selectedFileTypes = config.selectedFileTypes;
        profile.excludedFilePatterns = config.excludedFilePatterns;
        profile.syncRules = config.syncRules;
        profile.hosts = config.hosts;
        profile.copyEngine = config.copyEngine;
        profile.testCopyFileTypes = config.testCopyFileTypes;
        for (HostEntry &host : profile.hosts) {
            host.id = ensureUniqueId(host.id, usedHostIds);
        }
        config.releaseProfiles.append(profile);
    } else {
        for (int index = 0; index < config.releaseProfiles.size(); ++index) {
            ReleaseProfile &profile = config.releaseProfiles[index];
            profile.id = ensureUniqueId(profile.id, usedProfileIds);
            if (profile.name.trimmed().isEmpty()) {
                profile.name = defaultProfileName(profile.releaseDir, index);
            } else {
                profile.name = profile.name.trimmed();
            }
            if (profile.fileTypes.isEmpty()) {
                profile.fileTypes = defaultTypes();
            }
            for (const QString &type : profile.selectedFileTypes) {
                const QString normalized = normalizeStoredType(type);
                if (!normalized.isEmpty() && !profile.fileTypes.contains(normalized)) {
                    profile.fileTypes.append(normalized);
                }
            }
            for (HostEntry &host : profile.hosts) {
                host.id = ensureUniqueId(host.id, usedHostIds);
            }
        }
    }
    config.syncTopLevelFromActiveProfile();
}
}

QString ConfigManager::defaultConfigPath()
{
    return QDir(QCoreApplication::applicationDirPath()).filePath("sync_config.json");
}

AppConfig ConfigManager::load(const QString &filePath)
{
    AppConfig config;
    config.fileTypes = defaultTypes();
    config.selectedFileTypes = config.fileTypes;

    QFile file(filePath);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        Diagnostics::event("config.read_unavailable", {{"path", filePath}, {"exists", file.exists()}, {"error", file.errorString()}}, file.exists());
        ensureDefaultProfile(config);
        config.loadedActiveProfileSnapshot = config.releaseProfiles.at(config.activeProfileIndex());
        return config;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (!document.isObject()) {
        Diagnostics::event("config.read_invalid", {{"path", filePath}, {"error", parseError.errorString()}, {"offset", double(parseError.offset)}}, true);
        ensureDefaultProfile(config);
        config.loadedActiveProfileSnapshot = config.releaseProfiles.at(config.activeProfileIndex());
        return config;
    }

    const QJsonObject root = document.object();
    for (const auto &value : root.value("shortcuts").toArray()) {
        const auto item = value.toObject();
        const auto action = item.value("action").toString();
        const auto keys = item.value("keys").toString();
        if (!action.isEmpty() && !keys.isEmpty())
            config.shortcuts.append({action, keys, item.value("global").toBool()});
    }
    config.autoSync = root.value("autoSync").toBool(true);
    config.showTaskbarSyncProgress = root.value("showTaskbarSyncProgress").toBool(false);
    config.showStatusBarSyncProgress = root.value("showStatusBarSyncProgress").toBool(false);
    config.showShortcutFeedback = root.value("showShortcutFeedback").toBool(true);
    config.feedbackNotifications = root.value("feedbackNotifications").toBool(true);
    config.feedbackPreview = root.value("feedbackPreview").toBool(false);
    config.startWithSystem = root.value("startWithSystem").toBool(false);
    config.checkUpdatesOnStartup = root.value("checkUpdatesOnStartup").toBool(false);
    config.silentUpdate = root.value("silentUpdate").toBool(false);
    config.scanIntervalSeconds = qMax(1, root.value("scanIntervalSeconds").toInt(5));
    config.logRetentionDays = qBound(0, root.value("logRetentionDays").toInt(30), 365);
    config.seenFeatureGuideVersion = qMax(0, root.value("seenFeatureGuideVersion").toInt(0));

    for (const QJsonValue &value : root.value("hostTableColumnWidths").toArray()) {
        const int width = value.toInt(0);
        if (width > 0) config.hostTableColumnWidths.append(width);
    }

    const QJsonArray historyArray = root.value("releaseDirHistory").toArray();
    for (const QJsonValue &value : historyArray) {
        const QString path = value.toString().trimmed();
        if (!path.isEmpty() && !config.releaseDirHistory.contains(path)) {
            config.releaseDirHistory.append(path);
        }
    }

    QSet<QString> usedProfileIds;
    QSet<QString> usedHostIds;
    if (root.contains("releaseProfiles") && root.value("releaseProfiles").isArray()) {
        const QJsonArray profilesArray = root.value("releaseProfiles").toArray();
        for (int index = 0; index < profilesArray.size(); ++index) {
            if (!profilesArray.at(index).isObject()) continue;
            config.releaseProfiles.append(loadProfileObject(profilesArray.at(index).toObject(), index, usedProfileIds, usedHostIds));
        }
        config.activeProfileId = root.value("activeProfileId").toString().trimmed();
    } else {
        const ReleaseProfile migrated = loadProfileObject(root, 0, usedProfileIds, usedHostIds);
        config.releaseProfiles.append(migrated);
        config.activeProfileId = migrated.id;
    }

    ensureDefaultProfile(config);
    config.loadedActiveProfileSnapshot = config.releaseProfiles.at(config.activeProfileIndex());
    return config;
}

bool ConfigManager::save(const QString &filePath, const AppConfig &inputConfig, QString *errorMessage)
{
    AppConfig config = inputConfig;
    if (config.releaseProfiles.isEmpty()) {
        config.syncActiveProfileFromTopLevel();
    } else if (config.loadedActiveProfileSnapshot.has_value()) {
        const int activeIndex = config.activeProfileIndex();
        if (activeIndex >= 0
            && config.releaseProfiles.at(activeIndex).sameConfiguration(*config.loadedActiveProfileSnapshot)
            && !config.topLevelAsProfile().sameConfiguration(*config.loadedActiveProfileSnapshot)) {
            config.applyTopLevelToProfile(config.releaseProfiles[activeIndex]);
        }
    }
    ensureDefaultProfile(config);

    QJsonObject root;
    QJsonArray shortcuts;
    for (const auto &binding : config.shortcuts)
        shortcuts.append(QJsonObject{{"action", binding.action}, {"keys", binding.keys}, {"global", binding.global}});
    root.insert("shortcuts", shortcuts);
    root.insert("showShortcutFeedback", config.showShortcutFeedback);
    root.insert("feedbackNotifications", config.feedbackNotifications);
    root.insert("feedbackPreview", config.feedbackPreview);
    root.insert("autoSync", config.autoSync);
    root.insert("showTaskbarSyncProgress", config.showTaskbarSyncProgress);
    root.insert("showStatusBarSyncProgress", config.showStatusBarSyncProgress);
    root.insert("startWithSystem", config.startWithSystem);
    root.insert("checkUpdatesOnStartup", config.checkUpdatesOnStartup);
    root.insert("silentUpdate", config.silentUpdate);
    root.insert("scanIntervalSeconds", qMax(1, config.scanIntervalSeconds));
    root.insert("logRetentionDays", qBound(0, config.logRetentionDays, 365));
    root.insert("seenFeatureGuideVersion", qMax(0, config.seenFeatureGuideVersion));

    QJsonArray columnWidthsArray;
    for (int width : config.hostTableColumnWidths) {
        if (width > 0) columnWidthsArray.append(width);
    }
    if (!columnWidthsArray.isEmpty()) {
        root.insert("hostTableColumnWidths", columnWidthsArray);
    }

    QJsonArray historyArray;
    for (const QString &path : config.releaseDirHistory) {
        const QString normalized = path.trimmed();
        if (!normalized.isEmpty()) {
            historyArray.append(normalized);
        }
    }
    root.insert("releaseDirHistory", historyArray);

    const ReleaseProfile &activeProfile = config.releaseProfiles.at(config.activeProfileIndex());
    if (!writeProfileFields(activeProfile, &root, errorMessage, false)) return false;

    root.insert("activeProfileId", config.activeProfileId);
    QJsonArray profilesArray;
    for (const ReleaseProfile &profile : config.releaseProfiles) {
        QJsonObject item;
        if (!writeProfileFields(profile, &item, errorMessage, true)) return false;
        profilesArray.append(item);
    }
    root.insert("releaseProfiles", profilesArray);

    Diagnostics::event("config.write_requested", {{"path", filePath}, {"configuration", root}});
    QSaveFile file(filePath);
    const QByteArray data = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
        Diagnostics::event("config.write_failed", {{"path", filePath}, {"error", file.errorString()}}, true);
        if (errorMessage != nullptr) {
            *errorMessage = file.errorString();
        }
        return false;
    }

    Diagnostics::event("config.write_done", {{"path", filePath}, {"bytes", data.size()}});
    return true;
}
