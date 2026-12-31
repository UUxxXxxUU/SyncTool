#pragma once

#include "appconfig.h"
#include "syncplan.h"

#include <atomic>
#include <memory>
#include <QByteArray>
#include <QObject>
#include <QElapsedTimer>
#include <QMutex>
#include <QSet>
#include <QJsonObject>
#include <QStringList>
#include <QVector>
#include <QtMath>

class ProcessResourceMonitor;

struct SyncCancelContext
{
    explicit SyncCancelContext(std::shared_ptr<std::atomic<bool>> cancelFlag = std::make_shared<std::atomic<bool>>(false))
        : flag(std::move(cancelFlag))
    {
    }

    void requestCancel();

    std::shared_ptr<std::atomic<bool>> flag;
    QMutex ioMutex;
    quintptr blockingThreadHandle = 0;
};

class SyncEtaEstimator
{
public:
    static constexpr qint64 kWindowMs = 10000;
    static constexpr qint64 kMinElapsedMs = 3000;
    static constexpr qint64 kMinWindowSpanMs = 2000;

    void reset()
    {
        m_samples.clear();
        m_smoothedSeconds = -1.0;
    }

    qint64 update(qint64 elapsedMs, qint64 transferredBytes, qint64 totalBytes)
    {
        if (totalBytes <= 0 || transferredBytes < 0 || elapsedMs < 0) {
            return -1;
        }
        if (transferredBytes >= totalBytes) {
            m_smoothedSeconds = 0.0;
            return 0;
        }
        if (m_samples.isEmpty() || elapsedMs > m_samples.constLast().elapsedMs) {
            m_samples.append(Sample{elapsedMs, transferredBytes});
        } else if (elapsedMs == m_samples.constLast().elapsedMs) {
            m_samples.last().bytes = qMax(m_samples.last().bytes, transferredBytes);
        }

        while (m_samples.size() > 2 && elapsedMs - m_samples.at(1).elapsedMs >= kWindowMs) {
            m_samples.removeFirst();
        }
        if (elapsedMs < kMinElapsedMs) {
            return -1;
        }

        double rateBps = -1.0;
        if (m_samples.size() >= 2) {
            const Sample &oldest = m_samples.constFirst();
            const qint64 spanMs = elapsedMs - oldest.elapsedMs;
            const qint64 deltaBytes = transferredBytes - oldest.bytes;
            if (spanMs >= kMinWindowSpanMs && deltaBytes > 0) {
                rateBps = double(deltaBytes) * 1000.0 / double(spanMs);
            }
        }
        if (rateBps <= 0.0 && transferredBytes > 0 && elapsedMs >= kMinElapsedMs) {
            rateBps = double(transferredBytes) * 1000.0 / double(elapsedMs);
        }
        if (rateBps <= 0.0) {
            return -1;
        }

        const double remainingSeconds = double(totalBytes - transferredBytes) / rateBps;
        if (m_smoothedSeconds < 0.0) {
            m_smoothedSeconds = remainingSeconds;
        } else {
            m_smoothedSeconds = 0.3 * remainingSeconds + 0.7 * m_smoothedSeconds;
        }
        return qMax<qint64>(1, qRound64(m_smoothedSeconds));
    }

    static QString formatEta(qint64 seconds)
    {
        if (seconds < 0) return QStringLiteral("估算中…");
        if (seconds < 60) return QStringLiteral("约 %1 秒").arg(qMax<qint64>(1, seconds));
        if (seconds < 3600) {
            const qint64 minutes = seconds / 60;
            const qint64 remSeconds = seconds % 60;
            return remSeconds == 0
                ? QStringLiteral("约 %1 分").arg(minutes)
                : QStringLiteral("约 %1 分 %2 秒").arg(minutes).arg(remSeconds);
        }
        const qint64 hours = seconds / 3600;
        const qint64 remMinutes = (seconds % 3600) / 60;
        return remMinutes == 0
            ? QStringLiteral("约 %1 小时").arg(hours)
            : QStringLiteral("约 %1 小时 %2 分").arg(hours).arg(remMinutes);
    }

    static qint64 aggregateTotalEtaSeconds(const QVector<qint64> &hostEtas)
    {
        qint64 maxKnown = -1;
        for (qint64 eta : hostEtas) {
            if (eta >= 0 && eta > maxKnown) {
                maxKnown = eta;
            }
        }
        return maxKnown;
    }

private:
    struct Sample {
        qint64 elapsedMs = 0;
        qint64 bytes = 0;
    };

    QVector<Sample> m_samples;
    double m_smoothedSeconds = -1.0;
};

class SyncWorker : public QObject
{
    Q_OBJECT

public:
    enum VisualState
    {
        Checking = 0,
        Syncing = 1,
        InSync = 2,
        Mismatch = 3,
        Disconnected = 4,
        Error = 5,
        Stopping = 6,
        Stopped = 7
    };
    Q_ENUM(VisualState)

    using LocalFile = SyncPlan::File;

    struct LocalSnapshot {
        QMutex mutex;
        QElapsedTimer age;
        SyncPlan::Files files;
    };
    void setLocalSnapshot(const std::shared_ptr<LocalSnapshot> &snapshot) { m_snapshot = snapshot; }
    void setStrictVerification(bool enabled) { m_strictVerification = enabled; }
    void setRemoteLinkBitsPerSecond(quint64 bitsPerSecond) { m_remoteLinkBitsPerSecond = bitsPerSecond; }
    static int recommendedRobocopyThreadCount(const QVector<qint64> &fileSizes, quint64 remoteLinkBitsPerSecond = 0);

    struct ComparisonSummary
    {
        int localCount = 0;
        int matchingCount = 0;
        int missingCount = 0;
        int outdatedCount = 0;
        int extraCount = 0;
        int failedCount = 0;
        qint64 totalCopyBytes = 0;
        QString detail;
        QStringList extraFiles;
        QByteArray diagnosticSignature;
    };

    SyncWorker(HostEntry host, QString releaseDir, QStringList fileTypes, bool performCopy,
               QVector<SyncRule> rules = {}, QObject *parent = nullptr, QStringList exclusions = {},
               std::shared_ptr<ProcessResourceMonitor> resourceMonitor = {}, CopyEngine copyEngine = CopyEngine::Robocopy,
               QStringList testCopyFileTypes = {});
    void emitProgress(int percent, const QString &detail);
    void emitCopySpeed(double bytesPerSecond, qint64 elapsedMs);
    void emitCopyEta(qint64 etaSeconds);
    void emitRecentFiles(const QStringList &files, const QString &title);
    void recordDiagnostic(const char *name, const QJsonObject &fields, bool warning = false);
    void flushDiagnostics(bool force = true);
    bool isCancelled() const;
    static QString managedRcloneDir();
    static QString findRcloneExecutable();
    std::shared_ptr<std::atomic<bool>> cancellationFlag() const;
    std::shared_ptr<SyncCancelContext> cancelContext() const;
    std::shared_ptr<std::atomic<bool>> verificationYieldFlag() const { return m_yieldVerification; }
    static void releaseShareConnections();
    struct DumpFile {
        QString path;
        QDateTime modified;
        qint64 size;
    };
    struct DumpResult {
        QVector<DumpFile> files;
        QString error;
    };
    static DumpResult scanDumps(const HostEntry &host);

public slots:
    void process();
    void cancel();

signals:
    void verificationProgress(const QString &hostId, int percent, const QString &detail);
    void verificationDeferred(const QString &hostId, bool copied);
    void copySucceeded(const QString &hostId, const QDateTime &completedUtc);
    void progressChanged(const QString &hostId, int percent, const QString &detail);
    void copySpeedUpdated(const QString &hostId, double bytesPerSecond, qint64 elapsedMs);
    void copyEtaUpdated(const QString &hostId, qint64 etaSeconds);
    void cancelRequested();
    void recentFilesChanged(const QString &hostId, const QStringList &files, const QString &title);
    void stateChanged(const QString &hostId,
                      int state,
                      int mismatchPercent,
                      const QString &statusText,
                      const QString &detail,
                      const QString &detailTooltip,
                      const QByteArray &displaySignature);
    void finished(const QString &hostId);

private:
    void emitState(int state,
                   int mismatchPercent,
                   const QString &statusText,
                   const QString &detail,
                   const QString &detailTooltip = QString());
    void emitFinished();
    void finishWithError(int state, const QString &statusText, const QString &detail);
    bool finishIfCancelled();

    QString normalizedReleaseDir() const;
    QString normalizedRemoteDir() const;
    QByteArray diagnosticContext() const;

    HostEntry m_host;
    std::shared_ptr<LocalSnapshot> m_snapshot;
    QString m_releaseDir;
    QStringList m_fileTypes;
    QVector<SyncRule> m_rules;
    QStringList m_exclusions;
    QString m_operationId;
    QString m_parentAction;
    QElapsedTimer m_elapsed;
    int m_loggedProgress = -1;
    int m_copyProgressStart = 0;
    int m_copyProgressSpan = 100;
    QSet<QString> m_loggedFiles;
    struct DeferredDiagnostic { QByteArray name; QJsonObject fields; bool warning; };
    QVector<DeferredDiagnostic> m_deferredDiagnostics;
    int m_deferredBytes = 0;
    bool m_backgroundLogging = false;
    bool m_detailedLogging = true;
    bool m_copyAttempted = false;
    QString m_diagnosticKey;
    QByteArray m_diagnosticConfiguration;
    QByteArray m_comparisonSignature;
    bool m_performCopy = false;
    bool m_strictVerification = false;
    quint64 m_remoteLinkBitsPerSecond = 0;
    std::shared_ptr<std::atomic<bool>> m_cancelled;
    std::shared_ptr<SyncCancelContext> m_cancelContext;
    std::shared_ptr<std::atomic<bool>> m_yieldVerification = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<ProcessResourceMonitor> m_resourceMonitor;
    CopyEngine m_copyEngine;
    QStringList m_testCopyFileTypes;
};
