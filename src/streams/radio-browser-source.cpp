/**
 * @file radio-browser-source.cpp
 * @brief Поиск по radio-browser в раскладке онлайн-каталога.
 */

#include "radio-browser-source.h"

RadioBrowserSource::RadioBrowserSource(RadioBrowserApi *api, QObject *parent)
    : QObject(parent)
    , api_(api)
{
    if (!api_)
        return;
    // Клиент сообщает об отказе одним общим сигналом — без адресата запроса.  Пока
    // хоть один поиск в воздухе, любой apiError засчитывается всем: это ровно
    // то поведение, что было у браузера, когда он слушал тот же сигнал сам.
    // Отдельная правда в этом есть: radio-browser лежит целиком, а не одним
    // эндпоинтом, — придумывать адресную отчётность клиенту, который её не
    // даёт, смысла нет.
    connect(api_, &RadioBrowserApi::apiError, this, [this](const QString &why) {
        for (const std::shared_ptr<Call> &call : pending_) {
            call->failed = true;
            if (call->error.isEmpty())
                call->error = why;
        }
    });
}

const char *RadioBrowserSource::serviceName() const
{
    return kServiceRadioBrowser;
}

QString RadioBrowserSource::baseUrl() const
{
    return api_ ? api_->baseUrl() : QString();
}

QString RadioBrowserSource::probeUrl() const
{
    if (!api_)
        return {};
    return api_->baseUrl() + QStringLiteral("/json/stats");
}

void RadioBrowserSource::search(const QString &query, SourceAnswerHandler done)
{
    if (!api_) {
        SourceAnswer answer;
        answer.error = QStringLiteral("radio-browser client is not available");
        done(answer);
        return;
    }

    auto call = std::make_shared<Call>();
    pending_.append(call);

    RadioBrowserApi::SearchParams params;
    params.name = query;
    // params.limit остаётся kStreamApiNoLimit: в снимок идёт весь ответ, а
    // лишнее отсекает поле фильтра — локально, без второго запроса.
    params.order = QStringLiteral("clickcount");
    params.reverse = true;
    // params.hidebroken stays true: a station that will not open is not a
    // result, it is a dead entry in the snapshot.

    api_->searchStations(params, [this, call, done](QVector<RadioBrowserApi::RawStation> rows) {
        pending_.removeAll(call);
        // Отменённый запрос: браузер уже не ждёт, и второй колбэк ему вреден.
        if (!call->live)
            return;
        SourceAnswer answer;
        answer.ok = !call->failed;
        answer.error = call->error;
        answer.stations = translate(rows);
        done(answer);
    });
}

void RadioBrowserSource::cancelPending()
{
    for (const std::shared_ptr<Call> &call : pending_)
        call->live = false;
    pending_.clear();
    if (api_)
        api_->clearPending();
}

QVector<SourceStation>
RadioBrowserSource::translate(const QVector<RadioBrowserApi::RawStation> &rows)
{
    QVector<SourceStation> out;
    out.reserve(rows.size());
    for (const RadioBrowserApi::RawStation &rs : rows) {
        SourceStation s;
        s.id          = rs.stationuuid;
        s.name        = rs.name;
        s.url         = rs.url;
        s.urlResolved = rs.urlResolved;
        s.homepage    = rs.homepage;
        s.favicon     = rs.favicon;
        s.tags        = rs.tags;
        s.countrycode = rs.countrycode;
        s.language    = rs.language;
        s.codec       = rs.codec;
        s.bitrate     = rs.bitrate;
        s.hls         = rs.hls;
        s.lastcheckok = rs.lastcheckok;
        s.popularity  = rs.clickcount;
        out.append(s);
    }
    return out;
}
