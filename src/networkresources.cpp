#include "networkresources.h"

#include <limits>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h> // IP Helper exposes IPv6 and interface APIs after this header.
#include <windows.h>
#include <iphlpapi.h>
#include <winnetwk.h>

#include <QDir>
#include <QFileInfo>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkInterface>
#include <QProcessEnvironment>
#include <algorithm>
#include <utility>

namespace
{
constexpr qint64 kInterfaceRefreshMs = 5000;
constexpr qint64 kSmbQueryIntervalMs = 30000;
constexpr int kSmbQueryTimeoutMs = 4000;
constexpr qint64 kNameRefreshIntervalMs = 15000;
constexpr int kNameRefreshTimeoutMs = 6000;
constexpr quint16 kSmbPort = 445;

QString windowsPowerShell()
{
    const QString systemRoot = qEnvironmentVariable("SystemRoot");
    if (systemRoot.isEmpty())
        return {};
    const auto path = QDir(systemRoot).filePath(QStringLiteral("System32/WindowsPowerShell/v1.0/powershell.exe"));
    return QFileInfo(path).isFile() ? path : QString();
}

QString normalizedServer(QString name)
{
    name = name.trimmed().toLower();
    if (name.endsWith(QLatin1Char('.')))
        name.chop(1);
    return name;
}

QHostAddress normalizedAddress(QHostAddress address)
{
    bool ipv4 = false;
    const quint32 ipv4Address = address.toIPv4Address(&ipv4);
    if (ipv4)
        return QHostAddress(ipv4Address);
    address.setScopeId(QString());
    return address;
}

bool readActiveInterface(quint32 index, MIB_IF_ROW2 &row)
{
    row.InterfaceIndex = index;
    return GetIfEntry2(&row) == NO_ERROR && row.OperStatus == IfOperStatusUp
        && row.Type != IF_TYPE_SOFTWARE_LOOPBACK;
}

template <typename Table, typename Visitor>
void visitTcpConnections(ULONG family, Visitor visit)
{
    QByteArray storage(4096, Qt::Uninitialized);
    for (int attempt = 0; attempt < 3; ++attempt) {
        ULONG size = static_cast<ULONG>(storage.size());
        const DWORD result = GetExtendedTcpTable(storage.data(), &size, FALSE, family,
                                                  TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
        if (result == NO_ERROR) {
            const auto *table = reinterpret_cast<const Table *>(storage.constData());
            for (DWORD i = 0; i < table->dwNumEntries; ++i) {
                const auto &entry = table->table[i];
                if (entry.dwState == MIB_TCP_STATE_ESTAB
                    && ntohs(static_cast<u_short>(entry.dwRemotePort)) == kSmbPort)
                    visit(entry);
            }
            return;
        }
        if (result != ERROR_INSUFFICIENT_BUFFER || size <= static_cast<ULONG>(storage.size())
            || size > 16 * 1024 * 1024)
            return;
        storage.resize(static_cast<int>(size));
    }
}

QHash<QHostAddress, QSet<quint32>> tcpSmbInterfaces()
{
    QHash<QHostAddress, QSet<quint32>> localInterfaces;
    for (const auto &adapter : QNetworkInterface::allInterfaces()) {
        if (adapter.index() <= 0 || !adapter.flags().testFlag(QNetworkInterface::IsUp)
            || adapter.flags().testFlag(QNetworkInterface::IsLoopBack))
            continue;
        for (const auto &entry : adapter.addressEntries())
            localInterfaces[normalizedAddress(entry.ip())].insert(static_cast<quint32>(adapter.index()));
    }

    QHash<QHostAddress, QSet<quint32>> byRemote;
    const auto record = [&](QHostAddress local, QHostAddress remote) {
        local = normalizedAddress(local);
        remote = normalizedAddress(remote);
        const auto it = localInterfaces.constFind(local);
        if (it != localInterfaces.cend() && !remote.isLoopback() && !localInterfaces.contains(remote))
            byRemote[remote].unite(it.value());
    };
    visitTcpConnections<MIB_TCPTABLE_OWNER_PID>(AF_INET, [&](const MIB_TCPROW_OWNER_PID &row) {
        record(QHostAddress(ntohl(row.dwLocalAddr)), QHostAddress(ntohl(row.dwRemoteAddr)));
    });
    visitTcpConnections<MIB_TCP6TABLE_OWNER_PID>(AF_INET6, [&](const MIB_TCP6ROW_OWNER_PID &row) {
        record(QHostAddress(row.ucLocalAddr), QHostAddress(row.ucRemoteAddr));
    });
    return byRemote;
}
}

QString smbServerForPath(const QString &directory)
{
    QString path = QDir::fromNativeSeparators(directory.trimmed());
    if (path.size() >= 3 && path.at(1) == QLatin1Char(':') && path.at(2) == QLatin1Char('/')) {
        const QString drive = path.left(2);
        const QString root = QDir::toNativeSeparators(path.left(3));
        if (GetDriveTypeW(reinterpret_cast<const wchar_t *>(root.utf16())) != DRIVE_REMOTE)
            return {};
        wchar_t share[1024] = {};
        DWORD length = static_cast<DWORD>(sizeof(share) / sizeof(share[0]));
        if (WNetGetConnectionW(reinterpret_cast<const wchar_t *>(drive.utf16()), share, &length) != NO_ERROR)
            return {};
        path = QDir::fromNativeSeparators(QString::fromWCharArray(share));
    }
    if (path.startsWith(QStringLiteral("//?/UNC/"), Qt::CaseInsensitive))
        path = QStringLiteral("//") + path.mid(8);
    if (!path.startsWith(QStringLiteral("//")) || path.startsWith(QStringLiteral("//?/")))
        return {};
    const int shareSeparator = path.indexOf(QLatin1Char('/'), 2);
    return shareSeparator > 2 ? path.mid(2, shareSeparator - 2).toLower() : QString();
}
#endif

QString formatNetworkRate(double bytesPerSecond)
{
    if (bytesPerSecond < 0.0)
        return QStringLiteral("—");
    if (bytesPerSecond >= 1024.0 * 1024.0)
        return QString::number(bytesPerSecond / (1024.0 * 1024.0), 'f', 2) + QStringLiteral(" MiB/s");
    return QString::number(bytesPerSecond / 1024.0, 'f', 1) + QStringLiteral(" KiB/s");
}

namespace
{
bool knownLinkSpeed(quint64 bitsPerSecond)
{
    return bitsPerSecond > 0 && bitsPerSecond != std::numeric_limits<quint64>::max();
}

QString formatLinkSpeed(quint64 bitsPerSecond)
{
    if (!knownLinkSpeed(bitsPerSecond))
        return QStringLiteral("未知");
    const double bits = double(bitsPerSecond);
    const QString rate = bitsPerSecond >= 1000000000
        ? QString::number(bits / 1000000000, 'g', 4) + QStringLiteral(" Gbps")
        : QString::number(bits / 1000000, 'g', 4) + QStringLiteral(" Mbps");
    return QStringLiteral("%1（%2）").arg(rate, formatNetworkRate(bits / 8));
}
}

QString formatNetworkLink(const NetworkInterfaceLink &link)
{
    if (!knownLinkSpeed(link.receiveBitsPerSecond) && !knownLinkSpeed(link.sendBitsPerSecond))
        return QStringLiteral("%1 · 链路速率未知").arg(link.name);
    if (link.receiveBitsPerSecond == link.sendBitsPerSecond)
        return QStringLiteral("%1 · 链路 %2").arg(link.name, formatLinkSpeed(link.receiveBitsPerSecond));
    return QStringLiteral("%1 · 链路接收 %2 / 发送 %3")
        .arg(link.name, formatLinkSpeed(link.receiveBitsPerSecond), formatLinkSpeed(link.sendBitsPerSecond));
}

double NetworkResourceSample::referenceBytesPerSecond() const
{
    if (unconfirmedServers > 0 || interfaces.size() != 1)
        return 0;
    const auto &link = interfaces.first();
    return knownLinkSpeed(link.receiveBitsPerSecond) && link.receiveBitsPerSecond == link.sendBitsPerSecond
        ? double(link.receiveBitsPerSecond) / 8 : 0;
}

NetworkResourceMonitor::NetworkResourceMonitor(QObject *parent)
    : QObject(parent)
{
#ifdef Q_OS_WIN
    const auto hideWindow = [](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    };
    m_smbQuery.setCreateProcessArgumentsModifier(hideWindow);
    m_nameRefresh.setCreateProcessArgumentsModifier(hideWindow);
    m_nameRefreshTimeout.setSingleShot(true);
    connect(&m_nameRefreshTimeout, &QTimer::timeout, &m_nameRefresh, &QProcess::kill);
    connect(&m_nameRefresh, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int, QProcess::ExitStatus) {
        m_nameRefreshTimeout.stop();
        const QByteArray output = m_nameRefresh.readAllStandardOutput();
        if (m_nameRefreshGeneration == m_lookupGeneration)
            applyNameRefresh(output);
    });
    connect(&m_nameRefresh, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            m_nameRefreshTimeout.stop();
    });
    m_queryTimeout.setSingleShot(true);
    connect(&m_queryTimeout, &QTimer::timeout, &m_smbQuery, &QProcess::kill);
    connect(&m_smbQuery, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus status) {
        m_queryTimeout.stop();
        if (status == QProcess::NormalExit && code == ERROR_ACCESS_DENIED)
            m_smbQueryAllowed = false;
        if (code == 0 && status == QProcess::NormalExit && !m_servers.isEmpty()) {
            readSmbQuery();
        } else {
            m_smbChannels.clear();
            m_nextRefreshMs = 0;
        }
    });
    connect(&m_smbQuery, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            m_queryTimeout.stop();
    });
#endif
}

NetworkResourceMonitor::~NetworkResourceMonitor()
{
#ifdef Q_OS_WIN
    m_smbQuery.disconnect(this);
    m_nameRefresh.disconnect(this);
#endif
    reset();
}

void NetworkResourceMonitor::reset()
{
#ifdef Q_OS_WIN
    ++m_lookupGeneration;
    for (int id : m_dnsLookups)
        QHostInfo::abortHostLookup(id);
    m_dnsLookups.clear();
    m_addresses.clear();
    m_servers.clear();
    m_smbChannels.clear();
    m_interfaces.clear();
    m_previousCounters.clear();
    m_previousTimeMs = -1;
    m_nextRefreshMs = 0;
    m_nextSmbQueryMs = 0;
    m_nextNameRefreshMs = 0;
    m_unconfirmedTargets.clear();
    stopNameRefresh();
    m_queryTimeout.stop();
    if (m_smbQuery.state() != QProcess::NotRunning)
        m_smbQuery.kill();
#endif
}

#ifdef Q_OS_WIN
void NetworkResourceMonitor::setServers(const QStringList &servers, qint64 nowMs)
{
    if (servers.isEmpty()) {
        const qint64 nextSmbQueryMs = m_nextSmbQueryMs;
        reset();
        m_nextSmbQueryMs = nextSmbQueryMs;
        return;
    }

    ++m_lookupGeneration;
    stopNameRefresh();
    for (int id : m_dnsLookups)
        QHostInfo::abortHostLookup(id);
    m_dnsLookups.clear();
    for (auto it = m_addresses.begin(); it != m_addresses.end();) {
        if (!servers.contains(it.key()))
            it = m_addresses.erase(it);
        else
            ++it;
    }
    m_servers = servers;
    m_interfaces.clear();
    m_previousCounters.clear();
    m_previousTimeMs = -1;
    m_nextRefreshMs = 0;
    m_unconfirmedTargets = servers;
    m_nextNameRefreshMs = nowMs + kInterfaceRefreshMs;
    const auto generation = m_lookupGeneration;
    for (const QString &server : servers) {
        if (m_addresses.contains(server))
            continue;
        QHostAddress address;
        if (address.setAddress(server)) {
            m_addresses[server].insert(normalizedAddress(address));
        } else {
            const int id = QHostInfo::lookupHost(server, this, [this, server, generation](const QHostInfo &info) {
                if (generation != m_lookupGeneration || m_dnsLookups.value(server, -1) != info.lookupId())
                    return;
                m_dnsLookups.remove(server);
                for (const auto &resolved : info.addresses())
                    m_addresses[server].insert(normalizedAddress(resolved));
                m_nextRefreshMs = 0;
            });
            if (id >= 0)
                m_dnsLookups.insert(server, id);
        }
    }
}

void NetworkResourceMonitor::startSmbQuery()
{
    if (m_smbQuery.state() != QProcess::NotRunning)
        return;
    const QString powershell = windowsPowerShell();
    if (powershell.isEmpty())
        return;

    // The query has no interpolated host names. Its result is matched to active copies in-process.
    const QString command = QStringLiteral(
        "[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false); "
        "try { "
        "$rows=@(Get-SmbMultichannelConnection -ErrorAction Stop | "
        "Where-Object { $_.Selected -and $_.CurrentChannels -gt 0 } | "
        "Select-Object ServerName, ServerIpAddress, ClientInterfaceIndex); "
        "ConvertTo-Json -InputObject $rows -Compress "
        "} catch { if ($_.CategoryInfo.Category -eq 'PermissionDenied') { exit 5 }; exit 1 }");
    m_smbQuery.start(powershell, {QStringLiteral("-NoLogo"), QStringLiteral("-NoProfile"),
                                  QStringLiteral("-NonInteractive"), QStringLiteral("-Command"), command});
    m_queryTimeout.start(kSmbQueryTimeoutMs);
}

void NetworkResourceMonitor::readSmbQuery()
{
    const auto document = QJsonDocument::fromJson(m_smbQuery.readAllStandardOutput());
    m_smbChannels.clear();
    m_nextRefreshMs = 0;
    if (!document.isArray())
        return;
    for (const auto value : document.array()) {
        const auto row = value.toObject();
        const int index = row.value(QStringLiteral("ClientInterfaceIndex")).toInt();
        if (index <= 0)
            continue;
        const auto server = normalizedServer(row.value(QStringLiteral("ServerName")).toString());
        const auto remote = normalizedAddress(QHostAddress(row.value(QStringLiteral("ServerIpAddress")).toString()));
        m_smbChannels.append(SmbChannel{server, remote, static_cast<quint32>(index)});
    }
}

void NetworkResourceMonitor::startNameRefresh()
{
    QStringList names;
    for (const auto &target : m_unconfirmedTargets) {
        QHostAddress literal;
        if (!literal.setAddress(target))
            names.append(target);
    }
    if (names.isEmpty())
        return;
    const QString powershell = windowsPowerShell();
    if (powershell.isEmpty())
        return;

    // Keep host names out of the command and emit completed targets even if a later lookup times out.
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("SYNCTOOL_SMB_NAME_REFRESH"),
                       QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(names)).toJson(QJsonDocument::Compact)));
    m_nameRefresh.setProcessEnvironment(environment);
    m_nameRefreshGeneration = m_lookupGeneration;
    const QString command = QStringLiteral(
        "[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false); "
        "$names=ConvertFrom-Json -InputObject $env:SYNCTOOL_SMB_NAME_REFRESH; "
        "function Write-AddressResult($target, $records) { "
        "$addresses=@($records | Where-Object IPAddress | Select-Object -ExpandProperty IPAddress -Unique); "
        "if($addresses.Count) { "
        "[pscustomobject]@{Server=$target; Addresses=$addresses} | ConvertTo-Json -Compress } "
        "}; "
        "foreach($target in $names) { "
        "if($target -notmatch '[.]') { "
        "Write-AddressResult $target @(Resolve-DnsName -Name $target -LlmnrNetbiosOnly "
        "-QuickTimeout -ErrorAction SilentlyContinue) }; "
        "Write-AddressResult $target @(Resolve-DnsName -Name $target -QuickTimeout -ErrorAction SilentlyContinue) "
        "}");
    m_nameRefreshTimeout.start(kNameRefreshTimeoutMs);
    m_nameRefresh.start(powershell, {QStringLiteral("-NoLogo"), QStringLiteral("-NoProfile"),
                                     QStringLiteral("-NonInteractive"), QStringLiteral("-Command"), command});
}

void NetworkResourceMonitor::stopNameRefresh()
{
    m_nameRefreshTimeout.stop();
    if (m_nameRefresh.state() != QProcess::NotRunning)
        m_nameRefresh.kill();
}

void NetworkResourceMonitor::applyNameRefresh(const QByteArray &output)
{
    QHash<QString, QSet<QHostAddress>> refreshed;
    for (const QByteArray &line : output.split('\n')) {
        const auto row = QJsonDocument::fromJson(line).object();
        const auto server = normalizedServer(row.value(QStringLiteral("Server")).toString());
        const auto target = std::find_if(m_unconfirmedTargets.cbegin(), m_unconfirmedTargets.cend(),
            [&server](const QString &candidate) { return normalizedServer(candidate) == server; });
        if (target == m_unconfirmedTargets.cend())
            continue;
        for (const auto addressValue : row.value(QStringLiteral("Addresses")).toArray()) {
            QHostAddress address;
            if (address.setAddress(addressValue.toString()))
                refreshed[*target].insert(normalizedAddress(address));
        }
    }

    for (auto it = refreshed.cbegin(); it != refreshed.cend(); ++it) {
        const int lookup = m_dnsLookups.value(it.key(), -1);
        if (lookup >= 0) {
            m_dnsLookups.remove(it.key());
            QHostInfo::abortHostLookup(lookup);
        }
        m_addresses.insert(it.key(), it.value());
        m_nextRefreshMs = 0;
    }
}

QSet<quint32> NetworkResourceMonitor::matchTcpInterfaces(const QSet<QHostAddress> &addresses,
                                                        const TcpInterfaceMap &tcpInterfaces)
{
    QSet<quint32> found;
    for (const auto &address : addresses)
        found.unite(tcpInterfaces.value(address));
    // Without SMB channel data, several TCP candidates cannot identify the copy's interface.
    return found.size() == 1 ? found : QSet<quint32>();
}

void NetworkResourceMonitor::refreshInterfaces()
{
    QSet<quint32> interfaces;
    QStringList unconfirmed;
    TcpInterfaceMap tcpInterfaces;
    QHash<quint32, bool> activeInterfaces;
    const auto removeInactive = [&activeInterfaces](QSet<quint32> &found) {
        for (auto it = found.begin(); it != found.end();) {
            auto active = activeInterfaces.find(*it);
            if (active == activeInterfaces.end()) {
                MIB_IF_ROW2 row{};
                active = activeInterfaces.insert(*it, readActiveInterface(*it, row));
            }
            if (active.value())
                ++it;
            else
                it = found.erase(it);
        }
    };

    bool readTcp = false;
    for (const QString &server : m_servers) {
        const auto addresses = m_addresses.value(server);
        QSet<quint32> found;
        for (const auto &channel : m_smbChannels) {
            if (channel.server == normalizedServer(server) || addresses.contains(channel.remoteAddress))
                found.insert(channel.interfaceIndex);
        }
        removeInactive(found);
        if (found.isEmpty() && !addresses.isEmpty()) {
            if (!readTcp) {
                tcpInterfaces = tcpSmbInterfaces();
                readTcp = true;
            }
            found = matchTcpInterfaces(addresses, tcpInterfaces);
            removeInactive(found);
        }
        if (found.isEmpty())
            unconfirmed.append(server);
        interfaces.unite(found);
    }
    m_interfaces = std::move(interfaces);
    m_unconfirmedTargets = std::move(unconfirmed);
    if (m_unconfirmedTargets.isEmpty())
        stopNameRefresh();
}
#endif

NetworkResourceSample NetworkResourceMonitor::sample(const QStringList &servers, qint64 nowMs,
                                                     const QSet<quint32> &knownInterfaces)
{
    NetworkResourceSample result;
#ifdef Q_OS_WIN
    if (servers != m_servers)
        setServers(servers, nowMs);
    if (!m_servers.isEmpty() && m_smbQueryAllowed && nowMs >= m_nextSmbQueryMs
        && m_smbQuery.state() == QProcess::NotRunning) {
        m_nextSmbQueryMs = nowMs + kSmbQueryIntervalMs;
        startSmbQuery();
    }
    if (!m_servers.isEmpty() && nowMs >= m_nextRefreshMs) {
        m_nextRefreshMs = nowMs + kInterfaceRefreshMs;
        refreshInterfaces();
    }

    if (!m_unconfirmedTargets.isEmpty() && nowMs >= m_nextNameRefreshMs
        && m_nameRefresh.state() == QProcess::NotRunning) {
        m_nextNameRefreshMs = nowMs + kNameRefreshIntervalMs;
        startNameRefresh();
    }

    result.unconfirmedServers = static_cast<int>(m_unconfirmedTargets.size());
    QMap<quint32, InterfaceCounters> current;
    QSet<quint32> unavailableInterfaces;
    const QSet<quint32> interfaces = m_interfaces | knownInterfaces;
    for (quint32 index : interfaces) {
        MIB_IF_ROW2 row{};
        if (!readActiveInterface(index, row)) {
            ++result.unconfirmedServers;
            unavailableInterfaces.insert(index);
            continue;
        }
        const QString name = QString::fromWCharArray(row.Alias);
        result.interfaces.append({name.isEmpty() ? QString::number(index) : name, row.ReceiveLinkSpeed, row.TransmitLinkSpeed});
        current.insert(index, {row.InterfaceLuid.Value, row.InOctets, row.OutOctets});
    }
    if (!unavailableInterfaces.isEmpty()) {
        const auto alive = std::remove_if(m_smbChannels.begin(), m_smbChannels.end(),
            [&unavailableInterfaces](const SmbChannel &channel) {
                return unavailableInterfaces.contains(channel.interfaceIndex);
            });
        if (alive != m_smbChannels.end()) {
            m_smbChannels.erase(alive, m_smbChannels.end());
            m_nextRefreshMs = 0;
        }
    }
    std::sort(result.interfaces.begin(), result.interfaces.end(), [](const NetworkInterfaceLink &a, const NetworkInterfaceLink &b) {
        return a.name < b.name;
    });
    const qint64 elapsedMs = nowMs - m_previousTimeMs;
    bool valid = !current.isEmpty() && current.size() == interfaces.size()
        && current.size() == m_previousCounters.size() && m_previousTimeMs >= 0 && elapsedMs > 0 && elapsedMs <= 3000;
    double received = 0;
    double sent = 0;
    for (auto it = current.constBegin(); valid && it != current.constEnd(); ++it) {
        const auto previous = m_previousCounters.constFind(it.key());
        const auto &counter = it.value();
        valid = previous != m_previousCounters.cend() && counter.luid == previous->luid
            && counter.received >= previous->received && counter.sent >= previous->sent;
        if (valid) {
            received += double(counter.received - previous->received);
            sent += double(counter.sent - previous->sent);
        }
    }
    m_previousCounters = std::move(current);
    m_previousTimeMs = nowMs;
    if (valid) {
        result.receiveBytesPerSecond = received * 1000.0 / elapsedMs;
        result.sendBytesPerSecond = sent * 1000.0 / elapsedMs;
    }
#else
    Q_UNUSED(servers);
    Q_UNUSED(nowMs);
    Q_UNUSED(knownInterfaces);
#endif
    return result;
}
