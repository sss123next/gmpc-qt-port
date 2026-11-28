#pragma once

/**
 * @file stream-cache-validator.h
 * @brief Background HEAD-validator for cached stations, network-aware.
 *
 * Features:
 *   - Pre-flight network reachability check before starting.
 *   - Classifies errors as network-level vs HTTP-level.
 *   - After 2 consecutive network errors pauses and re-checks network;
 *     resumes automatically when network is back, giving up after
 *     kMaxNetworkProbeRetries probes.
 *   - Network errors do NOT increment a station's consecutive_failures
 *     (only HTTP-level failures do).
 *   - A HEAD answered 405/501 is repeated as a GET: a server refusing the
 *     method is not a dead station, and three such answers in a row used to
 *     bury live ones.
 *   - A reply that does not parse as HTTP at all is recorded as "probed, no
 *     verdict" — it neither revives nor kills the station.
 *   - finished() reports how many stations were actually probed, so an empty
 *     batch can no longer be mistaken for a completed one.
 */

#include <QObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QHash>
#include <QQueue>
#include <QSet>
#include <QTimer>
#include "stream-cache.h"

class QNetworkReply;

/// Network-aware stream URL validator.
class StreamCacheValidator : public QObject {
    Q_OBJECT
public:
    explicit StreamCacheValidator(StreamCache *cache, QObject *parent = nullptr);
    ~StreamCacheValidator() override;

    /// Begin validating a batch of cached stations.
    void start();

    /// Cancel an ongoing validation (best-effort: in-flight requests finish).
    void cancel();

    /** @brief Resume after network-derived pause.
     *  Called automatically when network probe succeeds, but can also be
     *  called manually by the UI if the user knows the network is back. */
    void resume();

    bool isRunning() const { return running_; }
    bool isPaused() const  { return paused_; }

signals:
    /// Per-station progress.
    void progress(int checked, int total);
    /** @brief The batch is over — validated, empty, or aborted.
     *  @param checked  stations processed by this run
     *  @param total    stations the run was supposed to cover
     *  @param ranToCompletion  false when a failed network probe ended it.
     *
     *  @p checked belongs in the signal because the UI used to report
     *  CacheStats::totalStations instead: a run that sent zero requests and a
     *  run that walked the whole batch both announced "validation done — 1.5 M
     *  stations", which is how a broken validator looked healthy. */
    void finished(int checked, int total, bool ranToCompletion);
    /// A station's status changed as a result of validation.
    void stationStatusChanged(const QString &uuid, bool nowOk);
    /// Network appears to be down — validation paused.
    void networkUnavailable();
    /// Non-fatal warning / informational message.
    void warning(const QString &message);

private slots:
    void refillWindow();
    void onNetworkProbeFinished();

private:
    /** @brief Issue a HEAD probe to a reliable endpoint.
     *  @returns reply (caller must connect to finished). */
    QNetworkReply *probeNetwork();

    /** @brief Check whether @a reply indicates the probe target is reachable. */
    static bool probeSucceeded(QNetworkReply *reply);

    /** @brief True if @a error represents a network-level issue. */
    static bool isNetworkError(QNetworkReply::NetworkError error);

    /** @brief Start a probe; if it succeeds, call resume(). */
    void probeAndResume();

    /** @brief Send one probe (HEAD, or the GET that follows a 405/501). */
    void sendProbe(const CachedStation &station, bool useGet);

    /** @brief Process one station reply (extracted for clarity, no goto).
     *  @p fromGet marks the reply as produced by the GET fallback, whose own
     *  abort (we cut the stream as soon as headers arrive) is not a failure. */
    void handleReply(QNetworkReply *reply, const QString &uuid, bool fromGet);

    /** @brief Pause processing after too many consecutive network errors. */
    void pauseForNetwork();

    /** @brief Close out the batch once queue and window are both empty.
     *
     *  Kept separate from handleReply() because a network pause can drain the
     *  window while the queue is already empty: the batch is then over, but it
     *  must not be announced until resume() (or a probe giving up) clears the
     *  pause, or the UI would un-gate a run that is still waiting on the wire. */
    void finishIfDone();

    // Network probe endpoint (fast anycast DNS)
    static constexpr auto kNetworkProbeUrl =
        "https://1.1.1.1";
    static constexpr int kNetworkProbeTimeoutMs = 5000;   // 5 s
    static constexpr int kNetworkRetryIntervalMs = 30000; // 30 s
    static constexpr int kMaxConsecutiveNetworkErrors = 2;
    /// 10 пауз по 30 с ≈ 5 мин без сети, после которых прогон сдаётся.
    static constexpr int kMaxNetworkProbeRetries = 10;

    StreamCache *cache_ = nullptr;
    QNetworkAccessManager *nam_ = nullptr;

    bool running_   = false;
    bool cancelled_ = false;
    bool paused_    = false;
    int  total_     = 0;
    int  checked_   = 0;

    /// Consecutive network-level errors during this batch.
    int consecutiveNetworkErrors_ = 0;

    /// Failed reachability probes since the batch paused (see kMaxNetworkProbeRetries).
    int probeRetries_ = 0;

    /// Queue of stations still waiting to be checked.
    QQueue<CachedStation> queue_;
    /// In-flight stations, by uuid.  Сама станция нужна для повтора GET'ом
    /// после 405/501: адрес приходится переотправлять, а не только вердикт.
    QHash<QString, CachedStation> inflight_;

    /// Reply of an in-flight network probe (nullptr when idle).
    QNetworkReply *networkProbeReply_ = nullptr;

    /// All in-flight station HEAD replies (for safe teardown).
    QSet<QNetworkReply *> inflightReplies_;

    /// Timer to re-probe network after a pause.
    QTimer *retryTimer_ = nullptr;

    static constexpr int kMaxConcurrent = 5;
};
