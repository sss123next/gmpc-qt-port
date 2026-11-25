#pragma once

/**
 * @file radio-cache-validator.h
 * @brief Fire-and-forget background validator for cached radio stations.
 *
 * Reads a batch of stations from RadioCache::stationsNeedingCheck(),
 * performs HEAD requests to verify each stream URL (up to 5 concurrent),
 * and updates check results back into the cache.  Runs entirely in the
 * main thread — raw sqlite3 has no thread affinity and
 * QNetworkAccessManager is inherently async.
 */

#include <QObject>
#include <QNetworkAccessManager>
#include <QQueue>
#include <QSet>
#include "radio-cache.h"

class QNetworkReply;

/// Fire-and-forget stream URL validator.
class RadioCacheValidator : public QObject {
    Q_OBJECT
public:
    /** @brief Construct but do not start.  Call start() later.
     *  @param cache  Must be open() already; lifetime must exceed this
     *                validator's. */
    explicit RadioCacheValidator(RadioCache *cache, QObject *parent = nullptr);
    ~RadioCacheValidator() override;

    /// Begin validating a batch of cached stations.
    void start();

    /// Cancel an ongoing validation (best-effort: in-flight requests finish).
    void cancel();

    /// True while a validation batch is in progress.
    bool isRunning() const { return running_; }

signals:
    /// Emitted after each station is checked.
    void progress(int checked, int total);
    /// Emitted when the batch completes (or is cancelled).
    void finished();
    /// Emitted when a station's status changes as a result of validation.
    void stationStatusChanged(const QString &uuid, bool nowOk);

private slots:
    /// Feed the concurrency window until the queue is empty.
    void refillWindow();

private:
    /** @brief Process a single completed reply.
     *  @returns the station uuid that was checked. */
    QString handleReply(QNetworkReply *reply);

    RadioCache *cache_;
    QNetworkAccessManager *nam_;

    bool running_   = false;
    bool cancelled_ = false;
    int  total_     = 0;
    int  checked_   = 0;

    /// Queue of stations still waiting to be checked.
    QQueue<CachedStation> queue_;
    /// UUIDs currently in-flight (for dedup / safety).
    QSet<QString> inflight_;

    static constexpr int kMaxConcurrent = 5;
};
