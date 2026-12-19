#pragma once

#include "appconfig.h"
#include <QHash>
#include <QRegularExpression>
#include <atomic>

namespace SyncPlan
{
struct Scope
{
    QString relativePath;
    QString localPath;
    QString remotePath;
    QStringList fileTypes;
    QVector<QRegularExpression> excludedNames;
};

struct File
{
    QString absolutePath;
    QString relativePath;
    qint64 size = 0;
    qint64 modifiedMs = 0;
    quint64 fileId = 0;
    qint64 changedTicks = 0;
    int modifiedFraction = 0; // Windows 修改时间中不足一毫秒的部分，单位为 100 纳秒。
};

// 文件集合始终使用相对 Release 的路径，允许 ../，按 Windows 大小写规则去重。
using Files = QHash<QString, File>;
bool isAllTypesToken(const QString &value);
bool pathsOverlap(const QString &leftPath, const QString &rightPath);
bool normalizeTypes(const QStringList &values, QStringList *types, QString *error = nullptr);
bool normalizeExclusions(const QStringList &values, QStringList *patterns, QString *error);
bool normalizeRelativePath(const QString &value, QString *path, QString *error = nullptr);
QString resolvePath(const QString &base, const QString &relativePath);
bool validateRemotePath(const QString &base, const QString &relativePath, QString *error);
bool build(const QString &localBase, const QString &remoteBase, const QStringList &baseTypes,
           const QVector<SyncRule> &rules, QVector<Scope> *scopes, QString *error,
           const QStringList &exclusions = {});
Files collect(const QString &base, const QVector<Scope> &scopes, bool local,
              const std::atomic<bool> *cancelled, QString *error);
QString fingerprint(const QString &localBase, const QStringList &baseTypes, const QVector<SyncRule> &rules,
                    const QStringList &exclusions = {});
}
