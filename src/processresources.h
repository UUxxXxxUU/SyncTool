#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QMutex>
#include <QSet>
#include <QString>
#include <QStringList>
#include <memory>

class QNetworkReply;

struct ProcessResourceSnapshot
{
    qint64 workingSetBytes = -1;
    qint64 privateBytes = -1;
    qint64 peakWorkingSetBytes = -1;
    double cpuPercent = -1;
};

struct ResourceUsageSample
{
    ProcessResourceSnapshot application;
    ProcessResourceSnapshot copyProcesses;
    int copyProcessCount = 0;
    QStringList smbServers;
    QSet<quint32> networkInterfaces;
    QStringList networkActivities;
    QStringList httpActivities;
    double httpReceiveBytesPerSecond = -1;
    double httpSendBytesPerSecond = -1;
};

class ProcessResourceMonitor
{
public:
    void start();
    void stop();
    ResourceUsageSample sample();
    static void trackReply(const std::shared_ptr<ProcessResourceMonitor> &monitor,
                           QNetworkReply *reply, const QString &label);

    class NetworkActivity
    {
    public:
        NetworkActivity(ProcessResourceMonitor *monitor, const QString &label,
                        const QStringList &smbServers = {}, const QSet<quint32> &interfaces = {});
        ~NetworkActivity();
        NetworkActivity(const NetworkActivity &) = delete;
        NetworkActivity &operator=(const NetworkActivity &) = delete;

    private:
        ProcessResourceMonitor *m_monitor;
    };

    class CopyProcessRegistration
    {
    public:
        CopyProcessRegistration(ProcessResourceMonitor *monitor, quintptr processHandle,
                                const QString &smbServer = {});
        ~CopyProcessRegistration();
        CopyProcessRegistration(const CopyProcessRegistration &) = delete;
        CopyProcessRegistration &operator=(const CopyProcessRegistration &) = delete;

    private:
        ProcessResourceMonitor *m_monitor;
    };

private:
    void registerCopyProcess(const CopyProcessRegistration *registration, quintptr processHandle,
                             const QString &smbServer);
    void unregisterCopyProcess(const CopyProcessRegistration *registration);

    struct NetworkTargets
    {
        QSet<QString> labels;
        QSet<QString> smbServers;
        QSet<quint32> interfaces;
        void merge(const NetworkTargets &other);
    };
    struct HttpProgress
    {
        QString label;
        qint64 received = 0;
        qint64 sent = 0;
    };

    void recordHttpProgress(QNetworkReply *reply, qint64 bytes, bool download);
    void finishHttpRequest(QNetworkReply *reply);

    QMutex m_mutex;
    QElapsedTimer m_clock;
    QHash<const NetworkActivity *, NetworkTargets> m_networkActivities;
    NetworkTargets m_recentNetworkTargets;
    QHash<QNetworkReply *, HttpProgress> m_httpRequests;
    QSet<QString> m_recentHttpActivities;
    qint64 m_lastNetworkSampleNs = 0;
    qint64 m_receivedBytes = 0;
    qint64 m_sentBytes = 0;

#ifdef Q_OS_WIN
    struct CopyProcess { quintptr handle; qint64 cpuTime; QString smbServer; };
    QHash<const CopyProcessRegistration *, CopyProcess> m_copyProcesses;
    QSet<QString> m_recentSmbServers;
    qint64 m_lastSampleNs = -1;
    qint64 m_appCpuTime = -1;
    qint64 m_exitedCopyCpuTime = 0;
    bool m_copyCpuComplete = true;
    int m_logicalProcessors = 1;
#endif
};

QString formatResourceBytes(qint64 bytes);
QString formatResourceCpuPercent(double percent);