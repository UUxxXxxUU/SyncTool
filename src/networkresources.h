#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QHostAddress>
#include <QMap>
#include <QObject>
#include <QProcess>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QVector>

struct NetworkInterfaceLink
{
    QString name;
    quint64 receiveBitsPerSecond = 0;
    quint64 sendBitsPerSecond = 0;
    quint32 index = 0;
};

struct RemoteLink
{
    QString server;
    QHostAddress remoteAddress;
    quint32 interfaceIndex = 0;
    quint64 bitsPerSecond = 0;
    quint32 serverInterfaceIndex = 0;
    QString speedText() const;
    QString description() const;
};

struct NetworkResourceSample
{
    double receiveBytesPerSecond = -1;
    double sendBytesPerSecond = -1;
    QVector<NetworkInterfaceLink> interfaces;
    int unconfirmedServers = 0;
    QStringList remoteDetails;
    double estimatedUtilization = -1;

    double referenceBytesPerSecond() const;
};

class NetworkResourceMonitor final : public QObject
{
public:
    explicit NetworkResourceMonitor(QObject *parent = nullptr);
    ~NetworkResourceMonitor() override;

    NetworkResourceSample sample(const QStringList &servers, qint64 nowMs,
                                 const QSet<quint32> &knownInterfaces = {});
    void reset();
    void setDisplayServers(const QMap<QString, QString> &servers);
    void refreshRemoteLinks(bool copyingStarted = false);
    QVector<RemoteLink> remoteLinks(const QString &server) const;
    QString remoteQueryStatus() const;
    QDateTime lastLinkCheck() const { return m_lastLinkCheck; }

private:
    QDateTime m_lastLinkCheck;
    QMap<QString, QString> m_displayServers;
#ifdef Q_OS_WIN
    friend class SyncTests;

    using TcpInterfaceMap = QHash<QHostAddress, QSet<quint32>>;
    static QSet<quint32> matchTcpInterfaces(const QSet<QHostAddress> &addresses,
                                            const TcpInterfaceMap &tcpInterfaces);
    void setServers(const QStringList &servers, qint64 nowMs);
    void refreshInterfaces();
    void startSmbQuery();
    void readSmbQuery(const QByteArray &output);
    void appendDiagnostics(NetworkResourceSample &sample) const;
    void startNameRefresh();
    void stopNameRefresh();
    void applyNameRefresh(const QByteArray &output);

    struct InterfaceCounters
    {
        quint64 luid;
        quint64 received;
        quint64 sent;
    };

    QStringList m_servers;
    QHash<QString, QSet<QHostAddress>> m_addresses;
    QHash<QString, int> m_dnsLookups;
    QVector<RemoteLink> m_smbChannels;
    QSet<quint32> m_interfaces;
    QMap<quint32, InterfaceCounters> m_previousCounters;
    QProcess m_smbQuery;
    QTimer m_queryTimeout;
    QProcess m_nameRefresh;
    QTimer m_nameRefreshTimeout;
    quint64 m_lookupGeneration = 0;
    quint64 m_nameRefreshGeneration = 0;
    qint64 m_nextRefreshMs = 0;
    QElapsedTimer m_smbQueryClock;
    qint64 m_nextNameRefreshMs = 0;
    qint64 m_previousTimeMs = -1;
    QStringList m_unconfirmedTargets;
    bool m_smbQueryAllowed = true;
#endif
};

#ifdef Q_OS_WIN
QString smbServerForPath(const QString &directory);
#endif
QString formatNetworkRate(double bytesPerSecond);
QString formatNetworkLink(const NetworkInterfaceLink &link);
