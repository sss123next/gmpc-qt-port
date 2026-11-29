/**
 * @file station-source.cpp
 * @brief Очередь вопросов онлайн-каталогам и то, из неё выключено.
 */

#include "station-source.h"

void OnlineCatalogList::add(StationSource *source)
{
    if (!source || !source->serviceName())
        return;
    const QString name = QString::fromLatin1(source->serviceName());
    for (StationSource *known : sources_) {
        if (QString::fromLatin1(known->serviceName()) == name)
            return;
    }
    sources_.append(source);
}

StationSource *OnlineCatalogList::byName(const QString &name) const
{
    for (StationSource *source : sources_)
        if (QString::fromLatin1(source->serviceName()) == name)
            return source;
    return nullptr;
}

void OnlineCatalogList::setDisabled(const QStringList &names)
{
    disabled_ = names;
    disabled_.removeAll(QString());
    disabled_.removeDuplicates();
}

bool OnlineCatalogList::isEnabled(const QString &name) const
{
    return !disabled_.contains(name);
}

QVector<StationSource *> OnlineCatalogList::enabled() const
{
    QVector<StationSource *> out;
    out.reserve(sources_.size());
    for (StationSource *source : sources_)
        if (isEnabled(QString::fromLatin1(source->serviceName())))
            out.append(source);
    return out;
}
