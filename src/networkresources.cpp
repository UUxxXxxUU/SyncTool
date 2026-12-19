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
#include <QThread>
#include <memory>
#include <QProcessEnvironment>
#include <algorithm>
#include <utility>

namespace
{
constexpr qint64 kInterfaceRefreshMs = 5000;
constexpr qint64 kSmbQueryIntervalMs = 30000;
constexpr qint64 kPermissionRetryMs = 60000;
constexpr qint64 kLinkCacheMs = 10 * 60 * 1000;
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
    m_transitionTimer.setSingleShot(true);
    m_transitionTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_transitionTimer, &QTimer::timeout, this, [this] { refreshRemoteLinks(Refresh::Transition); });
    m_queryTimeout.setSingleShot(true);
    connect(&m_queryTimeout, &QTimer::timeout, this, [this] {
        m_timedOut = true;
        m_smbQuery.kill();
    });
    connect(&m_smbQuery, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus status) {
        m_queryTimeout.stop();
        finishSmbQuery(status == QProcess::NormalExit ? code : -1, m_smbQuery.readAllStandardOutput());
    });
    connect(&m_smbQuery, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            m_queryTimeout.stop();
            finishSmbQuery(-1, {});
        }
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
    m_smbQuery.disconnect(this);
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
    // 资源窗口停止采样后，主机表仍需使用最近一次有效的 SMB 查询。
    if (!m_displayServers.isEmpty()) return;
    m_smbChannels.clear();
    m_inactiveChannels.clear();
    m_transitionTimer.stop();
    m_queryError = QueryError::None;
    m_lastLinkCheck = QDateTime();
    m_smbQueryClock.invalidate();
    m_queryTimeout.stop();
    if (m_smbQuery.state() != QProcess::NotRunning)
        m_smbQuery.kill();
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

void NetworkResourceMonitor::refreshRemoteLinks(Refresh reason)
{
#ifdef Q_OS_WIN
    if (m_displayServers.isEmpty() && m_servers.isEmpty()) return;
    const bool manual = reason == Refresh::Manual;
    const auto interval = reason == Refresh::Periodic ? kSmbQueryIntervalMs : kInterfaceRefreshMs;
    if (!m_readingLocal && (manual || !m_localClock.isValid() || m_localClock.elapsed() >= interval))
        refreshLocalLinks();
    const auto limit = m_queryError == QueryError::AccessDenied ? kPermissionRetryMs : interval;
    if (!manual && m_smbQueryClock.isValid() && m_smbQueryClock.elapsed() < limit) {
        // 短任务可能在两次采样之间结束，合并密集的开始和结束事件，限频后补查一次。
        if (reason == Refresh::Transition && !m_transitionTimer.isActive())
            m_transitionTimer.start(int(qMax<qint64>(1, limit - m_smbQueryClock.elapsed())));
        return;
    }
    if (m_smbQuery.state() != QProcess::NotRunning) return;
    m_transitionTimer.stop();
    m_smbQueryClock.start();
    startSmbQuery();
#else
    Q_UNUSED(reason);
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
    matches = matchingLinks(server, m_smbChannels);
#else
    Q_UNUSED(server);
#endif
    return matches;
}

LinkDisplay NetworkResourceMonitor::displayLink(const QString &server) const
{
    LinkDisplay result;
#ifdef Q_OS_WIN
    const auto name = normalizedServer(server);
    if (name.isEmpty()) return result;
    const auto now = QDateTime::currentDateTime();
    const auto fresh = [&now](const QDateTime &time, qint64 limit) {
        const auto age = time.msecsTo(now);
        return time.isValid() && age >= 0 && age <= limit;
    };
    auto links = remoteLinks(server);
    const auto activeAddress = links.size() == 1 ? links.first().remoteAddress : QHostAddress();
    const auto show = [&](LinkDisplay::Source source, const QString &prefix) {
        result.source = source;
        for (const auto &link : links) result.details << link.description();
        if (links.size() == 1 || (source != LinkDisplay::Active && std::all_of(links.cbegin(), links.cend(),
            [&](const RemoteLink &link) { return link.bitsPerSecond == links.first().bitsPerSecond; }))) {
            result.speed = links.first().bitsPerSecond;
            result.text = prefix + links.first().speedText();
        } else result.text = prefix + QString("多链路（%1）").arg(links.size());
    };
    if (links.size() > 1 || (!links.isEmpty() && links.first().bitsPerSecond)) {
        result.details << "远端活动 SMB 链路";
        show(LinkDisplay::Active, {});
        return result;
    }
    result.details << (links.isEmpty() ? remoteQueryStatus() : QString("活动 SMB 链路未报告速率"));
    const QVector<RemoteLink> inactiveLinks = fresh(m_lastLinkCheck, kSmbQueryIntervalMs + kSmbQueryTimeoutMs)
        ? matchingLinks(server, m_inactiveChannels) : QVector<RemoteLink>();
    // 优先复用近期已确认的活动链路缓存，避免空闲瞬间被同主机未使用的其他网口（如 1 Gbps）覆盖导致跳变。
    auto cached = m_linkCache.constFind(name);
    if (cached == m_linkCache.cend() || !fresh(cached->checked, kLinkCacheMs)) {
        cached = m_linkCache.cend();
        auto addresses = m_addresses.value(server);
        if (addresses.isEmpty()) addresses = m_displayAddresses.value(name);
        for (const auto &address : addresses) {
            const auto byIp = m_linkCache.constFind(address.toString());
            if (byIp != m_linkCache.cend() && fresh(byIp->checked, kLinkCacheMs)) {
                cached = byIp;
                break;
            }
        }
    }
    if (cached != m_linkCache.cend()) {
        links = cached->links;
        result.details << "远端活动链路缓存（仅供参考）：" + cached->checked.toString("yyyy-MM-dd HH:mm:ss");
        show(LinkDisplay::Cached, "缓存 ");
        if (!inactiveLinks.isEmpty()) {
            result.details << "其他未使用的非活动 SMB 链路：";
            for (const auto &inactive : inactiveLinks) result.details << inactive.description();
        }
        return result;
    }
    if (!inactiveLinks.isEmpty()) {
        result.details << "未使用的非活动 SMB 候选链路（非当前传输速率）：";
        for (const auto &inactive : inactiveLinks) result.details << inactive.description();
    }
    if (fresh(m_localChecked, kSmbQueryIntervalMs + kSmbQueryTimeoutMs)) {
        auto addresses = m_addresses.value(server);
        if (addresses.isEmpty()) addresses = m_displayAddresses.value(name);
        if (!activeAddress.isNull()) addresses.insert(activeAddress);
        const auto literal = normalizedAddress(QHostAddress(name));
        if (!literal.isNull()) addresses = {literal};
        const auto indexes = matchTcpInterfaces(addresses, m_localSockets);
        if (indexes.size() == 1) {
            const auto local = m_localLinks.value(*indexes.cbegin());
            if (knownLinkSpeed(local.sendBitsPerSecond)) {
                result.details << "本机 SMB 发送网卡（远端速率未知）："
                               << formatNetworkLink(local) << "本地检测：" + m_localChecked.toString("yyyy-MM-dd HH:mm:ss");
            }
        }
    }
#else
    Q_UNUSED(server);
#endif
    return result;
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

QString NetworkResourceMonitor::remoteQueryStatus() const
{
#ifdef Q_OS_WIN
    if (m_smbQuery.state() != QProcess::NotRunning) return QStringLiteral("正在查询 SMB 链路…");
    if (m_queryError == QueryError::AccessDenied) return QStringLiteral("查询 SMB 链路的权限不足，每 60 秒重试");
    if (m_queryError == QueryError::TimedOut) return QStringLiteral("SMB 链路查询超时");
    if (m_queryError == QueryError::Failed) return QStringLiteral("SMB 链路查询失败");
#endif
    return QStringLiteral("未确认活动 SMB 链路");
}

#ifdef Q_OS_WIN
QVector<RemoteLink> NetworkResourceMonitor::matchingLinks(const QString &server, const QVector<RemoteLink> &links) const
{
    QVector<RemoteLink> matches;
    const auto name = normalizedServer(server);
    const auto literal = normalizedAddress(QHostAddress(name));
    for (const auto &link : links)
        if (link.server == name || (!literal.isNull() && literal == link.remoteAddress)) matches.append(link);
    // 优先匹配准确的主机名，避免把同 IP 的其他主机合并进来。
    if (matches.isEmpty()) {
        const auto addresses = m_addresses.value(server);
        for (const auto &link : links)
            if (addresses.contains(link.remoteAddress)) matches.append(link);
    }
    return matches;
}

void NetworkResourceMonitor::refreshLocalLinks()
{
    // 只读取现有的 TCP 445 连接，不探测远端，也不要求打开资源占用窗口。
    struct Snapshot {
        TcpInterfaceMap sockets;
        QHash<quint32, NetworkInterfaceLink> links;
    };
    m_localClock.start();
    m_readingLocal = true;
    const auto data = std::make_shared<Snapshot>();
    auto *thread = QThread::create([data] {
        data->sockets = tcpSmbInterfaces();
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
        m_localChecked = QDateTime::currentDateTime();
        m_displayAddresses.clear();
        if (!m_localLinks.isEmpty()) startDisplayLookups();
    }, Qt::QueuedConnection);
    thread->start(QThread::LowPriority);
}

void NetworkResourceMonitor::startDisplayLookups()
{
    for (auto it = m_displayServers.cbegin(); it != m_displayServers.cend(); ++it) {
        const auto &name = it.key();
        if (!QHostAddress(name).isNull() || m_displayLookups.contains(name)
            || !m_addresses.value(name).isEmpty() || !remoteLinks(name).isEmpty()) continue;
        // Qt 5.12.3 的函数对象回调可能在 DNS 工作线程直接执行。字符串槽重载显式使用排队连接。
        const int id = QHostInfo::lookupHost(name, this, SLOT(displayLookupFinished(QHostInfo)));
        if (id >= 0) m_displayLookups.insert(name, id);
    }
}

void NetworkResourceMonitor::displayLookupFinished(const QHostInfo &info)
{
    Q_ASSERT(QThread::currentThread() == thread());
    // 取消前已经排队的结果仍可能送达，按请求 ID 区分同名主机的新旧查询。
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

void NetworkResourceMonitor::startSmbQuery()
{
    if (m_smbQuery.state() != QProcess::NotRunning)
        return;
    m_timedOut = false;
    const QString powershell = windowsPowerShell();
    if (powershell.isEmpty()) {
        finishSmbQuery(-1, {});
        return;
    }

    // The query has no interpolated host names. Its result is matched to active copies in-process.
    const QString command = QStringLiteral(
        "[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false); "
        "try { "
        "$rows=@(Get-SmbMultichannelConnection -ErrorAction Stop | "
        "Where-Object { $_.Selected } | "
        "Select-Object ServerName, ServerIpAddress, ClientInterfaceIndex, ServerInterfaceIndex, ServerLinkSpeed, CurrentChannels); "
        "ConvertTo-Json -InputObject $rows -Compress "
        "} catch { if ($_.CategoryInfo.Category -eq 'PermissionDenied') { exit 5 }; exit 1 }");
    m_smbQuery.start(powershell, {QStringLiteral("-NoLogo"), QStringLiteral("-NoProfile"),
                                  QStringLiteral("-NonInteractive"), QStringLiteral("-Command"), command});
    m_queryTimeout.start(kSmbQueryTimeoutMs);
}

void NetworkResourceMonitor::finishSmbQuery(int code, const QByteArray &output)
{
    readSmbQuery(code == 0 && !m_timedOut ? output : QByteArray());
    if (m_timedOut) m_queryError = QueryError::TimedOut;
    else if (code == ERROR_ACCESS_DENIED) m_queryError = QueryError::AccessDenied;
    if (m_queryError == QueryError::AccessDenied) {
        m_smbQueryClock.start();
        m_transitionTimer.start(int(kPermissionRetryMs));
    }
}

void NetworkResourceMonitor::readSmbQuery(const QByteArray &output)
{
    const auto document = QJsonDocument::fromJson(output);
    m_smbChannels.clear();
    m_inactiveChannels.clear();
    m_queryError = document.isArray() ? QueryError::None : QueryError::Failed;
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
        const RemoteLink link{server, remote, static_cast<quint32>(index), speed, remoteIndex};
        if (row["CurrentChannels"].toInt() > 0) m_smbChannels.append(link);
        else if (row["CurrentChannels"].toInt(-1) == 0 && speed) m_inactiveChannels.append(link);
    }
    for (auto it = m_linkCache.begin(); it != m_linkCache.end();) {
        if (it->checked.msecsTo(m_lastLinkCheck) > kLinkCacheMs) it = m_linkCache.erase(it);
        else ++it;
    }
    // 同一主机的多个通道按本次快照整体替换，不能把不同时刻的速率拼成多链路。
    QHash<QString, QVector<RemoteLink>> targets;
    for (const auto &link : m_smbChannels) {
        if (!link.server.isEmpty()) targets[link.server].append(link);
        if (!link.remoteAddress.isNull() && link.remoteAddress.toString() != link.server)
            targets[link.remoteAddress.toString()].append(link);
    }
    for (auto it = targets.cbegin(); it != targets.cend(); ++it) {
        const auto &links = it.value();
        if (std::any_of(links.cbegin(), links.cend(), [](const RemoteLink &link) { return link.bitsPerSecond > 0; }))
            m_linkCache.insert(it.key(), {links, m_lastLinkCheck});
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
        // 若同目标同时存在物理网卡和虚拟 TUN 网卡通道，优先保留物理网卡。
        if (found.size() > 1) {
            QSet<quint32> physical;
            for (quint32 idx : found) {
                MIB_IF_ROW2 row{};
                if (readActiveInterface(idx, row) && !isVirtualInterfaceRow(row))
                    physical.insert(idx);
            }
            if (!physical.isEmpty()) found = std::move(physical);
        }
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
        const auto display = displayLink(it.key());
        if (display.source != LinkDisplay::Active) {
            sample.remoteDetails << it.value() + "    " + display.text + "    " + display.details.join(" · ");
            continue;
        }
        for (const auto &link : remoteLinks(it.key())) {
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
