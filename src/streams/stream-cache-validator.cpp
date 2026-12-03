/**
 * @file stream-cache-validator.cpp
 * @brief Network-aware background HEAD-validator for cached stations.
 */

#include "stream-cache-validator.h"
#include "stream-constants.h"
#include "tools/ssl-helpers.h"
#include "tools/log.h"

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
    QNetworkReply *reply = nam_->head(req);
    disableSslVerification(reply);
    return reply;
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
    LOG_INFO("[VALIDATOR] probing network (\u2192 {}) to resume", kNetworkProbeUrl);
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
        emit finished(0, 0, false);
        return;
    }

    // Pre-flight network check — fully async.
    running_   = true;
    cancelled_ = false;
    paused_    = false;
    probeRetries_             = 0;
    consecutiveNetworkErrors_ = 0;

    QNetworkReply *probe = probeNetwork();
    if (!probe) {
        emit warning(tr("Cannot create network probe"));
        running_ = false;
        emit finished(0, 0, false);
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
            // Не «работа сделана»: запросы к станциям не уходили вообще.
            // ranToCompletion=false — чтобы UI не выдал «проверка завершена»
            // там, где ничего не начиналось.
            emit networkUnavailable();
            emit warning(tr("Network unreachable — validation deferred"));
            running_ = false;
            emit finished(0, 0, false);
            return;
        }

        // Network OK — read batch and start.
        const auto stations = cache_->stationsNeedingCheck(
            kStreamValidatorMinAgeSec, kStreamValidatorBatchSize);

        if (stations.isEmpty()) {
            running_ = false;
            emit finished(0, 0, true);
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

    // Ответы ниже дисконнектятся, так что handleReply() уже не отработает и
    // сбросить running_ не сможет.  Без этого флага «✓ Validate» после отмены
    // нажималась бы впустую: start() выходит из `if (running_) return;`.
    running_ = false;
    queue_.clear();
    inflight_.clear();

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
    // Окно могло стечь, пока мы ждали сеть, а очередь к тому моменту уже
    // пуста — тогда пакет закрыт и «возобновляем» announcing не нужно.
    if (!running_) return;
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
        LOG_INFO("[VALIDATOR] network probe \u2192 REACHABLE, resuming");
        reply->deleteLater();
        probeRetries_ = 0;
        resume();
        return;
    }

    reply->deleteLater();
    LOG_WARN("[VALIDATOR] network probe \u2192 UNREACHABLE (attempt {}/{})",
             probeRetries_ + 1, kMaxNetworkProbeRetries);

    // Таймер перезапускался бессрочно: машина без сети долбила 1.1.1.1 каждые
    // 30 с, сколько живо приложение, а состояние «пауза» переживало любой
    // дедлайн.  После kMaxNetworkProbeRetries попыток прогон сдаётся вслух.
    if (++probeRetries_ >= kMaxNetworkProbeRetries) {
        emit warning(tr("No network after %1 s — validation abandoned")
                         .arg(kNetworkRetryIntervalMs / 1000 * kMaxNetworkProbeRetries));
        running_ = false;
        paused_  = false;
        emit finished(checked_, total_, false);
        return;
    }

    retryTimer_->start(kNetworkRetryIntervalMs);
}

// ── Core processing ────────────────────────────────────────────────────────

void StreamCacheValidator::refillWindow()
{
    if (cancelled_ || paused_) return;

    while (!queue_.isEmpty() && inflight_.size() < kMaxConcurrent) {
        const auto station = queue_.dequeue();
        sendProbe(station, /*useGet=*/false);
    }

    // Окно могло оказаться пустым, а очередь — уже пустой (типично после
    // паузы, когда дренировали последние ответы).  Тогда конец пакета не
    // наступил бы никогда: в handleReply() мы уже не попадём.
    finishIfDone();
}

void StreamCacheValidator::sendProbe(const CachedStation &station, bool useGet)
{
    const QString targetUrl = station.urlResolved.isEmpty()
                                  ? station.url
                                  : station.urlResolved;

    LOG_INFO("[VALIDATOR] probing {}{} \u2192 {}",
             station.name,
             useGet ? QStringLiteral(" (GET fallback)") : QString(),
             targetUrl);

    QNetworkRequest req{QUrl(targetUrl)};
    req.setRawHeader("User-Agent", kStreamUserAgent);
    req.setTransferTimeout(useGet ? kStreamGetProbeTimeoutMs : kStreamHeadProbeTimeoutMs);

    QNetworkReply *reply = useGet ? nam_->get(req) : nam_->head(req);
    disableSslVerification(reply);
    if (useGet) {
        // GET оставался бы открытым на весь льющийся стрим: обрываем, как
        // только получены заголовки — вердикт именно в них.
        connect(reply, &QNetworkReply::metaDataChanged, reply, [reply]() {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).isValid())
                QTimer::singleShot(0, reply, [reply]() { reply->abort(); });
        });
    }

    inflight_.insert(station.stationuuid, station);
    inflightReplies_.insert(reply);

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, uuid = station.stationuuid, useGet]() {
        handleReply(reply, uuid, useGet);
    });
}

void StreamCacheValidator::finishIfDone()
{
    if (!running_ || paused_ || cancelled_) return;
    if (!inflight_.isEmpty() || !queue_.isEmpty()) return;

    if (cache_ && cache_->isOpen())
        cache_->purgeDead(kStreamPurgeDeadDays);

    running_ = false;
    retryTimer_->stop();
    emit finished(checked_, total_, true);
}

void StreamCacheValidator::handleReply(QNetworkReply *reply, const QString &uuid, bool fromGet)
{
    // Always remove from tracking sets first.
    inflightReplies_.remove(reply);
    const auto it = inflight_.find(uuid);
    if (it == inflight_.end()) {
        // Окно уже сброшено (отмена) — вердикт записывать некому.
        reply->deleteLater();
        return;
    }
    const CachedStation station = it.value();
    inflight_.erase(it);

    const int status = reply->attribute(
        QNetworkRequest::HttpStatusCodeAttribute).toInt();

    // 405/501 на HEAD — это отказ от метода, а не мёртвая станция: HEAD не
    // реализуют многие icecast/shoutcast-эндпоинты, и три таких ответа подряд
    // раньше хоронили живую станцию (kStreamMaxConsecutiveFailures = 3).
    // Вердикт отдаст GET.
    if (!fromGet && (status == 405 || status == 501)) {
        LOG_INFO("[VALIDATOR] {} ({}) \u2192 {} (HEAD got {}, retrying GET)",
                 station.name, uuid, station.url, status);
        reply->deleteLater();
        sendProbe(station, /*useGet=*/true);
        return;
    }

    // Операционный abort — наш собственный, сразу после заголовков GET'а.
    const bool selfAbort = fromGet
        && reply->error() == QNetworkReply::OperationCanceledError && status > 0;

    if (reply->error() == QNetworkReply::NoError || selfAbort) {
        // ── HTTP success (2xx/3xx) ────────────────────────────────────
        const bool ok = (status >= 200 && status < 400);
        LOG_INFO("[VALIDATOR] {} ({}) \u2192 {} {} \u2192 {}",
                 station.name, uuid, status,
                 reply->errorString(),
                 ok ? "ALIVE" : "DEAD");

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
        LOG_WARN("[VALIDATOR] {} ({}) \u2192 NETWORK ERROR: {} (consecutive {}/{})",
                 station.name, uuid,
                 reply->errorString(),
                 consecutiveNetworkErrors_ + 1,
                 kMaxConsecutiveNetworkErrors);
        consecutiveNetworkErrors_++;
        checked_++;
        emit stationStatusChanged(uuid, false);
        emit progress(checked_, total_);

        if (consecutiveNetworkErrors_ >= kMaxConsecutiveNetworkErrors) {
            pauseForNetwork();
            reply->deleteLater();
            return;  // Don't refill — pauseForNetwork handles recovery.
        }

    } else if (status == 0) {
        // ── Ответ не разобран как HTTP (голый ICY-поток и т. п.). ──────
        LOG_INFO("[VALIDATOR] {} ({}) \u2192 {} (non-HTTP/ICY, touched no verdict)",
                 station.name, uuid, reply->errorString());
        // Ни «жива», ни «мертва»: вердикта нет.  Отметку времени ставим,
        // иначе станция с вечным «не проверено» вытесняла бы из пакета всё
        // остальное, а счётчик провалов не трогаем — за живую станцию он
        // раньше и так считался.
        if (cache_->isOpen())
            cache_->touchChecked(uuid);
        checked_++;
        consecutiveNetworkErrors_ = 0;
        emit progress(checked_, total_);

    } else {
        // ── HTTP-level error (4xx, 5xx) — the station is failing. ─────
        LOG_WARN("[VALIDATOR] {} ({}) \u2192 HTTP {} {}",
                 station.name, uuid, status, reply->errorString());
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

    // Конец пакета определяет finishIfDone() — из refillWindow() ниже или из
    // ветки паузы после resume().  На паузе и отмене не продолжаем.
    if (!paused_ && !cancelled_)
        refillWindow();
}

void StreamCacheValidator::pauseForNetwork()
{
    // Дренирующиеся in-flight ответы попадают сюда и повторно: без guard'а
    // второй «retrying in 30 s» перезапускал таймер и удваивал предупреждение.
    if (paused_) return;

    LOG_WARN("[VALIDATOR] pausing after {} consecutive network errors, "
             "retrying in {} s",
             kMaxConsecutiveNetworkErrors, kNetworkRetryIntervalMs / 1000);
    paused_ = true;
    emit networkUnavailable();
    emit warning(tr("Network errors — validation paused, retrying in %1 s")
                 .arg(kNetworkRetryIntervalMs / 1000));
    // Let in-flight requests drain naturally; don't abort them.
    // The timer will re-probe.
    retryTimer_->start(kNetworkRetryIntervalMs);
}
