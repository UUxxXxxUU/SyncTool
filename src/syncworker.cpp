#pragma execution_character_set("utf-8")

#include "syncworker.h"
#include "diagnostics.h"
#include "processresources.h"
#include "networkresources.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QCoreApplication>
#include <QJsonDocument>
#include <QLockFile>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QMetaEnum>
#include <QUuid>
#include <QMap>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QProcessEnvironment>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSemaphore>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <functional>
#include <vector>
#include <qdatetime.h>

#ifdef Q_OS_WIN
#include <windows.h>
#include <winnetwk.h>
#endif

namespace
{
using RemoteFile = SyncPlan::File;

struct PendingCopy
{
    QString sourcePath;
    QString destinationPath;
    QString relativePath;
    qint64 size = 0;
    qint64 modifiedMs = 0;
    bool contentConflict = false;
};

QString normalizeQtPath(const QString &value)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(value.trimmed()));
}

QString testCopyLockPath(const QString &localRoot, const QString &remoteRoot)
{
    const QByteArray key = QJsonDocument(QJsonArray{localRoot.toCaseFolded(), remoteRoot.toCaseFolded()})
        .toJson(QJsonDocument::Compact);
    const QString name = QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Sha256).toHex());
    return QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
        .filePath(QStringLiteral("TestCopyState/%1.json.lock").arg(name));
}

QString nativePath(const QString &value)
{
    return QDir::toNativeSeparators(value);
}

QString uncShareRoot(const QString &path)
{
    const QString native = nativePath(path);
    if (!native.startsWith("\\\\")) {
        return native;
    }

    const QString tail = native.mid(2);
    const QStringList parts = tail.split('\\', QString::SkipEmptyParts);
    if (parts.size() < 2) {
        return native;
    }

    return QString("\\\\%1\\%2").arg(parts.at(0), parts.at(1));
}

QString hostDisplayName(const HostEntry &host)
{
    if (!host.name.trimmed().isEmpty()) {
        return host.name.trimmed();
    }

    const QString native = nativePath(host.sharePath);
    if (native.startsWith("\\\\")) {
        const QStringList parts = native.mid(2).split('\\', QString::SkipEmptyParts);
        if (!parts.isEmpty()) {
            return parts.first();
        }
    }

    return host.sharePath;
}

bool unchanged(const SyncPlan::File &a, const SyncPlan::File &b)
{
    return a.size == b.size && a.modifiedMs == b.modifiedMs && a.modifiedFraction == b.modifiedFraction
        && a.fileId == b.fileId && a.changedTicks == b.changedTicks;
}

QString formatBytes(qint64 bytes);

bool comparable(const SyncPlan::File &local, const RemoteFile &remote, qint64 toleranceMs = 0)
{
    if (local.size != remote.size) return false;
    if (toleranceMs > 0) return qAbs(local.modifiedMs - remote.modifiedMs) <= toleranceMs;
    if (local.modifiedMs != remote.modifiedMs) return false;
    // 仅在两端均保留了不足 1ms 的 FILETIME 余数时精确核对，兼容只保留毫秒精度的复制组件或 Samba。
    if (local.modifiedFraction != 0 && remote.modifiedFraction != 0)
        return local.modifiedFraction == remote.modifiedFraction;
    return true;
}

class Verification
{
    SyncWorker &worker;
    const QString hostId;
    const std::atomic<bool> &yield;
    QElapsedTimer timer;
    qint64 total = 0, done = 0;
    int count = 0, index = 0;

    void report(qint64 position)
    {
        if (timer.isValid() && timer.elapsed() < 200) return;
        timer.start();
        const int percent = qBound(0, int(100.0 * position / qMax<qint64>(1, total)), 99);
        emit worker.verificationProgress(hostId, percent,
            QStringLiteral("正在校验 %1/%2 个文件，%3 / %4（%5%）")
                .arg(index).arg(count).arg(formatBytes(position), formatBytes(total)).arg(percent));
    }

public:
    bool deferred = false;
    qint64 bytesRead = 0;

    Verification(SyncWorker &owner, const QString &id, const std::atomic<bool> &request)
        : worker(owner), hostId(id), yield(request) {}

    void begin(const SyncPlan::Files &files)
    {
        done = total = 0;
        index = 0;
        count = files.size();
        timer.invalidate();
        for (const auto &file : files) total += file.size;
    }

    void advance(qint64 size) { ++index; done += size; }

    bool matches(const SyncPlan::File &local, const RemoteFile &remote, QString &error)
    {
        if (!local.size) return true;
        report(done - local.size);
        if (worker.isCancelled() || (deferred = yield.load())) return false;
        QFile source(local.absolutePath), target(remote.absolutePath);
        for (auto *file : {&source, &target}) {
            if (!file->open(QIODevice::ReadOnly)) {
                error = QString("无法校验 %1：%2").arg(file->fileName(), file->errorString());
                return false;
            }
        }
        const int block = int(qMin<qint64>(local.size, 512 * 1024));
        QByteArray a(block, Qt::Uninitialized), b(block, Qt::Uninitialized);
        for (qint64 left = local.size; left > 0; ) {
            if (worker.isCancelled() || (deferred = yield.load())) return false;
            const auto n = qMin<qint64>(left, block);
            if (source.read(a.data(), n) != n || target.read(b.data(), n) != n) {
                error = QString("文件读取失败或校验期间发生变化：%1").arg(local.relativePath);
                return false;
            }
            bytesRead += n;
            if (memcmp(a.constData(), b.constData(), size_t(n))) return false;
            left -= n;
            report(done - left);
        }
        return true;
    }
};

int mismatchPercent(const SyncWorker::ComparisonSummary &summary)
{
    const int mismatchUnits = summary.missingCount + summary.outdatedCount + summary.extraCount + summary.failedCount;
    const int base = qMax(1, summary.localCount + summary.extraCount);
    return qBound(0, qRound(static_cast<double>(mismatchUnits) * 100.0 / static_cast<double>(base)), 100);
}

bool hasSyncBlockingDifference(const SyncWorker::ComparisonSummary &summary)
{
    return summary.missingCount > 0 || summary.outdatedCount > 0 || summary.failedCount > 0;
}

QString syncDetailText(const SyncWorker::ComparisonSummary &summary)
{
    if (summary.extraCount > 0 && !hasSyncBlockingDifference(summary)) {
        return QString("远程有额外文件（%1 个）").arg(summary.extraCount);
    }

    if (summary.extraCount > 0) {
        return summary.detail + "；远端多余文件不会自动删除";
    }

    return summary.detail;
}

QString summaryText(const SyncWorker::ComparisonSummary &summary)
{
    return QString("本地 %1 个，匹配 %2 个，缺失 %3 个，需更新 %4 个，远端多余 %5 个")
        .arg(summary.localCount)
        .arg(summary.matchingCount)
        .arg(summary.missingCount)
        .arg(summary.outdatedCount)
        .arg(summary.extraCount);
}

QString detailTooltipText(const SyncWorker::ComparisonSummary &summary, bool includeExtraRetentionHint)
{
    QStringList lines;
    lines.append(summary.detail);

    if (!summary.extraFiles.isEmpty()) {
        lines.append(QString());
        lines.append(QString("远端多余文件 %1 个：").arg(summary.extraFiles.size()));

        for (const QString &path : summary.extraFiles) {
            lines.append(nativePath(path));
        }
        if (includeExtraRetentionHint) {
            lines.append(QString());
            lines.append("提示：远端多余文件不会自动删除");
        }
    }

    return lines.join("\n");
}

int recommendedRobocopyThreadCountImpl(const QVector<qint64> &fileSizes, quint64 remoteLinkBitsPerSecond)
{
    const int pendingCount = fileSizes.size();
    if (pendingCount <= 1) {
        return pendingCount;
    }

    const bool slowLink = remoteLinkBitsPerSecond > 0 && remoteLinkBitsPerSecond <= 100000000ULL;
    const int idealThreadCount = QThread::idealThreadCount();
    const int cpuCount = qMax(4, idealThreadCount > 0 ? idealThreadCount : 4);

    qint64 totalBytes = 0;
    int tinyFileCount = 0;
    for (qint64 size : fileSizes) {
        totalBytes += qMax<qint64>(0, size);
        if (size <= 256 * 1024) {
            tinyFileCount++;
        }
    }

    const qint64 averageBytes = pendingCount > 0 ? totalBytes / pendingCount : 0;
    // 以同步吞吐优先：大文件保持足够并发以掩盖单文件关闭刷盘与远端杀软扫描停顿，
    // 同时避免 32 路超大文件把远端磁盘写碎；小文件提升并发以摊薄 SMB2 元数据往返延迟。
    int maxThreads = 16;
    if (averageBytes >= 16 * 1024 * 1024) {
        maxThreads = 8;
    } else if (averageBytes >= 4 * 1024 * 1024) {
        maxThreads = slowLink ? 8 : 12;
    } else if (averageBytes >= 1024 * 1024) {
        maxThreads = slowLink ? 10 : 16;
    } else if (pendingCount >= 1200 || averageBytes <= 256 * 1024 || tinyFileCount * 10 >= pendingCount * 7) {
        maxThreads = slowLink ? 12 : qBound(16, cpuCount * 2, 24);
    } else {
        maxThreads = slowLink ? 12 : qBound(12, cpuCount * 2, 20);
    }

    return qMin(pendingCount, maxThreads);
}

int recommendedRobocopyThreads(const QVector<PendingCopy> &pendingCopies, quint64 remoteLinkBitsPerSecond = 0)
{
    QVector<qint64> sizes;
    sizes.reserve(pendingCopies.size());
    for (const PendingCopy &copy : pendingCopies) sizes.append(copy.size);
    return recommendedRobocopyThreadCountImpl(sizes, remoteLinkBitsPerSecond);
}

QString formatBytes(qint64 bytes)
{
    if (bytes >= 1024LL * 1024 * 1024) {
        return QString("%1 GB").arg(bytes / (1024.0 * 1024 * 1024), 0, 'f', 2);
    }
    if (bytes >= 1024LL * 1024) {
        return QString("%1 MB").arg(bytes / (1024.0 * 1024), 0, 'f', 1);
    }
    return QString("%1 KB").arg(qMax<qint64>(bytes, 0) / 1024);
}

QString outputTail(const QString &output, int maxLines = 6)
{
    QStringList lines;
    for (const QString &line : output.split(QRegularExpression("[\\r\\n]+"), QString::SkipEmptyParts)) {
        const QString trimmed = line.trimmed();
        if (!trimmed.isEmpty()) {
            lines.append(trimmed);
        }
    }

    if (lines.size() > maxLines) {
        lines = lines.mid(lines.size() - maxLines);
    }
    return lines.join(" | ");
}

#ifdef Q_OS_WIN
QString formatSystemErrorMessage(DWORD errorCode)
{
    wchar_t *buffer = nullptr;
    const DWORD size = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER
                                          | FORMAT_MESSAGE_FROM_SYSTEM
                                          | FORMAT_MESSAGE_IGNORE_INSERTS,
                                      nullptr,
                                      errorCode,
                                      MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                                      reinterpret_cast<LPWSTR>(&buffer),
                                      0,
                                      nullptr);
    if (size == 0 || buffer == nullptr) {
        return QString();
    }

    const QString message = QString::fromWCharArray(buffer, static_cast<int>(size)).trimmed();
    LocalFree(buffer);
    return message;
}

QString describeWindowsError(DWORD errorCode)
{
    switch (errorCode) {
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return "远端文件正在被程序占用，无法覆盖。请关闭远端正在使用该文件的程序后重试。";
    case ERROR_ACCESS_DENIED:
        return "访问被拒绝，可能是目标文件只读、权限不足，或文件正被程序占用";
    case ERROR_PATH_NOT_FOUND:
        return "目标路径不存在";
    case ERROR_FILE_NOT_FOUND:
        return "源文件不存在";
    case ERROR_NETWORK_ACCESS_DENIED:
        return "没有网络共享写入权限";
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:
    case ERROR_NETNAME_DELETED:
        return "网络共享路径不可用、连接已中断，或远程主机未开机";
    case ERROR_DISK_FULL:
        return "目标磁盘空间不足";
    default:
        return formatSystemErrorMessage(errorCode);
    }
}

int extractRobocopyErrorCode(const QString &output)
{
    static const QRegularExpression pattern("(?:ERROR|错误)\\s+(\\d+)", QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatchIterator iterator = pattern.globalMatch(output);
    int errorCode = -1;
    while (iterator.hasNext()) {
        const QRegularExpressionMatch match = iterator.next();
        errorCode = match.captured(1).toInt();
    }
    return errorCode;
}

QString describeRobocopyFailure(int exitCode, const QString &output)
{
    const int errorCode = extractRobocopyErrorCode(output);
    if (errorCode >= 0) {
        const QString reason = describeWindowsError(static_cast<DWORD>(errorCode));
        if (!reason.isEmpty()) {
            return QString("robocopy 同步失败：%1（错误码 %2，退出码 %3）")
                .arg(reason)
                .arg(errorCode)
                .arg(exitCode);
        }
        return QString("robocopy 同步失败，错误码 %1，退出码 %2").arg(errorCode).arg(exitCode);
    }

    const QString tail = outputTail(output);
    if (!tail.isEmpty()) {
        return QString("robocopy 同步失败，退出码 %1：%2").arg(exitCode).arg(tail);
    }

    return QString("robocopy 同步失败，退出码 %1").arg(exitCode);
}

// 本程序创建的共享连接（键为忽略大小写的共享根路径）。连接在程序运行期间保持，
// 不在每轮检查后断开：资源管理器与本程序共用同一登录会话的 SMB 连接，断开会让已打开的共享窗口失效。
QMutex &shareConnectionMutex()
{
    static QMutex mutex;
    return mutex;
}

QHash<QString, QString> &createdShareConnections()
{
    static QHash<QString, QString> connections;
    return connections;
}

bool isCreatedShareConnection(const QString &rootPath)
{
    QMutexLocker locker(&shareConnectionMutex());
    return createdShareConnections().contains(rootPath.toCaseFolded());
}

void rememberCreatedShareConnection(const QString &rootPath)
{
    QMutexLocker locker(&shareConnectionMutex());
    createdShareConnections().insert(rootPath.toCaseFolded(), rootPath);
}

void forgetCreatedShareConnection(const QString &rootPath)
{
    QMutexLocker locker(&shareConnectionMutex());
    createdShareConnections().remove(rootPath.toCaseFolded());
}

QSet<QString> &reusedShareConnections()
{
    static QSet<QString> connections;
    return connections;
}

bool isReusedShareConnection(const QString &rootPath)
{
    QMutexLocker locker(&shareConnectionMutex());
    return reusedShareConnections().contains(rootPath.toCaseFolded());
}

void rememberReusedShareConnection(const QString &rootPath)
{
    QMutexLocker locker(&shareConnectionMutex());
    reusedShareConnections().insert(rootPath.toCaseFolded());
}

void forgetReusedShareConnection(const QString &rootPath)
{
    QMutexLocker locker(&shareConnectionMutex());
    reusedShareConnections().remove(rootPath.toCaseFolded());
}

qint64 remoteTimestampToleranceMs(const QString &remoteRoot)
{
    QString volumeRoot = uncShareRoot(remoteRoot);
    if (volumeRoot.startsWith(QLatin1String("\\\\"))) {
        volumeRoot += QLatin1Char('\\');
    } else {
        const QString native = QDir::toNativeSeparators(QFileInfo(remoteRoot).absoluteFilePath());
        if (native.size() >= 3 && native.at(1) == QLatin1Char(':')) {
            volumeRoot = native.left(3);
        } else {
            return 0;
        }
    }
    wchar_t fsName[64] = {};
    if (!GetVolumeInformationW(reinterpret_cast<LPCWSTR>(volumeRoot.utf16()),
                               nullptr, 0, nullptr, nullptr, nullptr,
                               fsName, static_cast<DWORD>(sizeof(fsName) / sizeof(fsName[0])))) {
        return 0;
    }
    const QString fs = QString::fromWCharArray(fsName).toUpper();
    if (fs == QLatin1String("FAT") || fs == QLatin1String("FAT32")) return 2000;
    if (fs == QLatin1String("EXFAT")) return 10;
    return 0;
}

HANDLE copyProcessJobObject()
{
    static HANDLE job = []() -> HANDLE {
        HANDLE handle = CreateJobObjectW(nullptr, nullptr);
        if (!handle) return nullptr;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(handle, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            CloseHandle(handle);
            return nullptr;
        }
        return handle;
    }();
    return job;
}

void attachChildProcessToCopyJob(qint64 processId)
{
    if (processId <= 0) return;
    HANDLE job = copyProcessJobObject();
    if (!job) return;
    HANDLE processHandle = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(processId));
    if (!processHandle) return;
    AssignProcessToJobObject(job, processHandle);
    CloseHandle(processHandle);
}

struct ScopedProcessJob
{
    ScopedProcessJob() = default;
    ~ScopedProcessJob() { close(); }
    ScopedProcessJob(const ScopedProcessJob &) = delete;
    ScopedProcessJob &operator=(const ScopedProcessJob &) = delete;
    ScopedProcessJob(ScopedProcessJob &&other) noexcept : handle(other.handle) { other.handle = nullptr; }
    ScopedProcessJob &operator=(ScopedProcessJob &&other) noexcept
    {
        if (this != &other) {
            close();
            handle = other.handle;
            other.handle = nullptr;
        }
        return *this;
    }

    bool attach(qint64 processId)
    {
        if (processId <= 0) return false;
        if (!handle) {
            HANDLE created = CreateJobObjectW(nullptr, nullptr);
            if (!created) return false;
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(created, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
                CloseHandle(created);
                return false;
            }
            handle = created;
        }
        HANDLE processHandle = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(processId));
        if (!processHandle) return false;
        const bool ok = AssignProcessToJobObject(handle, processHandle) != FALSE;
        CloseHandle(processHandle);
        return ok;
    }

    void terminate()
    {
        if (handle) TerminateJobObject(handle, 1);
    }

    void close()
    {
        if (handle) {
            CloseHandle(handle);
            handle = nullptr;
        }
    }

    HANDLE handle = nullptr;
};

struct ProcessReaper
{
    QThread thread;
    QObject *worker = nullptr;

    ProcessReaper()
    {
        worker = new QObject();
        worker->moveToThread(&thread);
        thread.start();
    }

    ~ProcessReaper()
    {
        thread.quit();
        thread.wait(2000);
        delete worker;
    }
};

ProcessReaper &copyProcessReaper()
{
    static ProcessReaper reaper;
    return reaper;
}

// 避免 QProcess 析构时在内核 SMB 写挂起期间额外阻塞 30 秒：
// 先用独立 Job Object 结束整棵进程树并短等，若仍有残留内核态退出过程则交由后台回收线程异步收尾。
void detachStuckProcessToReaper(std::unique_ptr<QProcess> &proc, ScopedProcessJob &job)
{
    if (!proc || proc->state() == QProcess::NotRunning) return;
    proc->disconnect();
    ProcessReaper &reaper = copyProcessReaper();
    QProcess *raw = proc.release();
    raw->moveToThread(&reaper.thread);
    HANDLE rawJob = job.handle;
    job.handle = nullptr;
    QMetaObject::invokeMethod(reaper.worker, [raw, rawJob]() {
        if (rawJob) TerminateJobObject(rawJob, 1);
        if (raw->state() != QProcess::NotRunning) {
            raw->kill();
            raw->waitForFinished(10000);
        }
        delete raw;
        if (rawJob) CloseHandle(rawJob);
    }, Qt::QueuedConnection);
}

struct ScopedBlockingIoCancellation
{
    explicit ScopedBlockingIoCancellation(SyncCancelContext *ctx) : context(ctx)
    {
        if (!context) return;
        HANDLE dup = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &dup,
                            THREAD_TERMINATE | SYNCHRONIZE, FALSE, 0)) {
            QMutexLocker locker(&context->ioMutex);
            if (context->flag && context->flag->load()) {
                CloseHandle(dup);
                alreadyCancelled = true;
            } else {
                threadHandle = dup;
                context->blockingThreadHandle = reinterpret_cast<quintptr>(dup);
            }
        }
    }

    ~ScopedBlockingIoCancellation()
    {
        if (context && threadHandle) {
            QMutexLocker locker(&context->ioMutex);
            if (context->blockingThreadHandle == reinterpret_cast<quintptr>(threadHandle)) {
                context->blockingThreadHandle = 0;
            }
        }
        if (threadHandle) CloseHandle(threadHandle);
    }

    SyncCancelContext *context = nullptr;
    HANDLE threadHandle = nullptr;
    bool alreadyCancelled = false;
};

bool isShareAccessible(const QString &rootPath)
{
    const std::wstring path = (rootPath + "\\").toStdWString();
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool connectShare(const QString &fullPath, const QString &username, const QString &password, QString *error,
                  const std::function<void()> &connecting, SyncCancelContext *cancelCtx = nullptr)
{
    const auto isCancel = [&]() { return cancelCtx && cancelCtx->flag && cancelCtx->flag->load(); };
    if (isCancel()) return false;

    const QString rootPath = uncShareRoot(fullPath);
    if (!rootPath.startsWith("\\\\")) {
        return true;
    }

    // 未填写凭据时使用 Windows 当前会话，避免向已可访问的共享提交空密码。
    if (username.isEmpty() && password.isEmpty() && isShareAccessible(rootPath)) {
        return !isCancel();
    }
    if (isCancel()) return false;

    if (isCreatedShareConnection(rootPath)) {
        if (isShareAccessible(rootPath)) return !isCancel();
        forgetCreatedShareConnection(rootPath);
    }
    if (isCancel()) return false;
    if (isReusedShareConnection(rootPath)) {
        if (isShareAccessible(rootPath)) return !isCancel();
        forgetReusedShareConnection(rootPath);
    }
    if (isCancel()) return false;

    std::wstring remote = rootPath.toStdWString();
    NETRESOURCEW resource;
    ZeroMemory(&resource, sizeof(resource));
    resource.dwType = RESOURCETYPE_DISK;
    resource.lpRemoteName = remote.data();

    const std::wstring userValue = username.toStdWString();
    const std::wstring passValue = password.toStdWString();

    auto tryConnect = [&]() -> DWORD {
        if (isCancel()) return ERROR_CANCELLED;
        if (connecting) connecting();
        ScopedBlockingIoCancellation guard(cancelCtx);
        if (guard.alreadyCancelled || isCancel()) return ERROR_CANCELLED;
        return WNetAddConnection2W(&resource,
                                   password.isEmpty() ? (username.isEmpty() ? nullptr : L"") : passValue.c_str(),
                                   username.isEmpty() ? nullptr : userValue.c_str(),
                                   0);
    };

    DWORD result = tryConnect();
    if (result == NO_ERROR) {
        rememberCreatedShareConnection(rootPath);
        return true;
    }
    if (result == ERROR_ALREADY_ASSIGNED || result == ERROR_DEVICE_ALREADY_REMEMBERED) {
        rememberReusedShareConnection(rootPath);
        return true;
    }
    if (result == ERROR_SESSION_CREDENTIAL_CONFLICT) {
        // 当前会话已用其他账号连接该主机（通常是用户在资源管理器中打开的），不能断开它，直接复用并缓存避免重复建连。
        if (isShareAccessible(rootPath)) {
            rememberReusedShareConnection(rootPath);
            return true;
        }
        // 只重建本程序自己创建的连接（例如账号已修改），且不强制关闭已打开的文件。
        if (isCreatedShareConnection(rootPath)
            && WNetCancelConnection2W(remote.c_str(), 0, FALSE) == NO_ERROR) {
            forgetCreatedShareConnection(rootPath);
            result = tryConnect();
            if (result == NO_ERROR) {
                rememberCreatedShareConnection(rootPath);
                return true;
            }
        }
    }

    if (error != nullptr) {
        if (result == ERROR_SESSION_CREDENTIAL_CONFLICT) {
            *error = QString("共享连接失败：当前 Windows 登录已用其他账号连接该主机，且无权访问此共享。"
                             "请在资源管理器中改用相同账号，或断开现有连接后重试（错误码 %1）")
                         .arg(result);
        } else {
            const QString reason = describeWindowsError(result);
            *error = reason.isEmpty()
                ? QString("共享连接失败，错误码 %1").arg(result)
                : QString("共享连接失败：%1（错误码 %2）").arg(reason).arg(result);
        }
    }
    return false;
}

// Copy only the planned files. Per-directory batches also support ../ rules and
// overlapping filters without copying a file twice or widening the selected scope.
bool runDirectoryCopy(SyncWorker *worker, const QString &localBase,
                      const QVector<PendingCopy> &pendingCopies, int threadCount, const QString &operationId,
                      ProcessResourceMonitor *resourceMonitor, const QString &smbServer,
                      const QString &fastCopyProgram, QString *error, bool verify = false,
                      int *lastWin32Error = nullptr)
{
    const bool useFastCopy = !fastCopyProgram.isEmpty();
    const QString program = useFastCopy ? fastCopyProgram : QStringLiteral("robocopy");
    const QString engine = verify ? QStringLiteral("test.exe")
        : useFastCopy ? QStringLiteral("FastCopy") : QStringLiteral("robocopy");
    struct Batch {
        QString sourceDir;
        QString destinationDir;
        QVector<PendingCopy> files;
        qint64 bytes = 0;
    };
    QVector<Batch> batches;
    QMap<QString, QVector<PendingCopy>> groups;
    qint64 totalBytes = 0;
    QStringList pendingFiles;
    for (const PendingCopy &copy : pendingCopies) {
        const QString key = QFileInfo(copy.sourcePath).absolutePath().toCaseFolded() + '\n'
            + QFileInfo(copy.destinationPath).absolutePath().toCaseFolded();
        groups[key].append(copy);
        totalBytes += copy.size;
        pendingFiles.append(copy.relativePath);
    }
    for (auto group = groups.begin(); group != groups.end(); ++group) {
        auto &files = group.value();
        // 按文件体积降序排列（LPT 调度），让大 .pdb 优先并行起跑，避免尾段单线程拖尾和掉零。
        std::sort(files.begin(), files.end(), [](const PendingCopy &a, const PendingCopy &b) {
            return a.size != b.size ? a.size > b.size : a.relativePath < b.relativePath;
        });
        Batch batch;
        batch.sourceDir = QFileInfo(files.first().sourcePath).absolutePath();
        batch.destinationDir = QFileInfo(files.first().destinationPath).absolutePath();
        int commandLength = batch.sourceDir.size() + batch.destinationDir.size() + 512;
        for (const PendingCopy &copy : files) {
            const int nameLength = (useFastCopy ? copy.sourcePath.size() : QFileInfo(copy.sourcePath).fileName().size()) + 3;
            if (!batch.files.isEmpty() && commandLength + nameLength > 24000) {
                batches.append(batch);
                batch.files.clear();
                batch.bytes = 0;
                commandLength = batch.sourceDir.size() + batch.destinationDir.size() + 512;
            }
            batch.files.append(copy);
            batch.bytes += copy.size;
            commandLength += nameLength;
        }
        if (!batch.files.isEmpty()) batches.append(batch);
    }
    pendingFiles.sort(Qt::CaseInsensitive);
    worker->emitRecentFiles(pendingFiles, QString("本轮待复制文件（共 %1 个）").arg(pendingFiles.size()));
    QStringList processed;
    qint64 completedBytes = 0;
    const auto fastCopyFiles = useFastCopy ? std::make_unique<QTemporaryDir>() : nullptr;
    if (useFastCopy && !fastCopyFiles->isValid()) {
        *error = QStringLiteral("无法创建 FastCopy 文件清单目录：%1").arg(fastCopyFiles->errorString());
        return false;
    }
    QElapsedTimer elapsed;
    elapsed.start();
    qint64 nextSpeedEmitMs = 0;
    const int batchLimit = verify ? 1 : qMin(batches.size(), useFastCopy ? 2 : 4);
    const auto smallBatch = [&](const Batch &batch) {
        return batchLimit > 1 && batch.files.size() <= (useFastCopy ? 8 : 128) && batch.bytes <= 16 * 1024 * 1024;
    };
    // 每台主机保留原有的一批复制，额外的并发批次在所有主机之间共享。
    static QSemaphore extraBatchSlots(3);
    struct ActiveBatch {
        explicit ActiveBatch(int batchIndex, QSemaphore *slot) : index(batchIndex), extraSlot(slot) {}
        ~ActiveBatch()
        {
            registration.reset();
            if (handle) CloseHandle(handle);
            detachStuckProcessToReaper(process, job);
        }

        int index;
        QSemaphoreReleaser extraSlot;
        std::unique_ptr<QProcess> process = std::make_unique<QProcess>();
        ScopedProcessJob job;
        HANDLE handle = nullptr;
        std::unique_ptr<ProcessResourceMonitor::CopyProcessRegistration> registration;
        QString logPath;
        QByteArray output;
        qint64 written = 0;
    };

    QEventLoop batchEvent;
    QTimer checkpoint;
    checkpoint.setSingleShot(true);
    QObject::connect(&checkpoint, &QTimer::timeout, &batchEvent, &QEventLoop::quit);
    QObject::connect(worker, &SyncWorker::cancelRequested, &batchEvent, &QEventLoop::quit);
    SyncEtaEstimator etaEstimator;
    std::vector<std::unique_ptr<ActiveBatch>> active;
    const auto startBatch = [&](ActiveBatch &transfer) {
        const Batch &batch = batches.at(transfer.index);
        QStringList arguments;
        if (useFastCopy) {
            QFile manifest(fastCopyFiles->filePath(QStringLiteral("%1.txt").arg(transfer.index)));
            if (!manifest.open(QIODevice::WriteOnly)) {
                *error = QStringLiteral("无法创建 FastCopy 文件清单：%1").arg(manifest.errorString());
                return false;
            }
            // FastCopy 3.63 reads absolute paths as UTF-16LE with one path per CRLF-delimited line.
            QString paths(QChar(0xfeff));
            for (const auto &copy : batch.files)
                paths += nativePath(copy.sourcePath) + QStringLiteral("\r\n");
            const QByteArray data(reinterpret_cast<const char *>(paths.utf16()), int(paths.size() * sizeof(ushort)));
            if (manifest.write(data) != data.size() || !manifest.flush()) {
                *error = QStringLiteral("无法保存 FastCopy 文件清单：%1").arg(manifest.errorString());
                return false;
            }
            manifest.close();
            transfer.logPath = fastCopyFiles->filePath(QStringLiteral("%1.log").arg(transfer.index));
            QString destination = nativePath(batch.destinationDir);
            if (!destination.endsWith(QLatin1Char('\\')))
                destination += QLatin1Char('\\');
            arguments << QStringLiteral("/no_ui") << QStringLiteral("/force_close") << QStringLiteral("/cmd=force_copy")
                      << QStringLiteral("/bufsize=64") << QStringLiteral("/force_start=2") << QStringLiteral("/speed=full")
                      << (verify ? QStringLiteral("/verify=TRUE") : QStringLiteral("/verify=FALSE"))
                      << QStringLiteral("/acl=FALSE") << QStringLiteral("/stream=FALSE")
                      << QStringLiteral("/linkdest=FALSE") << QStringLiteral("/recreate=FALSE") << QStringLiteral("/postproc=FALSE")
                      << QStringLiteral("/log") << QStringLiteral("/utf8") << QStringLiteral("/filelog=FALSE")
                      << QStringLiteral("/logfile=") + nativePath(transfer.logPath)
                      << QStringLiteral("/srcfile_w=") + nativePath(manifest.fileName())
                      << QStringLiteral("/to=") + destination;
        } else {
            arguments << nativePath(batch.sourceDir) << nativePath(batch.destinationDir);
            for (const auto &copy : batch.files)
                arguments.append(QFileInfo(copy.sourcePath).fileName());
            // No /S: the explicit file list is scoped to this one directory.
            const int threads = smallBatch(batch)
                ? qBound(1, threadCount / batchLimit, batch.files.size()) : qMax(1, threadCount);
            // 清单已排除一致文件，强制覆盖同时间同大小但内容不同的目标。
            if (std::any_of(batch.files.cbegin(), batch.files.cend(), [](const PendingCopy &file) {
                    return file.contentConflict;
                })) arguments << "/IM";
            arguments << "/IS" << "/IT" << "/R:0" << "/W:0" << QString("/MT:%1").arg(threads)
                      << "/COPY:DAT" << "/DCOPY:DA" << "/XX" << "/FP" << "/NC" << "/NS"
                      << "/NDL" << "/NJH" << "/NJS" << "/NP";
            const auto fixedDrive = [](const QString &dir) {
                return dir.size() >= 3 && dir.at(1) == ':' &&
                    GetDriveTypeW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(dir.left(3)).utf16())) == DRIVE_FIXED;
            };
            // SMB 网络共享禁用 /J（无缓冲 I/O 会绕过 SMB 客户端异步写回缓存，导致实测速度暴跌）；
            // 仅在本机固定磁盘间复制超超大文件时启用 /J。
            const qint64 average = batch.files.isEmpty() ? 0 : batch.bytes / batch.files.size();
            if (average >= 512 * 1024 * 1024 && fixedDrive(batch.sourceDir) && fixedDrive(batch.destinationDir))
                arguments << "/J";
        }
        if (worker->isCancelled()) { *error = "同步已被用户取消"; return false; }
        QProcess &process = *transfer.process;
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
            args->flags |= CREATE_NO_WINDOW;
        });
        QObject::connect(&process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), &batchEvent, &QEventLoop::quit);
        worker->recordDiagnostic(useFastCopy ? "sync.fastcopy_start" : "sync.robocopy_start", {{"run", operationId},
            {"batch", transfer.index + 1}, {"total_batches", batches.size()}, {"engine", engine},
            {"arguments", QJsonArray::fromStringList(arguments)},
            {"files", batch.files.size()}, {"bytes", double(batch.bytes)}});
        process.start(program, arguments);
        if (!process.waitForStarted(5000)) {
            worker->recordDiagnostic(useFastCopy ? "sync.fastcopy_start_failed" : "sync.robocopy_start_failed",
                {{"run", operationId}, {"process_error", int(process.error())}}, true);
            *error = QString("无法启动 %1：%2").arg(engine, process.errorString());
            return false;
        }
        const qint64 processId = process.processId();
        if (processId > 0) {
            if (!transfer.job.attach(processId)) {
                attachChildProcessToCopyJob(processId);
            }
            transfer.handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(processId));
        }
        transfer.registration = std::make_unique<ProcessResourceMonitor::CopyProcessRegistration>(
            resourceMonitor, reinterpret_cast<quintptr>(transfer.handle), smbServer);
        return true;
    };

    const auto finishBatch = [&](ActiveBatch &transfer) {
        const Batch &batch = batches.at(transfer.index);
        const QString scope = QDir(localBase).relativeFilePath(batch.sourceDir);
        const QProcess &process = *transfer.process;
        QByteArray &output = transfer.output;
        const bool failed = process.exitStatus() != QProcess::NormalExit
            || (useFastCopy ? process.exitCode() != 0 : process.exitCode() >= 8);
        if (failed && useFastCopy) {
            QFile log(transfer.logPath);
            if (log.open(QIODevice::ReadOnly)) {
                if (log.size() > 65536)
                    log.seek(log.size() - 65536);
                output.append(log.readAll());
            }
            const QString message = outputTail(QString::fromUtf8(output));
            *error = QStringLiteral("%1：%2 复制失败（退出码 %3）%4")
                .arg(nativePath(scope), engine).arg(process.exitCode()).arg(message.isEmpty() ? QString() : QStringLiteral("：") + message);
            worker->recordDiagnostic("sync.fastcopy_failed", {{"run", operationId}, {"batch", transfer.index + 1},
                {"exit", process.exitCode()}, {"output", message}}, true);
            return false;
        }
        if (failed) {
            const QString processOutput = QString::fromLocal8Bit(output);
            const int win32Code = extractRobocopyErrorCode(processOutput);
            if (lastWin32Error) *lastWin32Error = win32Code;
            worker->recordDiagnostic("sync.robocopy_error_details", {{"run", operationId}, {"batch", transfer.index + 1},
                {"exit", process.exitCode()}, {"output", processOutput}, {"error", process.errorString()}}, true);
            worker->recordDiagnostic("sync.robocopy_failed", {{"run", operationId}, {"batch", transfer.index + 1},
                {"exit", process.exitCode()}, {"win32", win32Code}}, true);
            *error = QString("%1：%2").arg(nativePath(scope), process.exitStatus() == QProcess::NormalExit
                ? describeRobocopyFailure(process.exitCode(), processOutput)
                : QString("robocopy 异常退出：%1").arg(outputTail(processOutput)));
            return false;
        }
        for (const PendingCopy &copy : batch.files) processed.prepend(copy.relativePath);
        worker->recordDiagnostic(useFastCopy ? "sync.fastcopy_done" : "sync.robocopy_done",
            {{"run", operationId}, {"batch", transfer.index + 1}, {"exit", process.exitCode()},
            {"files", batch.files.size()}, {"elapsed_ms", double(elapsed.elapsed())}});
        completedBytes += batch.bytes;
        return true;
    };

    const auto stopActive = [&](const QString &title) {
        for (const auto &transfer : active) {
            transfer->job.terminate();
            if (transfer->process && transfer->process->state() != QProcess::NotRunning)
                transfer->process->kill();
        }
        QElapsedTimer deadline;
        deadline.start();
        for (const auto &transfer : active) {
            if (transfer->process && transfer->process->state() != QProcess::NotRunning)
                transfer->process->waitForFinished(qMax(0, 800 - int(deadline.elapsed())));
            detachStuckProcessToReaper(transfer->process, transfer->job);
        }
        worker->emitRecentFiles(processed, title.arg(processed.size()));
    };

    int next = 0;
    while (next < batches.size() || !active.empty()) {
        worker->flushDiagnostics(false);
        if (worker->isCancelled()) {
            stopActive(QStringLiteral("本轮处理记录（已取消，共 %1 个）"));
            *error = QStringLiteral("同步已被用户取消");
            return false;
        }

        // 仅交错不同目标目录的小批次。大批次和自定义组件继续独占各自的复制阶段。
        while (next < batches.size() && int(active.size()) < batchLimit) {
            QSemaphore *slot = nullptr;
            if (!active.empty()) {
                const Batch &batch = batches.at(next);
                const bool blocked = !smallBatch(batch) || std::any_of(active.cbegin(), active.cend(), [&](const auto &transfer) {
                    const Batch &running = batches.at(transfer->index);
                    return !smallBatch(running) || running.destinationDir.compare(batch.destinationDir, Qt::CaseInsensitive) == 0;
                });
                if (blocked || !extraBatchSlots.tryAcquire()) break;
                slot = &extraBatchSlots;
            }
            active.push_back(std::make_unique<ActiveBatch>(next++, slot));
            if (!startBatch(*active.back())) {
                stopActive(QStringLiteral("本轮处理记录（同步失败，共 %1 个）"));
                return false;
            }
        }

        bool finished = false;
        qint64 inFlightBytes = 0;
        for (auto it = active.begin(); it != active.end();) {
            ActiveBatch &transfer = **it;
            transfer.output.append(transfer.process->readAllStandardOutput());
            if (transfer.output.size() > 65536) transfer.output = transfer.output.right(65536);
            if (transfer.process->state() == QProcess::NotRunning) {
                if (!finishBatch(transfer)) {
                    stopActive(QStringLiteral("本轮处理记录（同步失败，共 %1 个）"));
                    return false;
                }
                it = active.erase(it);
                finished = true;
            } else {
                IO_COUNTERS counters = {};
                if (transfer.handle && GetProcessIoCounters(transfer.handle, &counters)) {
                    const qint64 written = qMin(static_cast<qint64>(counters.WriteTransferCount), batches.at(transfer.index).bytes);
                    transfer.written = qMax(transfer.written, written);
                }
                inFlightBytes += transfer.written;
                ++it;
            }
        }
        if (finished)
            worker->emitRecentFiles(processed, QString("本轮处理记录（共 %1 个，最新在前）").arg(processed.size()));
        if (active.empty()) continue;

        const int first = active.front()->index;
        const QString scope = QDir(localBase).relativeFilePath(batches.at(first).sourceDir);
        const qint64 transferred = completedBytes + inFlightBytes;
        const qint64 elapsedMs = elapsed.elapsed();
        const double speedBps = (transferred > 0 && elapsedMs >= 1000)
            ? (double(transferred) * 1000.0 / double(elapsedMs)) : -1.0;
        const qint64 etaSeconds = etaEstimator.update(elapsedMs, transferred, totalBytes);
        const int percent = totalBytes > 0 ? int(transferred * 99 / totalBytes)
            : (next - int(active.size())) * 99 / batches.size();
        QString detail = QString("同步 %1（第 %2/%3 组），已复制 %4 / %5，已运行 %6 秒")
            .arg(nativePath(scope)).arg(first + 1).arg(batches.size())
            .arg(formatBytes(transferred), formatBytes(totalBytes)).arg(elapsedMs / 1000);
        if (speedBps >= 0.0)
            detail += QStringLiteral("，约 %1").arg(formatNetworkRate(speedBps));
        if (etaSeconds >= 0)
            detail += QStringLiteral("，剩余%1").arg(SyncEtaEstimator::formatEta(etaSeconds));
        else if (elapsedMs >= 1000)
            detail += QStringLiteral("，剩余时间估算中…");
        if (elapsedMs >= nextSpeedEmitMs) {
            nextSpeedEmitMs = elapsedMs + 500;
            worker->emitCopySpeed(speedBps, elapsedMs);
            worker->emitCopyEta(etaSeconds);
        }
        worker->emitProgress(qBound(0, percent, 99), detail);
        if (!finished && !worker->isCancelled()) {
            checkpoint.start(100);
            batchEvent.exec(QEventLoop::ExcludeUserInputEvents);
            checkpoint.stop();
        }
    }
    return !worker->isCancelled();
}
struct RcloneBatch
{
    QString sourceRoot;
    QString destinationRoot;
    QMap<QString, const PendingCopy *> files;
    qint64 bytes = 0;
};

QVector<RcloneBatch> buildRcloneBatches(const QString &localRoot, const QString &remoteRoot,
                                       const QVector<PendingCopy> &pendingCopies, QString *error)
{
    int maxDepth = 0;
    for (const auto &copy : pendingCopies) {
        int depth = 0;
        while (copy.relativePath.mid(depth * 3, 3) == QLatin1String("../"))
            ++depth;
        maxDepth = qMax(maxDepth, depth);
    }

    QVector<RcloneBatch> batches{{localRoot, remoteRoot, {}, 0}};
    for (int depth = 0; depth < maxDepth; ++depth) {
        const auto &inner = batches.constLast();
        batches.append(RcloneBatch{SyncPlan::resolvePath(inner.sourceRoot, QStringLiteral("..")),
                                   SyncPlan::resolvePath(inner.destinationRoot, QStringLiteral("..")), {}, 0});
    }

    for (const auto &copy : pendingCopies) {
        bool assigned = false;
        // Prefer the broadest pair of roots that maps the exact same relative file on both sides.
        for (int i = batches.size() - 1; i >= 0; --i) {
            auto &batch = batches[i];
            const QString relative = QDir(batch.sourceRoot).relativeFilePath(copy.sourcePath);
            if (relative.isEmpty() || relative == QLatin1String("..") || relative.startsWith(QLatin1String("../"))
                || QDir::isAbsolutePath(relative) || relative.contains(QLatin1Char('\r')) || relative.contains(QLatin1Char('\n')))
                continue;
            const QString destination = QDir::cleanPath(QDir(batch.destinationRoot).filePath(relative));
            if (destination.compare(QDir::cleanPath(copy.destinationPath), Qt::CaseInsensitive) != 0)
                continue;
            batch.files.insert(relative, &copy);
            batch.bytes += copy.size;
            assigned = true;
            break;
        }
        if (!assigned) {
            *error = QStringLiteral("rclone 无法保持文件的目标路径：%1").arg(nativePath(copy.relativePath));
            return {};
        }
    }
    batches.erase(std::remove_if(batches.begin(), batches.end(), [](const RcloneBatch &batch) {
        return batch.files.isEmpty();
    }), batches.end());
    return batches;
}

bool runRclone(SyncWorker *worker, const QString &program, const QString &localRoot, const QString &remoteRoot,
               const QVector<PendingCopy> &pendingCopies, qint64 totalBytes, int transfers, const QString &operationId,
               ProcessResourceMonitor *resourceMonitor, const QString &smbServer, QString *error)
{
    const auto batches = buildRcloneBatches(localRoot, remoteRoot, pendingCopies, error);
    if (batches.isEmpty())
        return false;
    QTemporaryDir manifests;
    if (!manifests.isValid()) {
        *error = QStringLiteral("无法创建 rclone 文件清单目录：%1").arg(manifests.errorString());
        return false;
    }
    QStringList pendingFiles;
    for (const auto &copy : pendingCopies)
        pendingFiles.append(copy.relativePath);
    pendingFiles.sort(Qt::CaseInsensitive);
    worker->emitRecentFiles(pendingFiles, QString("本轮待复制文件（共 %1 个）").arg(pendingFiles.size()));

    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    for (const QString &key : environment.keys()) {
        if (key.startsWith(QLatin1String("RCLONE_"), Qt::CaseInsensitive))
            environment.remove(key);
    }
    QElapsedTimer elapsed;
    elapsed.start();
    QStringList processed;
    qint64 completedBytes = 0;
    for (int i = 0; i < batches.size(); ++i) {
        if (worker->isCancelled())
            return false;
        const auto &batch = batches.at(i);
        QFile manifest(manifests.filePath(QStringLiteral("%1.txt").arg(i)));
        if (!manifest.open(QIODevice::WriteOnly)) {
            *error = QStringLiteral("无法创建 rclone 文件清单：%1").arg(manifest.errorString());
            return false;
        }
        for (auto it = batch.files.cbegin(); it != batch.files.cend(); ++it) {
            if (worker->isCancelled())
                return false;
            const QByteArray line = it.key().toUtf8() + '\n';
            if (manifest.write(line) != line.size()) {
                *error = QStringLiteral("无法写入 rclone 文件清单：%1").arg(manifest.errorString());
                return false;
            }
        }
        if (!manifest.flush()) {
            *error = QStringLiteral("无法保存 rclone 文件清单：%1").arg(manifest.errorString());
            return false;
        }
        manifest.close();
        if (worker->isCancelled())
            return false;

        // Preserve SyncTool's file selection and reuse the Windows share connection.
        const QStringList arguments{
            QStringLiteral("copy"), nativePath(batch.sourceRoot), nativePath(batch.destinationRoot),
            QStringLiteral("--config=NUL"), QStringLiteral("--files-from-raw"), nativePath(manifest.fileName()),
            QStringLiteral("--no-traverse"), QStringLiteral("--no-check-dest"), QStringLiteral("--no-unicode-normalization"),
            QStringLiteral("--no-update-dir-modtime"), QStringLiteral("--ignore-checksum"),
            QStringLiteral("--retries=1"), QStringLiteral("--low-level-retries=1"),
            QStringLiteral("--transfers"), QString::number(transfers), QStringLiteral("--checkers"), QString::number(transfers),
            QStringLiteral("--buffer-size=4Mi"), QStringLiteral("--multi-thread-streams=0"),
            QStringLiteral("--use-json-log"), QStringLiteral("--log-level=INFO"), QStringLiteral("--stats=1s")
        };
        auto processPtr = std::make_unique<QProcess>();
        QProcess &process = *processPtr;
        ScopedProcessJob job;
        struct RcloneReapGuard {
            std::unique_ptr<QProcess> &proc;
            ScopedProcessJob &job;
            ~RcloneReapGuard() { detachStuckProcessToReaper(proc, job); }
        } reapGuard{processPtr, job};
        process.setProcessEnvironment(environment);
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
            args->flags |= CREATE_NO_WINDOW;
        });
        worker->recordDiagnostic("sync.rclone_start", {{"run", operationId}, {"batch", i + 1},
            {"program", nativePath(program)}, {"total_batches", batches.size()}, {"files", batch.files.size()}, {"bytes", double(batch.bytes)}});
        process.start(program, arguments);
        if (!process.waitForStarted(5000)) {
            *error = QStringLiteral("无法启动 rclone：%1").arg(process.errorString());
            return false;
        }

        const qint64 processId = process.processId();
        if (!job.attach(processId)) {
            attachChildProcessToCopyJob(processId);
        }
        HANDLE handle = processId > 0
            ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(processId)) : nullptr;
        struct HandleCloser { HANDLE handle; ~HandleCloser() { if (handle) CloseHandle(handle); } } closer{handle};
        ProcessResourceMonitor::CopyProcessRegistration registration(
            resourceMonitor, reinterpret_cast<quintptr>(handle), smbServer);
        QByteArray output;
        QString lastError;
        SyncEtaEstimator etaEstimator;
        qint64 written = 0;
        qint64 nextProgressMs = 0;
        const auto progress = [&]() {
            const auto nowMs = elapsed.elapsed();
            if (nowMs < nextProgressMs)
                return;
            nextProgressMs = nowMs + 1000;
            const qint64 transferred = completedBytes + written;
            const double speedBps = (transferred > 0 && nowMs >= 1000)
                ? (double(transferred) * 1000.0 / double(nowMs)) : -1.0;
            const qint64 etaSeconds = etaEstimator.update(nowMs, transferred, totalBytes);
            const int percent = totalBytes > 0
                ? int(transferred * 99 / totalBytes)
                : i * 99 / batches.size();
            QString detail = QStringLiteral("rclone（第 %1/%2 组），已复制 %3 / %4，已运行 %5 秒")
                .arg(i + 1).arg(batches.size()).arg(formatBytes(transferred), formatBytes(totalBytes))
                .arg(nowMs / 1000);
            if (speedBps >= 0.0)
                detail += QStringLiteral("，约 %1").arg(formatNetworkRate(speedBps));
            if (etaSeconds >= 0)
                detail += QStringLiteral("，剩余%1").arg(SyncEtaEstimator::formatEta(etaSeconds));
            else if (nowMs >= 1000)
                detail += QStringLiteral("，剩余时间估算中…");
            worker->emitCopySpeed(speedBps, nowMs);
            worker->emitCopyEta(etaSeconds);
            worker->emitProgress(qBound(0, percent, 99), detail);
        };
        const auto readOutput = [&](bool finished) {
            output += process.readAllStandardOutput();
            if (finished && !output.isEmpty() && !output.endsWith('\n'))
                output.append('\n');
            int offset = 0;
            for (int end = output.indexOf('\n'); end >= 0; end = output.indexOf('\n', offset)) {
                const QByteArray line = output.mid(offset, end - offset);
                offset = end + 1;
                const auto record = QJsonDocument::fromJson(line).object();
                if (record.isEmpty()) {
                    if (!line.trimmed().isEmpty())
                        lastError = QString::fromUtf8(line).trimmed();
                    continue;
                }
                const auto level = record.value(QStringLiteral("level")).toString();
                const auto message = record.value(QStringLiteral("msg")).toString();
                if (level == QLatin1String("error") || level == QLatin1String("fatal"))
                    lastError = message;
                const auto bytes = record.value(QStringLiteral("stats")).toObject().value(QStringLiteral("bytes"));
                if (bytes.isDouble())
                    written = qMax(written, qint64(qBound(0.0, bytes.toDouble(), double(batch.bytes))));
                if (message.startsWith(QLatin1String("Copied ("))) {
                    const auto file = batch.files.constFind(record.value(QStringLiteral("object")).toString());
                    if (file != batch.files.cend())
                        processed.prepend(file.value()->relativePath);
                }
            }
            output.remove(0, offset);
        };
        progress();
        while (process.state() != QProcess::NotRunning) {
            worker->flushDiagnostics(false);
            if (worker->isCancelled()) {
                job.terminate();
                process.kill();
                process.waitForFinished(800);
                readOutput(false);
                detachStuckProcessToReaper(processPtr, job);
                worker->emitRecentFiles(processed, QString("本轮处理记录（已取消，共 %1 个）").arg(processed.size()));
                return false;
            }
            process.waitForFinished(50);
            readOutput(false);
            progress();
        }
        readOutput(true);
        if (worker->isCancelled())
            return false;
        if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
            if (lastError.isEmpty())
                lastError = process.errorString();
            *error = QStringLiteral("rclone 第 %1/%2 组失败（退出码 %3）：%4")
                .arg(i + 1).arg(batches.size()).arg(process.exitCode()).arg(lastError);
            worker->recordDiagnostic("sync.rclone_failed", {{"run", operationId}, {"batch", i + 1},
                {"exit", process.exitCode()}, {"error", lastError}}, true);
            worker->emitRecentFiles(processed, QString("本轮处理记录（同步失败，共 %1 个）").arg(processed.size()));
            return false;
        }
        completedBytes += batch.bytes;
        worker->recordDiagnostic("sync.rclone_done", {{"run", operationId}, {"batch", i + 1},
            {"files", batch.files.size()}, {"elapsed_ms", double(elapsed.elapsed())}});
        worker->emitRecentFiles(processed, QString("本轮处理记录（共 %1 个，最新在前）").arg(processed.size()));
    }
    return !worker->isCancelled();
}

bool runTestCopy(SyncWorker *worker, const QString &program, const QString &localRoot, const QVector<PendingCopy> &copies,
                 const QString &lockPath, const QString &operationId,
                 ProcessResourceMonitor *resourceMonitor, const QString &smbServer, QString *error)
{
    if (!QDir().mkpath(QFileInfo(lockPath).absolutePath())) {
        *error = QStringLiteral("无法创建 test.exe 锁文件目录。");
        return false;
    }
    QLockFile lock(lockPath);
    lock.setStaleLockTime(0);
    if (!lock.tryLock()) {
        *error = QStringLiteral("无法锁定 test.exe 同步记录，或已有相同目标正在同步。");
        return false;
    }

    QHash<QString, QString> stagedDirs;
    std::vector<std::unique_ptr<QTemporaryDir>> temporaryDirs;
    QVector<PendingCopy> staged;
    staged.reserve(copies.size());
    // 同一目标目录共享临时目录，写入及校验完成后只在同一共享内重命名。
    for (const PendingCopy &copy : copies) {
        if (worker->isCancelled()) return false;
        const QString parent = QFileInfo(copy.destinationPath).absolutePath();
        const QString key = parent.toCaseFolded();
        if (!stagedDirs.contains(key)) {
            if (!QDir().mkpath(parent)) {
                *error = QStringLiteral("无法创建目标目录：%1").arg(nativePath(parent));
                return false;
            }
            auto dir = std::make_unique<QTemporaryDir>(QDir(parent).filePath(QStringLiteral(".synctool-XXXXXX")));
            if (!dir->isValid()) {
                *error = QStringLiteral("无法在目标共享创建临时目录：%1").arg(nativePath(parent));
                return false;
            }
            stagedDirs.insert(key, dir->path());
            temporaryDirs.push_back(std::move(dir));
        }
        PendingCopy item = copy;
        item.destinationPath = QDir(stagedDirs.value(key)).filePath(QFileInfo(copy.sourcePath).fileName());
        staged.append(item);
    }
    if (!runDirectoryCopy(worker, localRoot, staged, 1, operationId, resourceMonitor, smbServer, program, error, true))
        return false;

    int installed = 0;
    for (int i = 0; i < copies.size() && !worker->isCancelled(); ++i) {
        const PendingCopy &copy = copies.at(i);
        const QFileInfo source(copy.sourcePath);
        const QFileInfo stagedFile(staged.at(i).destinationPath);
        if (!source.isFile() || source.size() != copy.size || source.lastModified().toMSecsSinceEpoch() != copy.modifiedMs) {
            *error = QStringLiteral("复制期间源文件发生变化：%1").arg(nativePath(copy.relativePath));
            break;
        }
        if (!stagedFile.isFile() || stagedFile.isSymLink()) {
            *error = QStringLiteral("找不到 test.exe 已校验的临时文件：%1").arg(nativePath(copy.relativePath));
            break;
        }
        const qint64 stagedSize = stagedFile.size();
        const std::wstring from = nativePath(stagedFile.filePath()).toStdWString();
        const std::wstring to = nativePath(copy.destinationPath).toStdWString();
        if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            const DWORD code = GetLastError();
            *error = QStringLiteral("无法替换目标文件 %1（Windows 错误 %2）。").arg(nativePath(copy.relativePath)).arg(code);
            break;
        }
        const QFileInfo destination(copy.destinationPath);
        if (!destination.isFile() || destination.size() != stagedSize) {
            *error = QStringLiteral("目标文件替换后的大小与临时文件不一致：%1").arg(nativePath(copy.relativePath));
            break;
        }
        ++installed;
    }
    if (installed > 0)
        worker->recordDiagnostic("sync.test_copy_installed", {{"engine", "test.exe"}, {"files", installed}});
    return installed == copies.size() && !worker->isCancelled();
}

#endif

SyncWorker::ComparisonSummary compareFiles(const QHash<QString, SyncWorker::LocalFile> &localFiles,
                                           const QHash<QString, RemoteFile> &remoteFiles,
                                           QVector<PendingCopy> *pendingCopies,
                                           const QString &remoteRoot, const QStringList &testCopyTypes,
                                           const std::atomic<bool> &cancelled, QString &error,
                                           QVector<PendingCopy> *testCopies = nullptr,
                                           Verification *verification = nullptr,
                                           const QSet<QString> *recheck = nullptr,
                                           qint64 timestampToleranceMs = 0)
{
    SyncWorker::ComparisonSummary summary;
    if (verification) verification->begin(localFiles);
    QMap<QString, QByteArray> differences;
    summary.localCount = localFiles.size();

    const bool useAllTestCopy = testCopyTypes.contains(QStringLiteral("*"))
        || testCopyTypes.contains(QStringLiteral("*.*"));
    for (auto it = localFiles.constBegin(); it != localFiles.constEnd(); ++it) {
        const QString relativePath = it.value().relativePath;
        if (cancelled.load()) return summary;
        const auto &pathKey = it.key();
        const SyncWorker::LocalFile &local = it.value();
        const auto remoteIt = remoteFiles.constFind(pathKey);
        const RemoteFile *remote = remoteIt == remoteFiles.constEnd() ? nullptr : &remoteIt.value();
        const bool useTestCopy = useAllTestCopy
            || (!testCopyTypes.isEmpty() && testCopyTypes.contains(QFileInfo(relativePath).suffix().toLower()));
        if (verification) verification->advance(local.size);
        const bool checkBytes = verification && (!recheck || recheck->contains(pathKey));
        const bool matches = remote && comparable(local, *remote, timestampToleranceMs)
            && (!checkBytes || verification->matches(local, *remote, error));
        if (!error.isEmpty() || cancelled.load() || (verification && verification->deferred)) return summary;
        if (matches) {
            summary.matchingCount++;
            continue;
        }

        QVector<PendingCopy> *queue = useTestCopy ? testCopies : pendingCopies;
        if (queue) {
            queue->append({local.absolutePath, remote ? remote->absolutePath : QDir(remoteRoot).filePath(relativePath),
                           relativePath, local.size, local.modifiedMs, remote && comparable(local, *remote, timestampToleranceMs)});
        }
        summary.totalCopyBytes += local.size;
        if (!remote) {
            differences.insert(pathKey, QJsonDocument(QJsonArray{"missing", QString::number(local.size), QString::number(local.modifiedMs)}).toJson(QJsonDocument::Compact));
            summary.missingCount++;
        } else {
            summary.outdatedCount++;
            differences.insert(pathKey, QJsonDocument(QJsonArray{"outdated", QString::number(local.size), QString::number(local.modifiedMs),
                QString::number(remote->size), QString::number(remote->modifiedMs)}).toJson(QJsonDocument::Compact));
        }
    }

    for (auto it = remoteFiles.constBegin(); it != remoteFiles.constEnd(); ++it) {
        if (!localFiles.contains(it.key())) {
            differences.insert(it.key(), QJsonDocument(QJsonArray{"extra", QString::number(it.value().size),
                QString::number(it.value().modifiedMs)}).toJson(QJsonDocument::Compact));
            summary.extraCount++;
            summary.extraFiles.append(it.value().relativePath);
        }
    }

    std::sort(summary.extraFiles.begin(), summary.extraFiles.end());
    QCryptographicHash digest(QCryptographicHash::Sha256);
    for (auto it = differences.constBegin(); it != differences.constEnd(); ++it) {
        digest.addData(QJsonDocument(QJsonArray{it.key()}).toJson(QJsonDocument::Compact));
        digest.addData(it.value());
    }
    summary.diagnosticSignature = digest.result();
    summary.detail = summaryText(summary);
    return summary;
}
}

SyncWorker::SyncWorker(HostEntry host, QString releaseDir, QStringList fileTypes, bool performCopy,
                       QVector<SyncRule> rules, QObject *parent, QStringList exclusions,
                       std::shared_ptr<ProcessResourceMonitor> resourceMonitor, CopyEngine copyEngine,
                       QStringList testCopyFileTypes)
    : QObject(parent)
    , m_host(host)
    , m_releaseDir(releaseDir)
    , m_fileTypes(fileTypes)
    , m_rules(std::move(rules))
    , m_exclusions(std::move(exclusions))
    , m_operationId(QUuid::createUuid().toString(QUuid::WithoutBraces))
    , m_parentAction(Diagnostics::lastUserAction())
    , m_performCopy(performCopy)
    , m_cancelled(std::make_shared<std::atomic<bool>>(false))
    , m_cancelContext(std::make_shared<SyncCancelContext>(m_cancelled))
    , m_resourceMonitor(std::move(resourceMonitor))
    , m_copyEngine(copyEngine)
    , m_testCopyFileTypes(std::move(testCopyFileTypes))
{
}

SyncWorker::DumpResult SyncWorker::scanDumps(const HostEntry &host)
{
    DumpResult result;
#ifdef Q_OS_WIN
    const QString root = normalizeQtPath(host.sharePath);
    if (!QDir::isAbsolutePath(root) || root.contains('*') || root.contains('?')) {
        result.error = "共享目录路径无效";
        return result;
    }
    if (!connectShare(root, host.username, host.password, &result.error, {})) return result;
    const QDir dir(root);
    const auto pattern = QDir::toNativeSeparators(dir.filePath("*")).toStdWString();
    WIN32_FIND_DATAW data{};
    // 一次枚举取得时间和大小，避免逐个请求 SMB 属性，并区分空目录与访问失败。
    HANDLE handle = FindFirstFileW(pattern.c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND)
            result.error = QString("无法读取目录（%1）%2").arg(error).arg(describeWindowsError(error));
        return result;
    }
    const QStringList extensions{"dmp", "mdmp", "hdmp", "dump"};
    do {
        if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const QString name = QString::fromWCharArray(data.cFileName);
        if (!extensions.contains(QFileInfo(name).suffix(), Qt::CaseInsensitive)) continue;
        const auto time = data.ftLastWriteTime;
        const quint64 ticks = (quint64(time.dwHighDateTime) << 32) | time.dwLowDateTime;
        // FILETIME 从 1601 年起按 100 ns 计数，转换为 Unix 毫秒。
        const auto modified = QDateTime::fromMSecsSinceEpoch(qint64(ticks / 10000) - 11644473600000LL, Qt::UTC);
        const qint64 size = (qint64(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        result.files.append(DumpFile{QDir::toNativeSeparators(dir.filePath(name)), modified, size});
    } while (FindNextFileW(handle, &data));
    const DWORD error = GetLastError();
    FindClose(handle);
    if (error != ERROR_NO_MORE_FILES) {
        result.files.clear();
        result.error = QString("目录读取中断（%1）%2").arg(error).arg(describeWindowsError(error));
        return result;
    }
    std::sort(result.files.begin(), result.files.end(), [](const DumpFile &a, const DumpFile &b) {
        return a.modified == b.modified ? a.path < b.path : a.modified > b.modified;
    });
#else
    Q_UNUSED(host)
    result.error = "仅支持 Windows";
#endif
    return result;
}

void SyncWorker::releaseShareConnections()
{
#ifdef Q_OS_WIN
    QHash<QString, QString> connections;
    {
        QMutexLocker locker(&shareConnectionMutex());
        connections.swap(createdShareConnections());
    }
    for (const QString &rootPath : connections) {
        const std::wstring remote = rootPath.toStdWString();
        WNetCancelConnection2W(remote.c_str(), 0, FALSE);
    }
#endif
}

void SyncCancelContext::requestCancel()
{
    if (flag) flag->store(true);
#ifdef Q_OS_WIN
    QMutexLocker locker(&ioMutex);
    if (blockingThreadHandle) {
        CancelSynchronousIo(reinterpret_cast<HANDLE>(blockingThreadHandle));
    }
#endif
}

void SyncWorker::cancel()
{
    if (m_cancelContext) m_cancelContext->requestCancel();
    else m_cancelled->store(true);
    emit cancelRequested();
}

bool SyncWorker::isCancelled() const
{
    return m_cancelled->load();
}

std::shared_ptr<std::atomic<bool>> SyncWorker::cancellationFlag() const
{
    return m_cancelled;
}

std::shared_ptr<SyncCancelContext> SyncWorker::cancelContext() const
{
    return m_cancelContext;
}

QByteArray SyncWorker::diagnosticContext() const
{
    return QCryptographicHash::hash(m_diagnosticConfiguration + m_comparisonSignature, QCryptographicHash::Sha256);
}

void SyncWorker::recordDiagnostic(const char *name, const QJsonObject &fields, bool warning)
{
    if (!name || !*name) return;
    QJsonObject context = fields;
    context.insert("host", m_host.id);
    if (!context.contains("run")) context.insert("run", m_operationId);
    if (m_detailedLogging) { Diagnostics::event(name, context, warning); return; }
    context.insert("observed_utc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    if (!context.contains("elapsed_ms")) context.insert("elapsed_ms", double(m_elapsed.elapsed()));
    m_deferredBytes += QJsonDocument(context).toJson(QJsonDocument::Compact).size();
    m_deferredDiagnostics.append({name, context, warning});
    // 小型重复轮询可整轮丢弃；大批量上下文及时落盘，避免缓存过大或故障时丢失诊断线索。
    if (m_deferredDiagnostics.size() >= 64 || m_deferredBytes >= 512 * 1024) flushDiagnostics();
}

void SyncWorker::flushDiagnostics(bool force)
{
    if (m_detailedLogging || (!force && m_elapsed.elapsed() < 30000)) return;
    m_detailedLogging = true;
    for (const auto &entry : m_deferredDiagnostics) Diagnostics::event(entry.name.constData(), entry.fields, entry.warning);
    m_deferredDiagnostics.clear();
    m_deferredBytes = 0;
}

void SyncWorker::emitProgress(int percent, const QString &detail)
{
    percent = m_copyProgressStart + percent * m_copyProgressSpan / 100;
    if (percent == 100 || m_loggedProgress < 0 || percent / 10 != m_loggedProgress / 10) {
        recordDiagnostic("sync.progress", {{"run", m_operationId}, {"host", m_host.id}, {"percent", percent}, {"detail", detail}});
        m_loggedProgress = percent;
    }
    emit progressChanged(m_host.id, percent, detail);
}

void SyncWorker::emitCopySpeed(double bytesPerSecond, qint64 elapsedMs)
{
    emit copySpeedUpdated(m_host.id, bytesPerSecond, elapsedMs);
}

void SyncWorker::emitCopyEta(qint64 etaSeconds)
{
    emit copyEtaUpdated(m_host.id, etaSeconds);
}

void SyncWorker::emitRecentFiles(const QStringList &files, const QString &title)
{
    QStringList added;
    for (const auto &file : files) if (!m_loggedFiles.contains(file)) { m_loggedFiles.insert(file); added.append(file); }
    recordDiagnostic("sync.files", {{"run", m_operationId}, {"host", m_host.id}, {"title", title},
        {"count", files.size()}, {"added", QJsonArray::fromStringList(added)}});
    emit recentFilesChanged(m_host.id, files, title);
}

void SyncWorker::emitState(int state,
                           int mismatchPercentValue,
                           const QString &statusText,
                           const QString &detail,
                           const QString &detailTooltip)
{
    const bool terminal = state != Checking && state != Syncing && state != Stopping;
    const bool warning = state == Error || state == Disconnected;
    const QJsonObject result{{"state", QString::fromLatin1(QMetaEnum::fromType<VisualState>().valueToKey(state))},
        {"difference_pct", mismatchPercentValue}, {"status", statusText}, {"detail", detail}, {"tooltip", detailTooltip}};
    if (m_backgroundLogging && terminal) {
        const bool changed = Diagnostics::backgroundState(m_diagnosticKey, diagnosticContext(), result,
            {{"run", m_operationId}, {"host", m_host.id}, {"local", normalizedReleaseDir()}, {"remote", normalizedRemoteDir()},
                {"trigger", "background_poll"}, {"cancelled", isCancelled()}}, warning);
        if ((warning && changed) || (m_copyAttempted && !warning) || state == Stopped) flushDiagnostics();
    }
    if (!terminal || m_detailedLogging) recordDiagnostic(terminal ? "sync.result" : "sync.stage", {{"run", m_operationId},
        {"host", m_host.id}, {"state", QString::fromLatin1(QMetaEnum::fromType<VisualState>().valueToKey(state))},
        {"difference_pct", mismatchPercentValue}, {"status", statusText}, {"detail", detail}, {"tooltip", detailTooltip}}, warning);
    const QByteArray displaySignature = terminal ? QCryptographicHash::hash(m_diagnosticConfiguration + m_comparisonSignature
        + QJsonDocument(result).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256) : QByteArray();
    emit stateChanged(m_host.id, state, mismatchPercentValue, statusText, detail, detailTooltip, displaySignature);
}

void SyncWorker::emitFinished()
{
    if (m_detailedLogging) recordDiagnostic("sync.finished", {{"run", m_operationId}, {"host", m_host.id},
        {"elapsed_ms", double(m_elapsed.isValid() ? m_elapsed.elapsed() : 0)}, {"cancelled", isCancelled()}});
    m_deferredDiagnostics.clear();
    m_deferredBytes = 0;
    emit finished(m_host.id);
}

void SyncWorker::finishWithError(int state, const QString &statusText, const QString &detail)
{
    if (finishIfCancelled()) {
        return;
    }

    emitState(state, 100, statusText, detail, detail);
    emitFinished();
}

bool SyncWorker::finishIfCancelled()
{
    if (!isCancelled()) {
        return false;
    }

    const QString detail = QString("%1：操作已被用户停止").arg(hostDisplayName(m_host));
    emitState(Stopped, 0, "已停止", detail, detail);
    emitFinished();
    return true;
}

QString SyncWorker::normalizedReleaseDir() const
{
    return m_releaseDir.trimmed().isEmpty() ? QString() : normalizeQtPath(m_releaseDir);
}

QString SyncWorker::normalizedRemoteDir() const
{
    return m_host.sharePath.trimmed().isEmpty() ? QString() : normalizeQtPath(m_host.sharePath);
}

void SyncWorker::process()
{
    m_elapsed.start();
    if (finishIfCancelled()) {
        return;
    }

    const QString localRoot = normalizedReleaseDir();
    const QString remoteRoot = normalizedRemoteDir();
    const QString displayName = hostDisplayName(m_host);
    const bool useRclone = m_copyEngine == CopyEngine::Rclone;
    const bool useFastCopy = m_copyEngine == CopyEngine::FastCopy;
    const QString engine = useFastCopy ? QStringLiteral("FastCopy")
        : useRclone ? QStringLiteral("rclone") : QStringLiteral("robocopy");
    Diagnostics::rememberSecret(m_host.password);
    m_backgroundLogging = property("diagnosticsBackground").toBool();
    m_detailedLogging = !m_backgroundLogging;
    if (m_backgroundLogging) m_parentAction.clear();
    m_diagnosticKey = property("diagnosticsScope").toString() + "/host/" + m_host.id;
    QJsonArray diagnosticRules;
    for (const auto &rule : m_rules) diagnosticRules.append(QJsonObject{{"path", rule.relativePath},
        {"types", QJsonArray::fromStringList(rule.fileTypes)}, {"enabled", rule.enabled}});
    const QJsonObject configuration{{"local", localRoot}, {"remote", remoteRoot}, {"user", m_host.username}, {"password", m_host.password},
        {"name", m_host.name}, {"copy", m_performCopy}, {"engine", engine}, {"types", QJsonArray::fromStringList(m_fileTypes)},
        {"rules", diagnosticRules}, {"exclusions", QJsonArray::fromStringList(m_exclusions)},
        {"test_copy_types", QJsonArray::fromStringList(m_testCopyFileTypes)}, {"strict", m_strictVerification}};
    // 凭据只参与内存中的配置摘要，不写入日志；同一报错在配置变化后必须重新记录。
    m_diagnosticConfiguration = QCryptographicHash::hash(QJsonDocument(configuration).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256);
    recordDiagnostic("sync.start", {{"run", m_operationId}, {"last_action", m_parentAction}, {"host", m_host.id}, {"name", m_host.name},
        {"source", property("diagnosticsSourceClass").toString()}, {"source_control", property("diagnosticsSourceObject").toString()},
        {"local", localRoot}, {"remote", remoteRoot}, {"user", m_host.username}, {"copy", m_performCopy},
        {"types", QJsonArray::fromStringList(m_fileTypes)}, {"rules", m_rules.size()}, {"exclusions", QJsonArray::fromStringList(m_exclusions)},
        {"trigger", m_backgroundLogging ? "background_poll" : "interactive_or_startup"}});

#ifdef Q_OS_WIN
    const QString smbServer = m_resourceMonitor ? smbServerForPath(remoteRoot) : QString();
    QStringList smbServers;
    if (m_resourceMonitor) {
        const QString sourceServer = smbServerForPath(localRoot);
        if (!sourceServer.isEmpty())
            smbServers.append(sourceServer);
        if (!smbServer.isEmpty() && !smbServers.contains(smbServer))
            smbServers.append(smbServer);
    }
    const ProcessResourceMonitor::NetworkActivity networkActivity(
        smbServers.isEmpty() ? nullptr : m_resourceMonitor.get(), QStringLiteral("共享目录检查与同步"), smbServers);
#endif

    if (localRoot.isEmpty() || !QFileInfo::exists(localRoot)) {
        finishWithError(Error, "本地目录无效", "请先配置有效的本地 release 目录");
        return;
    }
    if (remoteRoot.isEmpty()) {
        finishWithError(Error, "共享目录为空", "请为主机配置共享目录");
        return;
    }

    emitState(Checking,
              0,
              "检查中",
              QString("%1：正在检查共享目录").arg(displayName));

#ifdef Q_OS_WIN
    QString connectionError;
    int connectionAttempts = 0;
    if (!connectShare(remoteRoot, m_host.username, m_host.password, &connectionError, [&]() {
        ++connectionAttempts;
        recordDiagnostic("sync.share_connecting", {{"share", remoteRoot}, {"attempt", connectionAttempts}});
        emitState(Checking, 0, "检查中", QString("%1：正在连接共享目录").arg(displayName));
    }, m_cancelContext.get())) {
        finishWithError(Disconnected, "断线", QString("%1：%2").arg(displayName, connectionError));
        return;
    }
    recordDiagnostic("sync.share_connected", {{"run", m_operationId}, {"host", m_host.id}, {"share", remoteRoot},
        {"connection_attempts", connectionAttempts}, {"elapsed_ms", double(m_elapsed.elapsed())}});
#else
    finishWithError(Error, "平台不支持", "当前版本仅支持 Windows 下的 robocopy 同步");
    return;
#endif

    if (finishIfCancelled()) {
        return;
    }

    if (!QFileInfo::exists(remoteRoot)) {
        const QDir dir;
        if (!dir.mkpath(remoteRoot)) {
            finishWithError(Disconnected, "断线", QString("%1：共享路径不可达").arg(displayName));
            return;
        }
    }

    if (finishIfCancelled()) {
        return;
    }

    emitState(Checking, 0, "检查中", QString("%1：正在比较本地与共享目录").arg(displayName));
    QVector<SyncPlan::Scope> scopes;
    QString planError;
    if (!SyncPlan::build(localRoot, remoteRoot, m_fileTypes, m_rules, &scopes, &planError, m_exclusions)) {
        finishWithError(Error, "同步规则无效", planError);
        return;
    }
    const auto scanLocal = [&] { return SyncPlan::collect(localRoot, scopes, true, m_cancelled.get(), &planError); };
    SyncPlan::Files localFiles;
    if (m_snapshot) {
        // 只在同轮同方案内共享，连接过慢的主机重新扫描。取消或失败不得发布部分清单。
        while (!m_snapshot->mutex.tryLock(50)) {
            if (finishIfCancelled()) return;
        }
        if (m_snapshot->age.isValid() && m_snapshot->age.elapsed() < 1000) {
            localFiles = m_snapshot->files;
        } else {
            localFiles = scanLocal();
            if (!isCancelled() && planError.isEmpty()) {
                m_snapshot->files = localFiles;
                m_snapshot->age.start();
            }
        }
        m_snapshot->mutex.unlock();
    } else {
        localFiles = scanLocal();
    }
    if (finishIfCancelled()) return;
    if (!planError.isEmpty()) { finishWithError(Error, "本地扫描失败", planError); return; }
    const auto remoteFiles = SyncPlan::collect(remoteRoot, scopes, false, m_cancelled.get(), &planError);
    if (finishIfCancelled()) return;
    if (!planError.isEmpty()) { finishWithError(Error, "远端扫描失败", planError); return; }
#ifdef Q_OS_WIN
    const qint64 timestampToleranceMs = remoteTimestampToleranceMs(remoteRoot);
#else
    const qint64 timestampToleranceMs = 0;
#endif
    bool netnameResumed = false;
    QVector<PendingCopy> pendingCopies;
    QVector<PendingCopy> testCopies;
    auto copyBatch = [&](const ComparisonSummary &summary) {
        if (finishIfCancelled()) return false;
        m_comparisonSignature = summary.diagnosticSignature;
        const int initialMismatch = mismatchPercent(summary);
#ifdef Q_OS_WIN
        qint64 regularBytes = 0;
        for (const PendingCopy &copy : pendingCopies) regularBytes += copy.size;
        const int regularSpan = testCopies.isEmpty() ? 100 : pendingCopies.isEmpty() ? 0
            : qBound(1, int(100.0 * (summary.totalCopyBytes > 0 ? double(regularBytes) / summary.totalCopyBytes
                : double(pendingCopies.size()) / (pendingCopies.size() + testCopies.size()))), 99);

        const QString testEngine = QStringLiteral("test.exe");
        m_copyAttempted = true;
        if (!m_backgroundLogging || !Diagnostics::backgroundFailure(m_diagnosticKey, diagnosticContext())) flushDiagnostics();
        auto beginCopy = [&](const QString &name, int files, qint64 bytes, int threads) {
            recordDiagnostic("sync.copy", {{"run", m_operationId}, {"engine", name}, {"files", files},
                {"bytes", double(bytes)}, {"threads", threads}});
            const QString detail = QStringLiteral("%1 准备同步 %2 个文件，最多 %3 路并发").arg(name).arg(files).arg(threads);
            emitState(Syncing, initialMismatch, "同步中", QStringLiteral("%1：%2").arg(displayName, detail));
            emitCopyEta(-1);
            emitProgress(0, detail);
        };

        QString regularError;
        QString regularStatus = QStringLiteral("同步失败");
        if (!pendingCopies.isEmpty()) {
            m_copyProgressSpan = regularSpan;
            QString rcloneProgram;
            if (useRclone) {
                rcloneProgram = findRcloneExecutable();
                if (rcloneProgram.isEmpty()) {
                    regularStatus = QStringLiteral("找不到 rclone");
                    regularError = QStringLiteral("尚未安装 rclone 组件。请在复制方式中重新选择 rclone 以自动下载，或手动将 rclone.exe 放入程序目录的 Rclone 子目录。");
                }
            }
            QString fastCopyProgram;
            if (useFastCopy) {
                fastCopyProgram = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("FastCopy/FastCopy.exe"));
                if (!QFileInfo(fastCopyProgram).isFile()) {
                    regularStatus = QStringLiteral("找不到 FastCopy 3.63");
                    regularError = QStringLiteral("请使用包含 FastCopy 组件的 SyncTool 发行包，也可在偏好设置中切回 Robocopy。");
                }
            }
            if (regularError.isEmpty()) {
                const int threadCount = useFastCopy ? 1
                    : useRclone ? qMin(8, int(pendingCopies.size()))
                                : recommendedRobocopyThreads(pendingCopies, m_remoteLinkBitsPerSecond);
                beginCopy(engine, pendingCopies.size(), regularBytes, threadCount);
                int regularWin32Error = 0;
                bool ok = useRclone
                    ? runRclone(this, rcloneProgram, localRoot, remoteRoot, pendingCopies, regularBytes,
                                threadCount, m_operationId, m_resourceMonitor.get(), smbServer, &regularError)
                    : runDirectoryCopy(this, localRoot, pendingCopies, threadCount, m_operationId,
                                       m_resourceMonitor.get(), smbServer, fastCopyProgram, &regularError,
                                       false, &regularWin32Error);
                // 百兆/不稳定共享传输途中出现 Win32 错误 64（网络名不再可用）时，自动重置共享缓存并原地续传剩余文件 1 次。
                if (!ok && !useFastCopy && !useRclone && regularWin32Error == ERROR_NETNAME_DELETED
                    && !netnameResumed && !isCancelled()) {
                    netnameResumed = true;
                    const QString shareRoot = uncShareRoot(remoteRoot);
                    if (!shareRoot.isEmpty()) {
                        forgetCreatedShareConnection(shareRoot);
                        forgetReusedShareConnection(shareRoot);
                    }
                    recordDiagnostic("sync.netname_resume", {{"run", m_operationId}, {"win32", regularWin32Error},
                        {"share", remoteRoot}});
                    emitState(Syncing, initialMismatch, QStringLiteral("重连续传中"),
                              QStringLiteral("%1：SMB 连接中断，正在自动重连续传剩余文件…").arg(displayName));
                    QString reconnectError;
                    if (connectShare(remoteRoot, m_host.username, m_host.password, &reconnectError, {}, m_cancelContext.get()) && !isCancelled()) {
                        QString resumePlanError;
                        const auto resumedRemote = SyncPlan::collect(remoteRoot, scopes, false, m_cancelled.get(), &resumePlanError);
                        if (!isCancelled() && resumePlanError.isEmpty()) {
                            QVector<PendingCopy> remainingCopies;
                            compareFiles(localFiles, resumedRemote, &remainingCopies, remoteRoot,
                                         m_testCopyFileTypes, *m_cancelled, resumePlanError, nullptr,
                                         nullptr, nullptr, timestampToleranceMs);
                            if (!isCancelled() && resumePlanError.isEmpty()) {
                                if (remainingCopies.isEmpty()) {
                                    ok = true;
                                    regularError.clear();
                                } else {
                                    qint64 remainingBytes = 0;
                                    for (const PendingCopy &c : remainingCopies) remainingBytes += c.size;
                                    const int resumeThreads = recommendedRobocopyThreads(remainingCopies, m_remoteLinkBitsPerSecond);
                                    regularError.clear();
                                    beginCopy(engine, remainingCopies.size(), remainingBytes, resumeThreads);
                                    ok = runDirectoryCopy(this, localRoot, remainingCopies, resumeThreads, m_operationId,
                                                          m_resourceMonitor.get(), smbServer, fastCopyProgram, &regularError);
                                }
                            }
                        }
                    }
                }
                if (!ok && regularError.isEmpty()) regularError = QStringLiteral("常规文件复制未完成。");
            }
        }

        QString testError;
        if (!testCopies.isEmpty() && !isCancelled()) {
            const QString program = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("CustomCopy/test.exe"));
            const QFileInfo executable(program);
            if (!executable.isFile() || executable.isSymLink()) {
                testError = QStringLiteral("找不到可用的复制组件，请单独部署到程序目录下的 CustomCopy\\test.exe。");
            } else {
                m_copyProgressStart = regularSpan;
                m_copyProgressSpan = 100 - regularSpan;
                beginCopy(testEngine, testCopies.size(), summary.totalCopyBytes - regularBytes, 1);
                if (!runTestCopy(this, program, localRoot, testCopies, testCopyLockPath(localRoot, remoteRoot),
                                 m_operationId, m_resourceMonitor.get(), smbServer, &testError)
                    && testError.isEmpty()) {
                    testError = QStringLiteral("test.exe 文件复制未完成。");
                }
            }
        }
        m_copyProgressStart = 0;
        m_copyProgressSpan = 100;
        if (finishIfCancelled()) return false;
        if (!regularError.isEmpty() || !testError.isEmpty()) {
            QStringList errors;
            if (!regularError.isEmpty()) errors.append(regularError);
            if (!testError.isEmpty()) errors.append(QStringLiteral("test.exe：%1").arg(testError));
            finishWithError(Error, regularError.isEmpty() ? QStringLiteral("按类型复制失败") : regularStatus,
                            errors.join(QLatin1Char('\n')));
            return false;
        }
#endif
        pendingCopies.clear();
        testCopies.clear();
        return true;
    };

    auto rescan = [&](SyncPlan::Files &destination) {
        // Re-read the destination instead of assuming that a successful process copied every file.
        destination = SyncPlan::collect(remoteRoot, scopes, false, m_cancelled.get(), &planError);
        if (finishIfCancelled()) return false;
        if (!planError.isEmpty()) { finishWithError(Error, "同步后校验失败", planError); return false; }
        const auto finalLocal = scanLocal();
        if (finishIfCancelled()) return false;
        if (!planError.isEmpty()) { finishWithError(Error, "本地复查失败", planError); return false; }
        if (finalLocal.size() != localFiles.size() || !std::all_of(localFiles.cbegin(), localFiles.cend(),
                [&](const LocalFile &file) {
                    const auto found = finalLocal.constFind(file.relativePath.toCaseFolded());
                    return found != finalLocal.cend() && unchanged(file, found.value());
                })) {
            finishWithError(Error, "源文件已变化", "复制期间源文件发生变化，请重新同步");
            return false;
        }
        return true;
    };

    SyncPlan::Files destination = remoteFiles;
    Verification verification(*this, m_host.id, *m_yieldVerification);
    auto compare = [&](bool queue, bool strict, const QSet<QString> *recheck = nullptr) {
        return compareFiles(localFiles, destination, queue ? &pendingCopies : nullptr, remoteRoot,
                            m_testCopyFileTypes, *m_cancelled, planError, queue ? &testCopies : nullptr,
                            strict ? &verification : nullptr, recheck, timestampToleranceMs);
    };
    bool copied = false;
    auto interrupted = [&] {
        if (finishIfCancelled()) return true;
        if (!planError.isEmpty()) {
            finishWithError(Error, "内容校验失败", planError);
            return true;
        }
        if (!verification.deferred) return false;
        emit verificationDeferred(m_host.id, copied);
        emitFinished();
        return true;
    };

    // 快速同步只用本轮清单。严格模式也先复制明确差异，再读取两端内容。
    auto finalSummary = compare(m_performCopy, false);
    if (interrupted()) return;
    if (!pendingCopies.isEmpty() || !testCopies.isEmpty()) {
        if (!copyBatch(finalSummary) || !rescan(destination)) return;
        copied = true;
        if (!m_strictVerification) finalSummary = compare(false, false);
    }
    if (m_strictVerification) {
        finalSummary = compare(m_performCopy, true);
        if (interrupted()) return;

        // 同一轮只对刚修复的冲突再次逐字节复核。其他文件在校验期间改变时要求重试。
        QSet<QString> conflicts;
        auto selectConflicts = [&](QVector<PendingCopy> &batch) {
            batch.erase(std::remove_if(batch.begin(), batch.end(),
                [](const PendingCopy &item) { return !item.contentConflict; }), batch.end());
            for (const auto &item : batch) conflicts.insert(item.relativePath.toCaseFolded());
        };
        selectConflicts(pendingCopies);
        selectConflicts(testCopies);
        if (!conflicts.isEmpty()) {
            if (!copyBatch(finalSummary)) return;
            copied = true;
        }
        const auto before = destination;
        if (!rescan(destination)) return;
        for (auto it = localFiles.cbegin(); it != localFiles.cend(); ++it) {
            if (conflicts.contains(it.key())) continue;
            const auto prior = before.constFind(it.key());
            const auto now = destination.constFind(it.key());
            if ((prior == before.cend()) != (now == destination.cend())
                || (now != destination.cend() && !unchanged(prior.value(), now.value()))) {
                finishWithError(Error, "远端文件已变化", "校验期间远端文件发生变化，请重新同步");
                return;
            }
        }
        if (!conflicts.isEmpty()) {
            finalSummary = compare(false, true, &conflicts);
            if (interrupted()) return;
        }
    }
    if (finishIfCancelled()) return;
    if (verification.bytesRead) recordDiagnostic("sync.verified", {{"bytes", double(verification.bytesRead)}});
    if (!copied) {
        const auto &summary = finalSummary;
        m_comparisonSignature = summary.diagnosticSignature;
        const int initialMismatch = mismatchPercent(summary);
        if (!m_performCopy) {
            const bool matches = !hasSyncBlockingDifference(summary) && !summary.extraCount;
            if (verification.bytesRead) emit verificationProgress(m_host.id, 100, QStringLiteral("校验完成"));
            emitState(matches ? InSync : Mismatch, initialMismatch, matches ? "完全一致" : "不一致",
                      summary.detail, detailTooltipText(summary, false));
        } else {
            emitProgress(100, "无需复制");
            emitState(InSync, 0, "已同步", syncDetailText(summary),
                      detailTooltipText(summary, summary.extraCount > 0));
        }
        emitFinished();
        return;
    }
    m_comparisonSignature = finalSummary.diagnosticSignature;
    const int finalMismatch = mismatchPercent(finalSummary);
    const bool hasBlockingDifference = hasSyncBlockingDifference(finalSummary);

    emitProgress(100, hasBlockingDifference ? "同步完成但仍有差异" : "同步完成");
    emitState(hasBlockingDifference ? Mismatch : InSync,
              hasBlockingDifference ? finalMismatch : 0,
              hasBlockingDifference ? "仍有差异" : "已同步",
              syncDetailText(finalSummary),
              detailTooltipText(finalSummary, finalSummary.extraCount > 0));
    if (!hasBlockingDifference && !isCancelled()) {
        emit copySucceeded(m_host.id, QDateTime::currentDateTimeUtc());
    }
    emitFinished();
}


int SyncWorker::recommendedRobocopyThreadCount(const QVector<qint64> &fileSizes, quint64 remoteLinkBitsPerSecond)
{
    return recommendedRobocopyThreadCountImpl(fileSizes, remoteLinkBitsPerSecond);
}

QString SyncWorker::managedRcloneDir()
{
    const QString root = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    return QDir(root).filePath(QStringLiteral("RemoteReleaseSync/Components/Rclone"));
}

QString SyncWorker::findRcloneExecutable()
{
    const auto executable = QStringLiteral("rclone.exe");
    const QString appDir = QCoreApplication::applicationDirPath();
    QString found = QStandardPaths::findExecutable(
        executable, {QDir(appDir).filePath(QStringLiteral("Rclone")), appDir, managedRcloneDir()});
    if (found.isEmpty()) {
        found = QStandardPaths::findExecutable(executable);
    }
    return found;
}
