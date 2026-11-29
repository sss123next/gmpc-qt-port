/**
 * @file somafm-source.cpp
 * @brief Список каналов SomaFM, дополненный адресами потока.
 */

#include "somafm-source.h"

#include "stream-constants.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QUrl>
#include <algorithm>

namespace {

/// Ключи собственного файла индекса.  Короткие и свои: формат SomaFM нам не
/// принадлежит, а разбирать чужое и писать своё в одних и тех же ключах —
/// способ однажды перестать читать то, что записал сам.
constexpr auto kIdxId = "id";
constexpr auto kIdxName = "n";
constexpr auto kIdxUrl = "u";
constexpr auto kIdxTags = "g";
constexpr auto kIdxCodec = "c";
constexpr auto kIdxBitrate = "b";
constexpr auto kIdxListeners = "l";
constexpr auto kIdxImage = "i";

/// «…/beatblender-128-mp3» → 128 и «mp3».  Адрес потока — единственное место,
/// где SomaFM говорит о качестве в числах; в channels.json оно словом
/// «highest».
const QRegularExpression kStreamTailRe(QStringLiteral("-([0-9]+)-(mp3|aac|ogg|opus)$"));

/// «file1=» в начале строки .pls.
constexpr int kPlsFileKeyLen = 6;

void applyQuality(SourceStation &s)
{
    const auto match = kStreamTailRe.match(s.url);
    if (!match.hasMatch())
        return;
    s.bitrate = match.captured(1).toInt();
    s.codec = match.captured(2);
}

/// Первый File1 из .pls.  Ключи в файле вразноброс («numberofentries» строчными,
/// «File1» с заглавной), поэтому сравнение без регистра; зеркала идут под
/// номерами, и берётся первое — выбирать между ними слушателю, не каталогу.
QString firstStreamUrl(const QByteArray &pls)
{
    for (const QByteArray &line : pls.split('\n')) {
        const QByteArray trimmed = line.trimmed();
        if (trimmed.left(kPlsFileKeyLen).compare("file1=", Qt::CaseInsensitive) != 0)
            continue;
        return QString::fromUtf8(trimmed.mid(kPlsFileKeyLen)).trimmed();
    }
    return {};
}

} // namespace

SomaFmSource::SomaFmSource(QObject *parent)
    : QObject(parent)
    , dump_(QStringLiteral("somafm-index.json"), kSomaFmIndexTtlHours)
{
}

void SomaFmSource::setBaseUrl(const QString &url)
{
    if (!url.isEmpty())
        base_ = url;
}

void SomaFmSource::setCacheDir(const QString &dir)
{
    dump_.setDir(dir);
}

const char *SomaFmSource::serviceName() const
{
    return kServiceSomaFm;
}

void SomaFmSource::search(const QString &query, SourceAnswerHandler done)
{
    haveIndex([this, query, done](bool ok, const QString &error) {
        SourceAnswer answer;
        answer.ok = ok;
        answer.error = error;
        answer.stations = filter(index_, query);
        done(answer);
    });
}

void SomaFmSource::cancelPending()
{
    waiting_.clear();
    dump_.cancel();
}

// ── Индекс ───────────────────────────────────────────────────────────────────

void SomaFmSource::haveIndex(std::function<void(bool ok, QString error)> ready)
{
    waiting_.append(std::move(ready));
    if (loaded_) {
        drainWaiting(true, {});
        return;
    }
    if (building_)
        return;
    building_ = true;

    if (dump_.fresh()) {
        const QVector<SourceStation> cached = deserializeIndex(dump_.load());
        if (!cached.isEmpty()) {
            index_ = cached;
            loaded_ = true;
            building_ = false;
            drainWaiting(true, {});
            return;
        }
        // Файл, из которого нечего взять, свежим считаться не должен: иначе
        // каталог молча сидел бы на пустом индексе все сутки TTL.
        dump_.clear();
    }

    dump_.download(QUrl(base_ + QString::fromLatin1(kSomaFmChannelsPath)),
                   [this](bool ok, QByteArray body, const QString &error) {
                       if (!ok) {
                           const QVector<SourceStation> stale =
                               deserializeIndex(dump_.load());
                           if (!stale.isEmpty()) {
                               index_ = stale;
                               loaded_ = true;
                               // ok: показать есть что.  Про старость — рядом,
                               // чтобы «ничего не нашлось» не читалось как
                               // «у SomaFM нет такой станции».
                               drainWaiting(true,
                                            QStringLiteral(
                                                "served from a %1 h old index (%2)")
                                                .arg(dump_.ageHours())
                                                .arg(error));
                               return;
                           }
                           drainWaiting(false, error);
                           return;
                       }
                       onChannels(body);
                   });
}

void SomaFmSource::onChannels(const QByteArray &body)
{
    QHash<QString, QString> playlists;
    QVector<SourceStation> channels = parseChannels(body, &playlists);
    if (channels.isEmpty()) {
        drainWaiting(false, QStringLiteral("could not read the channel list"));
        return;
    }
    if (playlists.isEmpty()) {
        // Каналы есть, а адресов спросить не у чего: отдавать список без url
        // — значит наполнить снимок станциями, которые не открываются.
        drainWaiting(false, QStringLiteral("channel list carries no playlist"));
        return;
    }
    QVector<QUrl> urls;
    urls.reserve(playlists.size());
    for (const QString &pls : playlists)
        urls.append(QUrl(pls));
    dump_.downloadMany(urls, [this, channels, playlists](QHash<QString, QByteArray> bodies) {
        QVector<SourceStation> found = channels;
        applyPlaylists(found, playlists, bodies);
        QVector<SourceStation> resolved;
        resolved.reserve(found.size());
        for (const SourceStation &s : found)
            if (!s.url.isEmpty())
                resolved.append(s);
        if (resolved.isEmpty()) {
            drainWaiting(false, QStringLiteral("no channel answered with a stream url"));
            return;
        }
        // Прошло бы и без записи — индекс уже в памяти; без неё следующий
        // запуск заплатит пятьюдесятью запросами.
        dump_.save(serializeIndex(resolved));
        index_ = resolved;
        loaded_ = true;
        drainWaiting(true, {});
    });
}

void SomaFmSource::drainWaiting(bool ok, const QString &error)
{
    building_ = false;
    const QVector<std::function<void(bool, QString)>> waiting = waiting_;
    waiting_.clear();
    for (const auto &ready : waiting)
        if (ready)
            ready(ok, error);
}

// ── Разбор ───────────────────────────────────────────────────────────────────

QVector<SourceStation> SomaFmSource::parseChannels(const QByteArray &json,
                                                   QHash<QString, QString> *playlists)
{
    QVector<SourceStation> out;
    QJsonParseError bad{};
    const QJsonDocument doc = QJsonDocument::fromJson(json, &bad);
    if (bad.error != QJsonParseError::NoError || !doc.isObject())
        return out;
    const QJsonArray channels = doc.object().value(QStringLiteral("channels")).toArray();
    out.reserve(channels.size());
    for (const QJsonValue &value : channels) {
        const QJsonObject o = value.toObject();
        const QString id = o.value(QStringLiteral("id")).toString();
        if (id.isEmpty())
            continue;
        SourceStation s;
        s.id = QStringLiteral("somafm-") + id;
        s.name = o.value(QStringLiteral("title")).toString();
        s.tags = o.value(QStringLiteral("genre")).toString();
        s.favicon = o.value(QStringLiteral("image")).toString();
        // Поле listeners встречается и числом, и строкой — SomaFM не стесняется.
        const QJsonValue listeners = o.value(QStringLiteral("listeners"));
        s.popularity = listeners.isString() ? listeners.toString().toInt()
                                            : listeners.toInt();
        if (playlists) {
            const QString pls = preferredPlaylist(o);
            if (!pls.isEmpty())
                playlists->insert(s.id, pls);
        }
        out.append(s);
    }
    return out;
}

QString SomaFmSource::preferredPlaylist(const QJsonObject &channel)
{
    // Первый плейлист в списке — mp3 наивысшего качества: у всех пятидесяти
    // каналов он идёт первым, и mp3 открывает любой выход MPD, в отличие от
    // aacp.
    for (const QJsonValue &value : channel.value(QStringLiteral("playlists")).toArray()) {
        const QString url = value.toObject().value(QStringLiteral("url")).toString();
        if (!url.isEmpty())
            return url;
    }
    return {};
}

void SomaFmSource::applyPlaylists(QVector<SourceStation> &channels,
                                  const QHash<QString, QString> &playlistUrls,
                                  const QHash<QString, QByteArray> &bodies)
{
    for (SourceStation &s : channels) {
        const QString pls = playlistUrls.value(s.id);
        if (pls.isEmpty())
            continue;
        const auto it = bodies.constFind(pls);
        if (it == bodies.constEnd())
            continue;
        s.url = firstStreamUrl(it.value());
        if (s.url.isEmpty())
            continue;
        s.urlResolved = s.url;
        applyQuality(s);
    }
}

// ── Кэш индекса на диске ────────────────────────────────────────────────────

QByteArray SomaFmSource::serializeIndex(const QVector<SourceStation> &index)
{
    QJsonArray arr;
    for (const SourceStation &s : index) {
        QJsonObject o;
        o[QString::fromLatin1(kIdxId)] = s.id;
        o[QString::fromLatin1(kIdxName)] = s.name;
        o[QString::fromLatin1(kIdxUrl)] = s.url;
        o[QString::fromLatin1(kIdxTags)] = s.tags;
        o[QString::fromLatin1(kIdxCodec)] = s.codec;
        o[QString::fromLatin1(kIdxBitrate)] = s.bitrate;
        o[QString::fromLatin1(kIdxListeners)] = s.popularity;
        o[QString::fromLatin1(kIdxImage)] = s.favicon;
        arr.append(o);
    }
    return QJsonDocument(arr).toJson(QJsonDocument::Compact);
}

QVector<SourceStation> SomaFmSource::deserializeIndex(const QByteArray &saved)
{
    QVector<SourceStation> out;
    QJsonParseError bad{};
    const QJsonDocument doc = QJsonDocument::fromJson(saved, &bad);
    if (bad.error != QJsonParseError::NoError || !doc.isArray())
        return out;
    for (const QJsonValue &value : doc.array()) {
        const QJsonObject o = value.toObject();
        SourceStation s;
        s.id = o.value(QString::fromLatin1(kIdxId)).toString();
        s.name = o.value(QString::fromLatin1(kIdxName)).toString();
        s.url = o.value(QString::fromLatin1(kIdxUrl)).toString();
        if (s.url.isEmpty())
            continue;
        s.urlResolved = s.url;
        s.tags = o.value(QString::fromLatin1(kIdxTags)).toString();
        s.codec = o.value(QString::fromLatin1(kIdxCodec)).toString();
        s.bitrate = o.value(QString::fromLatin1(kIdxBitrate)).toInt();
        s.popularity = o.value(QString::fromLatin1(kIdxListeners)).toInt();
        s.favicon = o.value(QString::fromLatin1(kIdxImage)).toString();
        out.append(s);
    }
    return out;
}

QVector<SourceStation> SomaFmSource::filter(const QVector<SourceStation> &index,
                                            const QString &query)
{
    QVector<SourceStation> out;
    const QString needle = query.trimmed();
    for (const SourceStation &s : index) {
        if (!needle.isEmpty()
            && !s.name.contains(needle, Qt::CaseInsensitive)
            && !s.tags.contains(needle, Qt::CaseInsensitive))
            continue;
        out.append(s);
    }
    std::sort(out.begin(), out.end(), [](const SourceStation &a, const SourceStation &b) {
        if (a.popularity != b.popularity)
            return a.popularity > b.popularity;
        return a.name.localeAwareCompare(b.name) < 0;
    });
    return out;
}
