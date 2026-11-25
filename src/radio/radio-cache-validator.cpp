/**
 * @file radio-cache-validator.cpp
 * @brief Fire-and-forget background validator for cached radio stations.
 */

#include "radio-cache-validator.h"
#include "radio-constants.h"

#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>
#include <QDebug>

// ── Construction / destruction ──────────────────────────────────────────────

RadioCacheValidator::RadioCacheValidator(RadioCache *cache, QObject *parent)
    : QObject(parent)
    , cache_(cache)
    , nam_(new QNetworkAccessManager(this))
{
}

RadioCacheValidator::~RadioCacheValidator()
{
    cancel();
}

// ── Start / cancel ─────────────────────────────────────────────────────────

void RadioCacheValidator::start()
{
    if (running_) return;
    if (!cache_ || !cache_->isOpen()) {
        emit finished();
        return;
    }

    const auto stations = cache_->stationsNeedingCheck(
        kRadioValidatorMinAgeSec, kRadioValidatorBatchSize);

    if (stations.isEmpty()) {
        emit finished();
        return;
    }

    running_   = true;
    cancelled_ = false;
    total_     = stations.size();
    checked_   = 0;
    queue_.clear();
    inflight_.clear();

    for (const auto &s : stations)
        queue_.enqueue(s);

    // Fill the concurrency window.
    refillWindow();
}

void RadioCacheValidator::cancel()
{
    cancelled_ = true;
    // In-flight replies will complete harmlessly; we ignore their results
    // because cancelled_ prevents purging and further enqueuing.
}

// ── Slots ──────────────────────────────────────────────────────────────────

void RadioCacheValidator::refillWindow()
{
    if (cancelled_) {
        // Abort any remaining — don't start new ones.
        running_ = false;
        emit finished();
        return;
    }

    // Launch up to kMaxConcurrent requests.
    while (!queue_.isEmpty() && inflight_.size() < kMaxConcurrent) {
        const auto station = queue_.dequeue();
        inflight_.insert(station.stationuuid);

        const QString targetUrl = station.urlResolved.isEmpty()
                                      ? station.url
                                      : station.urlResolved;

        QNetworkRequest req{QUrl(targetUrl)};
        req.setRawHeader("User-Agent", kRadioUserAgent);
        // 10-second timeout.
        req.setTransferTimeout(10000);

        QNetworkReply *reply = nam_->head(req);

        // Capture uuid by value so it survives reply reordering.
        connect(reply, &QNetworkReply::finished, this,
                [this, reply, uuid = station.stationuuid]() {
            if (cancelled_) {
                // Still track completion for progress, but skip DB writes.
                inflight_.remove(uuid);
                checked_++;
                emit progress(checked_, total_);
                if (inflight_.isEmpty() && queue_.isEmpty()) {
                    running_ = false;
                    emit finished();
                }
                return;
            }

            // Process result.
            bool ok = false;
            if (reply->error() == QNetworkReply::NoError) {
                const int status = reply->attribute(
                    QNetworkRequest::HttpStatusCodeAttribute).toInt();
                ok = (status >= 200 && status < 400);
            }

            if (cache_->isOpen()) {
                cache_->updateCheckResult(uuid, ok);
                if (!ok) {
                    // Check if this station crossed the dead threshold.
                    const auto st = cache_->station(uuid);
                    if (st && st->consecutiveFailures >=
                            kRadioMaxConsecutiveFailures) {
                        cache_->markDead(uuid);
                    }
                }
            }

            inflight_.remove(uuid);
            checked_++;
            emit stationStatusChanged(uuid, ok);
            emit progress(checked_, total_);

            // Signal or continue.
            if (inflight_.isEmpty() && queue_.isEmpty()) {
                // Batch complete — schedule purge.
                if (cache_->isOpen())
                    cache_->purgeDead(kRadioPurgeDeadDays);
                running_ = false;
                emit finished();
            } else {
                // Try to fill the window again.
                refillWindow();
            }

            reply->deleteLater();
        });
    }

    // Edge case: queue not empty but inflight already at max.
    // The next reply->finished will call refillWindow() again.
}
