/**
 * @file host-affinity.cpp
 * @brief Разбор адреса сервера: сокет, петля, адрес этого хоста или чужой.
 */

#include "host-affinity.h"

#include <QHostInfo>
#include <QNetworkInterface>

namespace {

/// IPv6 в квадратных скобках (так его пишут вместе с портом).
QString unbracket(const QString &host)
{
    if (host.size() > 2 && host.startsWith(QLatin1Char('['))
        && host.endsWith(QLatin1Char(']')))
        return host.mid(1, host.size() - 2);
    return host;
}

/// Совпадает ли адрес с одним из адресов машины либо с петлёй.
bool isOwnAddress(const QHostAddress &address,
                  const QList<QHostAddress> &localAddresses)
{
    // Петля принадлежит этой машине всегда, даже когда список интерфейсов пуст
    // (права, контейнер, тест без разведки).
    if (address.isLoopback())
        return true;
    return localAddresses.contains(address);
}

} // namespace

namespace hostaffinity {

bool isSocketPath(const QString &host)
{
    if (host.isEmpty())
        return false;

    // Unix-сокет и его abstract-форма (первый байт «@»).
    if (host.startsWith(QLatin1Char('/')) || host.startsWith(QLatin1Char('@')))
        return true;
    // Windows: UNC и именованный канал \\.\pipe\mpd_socket.
    if (host.startsWith(QLatin1String("\\\\")))
        return true;
    // Диск: «C:», «C:\mpd\sock» — сетевым адресом такое не бывает ни на одной ОС.
    if (host.size() >= 2 && host.at(1) == QLatin1Char(':') && host.at(0).isLetter())
        return true;

    return false;
}

HostAffinity classify(const Facts &facts)
{
    const QString host = facts.host.trimmed();
    if (host.isEmpty())
        return HostAffinity::Unknown;

    if (isSocketPath(host))
        return HostAffinity::SameHost;

    if (host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0)
        return HostAffinity::SameHost;

    // К себе обращаются и по имени машины: резолвер тут ни при чём.
    for (const QString &name : facts.localNames) {
        if (!name.isEmpty() && name.compare(host, Qt::CaseInsensitive) == 0)
            return HostAffinity::SameHost;
    }

    QList<QHostAddress> addresses;
    const QHostAddress literal(unbracket(host));
    if (!literal.isNull()) {
        addresses << literal;
    } else {
        // Имя. Без ответа резолвера вердикта нет: угадывать по длине имени —
        // значит однажды назвать своим адрес чужой машины.
        addresses = facts.resolved;
    }

    if (addresses.isEmpty())
        return HostAffinity::Unknown;

    for (const QHostAddress &address : addresses) {
        if (isOwnAddress(address, facts.localAddresses))
            return HostAffinity::SameHost;
    }
    return HostAffinity::DifferentHost;
}

HostAffinity classifyConnectedHost(const QString &host)
{
    Facts facts;
    facts.host = host;
    if (facts.host.trimmed().isEmpty() || isSocketPath(facts.host))
        return classify(facts);

    facts.localNames << QHostInfo::localHostName();
    // QHostInfo::localFqdnName() появился в Qt 6.14; на Qt 6.12 получаем FQDN
    // через резолвер — он всё равно понадобится для самого адреса ниже, и сидит
    // он в том же рабочем потоке (см. doc у classifyConnectedHost).
    const QHostInfo self = QHostInfo::fromName(QHostInfo::localHostName());
    if (!self.hostName().isEmpty() && self.hostName() != QHostInfo::localHostName())
        facts.localNames << self.hostName();
    facts.localAddresses = QNetworkInterface::allAddresses();

    // Литеральный адрес резолверу не показывают — иначе «10.0.0.5» уйдёт в DNS
    // и вернёт пустой список, который легко спутать с «не разрезолвалось».
    if (QHostAddress(unbracket(facts.host)).isNull())
        facts.resolved = QHostInfo::fromName(facts.host).addresses();

    return classify(facts);
}

const char *describe(HostAffinity affinity)
{
    switch (affinity) {
    case HostAffinity::SameHost:      return "same host";
    case HostAffinity::DifferentHost: return "different host";
    case HostAffinity::Unknown:       break;
    }
    return "host unknown";
}

} // namespace hostaffinity
