/**
 * @file radio-browser-api.cpp
 * @brief HTTP client for radio-browser.info API.
 */

#include "radio-browser-api.h"
#include "stream-constants.h"
#include "tools/ssl-helpers.h"
#include "tools/log.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkReply>
#include <QUrlQuery>
#include <QDebug>

#include <memory>

// ── Construction ─────────────────────────────────────────────────────────────

RadioBrowserApi::RadioBrowserApi(QObject *parent)
    : QObject(parent)
    , nam_(new QNetworkAccessManager(this))
    , rateTimer_(new QTimer(this))
{
    rateTimer_->setSingleShot(true);
    rateTimer_->setInterval(kStreamApiMinDelayMs);
    connect(rateTimer_, &QTimer::timeout, this, &RadioBrowserApi::processQueue);
}

// ── Facets ──────────────────────────────────────────────────────────────────

void RadioBrowserApi::fetchTags(FacetCallback callback)
{
    QNetworkRequest req(QUrl(baseUrl_ + QStringLiteral("/json/tags")));
    req.setRawHeader("User-Agent", kStreamUserAgent);
    req.setRawHeader("Accept", "application/json");

    enqueue(req, [this, callback](const QJsonDocument &doc) {
        QVector<CachedFacet> out;
        if (!doc.isArray()) { callback(out); return; }
        for (const auto &v : doc.array()) {
            const QJsonObject o = v.toObject();
            CachedFacet f;
            f.kind  = QStringLiteral("genre");
            f.value = o.value(QStringLiteral("name")).toString();
            f.stationCount = o.value(QStringLiteral("stationcount")).toInt();
            if (!f.value.isEmpty())
                out.append(f);
        }
        callback(out);
    });
}

void RadioBrowserApi::fetchCountries(FacetCallback callback)
{
    QNetworkRequest req(QUrl(baseUrl_ + QStringLiteral("/json/countries")));
    req.setRawHeader("User-Agent", kStreamUserAgent);
    req.setRawHeader("Accept", "application/json");

    enqueue(req, [this, callback](const QJsonDocument &doc) {
        QVector<CachedFacet> out;
        if (!doc.isArray()) { callback(out); return; }
        for (const auto &v : doc.array()) {
            const QJsonObject o = v.toObject();
            CachedFacet f;
            f.kind  = QStringLiteral("country");
            f.value = o.value(QStringLiteral("name")).toString();
            f.stationCount = o.value(QStringLiteral("stationcount")).toInt();
            if (!f.value.isEmpty())
                out.append(f);
        }
        callback(out);
    });
}

void RadioBrowserApi::fetchLanguages(FacetCallback callback)
{
    QNetworkRequest req(QUrl(baseUrl_ + QStringLiteral("/json/languages")));
    req.setRawHeader("User-Agent", kStreamUserAgent);
    req.setRawHeader("Accept", "application/json");

    enqueue(req, [this, callback](const QJsonDocument &doc) {
        QVector<CachedFacet> out;
        if (!doc.isArray()) { callback(out); return; }
        for (const auto &v : doc.array()) {
            const QJsonObject o = v.toObject();
            CachedFacet f;
            f.kind  = QStringLiteral("language");
            f.value = o.value(QStringLiteral("name")).toString();
            f.stationCount = o.value(QStringLiteral("stationcount")).toInt();
            if (!f.value.isEmpty())
                out.append(f);
        }
        callback(out);
    });
}

// ── Stations ────────────────────────────────────────────────────────────────

void RadioBrowserApi::fetchStats(std::function<void(int stationCount)> callback)
{
    QNetworkRequest req(QUrl(baseUrl_ + QStringLiteral("/json/stats")));
    req.setRawHeader("User-Agent", kStreamUserAgent);
    req.setRawHeader("Accept", "application/json");

    enqueue(req, [callback](const QJsonDocument &doc) {
        if (!doc.isObject()) { callback(0); return; }
        callback(doc.object().value(QStringLiteral("stations")).toInt());
    });
}

void RadioBrowserApi::searchStations(const SearchParams &params,
                                     StationsCallback callback)
{
    QUrl url(baseUrl_ + QStringLiteral("/json/stations/search"));
    QUrlQuery query;
    if (!params.tag.isEmpty())
        query.addQueryItem(QStringLiteral("tag"), params.tag);
    if (!params.countrycode.isEmpty())
        query.addQueryItem(QStringLiteral("countrycode"), params.countrycode);
    if (!params.language.isEmpty())
        query.addQueryItem(QStringLiteral("language"), params.language);
    if (!params.name.isEmpty())
        query.addQueryItem(QStringLiteral("name"), params.name);
    // kStreamApiNoLimit: не слать `limit` вовсе.  Сервер сам решает, сколько
    // отдать (radio-browser — 10000 строк), и это потолок ответа; слать свой
    // потолок здесь означало бы молча резать снимок сохранённого поиска.
    if (params.limit >= 0)
        query.addQueryItem(QStringLiteral("limit"), QString::number(params.limit));
    query.addQueryItem(QStringLiteral("offset"), QString::number(params.offset));
    if (params.hidebroken)
        query.addQueryItem(QStringLiteral("hidebroken"), QStringLiteral("true"));
    if (!params.order.isEmpty())
        query.addQueryItem(QStringLiteral("order"), params.order);
    if (params.reverse)
        query.addQueryItem(QStringLiteral("reverse"), QStringLiteral("true"));

    url.setQuery(query);

    QNetworkRequest req(url);
    req.setRawHeader("User-Agent", kStreamUserAgent);
    req.setRawHeader("Accept", "application/json");

    enqueue(req, [this, callback](const QJsonDocument &doc) {
        QVector<RawStation> out;
        if (!doc.isArray()) { callback(out); return; }
        for (const auto &v : doc.array()) {
            const QJsonObject o = v.toObject();
            RawStation s;
            s.stationuuid  = o.value(QStringLiteral("stationuuid")).toString();
            s.changeuuid   = o.value(QStringLiteral("changeuuid")).toString();
            s.name         = o.value(QStringLiteral("name")).toString();
            s.url          = o.value(QStringLiteral("url")).toString();
            s.urlResolved  = o.value(QStringLiteral("url_resolved")).toString();
            s.homepage     = o.value(QStringLiteral("homepage")).toString();
            s.favicon      = o.value(QStringLiteral("favicon")).toString();
            s.tags         = o.value(QStringLiteral("tags")).toString();
            s.countrycode  = o.value(QStringLiteral("countrycode")).toString();
            s.language     = o.value(QStringLiteral("language")).toString();
            s.codec        = o.value(QStringLiteral("codec")).toString();
            s.bitrate      = o.value(QStringLiteral("bitrate")).toInt();
            s.hls          = o.value(QStringLiteral("hls")).toBool();
            s.lastcheckok  = o.value(QStringLiteral("lastcheckok")).toBool();
            s.clickcount   = o.value(QStringLiteral("clickcount")).toInt();
            s.clicktrend   = o.value(QStringLiteral("clicktrend")).toInt();
            s.votes        = o.value(QStringLiteral("votes")).toInt();
            out.append(s);
        }
        callback(out);
    });
}

void RadioBrowserApi::fetchStationsByTag(const QString &tag,
                                          int limit, int offset,
                                          StationsCallback callback)
{
    SearchParams p;
    p.tag = tag;
    p.limit = limit;
    p.offset = offset;
    searchStations(p, std::move(callback));
}

void RadioBrowserApi::fetchAllStations(const SearchParams &base, int pageSize,
                                       StationsCallback onPage,
                                       std::function<void()> onDone)
{
    auto params = std::make_shared<SearchParams>(base);
    params->limit = pageSize > 0 ? pageSize : kStreamApiPageSize;
    params->offset = 0;

    // A shared std::function rather than recursion: each page resumes inside
    // the previous reply's finished() handler, so the stack unwinds between
    // requests and the shared rate timer keeps the pacing.
    auto nextPage = std::make_shared<std::function<void()>>();
    *nextPage = [this, params, onPage, onDone, nextPage]() {
        searchStations(*params,
            [this, params, onPage, onDone, nextPage](QVector<RawStation> page) {
                const int got = page.size();
                // searchStations reports a failed request as an empty page,
                // so this also ends the walk on a hard network error.
                if (got == 0) {
                    if (onDone) onDone();
                    return;
                }
                params->offset += got;
                if (onPage) onPage(std::move(page));
                if (got >= params->limit && params->offset < kStreamApiMaxStations)
                    (*nextPage)();
                else if (onDone)
                    onDone();
            });
    };
    (*nextPage)();
}

void RadioBrowserApi::resolveUrl(const QString &uuid,
                                  std::function<void(QString)> callback)
{
    QNetworkRequest req(QUrl(baseUrl_ + QStringLiteral("/json/url/") + uuid));
    req.setRawHeader("User-Agent", kStreamUserAgent);
    req.setRawHeader("Accept", "application/json");

    enqueue(req, [callback](const QJsonDocument &doc) {
        if (!doc.isObject()) { callback({}); return; }
        callback(doc.object().value(QStringLiteral("url")).toString());
    });
}

void RadioBrowserApi::recordClick(const QString &uuid,
                                   std::function<void(bool)> callback)
{
    QNetworkRequest req(QUrl(baseUrl_ + QStringLiteral("/json/click/") + uuid));
    req.setRawHeader("User-Agent", kStreamUserAgent);
    req.setRawHeader("Accept", "application/json");

    enqueue(req, [callback](const QJsonDocument &doc) {
        if (!doc.isObject()) { callback(false); return; }
        callback(doc.object().value(QStringLiteral("ok")).toBool());
    });
}

// ── Rate-limited request queue ───────────────────────────────────────────────

void RadioBrowserApi::clearPending()
{
    draining_ = true;
    queue_.clear();
    // Give a short tick so in-flight reply lambdas see draining_ before they fire.
    QTimer::singleShot(0, this, [this]() {
        draining_ = false;
        processing_ = false;
    });
}

void RadioBrowserApi::enqueue(const QNetworkRequest &req,
                               std::function<void(QJsonDocument)> callback)
{
    PendingRequest pr;
    pr.request = req;
    pr.callback = std::move(callback);
    queue_.enqueue(pr);

    LOG_INFO("[RADIO-BROWSER] enqueue {} (queue depth {})",
             req.url().toString(QUrl::RemoveQuery),
             queue_.size());

    if (!processing_) {
        processing_ = true;
        processQueue();
    }
}

void RadioBrowserApi::processQueue()
{
    if (queue_.isEmpty()) {
        processing_ = false;
        return;
    }

    auto pr = queue_.dequeue();
    const QUrl url = pr.request.url();
    LOG_INFO("[RADIO-BROWSER] GET {} (queue depth {})",
             url.toString(QUrl::RemoveQuery), queue_.size());

    QNetworkReply *reply = nam_->get(pr.request);
    disableSslVerification(reply);
    auto callback = pr.callback;
    int retries = pr.retriesLeft;

    connect(reply, &QNetworkReply::finished, this, [this, reply, url, callback, retries]() {
        reply->deleteLater();

        // If we're draining (new refresh cycle started), discard stale replies.
        if (draining_) {
            LOG_INFO("[RADIO-BROWSER] {} \u2192 discarded (draining)", url.toString(QUrl::RemoveQuery));
            rateTimer_->start();
            return;
        }

        const int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();

        if (reply->error() != QNetworkReply::NoError) {
            LOG_WARN("[RADIO-BROWSER] FAIL {} \u2192 {} (retries left: {})",
                     url.toString(QUrl::RemoveQuery),
                     reply->errorString(), retries);
            // Retry on server/network errors
            if (retries > 0 && reply->error() != QNetworkReply::ContentAccessDenied
                && reply->error() != QNetworkReply::AuthenticationRequiredError) {
                if (!draining_) {
                    PendingRequest pr;
                    pr.request = reply->request();
                    pr.callback = callback;
                    pr.retriesLeft = retries - 1;
                    queue_.prepend(pr);
                }
                emit apiRetry(QStringLiteral("RadioBrowserApi retry: ") + reply->errorString());
            } else {
                emit apiError(QStringLiteral("RadioBrowserApi error: ") + reply->errorString());
                if (callback && !draining_)
                    callback(QJsonDocument());
            }
            rateTimer_->start();
            return;
        }

        const QByteArray body = reply->readAll();
        LOG_INFO("[RADIO-BROWSER] {} \u2192 {} ({} bytes)",
                 url.toString(QUrl::RemoveQuery), status, body.size());

        bool ok = false;
        QJsonDocument doc = parseReply(body, ok);
        if (!ok) {
            emit apiError(QStringLiteral("RadioBrowserApi parse error"));
            if (callback && !draining_)
                callback(QJsonDocument());
        } else {
            if (callback && !draining_)
                callback(doc);
        }

        rateTimer_->start();  // schedule next
    });
}

QJsonDocument RadioBrowserApi::parseReply(const QByteArray &data, bool &ok)
{
    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    ok = (err.error == QJsonParseError::NoError);
    if (!ok) {
        qWarning() << "RadioBrowserApi: JSON error" << err.errorString();
    }
    return doc;
}
