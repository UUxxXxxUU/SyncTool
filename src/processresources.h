#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QMutex>
#include <QSet>
#include <QString>
#include <QStringList>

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
};

class ProcessResourceMonitor
{
public:
    void start();
    void stop();
    ResourceUsageSample sample();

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

#ifdef Q_OS_WIN
    QMutex m_mutex;
    struct CopyProcess { quintptr handle; qint64 cpuTime; QString smbServer; };
    QHash<const CopyProcessRegistration *, CopyProcess> m_copyProcesses;
    QSet<QString> m_recentSmbServers;
    QElapsedTimer m_clock;
    qint64 m_lastSampleNs = -1;
    qint64 m_appCpuTime = -1;
    qint64 m_exitedCopyCpuTime = 0;
    bool m_copyCpuComplete = true;
    int m_logicalProcessors = 1;
#endif
};

QString formatResourceBytes(qint64 bytes);
QString formatResourceCpuPercent(double percent);