#include "core/stream-meta.h"

#include "core/playlist-model.h"

#include <QPair>
#include <QRegularExpression>
#include <QRegularExpressionMatch>
#include <QRegularExpressionMatchIterator>
#include <QVector>

#include <iterator>

namespace {

/// Пары «токен в тексте → отображаемое имя».  Порядок значим: производные
/// (`he-aac`, `aac+`, `m4a`/`mp4`) обязаны стоять раньше базового `aac`.
constexpr struct { const char *token; const char *label; } kCodecs[] = {
    { "he-aac", "HE-AAC" },
    { "aacp",   "AAC+"   },
    { "aac\\+", "AAC+"   },
    { "mp3",    "MP3"    },
    { "ogg",    "OGG"    },
    { "opus",   "OPUS"   },
    { "flac",   "FLAC"   },
    { "wma",    "WMA"    },
    { "wav",    "WAV"    },
    { "aiff",   "AIFF"   },
    { "m4a",    "AAC"    },
    { "mp4",    "AAC"    },
    { "aac",    "AAC"    },
};

/// Токен ищется целым словом: границы — не буква и не цифра, поэтому
/// `/aac-128`, `radio.mp3` и `type=audio/aac` читаются, а `aacplus2` — нет
/// (там формат мог бы быть выдуман).
QVector<QPair<QRegularExpression, QString>> compiledCodecs()
{
    QVector<QPair<QRegularExpression, QString>> out;
    out.reserve(int(std::size(kCodecs)));
    for (const auto &c : kCodecs)
        out.append({ QRegularExpression(
                         QStringLiteral("(?<![a-z0-9])%1(?![a-z0-9])")
                             .arg(QLatin1String(c.token))),
                     QLatin1String(c.label) });
    return out;
}

/// Первый опознанный кодек в произвольном тексте (ожидаем нижний регистр).
QString codecTokenIn(const QString &text)
{
    static const QVector<QPair<QRegularExpression, QString>> kRe = compiledCodecs();
    if (text.isEmpty())
        return {};
    for (const auto &[re, label] : kRe)
        if (re.match(text).hasMatch())
            return label;
    return {};
}

} // namespace

namespace StreamMeta {

bool isStreamUri(const QString &uri)
{
    return uri.startsWith(QLatin1String("http://"))
        || uri.startsWith(QLatin1String("https://"))
        || uri.startsWith(QLatin1String("rtmp://"))
        || uri.startsWith(QLatin1String("rtmps://"))
        || uri.startsWith(QLatin1String("rtsp://"))
        || uri.startsWith(QLatin1String("rtp://"))
        || uri.startsWith(QLatin1String("icy://"))
        || uri.startsWith(QLatin1String("mms://"));
}

bool splitStreamTitle(SongEntry &song)
{
    if (!song.artist.isEmpty())
        return false;

    static const QRegularExpression kSeparator{QStringLiteral("\\s+[-–—]\\s+")};
    const QRegularExpressionMatch m = kSeparator.match(song.title);
    if (!m.hasMatch() || m.capturedStart() == 0)
        return false;

    const QString artist = song.title.left(m.capturedStart()).trimmed();
    const QString title  = song.title.mid(m.capturedEnd()).trimmed();
    if (artist.isEmpty() || title.isEmpty())
        return false;

    song.artist = artist;
    song.title  = title;
    return true;
}

QString codecFromUri(const QString &uri)
{
    QString text = uri.toLower();
    // Схема ничего не говорит о кодеке, а `mms://` сама похожа на `m4a`.
    const int schemeEnd = text.indexOf(QLatin1String("://"));
    if (schemeEnd > 0)
        text.remove(0, schemeEnd + 3);
    return codecTokenIn(text);
}

QString codecFromStationName(const QString &name)
{
    if (name.isEmpty())
        return {};

    // Станции почти всегда пишут формат в скобках; вне скобок слово может быть
    // частью названия, поэтому скобки смотрим первыми.
    static const QRegularExpression kBracketed{QStringLiteral("[\\[(]([^\\])]+)[\\])]")};
    const QString lower = name.toLower();
    for (auto it = kBracketed.globalMatch(lower); it.hasNext();) {
        if (QString codec = codecTokenIn(it.next().captured(1)); !codec.isEmpty())
            return codec;
    }
    return codecTokenIn(lower);
}

} // namespace StreamMeta
