#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QHostAddress>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QVector>

class QHostInfo;
class QThread;

struct NetworkInterfaceLink
{
    QString name;
    quint64 receiveBitsPerSecond = 0;
    quint64 sendBitsPerSecond = 0;
    quint32 index = 0;
};

struct ProxyConflictInfo
{
    bool detected = false;
    QString summary;
    QStringList hints;
};

struct NetworkResourceSample
{
    double receiveBytesPerSecond = -1;
    double sendBytesPerSecond = -1;
    QVector<NetworkInterfaceLink> interfaces;
    int unconfirmedServers = 0;

    double referenceBytesPerSecond() const;
};

class NetworkResourceMonitor final : public QObject
{
    Q_OBJECT

public:
    explicit NetworkResourceMonitor(QObject *parent = nullptr);
    ~NetworkResourceMonitor() override;

    NetworkResourceSample sample(const QStringList &servers, qint64 nowMs,
                                 const QSet<quint32> &knownInterfaces = {});
    void reset();
    void setDisplayServers(const QMap<QString, QString> &servers);
    void refreshLocalState(bool force = false);
    ProxyConflictInfo checkProxyConflict(const QString &server, bool copyStalled) const;
    static bool isVirtualTunnelAdapter(const QString &alias, const QString &description, quint32 ifType = 0);

private:
    QMap<QString, QString> m_displayServers;
#ifdef Q_OS_WIN
    friend class SyncTests;

    using TcpInterfaceMap = QHash<QHostAddress, QSet<quint32>>;
    static QSet<quint32> matchTcpInterfaces(const QSet<QHostAddress> &addresses,
                                            const TcpInterfaceMap &tcpInterfaces);
    void setServers(const QStringList &servers, qint64 nowMs);
    void refreshInterfaces();
    void refreshLocalLinks();
    void startDisplayLookups();
    Q_SLOT void displayLookupFinished(const QHostInfo &info);
    Q_SLOT void resourceLookupFinished(const QHostInfo &info);
    void startNameRefresh();
    void stopNameRefresh();
    void applyNameRefresh(const QByteArray &output);

    struct LocalVirtualAdapter
    {
        quint32 index = 0;
        QString name;
        bool hasIpv6 = false;
    };

    struct InterfaceCounters
    {
        quint64 luid;
        quint64 received;
        quint64 sent;
    };

    QStringList m_servers;
    QHash<QString, QSet<QHostAddress>> m_addresses;
    QHash<QString, int> m_dnsLookups;
    TcpInterfaceMap m_localSockets;
    QHash<quint32, NetworkInterfaceLink> m_localLinks;
    QHash<quint32, LocalVirtualAdapter> m_localVirtualAdapters;
    QHash<QString, QSet<QHostAddress>> m_displayAddresses;
    QHash<QString, int> m_displayLookups;
    QElapsedTimer m_localClock;
    QDateTime m_localChecked;
    bool m_readingLocal = false;
    QPointer<QThread> m_localLinkThread;
    QSet<quint32> m_interfaces;
    QMap<quint32, InterfaceCounters> m_previousCounters;
    QProcess m_nameRefresh;
    QTimer m_nameRefreshTimeout;
    quint64 m_lookupGeneration = 0;
    quint64 m_nameRefreshGeneration = 0;
    qint64 m_nextRefreshMs = 0;
    qint64 m_nextNameRefreshMs = 0;
    qint64 m_previousTimeMs = -1;
    QStringList m_unconfirmedTargets;
#endif
};

#ifdef Q_OS_WIN
QString smbServerForPath(const QString &directory);
#endif
QString formatNetworkRate(double bytesPerSecond);
QString formatNetworkLink(const NetworkInterfaceLink &link);
