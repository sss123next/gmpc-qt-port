/**
 * @file stream-cache-validator.cpp
 * @brief Network-aware background HEAD-validator for cached stations.
 */

#include "stream-cache-validator.h"
#include "stream-constants.h"

#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>
#include <QDebug>

// ── Construction / destruction ──────────────────────────────────────────────

StreamCacheValidator::StreamCacheValidator(StreamCache *cache, QObject *parent)
    : QObject(parent)
    , cache_(cache)
    , nam_(new QNetworkAccessManager(this))
    , retryTimer_(new QTimer(this))
{
    retryTimer_->setSingleShot(true);
    connect(retryTimer_, &QTimer::timeout, this, [this]() {
        if (paused_)
            probeAndResume();
    });
}

StreamCacheValidator::~StreamCacheValidator()
{
    cancel();
}

// ── Network probe ──────────────────────────────────────────────────────────

QNetworkReply *StreamCacheValidator::probeNetwork()
{
    QNetworkRequest req;
    req.setUrl(QUrl(QString::fromLatin1(kNetworkProbeUrl)));
    req.setTransferTimeout(kNetworkProbeTimeoutMs);
    req.setRawHeader("User-Agent", kStreamUserAgent);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::ManualRedirectPolicy);
    return nam_->head(req);
}

bool StreamCacheValidator::probeSucceeded(QNetworkReply *reply)
{
    if (!reply || reply->error() != QNetworkReply::NoError)
        return false;
    const int status = reply->attribute(
        QNetworkRequest::HttpStatusCodeAttribute).toInt();
    return (status >= 200 && status < 400);
}

bool StreamCacheValidator::isNetworkError(QNetworkReply::NetworkError error)
{
    switch (error) {
    case QNetworkReply::ConnectionRefusedError:
    case QNetworkReply::HostNotFoundError:
    case QNetworkReply::TimeoutError:
    case QNetworkReply::TemporaryNetworkFailureError:
    case QNetworkReply::NetworkSessionFailedError:
    case QNetworkReply::UnknownNetworkError:
    case QNetworkReply::ProxyConnectionRefusedError:
    case QNetworkReply::ProxyNotFoundError:
    case QNetworkReply::ProxyTimeoutError:
    case QNetworkReply::SslHandshakeFailedError:
        return true;
    default:
        return false;
    }
}

void StreamCacheValidator::probeAndResume()
{
    QNetworkReply *reply = probeNetwork();
    if (!reply) {
        retryTimer_->start(kNetworkRetryIntervalMs);
        return;
    }
    networkProbeReply_ = reply;
    connect(reply, &QNetworkReply::finished,
            this, &StreamCacheValidator::onNetworkProbeFinished);
}

// ── Start / cancel / resume ────────────────────────────────────────────────

void StreamCacheValidator::start()
{
    if (running_) return;
    if (!cache_ || !cache_->isOpen()) {
        emit finished();
        return;
    }

    // Pre-flight network check — fully async.
    running_   = true;
    cancelled_ = false;
    paused_    = false;
    consecutiveNetworkErrors_ = 0;

    QNetworkReply *probe = probeNetwork();
    if (!probe) {
        emit warning(tr("Cannot create network probe"));
        running_ = false;
        emit finished();
        return;
    }

    // Temporarily store the probe; onNetworkProbeFinished will continue.
    networkProbeReply_ = probe;
    connect(probe, &QNetworkReply::finished, this, [this]() {
        QNetworkReply *reply = networkProbeReply_;
        networkProbeReply_ = nullptr;
        if (!reply) return;

        const bool reachable = probeSucceeded(reply);
        reply->deleteLater();

        if (!reachable) {
            emit networkUnavailable();
            emit warning(tr("Network unreachable — validation deferred"));
            running_ = false;
            emit finished();
            return;
        }

        // Network OK — read batch and start.
        const auto stations = cache_->stationsNeedingCheck(
            kStreamValidatorMinAgeSec, kStreamValidatorBatchSize);

        if (stations.isEmpty()) {
            running_ = false;
            emit finished();
            return;
        }

        total_   = stations.size();
        checked_ = 0;
        queue_.clear();
        inflight_.clear();

        for (const auto &s : stations)
            queue_.enqueue(s);

        refillWindow();
    });
}

void StreamCacheValidator::cancel()
{
    cancelled_ = true;
    paused_    = false;
    retryTimer_->stop();

    // Abort and disconnect network probe.
    if (networkProbeReply_) {
        QObject::disconnect(networkProbeReply_, nullptr, this, nullptr);
        networkProbeReply_->abort();
        networkProbeReply_->deleteLater();
        networkProbeReply_ = nullptr;
    }

    // Disconnect and abort all in-flight station replies.
    for (QNetworkReply *reply : inflightReplies_) {
        QObject::disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
    inflightReplies_.clear();
}

void StreamCacheValidator::resume()
{
    if (!paused_) return;
    paused_ = false;
    retryTimer_->stop();
    consecutiveNetworkErrors_ = 0;
    emit warning(tr("Network back — resuming validation"));
    refillWindow();
}

// ── Probe callback ─────────────────────────────────────────────────────────

void StreamCacheValidator::onNetworkProbeFinished()
{
    QNetworkReply *reply = networkProbeReply_;
    networkProbeReply_ = nullptr;
    if (!reply) return;

    if (probeSucceeded(reply)) {
        reply->deleteLater();
        resume();
    } else {
        reply->deleteLater();
        retryTimer_->start(kNetworkRetryIntervalMs);
    }
}

// ── Core processing ────────────────────────────────────────────────────────

void StreamCacheValidator::refillWindow()
{
    if (cancelled_ || paused_) return;

    while (!queue_.isEmpty() && inflight_.size() < kMaxConcurrent) {
        const auto station = queue_.dequeue();
        inflight_.insert(station.stationuuid);

        const QString targetUrl = station.urlResolved.isEmpty()
                                      ? station.url
                                      : station.urlResolved;

        QNetworkRequest req{QUrl(targetUrl)};
        req.setRawHeader("User-Agent", kStreamUserAgent);
        req.setTransferTimeout(10000);

        QNetworkReply *reply = nam_->head(req);
        inflightReplies_.insert(reply);

        connect(reply, &QNetworkReply::finished, this,
                [this, reply, uuid = station.stationuuid]() {
            handleReply(reply, uuid);
        });
    }
}

void StreamCacheValidator::handleReply(QNetworkReply *reply, const QString &uuid)
{
    // Always remove from tracking sets first.
    inflightReplies_.remove(reply);
    inflight_.remove(uuid);

    bool wasNetworkError = false;

    if (reply->error() == QNetworkReply::NoError) {
        // ── HTTP success (2xx/3xx) ────────────────────────────────────
        const int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const bool ok = (status >= 200 && status < 400);

        if (cache_->isOpen())
            cache_->updateCheckResult(uuid, ok);

        if (!ok && cache_->isOpen()) {
            const auto st = cache_->station(uuid);
            if (st && st->consecutiveFailures >= kStreamMaxConsecutiveFailures)
                cache_->markDead(uuid);
        }

        checked_++;
        consecutiveNetworkErrors_ = 0;
        emit stationStatusChanged(uuid, ok);
        emit progress(checked_, total_);

    } else if (isNetworkError(reply->error())) {
        // ── Network-level failure — do NOT touch station DB record. ────
        wasNetworkError = true;
        consecutiveNetworkErrors_++;
        checked_++;
        emit stationStatusChanged(uuid, false);
        emit progress(checked_, total_);

        if (consecutiveNetworkErrors_ >= kMaxConsecutiveNetworkErrors) {
            pauseForNetwork();
            reply->deleteLater();
            return;  // Don't refill — pauseForNetwork handles recovery.
        }

    } else {
        // ── HTTP-level error (4xx, 5xx) — the station is failing. ─────
        if (cache_->isOpen())
            cache_->updateCheckResult(uuid, false);

        if (cache_->isOpen()) {
            const auto st = cache_->station(uuid);
            if (st && st->consecutiveFailures >= kStreamMaxConsecutiveFailures)
                cache_->markDead(uuid);
        }

        checked_++;
        consecutiveNetworkErrors_ = 0;
        emit stationStatusChanged(uuid, false);
        emit progress(checked_, total_);
    }

    reply->deleteLater();

    // ── Batch complete? ───────────────────────────────────────────────
    if (inflight_.isEmpty() && queue_.isEmpty()) {
        if (cache_->isOpen())
            cache_->purgeDead(kStreamPurgeDeadDays);
        running_ = false;
        if (!cancelled_)
            emit finished();
        return;
    }

    // Continue unless we just paused or cancelled.
    if (!paused_ && !cancelled_)
        refillWindow();
}

void StreamCacheValidator::pauseForNetwork()
{
    paused_ = true;
    emit networkUnavailable();
    emit warning(tr("Network errors — validation paused, retrying in %1 s")
                 .arg(kNetworkRetryIntervalMs / 1000));
    // Let in-flight requests drain naturally; don't abort them.
    // The timer will re-probe.
    retryTimer_->start(kNetworkRetryIntervalMs);
}
