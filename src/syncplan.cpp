#pragma execution_character_set("utf-8")
#include "syncplan.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QRegularExpression>
#include <QDateTime>
#include <algorithm>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
QString clean(const QString &path)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(path.trimmed()));
}

bool isWithin(const QString &path, const QString &root)
{
    return path.compare(root, Qt::CaseInsensitive) == 0
        || path.startsWith(root.endsWith('/') ? root : root + '/', Qt::CaseInsensitive);
}

QString shareRoot(const QString &path)
{
    if (!path.startsWith("//")) {
        return QString();
    }
    const QStringList parts = path.mid(2).split('/', QString::SkipEmptyParts);
    return parts.size() >= 2 ? "//" + parts.at(0) + '/' + parts.at(1) : QString();
}

enum class EntryKind { Regular, Missing, Shortcut };

#ifdef Q_OS_WIN
QString nativeAbsolutePath(const QString &path)
{
    const QString native = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
    if (native.size() < MAX_PATH || native.startsWith("\\\\?\\")) return native;
    return native.startsWith("\\\\") ? "\\\\?\\UNC\\" + native.mid(2) : "\\\\?\\" + native;
}

struct DirectoryHandle {
    HANDLE value;
    ~DirectoryHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

bool collectDirectory(const QString &path, const QString &relativeRoot, const SyncPlan::Scope &scope,
                      const std::atomic<bool> *cancelled, SyncPlan::Files &files, QString *error)
{
    // 目录记录已经包含属性、时间、大小及标识，避免 SMB 为每个文件再往返查询。
    struct Folder { QString path, relative; };
    QVector<Folder> pending{{path, relativeRoot == "." ? QString() : relativeRoot + '/'}};
    QByteArray buffer(64 * 1024, Qt::Uninitialized);
    while (!pending.isEmpty()) {
        if (cancelled && cancelled->load()) return true;
        const auto folder = pending.takeLast();
        const QString native = nativeAbsolutePath(folder.path);
        auto fail = [&](DWORD code) {
            *error = QString("枚举目录失败：%1（Windows 错误码 %2）").arg(native).arg(code);
            return false;
        };
        DirectoryHandle dir{CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        if (dir.value == INVALID_HANDLE_VALUE) return fail(GetLastError());
        auto add = [&](const QString &name, DWORD attributes, qint64 size, qint64 modified,
                       quint64 id, qint64 changed) {
            if (name == "." || name == "..") return true;
            if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                *error = QString("路径包含符号链接或目录联接，请改用实际目录：%1").arg(native + '\\' + name);
                return false;
            }
            if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
                pending.append(Folder{QDir(folder.path).filePath(name), folder.relative + name + '/'});
                return true;
            }
            if (name.endsWith(".lnk", Qt::CaseInsensitive)) return true;
            if (!scope.fileTypes.isEmpty() && !scope.fileTypes.contains(QFileInfo(name).suffix().toLower())) return true;
            for (const auto &pattern : scope.excludedNames)
                if (pattern.match(name).hasMatch()) return true;
            const QString relative = folder.relative + name;
            const QString absolute = QDir(folder.path).filePath(name);
            files.insert(relative.toCaseFolded(), {absolute, relative, size,
                modified / 10000 - 11644473600000LL, id, changed, int(modified % 10000)});
            return true;
        };
        bool first = true;
        for (;;) {
            if (cancelled && cancelled->load()) return true;
            if (!GetFileInformationByHandleEx(dir.value, first ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
                                              buffer.data(), DWORD(buffer.size()))) {
                const DWORD code = GetLastError();
                if (code == ERROR_NO_MORE_FILES) break;
                // 部分 NAS 无法提供稳定的文件 ID，回退到普通枚举，不复用内容校验结果。
                if (!first || (code != ERROR_INVALID_PARAMETER && code != ERROR_NOT_SUPPORTED
                    && code != ERROR_INVALID_FUNCTION && code != ERROR_CALL_NOT_IMPLEMENTED)) return fail(code);
                WIN32_FIND_DATAW entry{};
                const auto wildcard = nativeAbsolutePath(QDir(folder.path).filePath("*"));
                HANDLE handle = FindFirstFileW(reinterpret_cast<LPCWSTR>(wildcard.utf16()), &entry);
                if (handle == INVALID_HANDLE_VALUE) {
                    const DWORD findError = GetLastError();
                    if (findError == ERROR_FILE_NOT_FOUND) break;
                    return fail(findError);
                }
                do {
                    if (cancelled && cancelled->load()) { FindClose(handle); return true; }
                    const auto time = entry.ftLastWriteTime;
                    if (!add(QString::fromWCharArray(entry.cFileName), entry.dwFileAttributes,
                             (qint64(entry.nFileSizeHigh) << 32) | entry.nFileSizeLow,
                             (qint64(time.dwHighDateTime) << 32) | time.dwLowDateTime, 0, 0)) {
                        FindClose(handle);
                        return false;
                    }
                } while (FindNextFileW(handle, &entry));
                const DWORD last = GetLastError();
                FindClose(handle);
                if (last != ERROR_NO_MORE_FILES) return fail(last);
                break;
            }
            first = false;
            DWORD offset = 0;
            for (;;) {
                if (cancelled && cancelled->load()) return true;
                const DWORD available = DWORD(buffer.size()) - offset;
                if (available < sizeof(FILE_ID_BOTH_DIR_INFO)) return fail(ERROR_INVALID_DATA);
                const auto *entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(buffer.constData() + offset);
                if (entry->FileNameLength > available - offsetof(FILE_ID_BOTH_DIR_INFO, FileName)
                    || entry->FileNameLength % sizeof(WCHAR)) return fail(ERROR_INVALID_DATA);
                if (!add(QString::fromWCharArray(entry->FileName, int(entry->FileNameLength / sizeof(WCHAR))),
                         entry->FileAttributes, entry->EndOfFile.QuadPart, entry->LastWriteTime.QuadPart,
                         quint64(entry->FileId.QuadPart), entry->ChangeTime.QuadPart)) return false;
                if (!entry->NextEntryOffset) break;
                if (entry->NextEntryOffset > available || entry->NextEntryOffset % 8) return fail(ERROR_INVALID_DATA);
                offset += entry->NextEntryOffset;
            }
        }
    }
    return true;
}
#endif

bool inspectEntry(const QString &path, EntryKind &kind, QString *error)
{
    kind = EntryKind::Regular;
#ifdef Q_OS_WIN
    const QString nativePath = QDir::toNativeSeparators(path);
    QString attributePath = nativePath;
    if (nativePath.size() >= MAX_PATH && !nativePath.startsWith("\\\\?\\")) {
        const QString absolute = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
        attributePath = absolute.startsWith("\\\\") ? "\\\\?\\UNC\\" + absolute.mid(2) : "\\\\?\\" + absolute;
    }
    const DWORD attributes = GetFileAttributesW(reinterpret_cast<LPCWSTR>(attributePath.utf16()));
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            kind = EntryKind::Missing;
            return true;
        }
        // Windows does not support GetFileAttributesW on a bare UNC share.
        if (code == ERROR_BAD_NETPATH && path == shareRoot(path)) return true;
        *error = QString("无法读取路径属性：%1（Windows 错误码 %2）").arg(nativePath).arg(code);
        return false;
    }
    if (!(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        // Inspect the entry itself: Qt can report the shortcut target's type and permissions.
        if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) && path.endsWith(".lnk", Qt::CaseInsensitive)) {
            kind = EntryKind::Shortcut;
        }
        return true;
    }
#else
    if (!QFileInfo(path).isSymLink()) return true;
#endif
    *error = QString("路径包含符号链接或目录联接，请改用实际目录：%1").arg(QDir::toNativeSeparators(path));
    return false;
}

bool validateAncestors(QString path, QString *error)
{
    while (!path.isEmpty()) {
        EntryKind kind;
        if (!inspectEntry(path, kind, error)) return false;
        if (kind == EntryKind::Shortcut) {
            *error = QString("同步规则不支持 Windows 快捷方式：%1").arg(QDir::toNativeSeparators(path));
            return false;
        }
        const QString parent = clean(QFileInfo(path).absolutePath());
        if (parent == path || path == shareRoot(path)) {
            break;
        }
        path = parent;
    }
    return true;
}

QRegularExpression fileNamePattern(const QString &pattern)
{
    QString expression = QRegularExpression::escape(pattern);
    expression.replace(QStringLiteral("\\*"), QStringLiteral(".*"));
    expression.replace(QStringLiteral("\\?"), QStringLiteral("."));
    if (!pattern.contains('.') && !pattern.contains('*') && !pattern.contains('?')) {
        expression = QString("(?:.*\\.)?%1").arg(expression);
    }
    return QRegularExpression(QString("\\A(?:%1)\\z").arg(expression), QRegularExpression::CaseInsensitiveOption);
}
}

bool SyncPlan::isAllTypesToken(const QString &value)
{
    const QString trimmed = value.trimmed();
    return trimmed == QLatin1String("*") || trimmed == QLatin1String("*.*");
}

bool SyncPlan::pathsOverlap(const QString &leftPath, const QString &rightPath)
{
    if (leftPath.trimmed().isEmpty() || rightPath.trimmed().isEmpty()) return false;
    const QString left = clean(leftPath);
    const QString right = clean(rightPath);
    return isWithin(left, right) || isWithin(right, left);
}

bool SyncPlan::normalizeTypes(const QStringList &values, QStringList *types, QString *error)
{
    types->clear();
    for (QString value : values) {
        value = value.trimmed().toLower();
        if (isAllTypesToken(value)) {
            if (!types->contains(QStringLiteral("*"))) types->append(QStringLiteral("*"));
            continue;
        }
        if (value.startsWith("*.")) {
            value.remove(0, 2);
        }
        while (value.startsWith('.')) {
            value.remove(0, 1);
        }
        if (value.isEmpty() || value.contains(QRegularExpression("[\\s\\\\/:*?\"<>|.;,]"))) {
            if (error) *error = QString("无效的文件类型：%1；请填写 png、.qm、*.dll 或 *，多种类型用分号分隔。").arg(value);
            return false;
        }
#ifdef Q_OS_WIN
        if (value == "lnk") {
            if (error) *error = "当前不支持同步 Windows 快捷方式（.lnk）。";
            return false;
        }
#endif
        if (!types->contains(value)) types->append(value);
    }
    types->sort();
    return true;
}

bool SyncPlan::normalizeExclusions(const QStringList &values, QStringList *patterns, QString *error)
{
    QStringList normalized;
    const QRegularExpression invalid(R"pattern([\\/:"<>|;\x00-\x1f])pattern");
    for (QString value : values) {
        value = value.trimmed();
        if (value.isEmpty()) continue;
        if (value.contains(invalid) || value == "." || value == "..") {
            *error = QString("无效的排除项：%1。请填写文件名或通配符，例如 xx.dll 或 *.pdb。").arg(value);
            return false;
        }
        if (value.startsWith('.')) value.prepend('*');
        if (!normalized.contains(value, Qt::CaseInsensitive)) normalized.append(value);
    }
    normalized.sort(Qt::CaseInsensitive);
    *patterns = normalized;
    return true;
}

bool SyncPlan::normalizeRelativePath(const QString &value, QString *path, QString *error)
{
    const QString input = QDir::fromNativeSeparators(value.trimmed());
    if (input.isEmpty() || input.startsWith('/') || input.contains(QRegularExpression("[:*?\"<>|\\x00-\\x1f]"))) {
        if (error) *error = "请填写相对 Release 的路径，例如 ./image 或 ../Lang。";
        return false;
    }
    for (const QString &part : input.split('/', QString::SkipEmptyParts)) {
        if (part == "." || part == "..") continue;
        if (part.endsWith('.') || part.endsWith(' ') || part.contains(QRegularExpression("^(CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])(?:\\.|$)", QRegularExpression::CaseInsensitiveOption))) {
            if (error) *error = QString("路径包含 Windows 不支持的名称：%1").arg(part);
            return false;
        }
    }
    *path = clean(input);
    return true;
}

QString SyncPlan::resolvePath(const QString &base, const QString &relativePath)
{
    if (base.trimmed().isEmpty()) return QString();
    return clean(QDir(clean(base)).absoluteFilePath(relativePath));
}

bool SyncPlan::validateRemotePath(const QString &base, const QString &relativePath, QString *error)
{
    if (base.trimmed().isEmpty()) return true;
    const QString remote = clean(base);
    const QString share = shareRoot(remote);
    if (!QDir::isAbsolutePath(remote) || (remote.startsWith("//") && share.isEmpty())) {
        *error = "请填写完整的远端路径，例如 \\\\SERVER\\share\\Release。";
        return false;
    }
    if (!share.isEmpty() && !isWithin(resolvePath(remote, relativePath), share)) {
        *error = QString("规则 %1 超出了共享目录 %2。").arg(relativePath, QDir::toNativeSeparators(share));
        return false;
    }
    return true;
}

bool SyncPlan::build(const QString &localBase, const QString &remoteBase, const QStringList &baseTypes,
                     const QVector<SyncRule> &rules, QVector<Scope> *scopes, QString *error,
                     const QStringList &exclusions)
{
    error->clear();
    scopes->clear();
    const QString local = clean(localBase);
    const QString remote = remoteBase.trimmed().isEmpty() ? QString() : clean(remoteBase);
    if (localBase.trimmed().isEmpty() || !QFileInfo(local).isDir()) {
        *error = "请先配置有效的本地 Release 目录。";
        return false;
    }
    if (!validateRemotePath(remoteBase, ".", error)) return false;
    QStringList normalizedExclusions;
    if (!normalizeExclusions(exclusions, &normalizedExclusions, error)) return false;
    QVector<QRegularExpression> excludedNames;
    for (const QString &pattern : normalizedExclusions) {
        excludedNames.append(fileNamePattern(pattern));
    }
    if (!baseTypes.isEmpty()) {
        Scope scope;
        scope.relativePath = ".";
        scope.localPath = local;
        scope.remotePath = remote;
        if (!normalizeTypes(baseTypes, &scope.fileTypes, error)) return false;
        if (scope.fileTypes.contains(QStringLiteral("*"))) scope.fileTypes.clear();
        scopes->append(scope);
    }
    for (const SyncRule &rule : rules) {
        if (!rule.enabled) continue;
        Scope scope;
        if (!normalizeRelativePath(rule.relativePath, &scope.relativePath, error)
            || !normalizeTypes(rule.fileTypes, &scope.fileTypes, error)) return false;
        if (scope.fileTypes.contains(QStringLiteral("*"))) scope.fileTypes.clear();
        scope.localPath = resolvePath(local, scope.relativePath);
        scope.remotePath = resolvePath(remote, scope.relativePath);
        if (!validateRemotePath(remoteBase, scope.relativePath, error)) return false;
        scopes->append(scope);
    }
    if (scopes->isEmpty()) {
        *error = "请勾选基本同步类型，或启用至少一条附加同步规则。";
        return false;
    }
    for (Scope &scope : *scopes) {
        scope.excludedNames = excludedNames;
        if (!validateAncestors(scope.localPath, error)) return false;
        if (!QFileInfo(scope.localPath).exists()) {
            *error = QString("规则 %1 的本地路径不存在：%2").arg(scope.relativePath, QDir::toNativeSeparators(scope.localPath));
            return false;
        }
        if (!remote.isEmpty() && !validateAncestors(scope.remotePath, error)) return false;
        if (remote.isEmpty()) continue;
        for (const Scope &source : *scopes) {
            if (isWithin(scope.remotePath, source.localPath) || isWithin(source.localPath, scope.remotePath)) {
                *error = "本地路径和远端路径不能相同或互相包含。";
                return false;
            }
        }
    }
    return true;
}

SyncPlan::Files SyncPlan::collect(const QString &base, const QVector<Scope> &scopes, bool local,
                                 const std::atomic<bool> *cancelled, QString *error)
{
    error->clear();
    Files files;
    const QDir baseDir(clean(base));
    for (const Scope &scope : scopes) {
        if (cancelled && cancelled->load()) return files;
        const QString path = local ? scope.localPath : scope.remotePath;
        if (!validateAncestors(path, error)) return {};
        const QFileInfo root(path);
        if (!root.exists()) {
            if (!local) continue;
            *error = QString("规则 %1 的本地路径不存在：%2").arg(scope.relativePath, QDir::toNativeSeparators(path));
            return {};
        }
        if (!root.isReadable()) {
            *error = QString("无法读取：%1").arg(QDir::toNativeSeparators(path));
            return {};
        }
        const bool expectsFile = QFileInfo(scope.localPath).isFile();
        if (root.isFile() != expectsFile) {
            *error = QString("文件与目录冲突：%1").arg(QDir::toNativeSeparators(path));
            return {};
        }
        auto addFile = [&](const QFileInfo &info) {
            if (!scope.fileTypes.isEmpty() && !scope.fileTypes.contains(info.suffix().toLower())) return;
            const QString name = info.fileName();
            if (std::any_of(scope.excludedNames.cbegin(), scope.excludedNames.cend(),
                            [&](const QRegularExpression &pattern) { return pattern.match(name).hasMatch(); })) return;
            File file;
            file.absolutePath = info.absoluteFilePath();
            file.relativePath = clean(baseDir.relativeFilePath(file.absolutePath));
            file.size = info.size();
            file.modifiedMs = info.lastModified().toMSecsSinceEpoch();
#ifdef Q_OS_WIN
            // 单文件规则与目录枚举使用相同的长路径前缀、FILETIME 精度及文件标识/变更时间。
            const QString nativePath = nativeAbsolutePath(file.absolutePath);
            const auto *nativeWide = reinterpret_cast<LPCWSTR>(nativePath.utf16());
            bool filled = false;
            DirectoryHandle handle{CreateFileW(nativeWide, FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
            if (handle.value != INVALID_HANDLE_VALUE) {
                FILE_BASIC_INFO basic{};
                if (GetFileInformationByHandleEx(handle.value, FileBasicInfo, &basic, sizeof(basic))) {
                    const quint64 ticks = static_cast<quint64>(basic.LastWriteTime.QuadPart);
                    file.modifiedMs = qint64(ticks / 10000) - 11644473600000LL;
                    file.modifiedFraction = int(ticks % 10000);
                    file.changedTicks = basic.ChangeTime.QuadPart;
                    filled = true;
                }
                BY_HANDLE_FILE_INFORMATION byHandle{};
                if (GetFileInformationByHandle(handle.value, &byHandle)) {
                    file.fileId = (quint64(byHandle.nFileIndexHigh) << 32) | byHandle.nFileIndexLow;
                    file.size = (qint64(byHandle.nFileSizeHigh) << 32) | byHandle.nFileSizeLow;
                    if (!filled) {
                        const auto &stamp = byHandle.ftLastWriteTime;
                        const quint64 ticks = (quint64(stamp.dwHighDateTime) << 32) | stamp.dwLowDateTime;
                        file.modifiedMs = qint64(ticks / 10000) - 11644473600000LL;
                        file.modifiedFraction = int(ticks % 10000);
                        filled = true;
                    }
                }
            }
            if (!filled) {
                WIN32_FILE_ATTRIBUTE_DATA attributes{};
                if (!GetFileAttributesExW(nativeWide, GetFileExInfoStandard, &attributes)) {
                    *error = QStringLiteral("无法读取文件时间：%1").arg(file.absolutePath);
                    return;
                }
                const auto &stamp = attributes.ftLastWriteTime;
                const quint64 ticks = (quint64(stamp.dwHighDateTime) << 32) | stamp.dwLowDateTime;
                file.modifiedMs = qint64(ticks / 10000) - 11644473600000LL;
                file.modifiedFraction = int(ticks % 10000);
            }
#endif
            files.insert(file.relativePath.toCaseFolded(), file);
        };
        if (root.isFile()) {
            addFile(root);
            if (!error->isEmpty()) return {};
            continue;
        }
#ifdef Q_OS_WIN
        if (!collectDirectory(path, clean(baseDir.relativeFilePath(path)), scope, cancelled, files, error)) return {};
#else
        QDirIterator iterator(path, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
                              QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            if (cancelled && cancelled->load()) return files;
            iterator.next();
            const QFileInfo info = iterator.fileInfo();
            EntryKind kind;
            if (!inspectEntry(info.absoluteFilePath(), kind, error)) {
                *error = QString("规则 %1：%2").arg(scope.relativePath, *error);
                return {};
            }
            if (kind != EntryKind::Regular) continue;
            if (!info.isReadable()) {
                *error = QString("无法读取：%1").arg(QDir::toNativeSeparators(info.absoluteFilePath()));
                return {};
            }
            if (info.isFile()) addFile(info);
        }
#endif
    }
    return files;
}

QString SyncPlan::fingerprint(const QString &localBase, const QStringList &baseTypes,
                               const QVector<SyncRule> &rules, const QStringList &exclusions)
{
    QVector<Scope> scopes;
    QString error;
    if (!build(localBase, QString(), baseTypes, rules, &scopes, &error, exclusions)) return "error:" + error;
    const Files files = collect(localBase, scopes, true, nullptr, &error);
    if (!error.isEmpty()) return "error:" + error;
    QStringList records;
    for (const File &file : files) {
        records.append(QString("%1|%2|%3").arg(file.relativePath.toCaseFolded()).arg(file.size).arg(file.modifiedMs));
    }
    records.sort();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(clean(localBase).toUtf8());
    for (const auto &pattern : scopes.first().excludedNames) hash.addData(("\nexclude:" + pattern.pattern()).toUtf8());
    for (const Scope &scope : scopes) hash.addData(("\nrule:" + scope.relativePath + ':' + scope.fileTypes.join(';')).toUtf8());
    for (const QString &record : records) hash.addData(('\n' + record).toUtf8());
    return QString::fromLatin1(hash.result().toHex());
}
