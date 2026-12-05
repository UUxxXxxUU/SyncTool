#pragma execution_character_set("utf-8")
#include "processresources.h"

#include <QMutexLocker>
#include <QSet>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

namespace
{
qint64 fileTimeTo100ns(const FILETIME &fileTime)
{
    ULARGE_INTEGER value;
    value.LowPart = fileTime.dwLowDateTime;
    value.HighPart = fileTime.dwHighDateTime;
    return static_cast<qint64>(value.QuadPart);
}

qint64 processCpuTime(HANDLE process)
{
    FILETIME creation {}, exit {}, kernel {}, user {};
    if (!GetProcessTimes(process, &creation, &exit, &kernel, &user))
        return -1;
    return fileTimeTo100ns(kernel) + fileTimeTo100ns(user);
}

qint64 updateCpuDelta(HANDLE process, qint64 &previous)
{
    const qint64 current = processCpuTime(process);
    const qint64 delta = previous >= 0 && current >= previous ? current - previous : -1;
    previous = current;
    return delta;
}

void sampleMemory(HANDLE process, ProcessResourceSnapshot &snapshot)
{
    PROCESS_MEMORY_COUNTERS_EX counters {};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters), counters.cb)) {
        snapshot.workingSetBytes = static_cast<qint64>(counters.WorkingSetSize);
        snapshot.privateBytes = static_cast<qint64>(counters.PrivateUsage);
        snapshot.peakWorkingSetBytes = static_cast<qint64>(counters.PeakWorkingSetSize);
    }
}

double cpuPercent(qint64 cpu100ns, qint64 elapsedNs, int logicalProcessors)
{
    if (cpu100ns < 0 || elapsedNs <= 0)
        return -1;
    return qBound(0.0, double(cpu100ns) * 10000.0 / double(elapsedNs) / logicalProcessors, 100.0);
}
}
#endif

QString formatResourceBytes(qint64 bytes)
{
    if (bytes < 0)
        return QStringLiteral("—");
    const double mib = bytes / (1024.0 * 1024.0);
    return QString::number(mib, 'f', mib < 100.0 ? 1 : 0) + QStringLiteral(" MiB");
}

QString formatResourceCpuPercent(double percent)
{
    if (percent < 0.0)
        return QStringLiteral("—");
    return QString::number(percent, 'f', percent < 1.0 ? 2 : 1) + QStringLiteral("%");
}

void ProcessResourceMonitor::start()
{
#ifdef Q_OS_WIN
    QMutexLocker lock(&m_mutex);
    m_logicalProcessors = qMax(1, static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)));
    m_lastSampleNs = -1;
    m_appCpuTime = -1;
    m_exitedCopyCpuTime = 0;
    m_copyCpuComplete = true;
    m_recentSmbServers.clear();
    for (CopyProcess &process : m_copyProcesses)
        process.cpuTime = -1;
    m_clock.start();
#endif
}

void ProcessResourceMonitor::stop()
{
#ifdef Q_OS_WIN
    QMutexLocker lock(&m_mutex);
    m_clock.invalidate();
    m_recentSmbServers.clear();
#endif
}

ProcessResourceMonitor::CopyProcessRegistration::CopyProcessRegistration(ProcessResourceMonitor *monitor,
                                                                         quintptr processHandle,
                                                                         const QString &smbServer)
    : m_monitor(monitor)
{
    if (m_monitor)
        m_monitor->registerCopyProcess(this, processHandle, smbServer);
}

ProcessResourceMonitor::CopyProcessRegistration::~CopyProcessRegistration()
{
    if (m_monitor)
        m_monitor->unregisterCopyProcess(this);
}

void ProcessResourceMonitor::registerCopyProcess(const CopyProcessRegistration *registration, quintptr processHandle,
                                                 const QString &smbServer)
{
#ifdef Q_OS_WIN
    QMutexLocker lock(&m_mutex);
    qint64 baseline = -1;
    if (processHandle && m_clock.isValid())
        baseline = processCpuTime(reinterpret_cast<HANDLE>(processHandle));
    m_copyProcesses.insert(registration, {processHandle, baseline, smbServer});
    if (m_clock.isValid() && !smbServer.isEmpty())
        m_recentSmbServers.insert(smbServer);
#else
    Q_UNUSED(registration);
    Q_UNUSED(processHandle);
    Q_UNUSED(smbServer);
#endif
}

void ProcessResourceMonitor::unregisterCopyProcess(const CopyProcessRegistration *registration)
{
#ifdef Q_OS_WIN
    QMutexLocker lock(&m_mutex);
    const auto it = m_copyProcesses.find(registration);
    if (it == m_copyProcesses.end())
        return;
    if (m_clock.isValid() && m_lastSampleNs >= 0) {
        // Include the final CPU time of batches that end between timer ticks.
        const auto handle = reinterpret_cast<HANDLE>(it.value().handle);
        const qint64 delta = handle ? updateCpuDelta(handle, it.value().cpuTime) : -1;
        if (delta < 0)
            m_copyCpuComplete = false;
        else
            m_exitedCopyCpuTime += delta;
    }
    m_copyProcesses.erase(it);
#else
    Q_UNUSED(registration);
#endif
}

ResourceUsageSample ProcessResourceMonitor::sample()
{
    ResourceUsageSample result;
#ifdef Q_OS_WIN
    QMutexLocker lock(&m_mutex);
    if (!m_clock.isValid())
        return result;

    const qint64 nowNs = m_clock.nsecsElapsed();
    const qint64 elapsedNs = m_lastSampleNs < 0 ? 0 : nowNs - m_lastSampleNs;
    m_lastSampleNs = nowNs;

    const HANDLE currentProcess = GetCurrentProcess();
    const qint64 appDelta = updateCpuDelta(currentProcess, m_appCpuTime);
    result.application.cpuPercent = cpuPercent(appDelta, elapsedNs, m_logicalProcessors);
    sampleMemory(currentProcess, result.application);

    qint64 copyDelta = m_exitedCopyCpuTime;
    qint64 workingSet = 0;
    qint64 privateBytes = 0;
    bool memoryComplete = true;
    QSet<QString> smbServers;
    smbServers.swap(m_recentSmbServers);
    // The workers unregister borrowed handles under this lock before closing them.
    for (CopyProcess &process : m_copyProcesses) {
        if (!process.smbServer.isEmpty())
            smbServers.insert(process.smbServer);
        const auto handle = reinterpret_cast<HANDLE>(process.handle);
        if (!handle) {
            m_copyCpuComplete = false;
            memoryComplete = false;
            continue;
        }
        const qint64 delta = updateCpuDelta(handle, process.cpuTime);
        if (delta < 0)
            m_copyCpuComplete = false;
        else
            copyDelta += delta;

        ProcessResourceSnapshot memory;
        sampleMemory(handle, memory);
        if (memory.workingSetBytes < 0) {
            memoryComplete = false;
        } else {
            workingSet += memory.workingSetBytes;
            privateBytes += memory.privateBytes;
        }
    }
    result.copyProcessCount = static_cast<int>(m_copyProcesses.size());
    result.smbServers = smbServers.values();
    result.smbServers.sort();
    if (m_copyCpuComplete)
        result.copyProcesses.cpuPercent = cpuPercent(copyDelta, elapsedNs, m_logicalProcessors);
    if (memoryComplete) {
        result.copyProcesses.workingSetBytes = workingSet;
        result.copyProcesses.privateBytes = privateBytes;
    }
    m_exitedCopyCpuTime = 0;
    m_copyCpuComplete = true;
#endif
    return result;
}