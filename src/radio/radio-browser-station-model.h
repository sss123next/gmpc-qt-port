#pragma once

/**
 * @file radio-browser-station-model.h
 * @brief Table model for the radio browser station list (right panel).
 */

#include <QAbstractTableModel>
#include <QVector>
#include "radio-cache.h"

/// Table model for cached radio stations.
class RadioBrowserStationModel : public QAbstractTableModel {
    Q_OBJECT
public:
    /// Columns in the station table.
    enum Column {
        kName     = 0,
        kCodec,
        kBitrate,
        kCountry,
        kLanguage,
        kPopularity,
        kStatus,
        kColumnCount
    };

    explicit RadioBrowserStationModel(QObject *parent = nullptr);

    // QAbstractTableModel interface
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation,
                        int role = Qt::DisplayRole) const override;

    /// Replace the station list (resets the model).
    void setStations(const QVector<CachedStation> &stations);

    /// Access a station by model row.
    CachedStation stationAt(int row) const;

    /// The underlying station vector.
    const QVector<CachedStation> &stations() const { return stations_; }

private:
    QVector<CachedStation> stations_;
};
