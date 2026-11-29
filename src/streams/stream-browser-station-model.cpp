/**
 * @file stream-browser-station-model.cpp
 * @brief Table model for the streams station list (right panel).
 */

#include "stream-browser-station-model.h"
#include "tools/mem.h"

#include <QIcon>

// ── Construction ─────────────────────────────────────────────────────────────

StreamBrowserStationModel::StreamBrowserStationModel(QObject *parent)
    : QAbstractTableModel(parent)
{
}

// ── QAbstractTableModel interface ────────────────────────────────────────────

int StreamBrowserStationModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : stations_.size();
}

int StreamBrowserStationModel::columnCount(const QModelIndex &) const
{
    return kColumnCount;
}

QVariant StreamBrowserStationModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= stations_.size())
        return {};

    const auto &s = stations_[index.row()];

    switch (role) {
    case Qt::DisplayRole:
        switch (index.column()) {
        case kName:  return s.name;
        case kCodec: return s.codec;
        case kBitrate:
            return s.bitrate > 0 ? QString::number(s.bitrate) : QStringLiteral("?");
        case kCountry:   return s.countrycode;
        case kLanguage:  return s.language;
        case kPopularity:return s.clickcount > 0 ? QString::number(s.clickcount) : QString{};
        case kStatus:
            return s.dead ? tr("dead") :
                   s.lastcheckok ? tr("ok") : tr("?");
        default: return {};
        }

    case Qt::ToolTipRole:
        if (index.column() == kName) {
            QString tip = s.name;
            if (!s.homepage.isEmpty())
                tip += QStringLiteral("\n") + s.homepage;
            if (!s.tags.isEmpty())
                tip += QStringLiteral("\n") + s.tags;
            return tip;
        }
        return {};

    case Qt::DecorationRole:
        if (index.column() == kStatus) {
            if (s.dead) return QIcon::fromTheme(QStringLiteral("dialog-error"));
            if (!s.lastcheckok) return QIcon::fromTheme(QStringLiteral("dialog-warning"));
            return QIcon::fromTheme(QStringLiteral("dialog-ok"));
        }
        return {};

    default:
        return {};
    }
}

QVariant StreamBrowserStationModel::headerData(int section,
                                               Qt::Orientation orientation,
                                               int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};

    switch (section) {
    case kName:  return tr("Name");
    case kCodec: return tr("Codec");
    case kBitrate: return tr("Bitrate");
    case kCountry: return tr("Country");
    case kLanguage: return tr("Language");
    case kPopularity: return tr("Clicks");
    case kStatus: return tr("Status");
    default: return {};
    }
}

// ── Public API ───────────────────────────────────────────────────────────────

void StreamBrowserStationModel::setStations(const QVector<CachedStation> &stations)
{
    beginResetModel();
    // Пустой список — сворачивание вкладки (LMM): массив строк станций обязан
    // уйти вместе с ним, а Qt 6 при присваивании пустого оставляет за собой
    // ёмкость (см. tools/mem.h).
    if (stations.isEmpty())
        releaseContainer(stations_);
    else
        stations_ = stations;
    endResetModel();
}

CachedStation StreamBrowserStationModel::stationAt(int row) const
{
    if (row < 0 || row >= stations_.size())
        return {};
    return stations_[row];
}
