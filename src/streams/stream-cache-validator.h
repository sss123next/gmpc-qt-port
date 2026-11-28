#pragma once

/**
 * @file stream-cache-validator.h
 * @brief Background HEAD-validator for cached stations, network-aware.
 *
 * Features:
 *   - Pre-flight network reachability check before starting.
 *   - Classifies errors as network-level vs HTTP-level.
 *   - After 2 consecutive network errors pauses and re-checks network;
 *     resumes automatically when network is back.
 *   - Network errors do NOT increment a station's consecutive_failures
 *     (only HTTP-level failures do).
 */

#include <QObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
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
    /// Batch completed (or cancelled / aborted for network).
    void finished();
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

    /** @brief Process one station reply (extracted for clarity, no goto). */
    void handleReply(QNetworkReply *reply, const QString &uuid);

    /** @brief Pause processing after too many consecutive network errors. */
    void pauseForNetwork();

    // Network probe endpoint (fast anycast DNS)
    static constexpr auto kNetworkProbeUrl =
        "https://1.1.1.1";
    static constexpr int kNetworkProbeTimeoutMs = 5000;   // 5 s
    static constexpr int kNetworkRetryIntervalMs = 30000; // 30 s
    static constexpr int kMaxConsecutiveNetworkErrors = 2;

    StreamCache *cache_ = nullptr;
    QNetworkAccessManager *nam_ = nullptr;

    bool running_   = false;
    bool cancelled_ = false;
    bool paused_    = false;
    int  total_     = 0;
    int  checked_   = 0;

    /// Consecutive network-level errors during this batch.
    int consecutiveNetworkErrors_ = 0;

    /// Queue of stations still waiting to be checked.
    QQueue<CachedStation> queue_;
    /// UUIDs currently in-flight (for dedup / safety).
    QSet<QString> inflight_;

    /// Reply of an in-flight network probe (nullptr when idle).
    QNetworkReply *networkProbeReply_ = nullptr;

    /// All in-flight station HEAD replies (for safe teardown).
    QSet<QNetworkReply *> inflightReplies_;

    /// Timer to re-probe network after a pause.
    QTimer *retryTimer_ = nullptr;

    static constexpr int kMaxConcurrent = 5;
};
