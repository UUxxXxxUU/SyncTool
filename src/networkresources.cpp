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

QString shortLinkSpeed(quint64 bitsPerSecond)
{
    if (!knownLinkSpeed(bitsPerSecond))
        return QStringLiteral("未知");
    const double bits = double(bitsPerSecond);
    return bitsPerSecond >= 1000000000
        ? QString::number(bits / 1000000000, 'g', 4) + QStringLiteral(" Gbps")
        : QString::number(bits / 1000000, 'g', 4) + QStringLiteral(" Mbps");
}

QString formatLinkSpeed(quint64 bitsPerSecond)
{
    if (!knownLinkSpeed(bitsPerSecond)) return QStringLiteral("未知");
    return QStringLiteral("%1（%2）").arg(shortLinkSpeed(bitsPerSecond), formatNetworkRate(double(bitsPerSecond) / 8));
}
}

QString RemoteLink::speedText() const
{
    return knownLinkSpeed(bitsPerSecond) ? shortLinkSpeed(bitsPerSecond) : QStringLiteral("未确认");
}

QString RemoteLink::description() const
{
    QString address = remoteAddress.isNull() ? QStringLiteral("IP 未确认") : remoteAddress.toString();
    if (serverInterfaceIndex) address += QStringLiteral("（接口 %1）").arg(serverInterfaceIndex);
    if (!knownLinkSpeed(bitsPerSecond)) return address + QStringLiteral("    链路速率未确认");
    return QStringLiteral("%1    %2    理论上限 %3")
        .arg(address, speedText(), formatNetworkRate(double(bitsPerSecond) / 8));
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
        readSmbQuery(code == 0 && status == QProcess::NormalExit
                     ? m_smbQuery.readAllStandardOutput() : QByteArray());
    });
    connect(&m_smbQuery, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            m_queryTimeout.stop();
            readSmbQuery({});
        }
    });
#endif
}

NetworkResourceMonitor::~NetworkResourceMonitor()
{
#ifdef Q_OS_WIN
    m_smbQuery.disconnect(this);
    m_nameRefresh.disconnect(this);
    m_displayServers.clear();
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
    m_interfaces.clear();
    m_previousCounters.clear();
    m_previousTimeMs = -1;
    m_nextRefreshMs = 0;
    m_nextNameRefreshMs = 0;
    m_unconfirmedTargets.clear();
    stopNameRefresh();
    // 资源窗口停止采样后，主机表仍需使用最近一次有效的 SMB 查询。
    if (!m_displayServers.isEmpty()) return;
    m_smbChannels.clear();
    m_lastLinkCheck = QDateTime();
    m_smbQueryClock.invalidate();
    m_queryTimeout.stop();
    if (m_smbQuery.state() != QProcess::NotRunning)
        m_smbQuery.kill();
#endif
}

void NetworkResourceMonitor::setDisplayServers(const QMap<QString, QString> &servers)
{
    m_displayServers = servers;
}

void NetworkResourceMonitor::refreshRemoteLinks(bool copyingStarted)
{
#ifdef Q_OS_WIN
    if ((m_displayServers.isEmpty() && m_servers.isEmpty()) || !m_smbQueryAllowed
        || m_smbQuery.state() != QProcess::NotRunning) return;
    const auto interval = copyingStarted ? kInterfaceRefreshMs : kSmbQueryIntervalMs;
    if (m_smbQueryClock.isValid() && m_smbQueryClock.elapsed() < interval) return;
    m_smbQueryClock.start();
    startSmbQuery();
#else
    Q_UNUSED(copyingStarted);
#endif
}

QVector<RemoteLink> NetworkResourceMonitor::remoteLinks(const QString &server) const
{
    QVector<RemoteLink> matches;
#ifdef Q_OS_WIN
    const auto name = normalizedServer(server);
    const auto age = m_lastLinkCheck.msecsTo(QDateTime::currentDateTime());
    if (name.isEmpty() || !m_lastLinkCheck.isValid() || age < 0 || age > kSmbQueryIntervalMs + kSmbQueryTimeoutMs)
        return matches;
    const QHostAddress literal = normalizedAddress(QHostAddress(name));
    for (const auto &link : m_smbChannels) {
        if (link.server == name || (!literal.isNull() && literal == link.remoteAddress))
            matches.append(link);
    }
    // 仅在没有同名通道时才使用已解析的别名，避免把同 IP 的另一主机混入结果。
    if (matches.isEmpty()) {
        const auto addresses = m_addresses.value(server);
        for (const auto &link : m_smbChannels)
            if (addresses.contains(link.remoteAddress)) matches.append(link);
    }
#else
    Q_UNUSED(server);
#endif
    return matches;
}

QString NetworkResourceMonitor::remoteQueryStatus() const
{
#ifdef Q_OS_WIN
    if (!m_smbQueryAllowed) return QStringLiteral("查询 SMB 链路的权限不足");
    if (m_smbQuery.state() != QProcess::NotRunning) return QStringLiteral("正在查询 SMB 链路…");
    if (m_smbQueryClock.isValid() && !m_lastLinkCheck.isValid()) return QStringLiteral("SMB 链路查询失败");
#endif
    return QStringLiteral("未确认活动 SMB 链路");
}

#ifdef Q_OS_WIN
void NetworkResourceMonitor::setServers(const QStringList &servers, qint64 nowMs)
{
    if (servers.isEmpty()) {
        const auto previousQuery = m_smbQueryClock;
        reset();
        m_smbQueryClock = previousQuery;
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
    if (powershell.isEmpty()) {
        readSmbQuery({});
        return;
    }

    // The query has no interpolated host names. Its result is matched to active copies in-process.
    const QString command = QStringLiteral(
        "[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false); "
        "try { "
        "$rows=@(Get-SmbMultichannelConnection -ErrorAction Stop | "
        "Where-Object { $_.Selected -and $_.CurrentChannels -gt 0 } | "
        "Select-Object ServerName, ServerIpAddress, ClientInterfaceIndex, ServerInterfaceIndex, ServerLinkSpeed); "
        "ConvertTo-Json -InputObject $rows -Compress "
        "} catch { if ($_.CategoryInfo.Category -eq 'PermissionDenied') { exit 5 }; exit 1 }");
    m_smbQuery.start(powershell, {QStringLiteral("-NoLogo"), QStringLiteral("-NoProfile"),
                                  QStringLiteral("-NonInteractive"), QStringLiteral("-Command"), command});
    m_queryTimeout.start(kSmbQueryTimeoutMs);
}

void NetworkResourceMonitor::readSmbQuery(const QByteArray &output)
{
    const auto document = QJsonDocument::fromJson(output);
    m_smbChannels.clear();
    m_nextRefreshMs = 0;
    m_lastLinkCheck = document.isArray() ? QDateTime::currentDateTime() : QDateTime();
    if (!document.isArray())
        return;
    for (const auto value : document.array()) {
        const auto row = value.toObject();
        const int index = row.value(QStringLiteral("ClientInterfaceIndex")).toInt();
        if (index <= 0)
            continue;
        const auto server = normalizedServer(row.value(QStringLiteral("ServerName")).toString());
        const auto remote = normalizedAddress(QHostAddress(row.value(QStringLiteral("ServerIpAddress")).toString()));
        if (server.isEmpty() && remote.isNull()) continue;
        const auto valueSpeed = row.value(QStringLiteral("ServerLinkSpeed"));
        const double bits = valueSpeed.isString() ? valueSpeed.toString().toDouble() : valueSpeed.toDouble();
        // Windows 可能用无符号最大值表示未知，转换前剔除超过 JSON 精确整数范围的值。
        const quint64 speed = bits > 0 && bits < double(1ULL << 53) ? quint64(bits) : 0;
        const auto remoteIndex = row.value(QStringLiteral("ServerInterfaceIndex")).toVariant().toUInt();
        m_smbChannels.append(RemoteLink{server, remote, static_cast<quint32>(index),
                                        speed, remoteIndex});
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
        for (const auto &channel : remoteLinks(server))
            found.insert(channel.interfaceIndex);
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

void NetworkResourceMonitor::appendDiagnostics(NetworkResourceSample &sample) const
{
    auto targets = m_displayServers;
    for (const auto &server : m_servers) {
        const QString key = normalizedServer(server);
        if (!targets.contains(key)) targets.insert(key, server);
    }
    for (auto it = targets.cbegin(); it != targets.cend(); ++it) {
        const auto links = remoteLinks(it.key());
        if (links.isEmpty()) {
            sample.remoteDetails << it.value() + "    " + remoteQueryStatus();
            continue;
        }
        for (const auto &link : links) {
            QString line = it.value() + "    " + link.description();
            if (link.bitsPerSecond > 0 && link.bitsPerSecond < 100000000)
                line += "    链路速率较低，请检查网络设备";
            else if (link.bitsPerSecond == 100000000)
                line += "    百兆链路，可能限制同步速度";
            sample.remoteDetails << line;
        }
    }
    if (targets.isEmpty()) sample.remoteDetails << "当前无远端主机";
    if (m_lastLinkCheck.isValid() && !targets.isEmpty())
        sample.remoteDetails << "最近检测：" + m_lastLinkCheck.toString("HH:mm:ss");

    // 计数器是本机网卡总量，多目标、多通道或接口未确认时不拆分给单台机。
    if (m_servers.size() > 1) {
        sample.remoteDetails << "正在监测多个目标，不估算单机带宽利用率。";
        return;
    }
    if (m_servers.isEmpty() || sample.interfaces.size() != 1 || sample.unconfirmedServers
        || sample.sendBytesPerSecond < 0) return;
    const auto links = remoteLinks(m_servers.first());
    if (links.size() > 1) sample.remoteDetails << "当前目标有多条 SMB 链路，不估算单机带宽利用率。";
    if (links.size() != 1) return;
    const auto &link = links.first();
    const auto &local = sample.interfaces.first();
    if (link.interfaceIndex != local.index || !knownLinkSpeed(link.bitsPerSecond)
        || !knownLinkSpeed(local.sendBitsPerSecond)) return;
    const quint64 limit = qMin(link.bitsPerSecond, local.sendBitsPerSecond);
    if (link.bitsPerSecond < local.sendBitsPerSecond)
        sample.remoteDetails << "远端链路低于本机发送链路，请检查网线、交换机端口及网卡。";
    const double ratio = sample.sendBytesPerSecond * 8.0 / double(limit) * 100.0;
    if (ratio > 100.0) {
        sample.remoteDetails << "本机总发送速率超过链路参考值，无法估算单机利用率。";
        return;
    }
    sample.estimatedUtilization = ratio;
    sample.remoteDetails << QStringLiteral("%1    本机总发送 %2    参考带宽 %3    估算利用率 %4%")
        .arg(targets.value(normalizedServer(m_servers.first())), formatNetworkRate(sample.sendBytesPerSecond),
             shortLinkSpeed(limit), QString::number(ratio, 'f', 1));
    if (ratio >= 90.0) sample.remoteDetails << "疑似接近链路带宽上限。";
    sample.remoteDetails << "估算包含本机网卡上的其他流量，仅供参考。";
}
#endif

NetworkResourceSample NetworkResourceMonitor::sample(const QStringList &servers, qint64 nowMs,
                                                     const QSet<quint32> &knownInterfaces)
{
    NetworkResourceSample result;
#ifdef Q_OS_WIN
    if (servers != m_servers)
        setServers(servers, nowMs);
    if (!m_servers.isEmpty() || !m_displayServers.isEmpty()) refreshRemoteLinks();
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
        result.interfaces.append({name.isEmpty() ? QString::number(index) : name, row.ReceiveLinkSpeed, row.TransmitLinkSpeed, index});
        current.insert(index, {row.InterfaceLuid.Value, row.InOctets, row.OutOctets});
    }
    if (!unavailableInterfaces.isEmpty()) {
        const auto alive = std::remove_if(m_smbChannels.begin(), m_smbChannels.end(),
            [&unavailableInterfaces](const RemoteLink &channel) {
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
    appendDiagnostics(result);
#else
    Q_UNUSED(servers);
    Q_UNUSED(nowMs);
    Q_UNUSED(knownInterfaces);
#endif
    return result;
}
