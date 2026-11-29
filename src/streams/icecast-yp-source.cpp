/**
 * @file icecast-yp-source.cpp
 * @brief Разбор дампа Icecast YP и поиск по нему на месте.
 */

#include "icecast-yp-source.h"

#include "stream-constants.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>
#include <QXmlStreamReader>
#include <algorithm>

namespace {

constexpr auto kIdxId = "id";
constexpr auto kIdxName = "n";
constexpr auto kIdxUrl = "u";
constexpr auto kIdxTags = "g";
constexpr auto kIdxCodec = "c";
constexpr auto kIdxBitrate = "b";

/// «audio/mpeg» → «mp3».  Имена кодеков в yp.xml — MIME, а колонка кодека в
/// таблице ждёт то, что понимает MPD.  Неизвестное отдаётся как есть: выдумывать
/// за каталог, во что превратится «audio/xscpls», надежнее, чем показать пусто.
QString codecFromMimeType(const QString &mime)
{
    static const QHash<QString, QString> kMap = {
        {QStringLiteral("audio/mpeg"), QStringLiteral("mp3")},
        {QStringLiteral("audio/mp3"), QStringLiteral("mp3")},
        {QStringLiteral("audio/mp4"), QStringLiteral("aac")},
        {QStringLiteral("audio/aac"), QStringLiteral("aac")},
        {QStringLiteral("audio/aacp"), QStringLiteral("aacp")},
        {QStringLiteral("audio/ogg"), QStringLiteral("ogg")},
        {QStringLiteral("audio/opus"), QStringLiteral("opus")},
    };
    const QString hit = kMap.value(mime.toLower());
    if (!hit.isEmpty())
        return hit;
    const int slash = mime.indexOf(QLatin1Char('/'));
    return slash >= 0 ? mime.mid(slash + 1) : mime;
}

/// «NULL» — то, что пишет часть серверов вместо пустого жанра (412 записей в
/// живом дампе).  Показывать его в колонке тегов — врать пользователю.
QString genreOrNull(const QString &genre)
{
    const QString trimmed = genre.trimmed();
    if (trimmed.compare(QLatin1String("null"), Qt::CaseInsensitive) == 0)
        return {};
    return trimmed;
}

} // namespace

IcecastYpSource::IcecastYpSource(QObject *parent)
    : QObject(parent)
    , dump_(QStringLiteral("icecast-yp-index.json"), kIcecastYpTtlHours)
{
}

void IcecastYpSource::setBaseUrl(const QString &url)
{
    if (!url.isEmpty())
        base_ = url;
}

void IcecastYpSource::setCacheDir(const QString &dir)
{
    dump_.setDir(dir);
}

const char *IcecastYpSource::serviceName() const
{
    return kServiceIcecastYp;
}

void IcecastYpSource::search(const QString &query, SourceAnswerHandler done)
{
    haveIndex([this, query, done](bool ok, const QString &error) {
        SourceAnswer answer;
        answer.ok = ok;
        answer.error = error;
        answer.stations = filter(index_, query);
        done(answer);
    });
}

void IcecastYpSource::cancelPending()
{
    waiting_.clear();
    dump_.cancel();
}

// ── Индекс ───────────────────────────────────────────────────────────────────

void IcecastYpSource::haveIndex(std::function<void(bool ok, QString error)> ready)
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
            drainWaiting(true, {});
            return;
        }
        dump_.clear();
    }

    dump_.download(QUrl(base_ + QString::fromLatin1(kIcecastYpDumpPath)),
                   [this](bool ok, QByteArray body, const QString &error) {
                       if (!ok) {
                           const QVector<SourceStation> stale =
                               deserializeIndex(dump_.load());
                           if (!stale.isEmpty()) {
                               index_ = stale;
                               loaded_ = true;
                               drainWaiting(true,
                                            QStringLiteral(
                                                "served from a %1 h old dump (%2)")
                                                .arg(dump_.ageHours())
                                                .arg(error));
                               return;
                           }
                           drainWaiting(false, error);
                           return;
                       }
                       onDump(body, [this](bool built, const QString &why) {
                           if (built)
                               loaded_ = true;
                           drainWaiting(built, why);
                       });
                   });
}

void IcecastYpSource::onDump(QByteArray body, std::function<void(bool, QString)> ready)
{
    const QVector<SourceStation> parsed = parseDump(body);
    body.clear();     // 9.4 МБ больше не нужны; индекс в разы меньше
    if (parsed.isEmpty()) {
        // Разобрался пустой дамп — значит либо это не yp.xml (прокси, страница
        // входа), либо каталог правда пуст.  Кэш на этом оставлять нельзя:
        // следующий запуск принял бы его за свежий и молчал сутки.
        dump_.clear();
        ready(false, QStringLiteral("dump has no usable entries"));
        return;
    }
    dump_.save(serializeIndex(parsed));
    index_ = parsed;
    ready(true, {});
}

void IcecastYpSource::drainWaiting(bool ok, const QString &error)
{
    building_ = false;
    const QVector<std::function<void(bool, QString)>> waiting = waiting_;
    waiting_.clear();
    for (const auto &ready : waiting)
        if (ready)
            ready(ok, error);
}

// ── Разбор ───────────────────────────────────────────────────────────────────

QVector<SourceStation> IcecastYpSource::parseDump(const QByteArray &xml, int *skipped)
{
    QVector<SourceStation> out;
    QXmlStreamReader reader(xml);
    SourceStation entry;
    QString field;
    QString text;
    int dead = 0;

    while (!reader.atEnd()) {
        const QXmlStreamReader::TokenType token = reader.readNext();
        if (token == QXmlStreamReader::StartElement) {
            field = reader.name().toString();
            text.clear();
            if (field == QLatin1String("entry"))
                entry = SourceStation{};
            continue;
        }
        if (token == QXmlStreamReader::Characters) {
            text += reader.text();
            continue;
        }
        if (token != QXmlStreamReader::EndElement)
            continue;

        const QString closing = reader.name().toString();
        // Конец записи считаем по её собственному закрывающему тегу: к </entry>
        // поле уже переписано последним ребёнком, и по полю запись не поймать —
        // она молча не выходила наружу совсем.
        if (closing == QLatin1String("entry")) {
            // Строка без listen_url — зарегистрированный сервер, о потоке
            // которого ничего не известно: 60% дампа.  В снимок такое идёт
            // пустой строкой таблицы, поэтому отсюда оно не выходит вовсе.
            if (entry.url.isEmpty())
                ++dead;
            else
                out.append(entry);
            field.clear();
            text.clear();
            continue;
        }
        // Значение берём только у листа: у узла с детьми text — смесь детских
        // текстов, и в поле попал бы мусор.
        if (field != closing)
            continue;
        field.clear();

        if (closing == QLatin1String("server_name")) {
            entry.name = text.trimmed();
        } else if (closing == QLatin1String("listen_url")) {
            entry.url = text.trimmed();
            if (!entry.url.isEmpty()) {
                entry.urlResolved = entry.url;
                entry.id = QStringLiteral("yp-")
                    + QString::fromLatin1(
                          QCryptographicHash::hash(entry.url.toUtf8(),
                                                   QCryptographicHash::Md5)
                            .toHex());
            }
        } else if (closing == QLatin1String("server_type")) {
            entry.codec = codecFromMimeType(text.trimmed());
        } else if (closing == QLatin1String("bitrate")) {
            entry.bitrate = text.trimmed().toInt();
        } else if (closing == QLatin1String("genre")) {
            entry.tags = genreOrNull(text);
        }
    }

    if (skipped)
        *skipped = dead;
    return out;
}

// ── Кэш на диске ────────────────────────────────────────────────────────────

QByteArray IcecastYpSource::serializeIndex(const QVector<SourceStation> &index)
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
        arr.append(o);
    }
    return QJsonDocument(arr).toJson(QJsonDocument::Compact);
}

QVector<SourceStation> IcecastYpSource::deserializeIndex(const QByteArray &saved)
{
    QVector<SourceStation> out;
    QJsonParseError bad{};
    const QJsonDocument doc = QJsonDocument::fromJson(saved, &bad);
    if (bad.error != QJsonParseError::NoError || !doc.isArray())
        return out;
    const QJsonArray arr = doc.array();
    out.reserve(arr.size());
    for (const QJsonValue &value : arr) {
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
        out.append(s);
    }
    return out;
}

QVector<SourceStation>
IcecastYpSource::filter(const QVector<SourceStation> &index, const QString &query)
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
    // Списков слушателей в yp.xml нет — остаётся качество как единственный
    // признак, за который стоит держаться.
    std::sort(out.begin(), out.end(), [](const SourceStation &a, const SourceStation &b) {
        if (a.bitrate != b.bitrate)
            return a.bitrate > b.bitrate;
        return a.name.localeAwareCompare(b.name) < 0;
    });
    return out;
}
