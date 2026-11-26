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

#include "radio-cache.h"  // CachedFacet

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

    // -- Stations -----------------------------------------------------------
    struct SearchParams {
        QString tag;
        QString countrycode;
        QString language;
        QString name;       ///< substring match
        int limit = 200;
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
    /// Emitted on any network/parsing error (for logging).
    void apiError(const QString &message);

private:
    // Internal request queue (rate-limited)
    struct PendingRequest {
        QNetworkRequest request;
        std::function<void(QJsonDocument)> callback;
        int retriesLeft = 2;
    };

    void enqueue(const QNetworkRequest &req,
                 std::function<void(QJsonDocument)> callback);
    void processQueue();
    QJsonDocument parseReply(const QByteArray &data, bool &ok);

    QString baseUrl_ = QStringLiteral("https://de1.api.radio-browser.info");
    QNetworkAccessManager *nam_;
    QTimer *rateTimer_;
    QQueue<PendingRequest> queue_;
    bool processing_ = false;
    bool draining_ = false;  ///< true when clearing — skip callback forwarding

    static constexpr int kMinDelayMs = 200;
};
