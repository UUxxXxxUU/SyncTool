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
#include <QThread>
#include <algorithm>
#include <memory>
#include <utility>

namespace
{
constexpr qint64 kInterfaceRefreshMs = 5000;
constexpr qint64 kLocalSocketFreshMs = 35000;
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

bool isLinkLocalIpv6(const QHostAddress &address)
{
    if (address.protocol() != QAbstractSocket::IPv6Protocol)
        return false;
    const Q_IPV6ADDR bytes = address.toIPv6Address();
    return bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80;
}

bool isUsableLanIpv4(const QHostAddress &address)
{
    bool ok = false;
    const quint32 ipv4 = address.toIPv4Address(&ok);
    if (!ok || ipv4 == 0)
        return false;
    const quint8 a = static_cast<quint8>((ipv4 >> 24) & 0xff);
    const quint8 b = static_cast<quint8>((ipv4 >> 16) & 0xff);
    // 排除回环（127/8）、APIPA 自动地址（169.254/16）、代理 Fake-IP（198.18/15）与组播/保留段（>=224）
    if (a == 0 || a == 127 || a >= 224)
        return false;
    if (a == 169 && b == 254)
        return false;
    if (a == 198 && (b == 18 || b == 19))
        return false;
    return true;
}

bool readActiveInterface(quint32 index, MIB_IF_ROW2 &row)
{
    row.InterfaceIndex = index;
    return GetIfEntry2(&row) == NO_ERROR && row.OperStatus == IfOperStatusUp
        && row.Type != IF_TYPE_SOFTWARE_LOOPBACK;
}

bool isVirtualInterfaceRow(const MIB_IF_ROW2 &row)
{
    return NetworkResourceMonitor::isVirtualTunnelAdapter(
        QString::fromWCharArray(row.Alias), QString::fromWCharArray(row.Description), row.Type);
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
#endif
}

NetworkResourceMonitor::~NetworkResourceMonitor()
{
#ifdef Q_OS_WIN
    if (m_localLinkThread) {
        m_localLinkThread->disconnect(this);
        if (m_localLinkThread->isRunning()) m_localLinkThread->wait();
    }
    m_nameRefresh.disconnect(this);
    setDisplayServers({});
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
#endif
}

void NetworkResourceMonitor::setDisplayServers(const QMap<QString, QString> &servers)
{
#ifdef Q_OS_WIN
    QMap<QString, QString> targets;
    for (auto it = servers.cbegin(); it != servers.cend(); ++it) {
        const QString name = normalizedServer(it.key());
        if (!name.isEmpty()) targets.insert(name, it.value());
    }
    for (auto it = m_displayServers.cbegin(); it != m_displayServers.cend(); ++it) {
        if (targets.contains(it.key())) continue;
        m_displayAddresses.remove(it.key());
        const int id = m_displayLookups.value(it.key(), -1);
        if (id >= 0) {
            m_displayLookups.remove(it.key());
            QHostInfo::abortHostLookup(id);
        }
    }
    m_displayServers = targets;
#else
    m_displayServers = servers;
#endif
}

void NetworkResourceMonitor::refreshLocalState(bool force)
{
#ifdef Q_OS_WIN
    if (m_displayServers.isEmpty() && m_servers.isEmpty())
        return;
    if (!m_readingLocal && (force || !m_localClock.isValid() || m_localClock.elapsed() >= kInterfaceRefreshMs))
        refreshLocalLinks();
#else
    Q_UNUSED(force);
#endif
}

ProxyConflictInfo NetworkResourceMonitor::checkProxyConflict(const QString &server, bool copyStalled) const
{
    ProxyConflictInfo info;
#ifdef Q_OS_WIN
    const auto name = normalizedServer(server);
    if (name.isEmpty() || m_localVirtualAdapters.isEmpty())
        return info;

    const auto now = QDateTime::currentDateTime();
    const bool localFresh = m_localChecked.isValid()
        && m_localChecked.msecsTo(now) >= 0
        && m_localChecked.msecsTo(now) <= kLocalSocketFreshMs;
    if (!localFresh)
        return info;

    QSet<QHostAddress> addresses = m_addresses.value(server);
    addresses.unite(m_addresses.value(name));
    addresses.unite(m_displayAddresses.value(name));
    const auto literal = normalizedAddress(QHostAddress(name));
    if (!literal.isNull())
        addresses = {literal};

    QSet<quint32> matchedVirtualIndexes;
    bool hasMatchedIpv4Socket = false;
    bool hasMatchedLinkLocalIpv6Socket = false;
    QString suggestedIpv4;
    for (const auto &address : addresses) {
        if (suggestedIpv4.isEmpty() && literal.isNull() && isUsableLanIpv4(address))
            suggestedIpv4 = address.toString();
        const auto it = m_localSockets.constFind(address);
        if (it == m_localSockets.cend() || it.value().isEmpty())
            continue;
        if (address.protocol() == QAbstractSocket::IPv4Protocol)
            hasMatchedIpv4Socket = true;
        else if (isLinkLocalIpv6(address))
            hasMatchedLinkLocalIpv6Socket = true;
        for (const quint32 idx : it.value()) {
            if (m_localVirtualAdapters.contains(idx))
                matchedVirtualIndexes.insert(idx);
        }
    }

    // 冲突 A（确凿拦截，零误报）：SMB TCP 445 连接直接落在虚拟代理网卡上。
    if (!matchedVirtualIndexes.isEmpty()) {
        QStringList names;
        for (const quint32 idx : matchedVirtualIndexes) {
            const QString adapterName = m_localVirtualAdapters.value(idx).name;
            if (!adapterName.isEmpty() && !names.contains(adapterName))
                names.append(adapterName);
        }
        std::sort(names.begin(), names.end());
        const QString joined = names.isEmpty() ? QStringLiteral("代理虚拟网卡") : names.join(QStringLiteral(" / "));
        info.detected = true;
        info.summary = QStringLiteral("代理冲突：SMB 流量经过虚拟网卡（%1）").arg(joined);
        info.hints = QStringList{
            QStringLiteral("排查建议：在代理软件（Clash / Mihomo 等）中将内网网段（如 192.168.0.0/16、10.0.0.0/8）与远端主机加入直连或绕过列表。"),
            QStringLiteral("生效方式：修改代理配置后，请断开重连共享目录或重启当前同步任务以切回物理网卡。")
        };
        return info;
    }

    // 冲突 B（仅在实际拷贝出现明显卡顿时触发，正常高速传输绝不误报）：
    // SMB 仅通过 IPv6 链路本地地址（fe80::）传输，且代理虚拟网卡启用了 IPv6。
    if (copyStalled && hasMatchedLinkLocalIpv6Socket && !hasMatchedIpv4Socket) {
        QStringList v6Adapters;
        for (auto it = m_localVirtualAdapters.cbegin(); it != m_localVirtualAdapters.cend(); ++it) {
            if (it.value().hasIpv6) {
                const QString adapterName = it.value().name;
                if (!adapterName.isEmpty() && !v6Adapters.contains(adapterName))
                    v6Adapters.append(adapterName);
            }
        }
        if (!v6Adapters.isEmpty()) {
            std::sort(v6Adapters.begin(), v6Adapters.end());
            const QString joined = v6Adapters.join(QStringLiteral(" / "));
            info.detected = true;
            info.summary = QStringLiteral("代理冲突：拷贝极慢且 SMB 正走 IPv6（fe80::），疑似与代理网卡（%1）IPv6 冲突").arg(joined);
            info.hints = QStringList{
                QStringLiteral("推荐修复：在 Windows「网络连接」中取消勾选代理虚拟网卡（%1）的“Internet 协议版本 6 (TCP/IPv6)”，或在代理配置中关闭 TUN 的 IPv6 / 排除 fe80::/10。").arg(joined)
            };
            if (!suggestedIpv4.isEmpty()) {
                info.hints << QStringLiteral("临时绕过：也可将共享路径中的主机名 %1 改为 IPv4 地址 %2 以强制走 IPv4。").arg(server, suggestedIpv4);
            }
            info.hints << QStringLiteral("生效方式：调整后请重新连接共享目录或重启当前同步任务后生效。");
        }
    }
#else
    Q_UNUSED(server);
    Q_UNUSED(copyStalled);
#endif
    return info;
}

bool NetworkResourceMonitor::isVirtualTunnelAdapter(const QString &alias, const QString &description, quint32 ifType)
{
#ifdef Q_OS_WIN
    if (ifType == IF_TYPE_TUNNEL || ifType == IF_TYPE_PROP_VIRTUAL || ifType == IF_TYPE_PPP)
        return true;
#else
    if (ifType == 131 || ifType == 53 || ifType == 23)
        return true;
#endif
    const auto matches = [](const QString &raw) {
        const QString lower = raw.toLower();
        return lower == QLatin1String("meta") || lower.contains(QLatin1String("meta tunnel"))
            || lower.contains(QLatin1String("mihomo")) || lower.contains(QLatin1String("clash"))
            || lower.contains(QLatin1String("wintun")) || lower.contains(QLatin1String("wireguard"))
            || lower.contains(QLatin1String("tap-windows")) || lower.contains(QLatin1String("tun "));
    };
    return matches(alias) || matches(description);
}

#ifdef Q_OS_WIN
void NetworkResourceMonitor::refreshLocalLinks()
{
    // 仅读取本机内核态 TCP 445 连接与网卡状态，不拉起 PowerShell，也不探测远端。
    struct Snapshot {
        TcpInterfaceMap sockets;
        QHash<quint32, NetworkInterfaceLink> links;
        QHash<quint32, LocalVirtualAdapter> virtualAdapters;
    };
    m_localClock.start();
    m_readingLocal = true;
    const auto data = std::make_shared<Snapshot>();
    auto *thread = QThread::create([data] {
        data->sockets = tcpSmbInterfaces();
        for (const auto &adapter : QNetworkInterface::allInterfaces()) {
            if (adapter.index() <= 0 || !adapter.flags().testFlag(QNetworkInterface::IsUp)
                || adapter.flags().testFlag(QNetworkInterface::IsLoopBack))
                continue;
            const quint32 idx = static_cast<quint32>(adapter.index());
            MIB_IF_ROW2 row{};
            const bool hasRow = readActiveInterface(idx, row);
            const QString alias = hasRow ? QString::fromWCharArray(row.Alias) : adapter.humanReadableName();
            const QString desc = hasRow ? QString::fromWCharArray(row.Description) : adapter.name();
            const quint32 ifType = hasRow ? row.Type : 0;
            if (!NetworkResourceMonitor::isVirtualTunnelAdapter(alias, desc, ifType))
                continue;
            bool hasIpv6 = false;
            for (const auto &entry : adapter.addressEntries()) {
                const QHostAddress ip = normalizedAddress(entry.ip());
                if (ip.protocol() == QAbstractSocket::IPv6Protocol && !ip.isLoopback()) {
                    hasIpv6 = true;
                    break;
                }
            }
            const QString displayName = !alias.isEmpty() ? alias : adapter.humanReadableName();
            data->virtualAdapters.insert(idx, {idx, displayName, hasIpv6});
        }
        for (const auto &indexes : data->sockets) {
            for (const auto index : indexes) {
                if (data->links.contains(index)) continue;
                MIB_IF_ROW2 row{};
                if (readActiveInterface(index, row))
                    data->links.insert(index, {QString::fromWCharArray(row.Alias), row.ReceiveLinkSpeed, row.TransmitLinkSpeed, index});
            }
        }
    });
    m_localLinkThread = thread;
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this, thread, data] {
        if (m_localLinkThread == thread) m_localLinkThread.clear();
        m_readingLocal = false;
        m_localSockets = data->sockets;
        m_localLinks = data->links;
        m_localVirtualAdapters = data->virtualAdapters;
        m_localChecked = QDateTime::currentDateTime();
        m_displayAddresses.clear();
        if (!m_localLinks.isEmpty() || !m_localSockets.isEmpty()) startDisplayLookups();
    }, Qt::QueuedConnection);
    thread->start(QThread::LowPriority);
}

void NetworkResourceMonitor::startDisplayLookups()
{
    for (auto it = m_displayServers.cbegin(); it != m_displayServers.cend(); ++it) {
        const auto &name = it.key();
        if (!QHostAddress(name).isNull() || m_displayLookups.contains(name)
            || !m_addresses.value(name).isEmpty()) continue;
        // Qt 5.12.3 的函数对象回调可能在 DNS 工作线程直接执行。字符串槽重载显式使用排队连接。
        const int id = QHostInfo::lookupHost(name, this, SLOT(displayLookupFinished(QHostInfo)));
        if (id >= 0) m_displayLookups.insert(name, id);
    }
}

void NetworkResourceMonitor::displayLookupFinished(const QHostInfo &info)
{
    Q_ASSERT(QThread::currentThread() == thread());
    const QString name = m_displayLookups.key(info.lookupId());
    if (name.isEmpty()) return;
    m_displayLookups.remove(name);
    if (info.error() != QHostInfo::NoError || !m_displayServers.contains(name)) return;
    for (const auto &address : info.addresses())
        m_displayAddresses[name].insert(normalizedAddress(address));
}

void NetworkResourceMonitor::resourceLookupFinished(const QHostInfo &info)
{
    Q_ASSERT(QThread::currentThread() == thread());
    const QString server = m_dnsLookups.key(info.lookupId());
    if (server.isEmpty()) return;
    m_dnsLookups.remove(server);
    if (info.error() != QHostInfo::NoError) return;
    for (const auto &resolved : info.addresses())
        m_addresses[server].insert(normalizedAddress(resolved));
    m_nextRefreshMs = 0;
}

void NetworkResourceMonitor::setServers(const QStringList &servers, qint64 nowMs)
{
    if (servers.isEmpty()) {
        reset();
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
    for (const QString &server : servers) {
        if (server.isEmpty() || m_addresses.contains(server) || m_dnsLookups.contains(server))
            continue;
        QHostAddress address;
        if (address.setAddress(server)) {
            m_addresses[server].insert(normalizedAddress(address));
        } else {
            const int id = QHostInfo::lookupHost(server, this, SLOT(resourceLookupFinished(QHostInfo)));
            if (id >= 0)
                m_dnsLookups.insert(server, id);
        }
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
        auto addresses = m_addresses.value(server);
        if (addresses.isEmpty())
            addresses = m_displayAddresses.value(normalizedServer(server));
        QSet<quint32> found;
        if (!addresses.isEmpty()) {
            if (!readTcp) {
                tcpInterfaces = tcpSmbInterfaces();
                readTcp = true;
            }
            found = matchTcpInterfaces(addresses, tcpInterfaces);
            removeInactive(found);
        }
        if (found.size() > 1) {
            QSet<quint32> physical;
            for (quint32 idx : found) {
                MIB_IF_ROW2 row{};
                if (readActiveInterface(idx, row) && !isVirtualInterfaceRow(row))
                    physical.insert(idx);
            }
            if (!physical.isEmpty()) found = std::move(physical);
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
    QSet<quint32> interfaces = m_interfaces;
    // knownInterfaces 可能包含代理/HTTP 使用的虚拟 TUN 网卡（如 Meta 100 Gbps），在监测 SMB 时不让其顶替物理网卡。
    for (quint32 index : knownInterfaces) {
        if (interfaces.contains(index)) continue;
        MIB_IF_ROW2 probe{};
        if (!m_servers.isEmpty() && readActiveInterface(index, probe) && isVirtualInterfaceRow(probe))
            continue;
        interfaces.insert(index);
    }
    if (interfaces.size() > 1) {
        QSet<quint32> physical;
        for (quint32 index : interfaces) {
            MIB_IF_ROW2 probe{};
            if (readActiveInterface(index, probe) && !isVirtualInterfaceRow(probe))
                physical.insert(index);
        }
        if (!physical.isEmpty()) interfaces = std::move(physical);
    }
    for (quint32 index : interfaces) {
        MIB_IF_ROW2 row{};
        if (!readActiveInterface(index, row)) {
            ++result.unconfirmedServers;
            continue;
        }
        const QString name = QString::fromWCharArray(row.Alias);
        result.interfaces.append({name.isEmpty() ? QString::number(index) : name, row.ReceiveLinkSpeed, row.TransmitLinkSpeed, index});
        current.insert(index, {row.InterfaceLuid.Value, row.InOctets, row.OutOctets});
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
