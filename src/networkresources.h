#pragma once

#include <QByteArray>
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
public:
    explicit NetworkResourceMonitor(QObject *parent = nullptr);
    ~NetworkResourceMonitor() override;

    NetworkResourceSample sample(const QStringList &servers, qint64 nowMs,
                                 const QSet<quint32> &knownInterfaces = {});
    void reset();

private:
#ifdef Q_OS_WIN
    friend class SyncTests;

    using TcpInterfaceMap = QHash<QHostAddress, QSet<quint32>>;
    static QSet<quint32> matchTcpInterfaces(const QSet<QHostAddress> &addresses,
                                            const TcpInterfaceMap &tcpInterfaces);
    void setServers(const QStringList &servers, qint64 nowMs);
    void refreshInterfaces();
    void startSmbQuery();
    void readSmbQuery();
    void startNameRefresh();
    void stopNameRefresh();
    void applyNameRefresh(const QByteArray &output);

    struct SmbChannel
    {
        QString server;
        QHostAddress remoteAddress;
        quint32 interfaceIndex = 0;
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
    QVector<SmbChannel> m_smbChannels;
    QSet<quint32> m_interfaces;
    QMap<quint32, InterfaceCounters> m_previousCounters;
    QProcess m_smbQuery;
    QTimer m_queryTimeout;
    QProcess m_nameRefresh;
    QTimer m_nameRefreshTimeout;
    quint64 m_lookupGeneration = 0;
    quint64 m_nameRefreshGeneration = 0;
    qint64 m_nextRefreshMs = 0;
    qint64 m_nextSmbQueryMs = 0;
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
