#pragma once

/**
 * @file radio-browser-api.h
 * @brief HTTP client for the radio-browser.info API.
 *
 * Keyless, rate-limited (200 ms between requests), with JSON parsing
 * via QJsonDocument. Fetches facets and stations, resolves URLs,
 * records clicks.
 */

#include <QObject>
#include <QString>
#include <QVector>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QJsonDocument>
#include <QQueue>
#include <QTimer>
#include <functional>

#include "stream-cache.h"  // CachedFacet
#include "stream-constants.h"  // kRadioBrowserDefaultBase, kStreamApiMaxRetries, kStreamApiNoLimit

/// HTTP client for radio-browser.info (v1 API).
class RadioBrowserApi : public QObject {
    Q_OBJECT
public:
    explicit RadioBrowserApi(QObject *parent = nullptr);
    ~RadioBrowserApi() override = default;

    /// Base URL (default: https://de1.api.radio-browser.info).
    QString baseUrl() const { return baseUrl_; }
    void setBaseUrl(const QString &url) { baseUrl_ = url; }

    // -- Facets -------------------------------------------------------------
    using FacetCallback = std::function<void(QVector<CachedFacet>)>;

    /// Fetch all tags (genres).
    void fetchTags(FacetCallback callback);
    /// Fetch all countries.
    void fetchCountries(FacetCallback callback);
    /// Fetch all languages.
    void fetchLanguages(FacetCallback callback);

    /// Total station count the server would serve, for progress reporting.
    /// @param callback Called with 0 when the request failed.
    void fetchStats(std::function<void(int stationCount)> callback);

    // -- Stations -----------------------------------------------------------
    struct SearchParams {
        QString tag;
        QString countrycode;
        QString language;
        QString name;       ///< substring match
        /// Rows to ask for.  kStreamApiNoLimit omits the parameter entirely and
        /// takes the server's own page, which is the widest answer there is;
        /// paged walks set a real page size and are unaffected.
        int limit = kStreamApiNoLimit;
        int offset = 0;
        bool hidebroken = true;
        QString order = QStringLiteral("clickcount");
        bool reverse = true;
    };

    struct RawStation {
        QString stationuuid, changeuuid, name, url, urlResolved;
        QString homepage, favicon, tags, countrycode, language, codec;
        int bitrate = 0; bool hls = false;
        bool lastcheckok = false;
        int clickcount = 0, clicktrend = 0, votes = 0;
    };

    using StationsCallback = std::function<void(QVector<RawStation>)>;

    /// Search stations with filters.
    void searchStations(const SearchParams &params, StationsCallback callback);

    /// Fetch stations for a tag (convenience: combines fetch + search).
    void fetchStationsByTag(const QString &tag, int limit, int offset,
                            StationsCallback callback);

    /** @brief Page through the entire index, honouring @p base's filters.
     *
     *  @p onPage fires once per non-empty page (paced by the shared rate
     *  limiter); @p onDone fires exactly once after the last page, including
     *  when a request fails — a failed request yields an empty page, which
     *  ends the walk rather than retrying it forever.
     *  @param base     Filters and ordering; limit/offset in it are ignored.
     *  @param pageSize Rows per request. */
    void fetchAllStations(const SearchParams &base, int pageSize,
                          StationsCallback onPage, std::function<void()> onDone);

    /// Resolve a single station URL by UUID.
    void resolveUrl(const QString &uuid,
                    std::function<void(QString resolvedUrl)> callback);

    // -- Write side ---------------------------------------------------------
    /// Record a click for a station.
    void recordClick(const QString &uuid,
                     std::function<void(bool ok)> callback);

    /// Clear all pending requests (call before starting a new refresh cycle).
    void clearPending();

signals:
    /// Emitted when rate limiting is detected (HTTP 429 or similar).
    void rateLimitHit();
    /// Emitted when a request is being retried — recoverable, not fatal.
    void apiRetry(const QString &message);
    /// Emitted when a request gave up (retries spent) or its JSON was junk.
    /// A paged walk sees this as a short page and stops, so callers that
    /// counted rows must report the result as partial.
    void apiError(const QString &message);

private:
    // Internal request queue (rate-limited)
    struct PendingRequest {
        QNetworkRequest request;
        std::function<void(QJsonDocument)> callback;
        int retriesLeft = kStreamApiMaxRetries;
    };

    void enqueue(const QNetworkRequest &req,
                 std::function<void(QJsonDocument)> callback);
    void processQueue();
    QJsonDocument parseReply(const QByteArray &data, bool &ok);

    QString baseUrl_ = QString::fromLatin1(kRadioBrowserDefaultBase);
    QNetworkAccessManager *nam_ = nullptr;
    QTimer *rateTimer_ = nullptr;
    QQueue<PendingRequest> queue_;
    bool processing_ = false;
    bool draining_ = false;  ///< true when clearing — skip callback forwarding
};
