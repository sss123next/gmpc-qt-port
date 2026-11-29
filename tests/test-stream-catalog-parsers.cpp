/**
 * @file test-stream-catalog-parsers.cpp
 * @brief Разборщики чужих форматов: SomaFM (channels.json + .pls) и Icecast YP (yp.xml).
 *
 * Сетевых тестов у каталогов уже достаточно (test-stream-online-search), но они
 * проверяют склейку ответа, а не разбор: фикстура и парсер, написанные с одного
 * листа, сходятся друг с другом и расходятся с живым каталогом — так и было
 * найдено, что yp.xml не разбирался вовсе (запись не выходила наружу, потому что
 * её конец искали по «последнему открытому» тегу).  Поэтому фикстуры здесь
 * повторяют набор и порядок тегов/полей, измеренные на настоящих ответах
 * api.somafm.com и dir.xiph.org, а не те, что удобнее было написать.
 *
 * Фикстура успокаивает только ровно до того момента, пока жив каталог: она
 * сходит с парсером руками одного автора.  Последние два кейса спрашивают
 * настоящий ответ, скачанный заранее, — по переменной окружения, как
 * GMPC_QT_TEST_MPD в интеграционных тестах:
 *
 *   curl -o /tmp/yp.xml https://dir.xiph.org/yp.xml
 *   curl -o /tmp/channels.json https://api.somafm.com/channels.json
 *   GMPC_QT_TEST_YP_XML=/tmp/yp.xml GMPC_QT_TEST_SOMAFM_JSON=/tmp/channels.json \
 *       ./tests/test-stream-catalog-parsers
 *
 * Без переменных кейсы молча пропускаются: тесты не должны зависеть от сети.
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "streams/icecast-yp-source.h"
#include "streams/somafm-source.h"
#include "streams/station-source.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QVector>

namespace {

/// Дамп yp.xml один в один по живому формату: корень `directory`, в записи
/// `server_name`, `server_type`, `bitrate`, `samplerate`, `channels`,
/// `listen_url`, `current_song`, `genre`.
QByteArray liveDump()
{
    return QByteArrayLiteral(
        "<?xml version=\"1.0\"?>\n"
        "<directory>\n"
        "<entry><server_name>1Mix Radio</server_name><server_type>audio/mpeg"
        "</server_type><bitrate>320</bitrate><samplerate>44100</samplerate>"
        "<channels>2</channels><listen_url>http://listen.1mix.co.uk:8080/mp3"
        "</listen_url><current_song>Artist - Track</current_song><genre>Trance"
        "</genre></entry>\n"
        // Две записи без адреса — те самые 60 %: сервер зарегистрирован, а что
        // с него течёт — неизвестно.  У второй жанр написан словом «NULL».
        "<entry><server_name>Silent One</server_name><server_type>audio/mpeg"
        "</server_type><bitrate>128</bitrate><samplerate>0</samplerate>"
        "<channels>0</channels><listen_url></listen_url><current_song></current_song>"
        "<genre>NULL</genre></entry>\n"
        "<entry><server_name>Silent Two</server_name><server_type>audio/aacp"
        "</server_type><bitrate>64</bitrate><samplerate>44100</samplerate>"
        "<channels>2</channels><listen_url>  </listen_url><current_song></current_song>"
        "<genre>Oldies</genre></entry>\n"
        // Поля вразноброс: у части серверов listen_url идёт раньше имени, и
        // разборщик, завязанный на порядок, потерял бы запись молча.
        "<entry><genre>NULL</genre><listen_url>http://stream.qmber.com/radio"
        "</listen_url><server_type>audio/aac</server_type><bitrate>64</bitrate>"
        "<server_name>Qmber</server_name></entry>\n"
        "</directory>\n");
}

/// channels.json по живому формату: адреса потока в нём нет.
QByteArray liveChannels()
{
    return QByteArrayLiteral(
        "{\"server_name\":\"SomaFM\",\"channels\":[\n"
        "{\"id\":\"defcon\",\"title\":\"DEF CON Radio\",\"genre\":\"Metal\","
        "\"description\":\"Music for hacking.\",\"image\":\"https://x/defcon.jpg\","
        "\"listeners\":1234,\"playlists\":[{\"title\":\"xmp m3u\",\"url\":\"\"},"
        "{\"url\":\"https://somafm.com/defcon.pls\"},"
        "{\"url\":\"https://somafm.com/defcon64.pls\"}]},\n"
        "{\"id\":\"beatblender\",\"title\":\"Beat Blender\",\"genre\":\"Deep House\","
        "\"listeners\":\"77\",\"image\":\"https://x/bb.jpg\",\"playlists\":["
        "{\"url\":\"https://somafm.com/beatblender.pls\"}]},\n"
        "{\"id\":\"ghost\",\"title\":\"Ghost\",\"genre\":\"Silent\"}\n"
        "]}\n");
}

/// Живой .pls: ключи вразноброс и четыре зеркала под номерами.
QByteArray livePls(const QByteArray &first, const QByteArray &second)
{
    return "[playlist]\r\nlabels\r\nNumberOfEntries=4\r\nFile1=" + first
        + "\r\nTitle1=SomaFM\r\nFile2=" + second + "\r\nLength2=-1\r\n";
}

} // namespace

TEST_CASE("SomaFM: канал из channels.json станцией ещё не является") {
    QHash<QString, QString> playlists;
    const QVector<SourceStation> channels = SomaFmSource::parseChannels(liveChannels(),
                                                                       &playlists);
    REQUIRE(channels.size() == 3);

    CHECK(channels[0].id == QStringLiteral("somafm-defcon"));
    CHECK(channels[0].name == QStringLiteral("DEF CON Radio"));
    CHECK(channels[0].tags == QStringLiteral("Metal"));
    CHECK(channels[0].favicon == QStringLiteral("https://x/defcon.jpg"));
    CHECK(channels[0].popularity == 1234);
    // Адреса потока в списке нет — он в .pls.  Станция с пустым url в снимок не
    // пойдёт, и это состояние («канал есть, играть нечем») здесь и проверяется.
    CHECK(channels[0].url.isEmpty());
    // «listeners» встречается и числом, и строкой — SomaFM не стесняется.
    CHECK(channels[1].popularity == 77);

    // Плейлист берётся первый непустой: у defcon у нулевого элемента url пустой.
    CHECK(playlists.value(QStringLiteral("somafm-defcon"))
          == QStringLiteral("https://somafm.com/defcon.pls"));
    // Канал без плейлистов спрашивать нечего: в карте его быть не должно, иначе
    // пачка .pls сходила бы по пустому адресу.
    CHECK_FALSE(playlists.contains(QStringLiteral("somafm-ghost")));

    // Разобрать чужой ответ пополам — не «нашли ноль», а поломка: пустой ответ
    // на битый json обязан быть пустым, а не «мусором наугад».
    CHECK(SomaFmSource::parseChannels("this is not json").isEmpty());
    CHECK(SomaFmSource::parseChannels("{}").isEmpty());
}

TEST_CASE("SomaFM: .pls добирает адрес, и первое зеркало из него") {
    QHash<QString, QString> playlists;
    QVector<SourceStation> channels = SomaFmSource::parseChannels(liveChannels(), &playlists);

    QHash<QString, QByteArray> bodies;
    bodies.insert(QStringLiteral("https://somafm.com/defcon.pls"),
                  livePls("https://ice6.somafm.com/defcon-128-mp3",
                          "https://ice2.somafm.com/defcon-128-mp3"));
    // Ключ вразноброс («file1» строчными) — то же самое должно читаться.
    bodies.insert(QStringLiteral("https://somafm.com/beatblender.pls"),
                  QByteArrayLiteral("NumberOfEntries=1\nfile1=https://ice1.somafm.com/"
                                    "beatblender-128-aac\n"));
    SomaFmSource::applyPlaylists(channels, playlists, bodies);

    CHECK(channels[0].url == QStringLiteral("https://ice6.somafm.com/defcon-128-mp3"));
    CHECK(channels[0].urlResolved == channels[0].url);
    // Качество SomaFM пишет только в адресе потока — отсюда и разбор хвоста.
    CHECK(channels[0].bitrate == 128);
    CHECK(channels[0].codec == QStringLiteral("mp3"));
    CHECK(channels[1].url == QStringLiteral("https://ice1.somafm.com/beatblender-128-aac"));
    CHECK(channels[1].codec == QStringLiteral("aac"));
    // Ни плейлиста, ни адреса: канал остаётся без url и до снимка не доживает.
    CHECK(channels[2].url.isEmpty());

    // Тело без File1 (страница ошибки, завернувшаяся в 200) — адрес брать
    // неоткуда, и выдумывать его нельзя.  Качество при этом тоже остаётся
    // нулевым: 128 в таблице, которого никто не обещал, было бы той же ложью.
    QVector<SourceStation> fresh = SomaFmSource::parseChannels(liveChannels(), nullptr);
    const QString pls = QStringLiteral("https://somafm.com/defcon.pls");
    QHash<QString, QString> onePlaylist;
    onePlaylist.insert(fresh[0].id, pls);
    QHash<QString, QByteArray> broken;
    broken.insert(pls, QByteArrayLiteral("<html>rate limit</html>"));
    SomaFmSource::applyPlaylists(fresh, onePlaylist, broken);
    CHECK(fresh[0].url.isEmpty());
    CHECK(fresh[0].bitrate == 0);
    CHECK(fresh[0].codec.isEmpty());
}

TEST_CASE("SomaFM: индекс, который записали, читается тем же составом") {
    QHash<QString, QString> playlists;
    QVector<SourceStation> channels = SomaFmSource::parseChannels(liveChannels(), &playlists);
    QHash<QString, QByteArray> bodies;
    bodies.insert(QStringLiteral("https://somafm.com/defcon.pls"),
                  livePls("https://ice6.somafm.com/defcon-128-mp3", {}));
    bodies.insert(QStringLiteral("https://somafm.com/beatblender.pls"),
                  livePls("https://ice1.somafm.com/beatblender-128-aac", {}));
    SomaFmSource::applyPlaylists(channels, playlists, bodies);

    const QVector<SourceStation> saved = SomaFmSource::deserializeIndex(
        SomaFmSource::serializeIndex(channels));
    // Обратного хода у канала без адреса нет: в приложении такой до записи не
    // доживает (onChannels отсеивает), но прочитать файл с пустым url — значит
    // наполнить снимок строкой, которая не открывается.
    REQUIRE(saved.size() == 2);
    CHECK(saved[0].id == channels[0].id);
    CHECK(saved[0].name == channels[0].name);
    CHECK(saved[0].url == channels[0].url);
    CHECK(saved[0].urlResolved == channels[0].url);
    CHECK(saved[0].tags == channels[0].tags);
    CHECK(saved[0].codec == channels[0].codec);
    CHECK(saved[0].bitrate == channels[0].bitrate);
    CHECK(saved[0].popularity == channels[0].popularity);
    CHECK(saved[0].favicon == channels[0].favicon);

    CHECK(SomaFmSource::deserializeIndex(QByteArrayLiteral("не json")).isEmpty());
    CHECK(SomaFmSource::deserializeIndex(QByteArrayLiteral("{}")).isEmpty());
}

TEST_CASE("Icecast YP: запись наружу выходит только с адресом") {
    int skipped = -1;
    const QVector<SourceStation> found = IcecastYpSource::parseDump(liveDump(), &skipped);

    // Здесь и умирал разбор: конец записи искали не по её закрывающему тегу, и
    // ни одна запись из дампа не выходила — каталог отдавал ноль на живых 33 394.
    REQUIRE(found.size() == 2);
    CHECK(skipped == 2);

    CHECK(found[0].name == QStringLiteral("1Mix Radio"));
    CHECK(found[0].url == QStringLiteral("http://listen.1mix.co.uk:8080/mp3"));
    CHECK(found[0].urlResolved == found[0].url);
    CHECK(found[0].codec == QStringLiteral("mp3"));   // «audio/mpeg» → то, что понимает MPD
    CHECK(found[0].bitrate == 320);
    CHECK(found[0].tags == QStringLiteral("Trance"));
    CHECK(found[0].id.startsWith(QStringLiteral("yp-")));
    // Идентификатор построен из адреса: поток, заявленный дважды (одна станция
    // в двух регистрах), в снимке склеится в одну строку, а не займёт две.
    const QByteArray twice = QByteArrayLiteral(
        "<directory>"
        "<entry><server_name>A</server_name><listen_url>http://x/one</listen_url></entry>"
        "<entry><server_name>B</server_name><listen_url>http://x/one</listen_url></entry>"
        "</directory>");
    const QVector<SourceStation> dupes = IcecastYpSource::parseDump(twice);
    REQUIRE(dupes.size() == 2);
    CHECK(dupes[0].id == dupes[1].id);
    CHECK_FALSE(dupes[0].id == dupes[0].url);   // id — не сам адрес: в таблице он короче

    // Поля вразноброс: имя пришло после адреса — запись всё равно полная.
    CHECK(found[1].name == QStringLiteral("Qmber"));
    CHECK(found[1].url == QStringLiteral("http://stream.qmber.com/radio"));
    CHECK(found[1].codec == QStringLiteral("aac"));
    // «NULL» вместо жанра — 412 записей в живом дампе; жанром это притворяться
    // не должно.
    CHECK(found[1].tags.isEmpty());
}

TEST_CASE("Icecast YP: страница вместо дампа — ноль записей и ноль выброшенных") {
    int skipped = 0;
    CHECK(IcecastYpSource::parseDump("<html><body>Proxy login</body></html>", &skipped)
              .isEmpty());
    CHECK(skipped == 0);

    // Пустой ответ — не «каталог пуст», а «дампа нет»: кэш на таком не остаётся
    // (это уже решение onDump), и парсер обязан честно вернуть пустой список.
    int empty = 0;
    CHECK(IcecastYpSource::parseDump(QByteArray(), &empty).isEmpty());
    CHECK(empty == 0);
    CHECK(IcecastYpSource::parseDump("<directory></directory>", &empty).isEmpty());
}

TEST_CASE("Icecast YP: индекс, который записали, читается тем же составом") {
    const QVector<SourceStation> index = IcecastYpSource::parseDump(liveDump());
    REQUIRE(index.size() == 2);

    const QVector<SourceStation> saved =
        IcecastYpSource::deserializeIndex(IcecastYpSource::serializeIndex(index));
    REQUIRE(saved.size() == 2);
    for (int i = 0; i < saved.size(); ++i) {
        CHECK(saved[i].id == index[i].id);
        CHECK(saved[i].name == index[i].name);
        CHECK(saved[i].url == index[i].url);
        CHECK(saved[i].urlResolved == index[i].url);
        CHECK(saved[i].tags == index[i].tags);
        CHECK(saved[i].codec == index[i].codec);
        CHECK(saved[i].bitrate == index[i].bitrate);
    }

    CHECK(IcecastYpSource::deserializeIndex("не json").isEmpty());
    // Запись без адреса из кэша тоже выбрасывается: на диске её быть не должно,
    // но прочитать файл, испорченный чужой рукой, — не значит наполнить снимок
    // пустыми строками.
    CHECK(IcecastYpSource::deserializeIndex(
              "[{\"id\":\"yp-x\",\"n\":\"NoUrl\",\"u\":\"\"}]")
              .isEmpty());
}

TEST_CASE("Живой yp.xml: у каждой записи дампа есть судьба") {
    const QByteArray path = qgetenv("GMPC_QT_TEST_YP_XML");
    if (path.isEmpty()) {
        MESSAGE("GMPC_QT_TEST_YP_XML не задан — проверка живым дампом пропущена");
        return;
    }
    QFile file(QString::fromUtf8(path));
    REQUIRE(file.open(QIODevice::ReadOnly));
    const QByteArray dump = file.readAll();
    // Дамп, а не страница ошибки прокси и не усечённая загрузка.
    REQUIRE(dump.size() > 1000000);

    int entries = 0;
    for (int at = dump.indexOf("<entry>"); at != -1; at = dump.indexOf("<entry>", at + 7))
        ++entries;
    REQUIRE(entries > 1000);

    QElapsedTimer clock;
    clock.start();
    int skipped = 0;
    const QVector<SourceStation> found = IcecastYpSource::parseDump(dump, &skipped);
    const qint64 elapsed = clock.elapsed();

    // Ровно та инвариант, которую нарушал баг: наружу обязана выйти каждая
    // запись — либо станцией, либо в счётчик выброшенных.  До фикса тут было
    // 0 + 0 на тридцати трёх тысячах записей, и «ok» вместо отказа.
    CHECK(found.size() + skipped == entries);
    CHECK(skipped > 0);                                   // те самые ~60 %
    CHECK(found.size() > entries / 3);

    int broken = 0;
    for (const SourceStation &s : found)
        if (s.url.isEmpty() || s.id.isEmpty())
            ++broken;
    CHECK(broken == 0);
    MESSAGE("записей " << entries << ", станций " << found.size() << ", без адреса "
                       << skipped << ", разбор " << elapsed << " мс");

    // Обратный ход на живом объёме: ~13k станций через json туда и обратно.
    // На фикстуре из двух записей проверить нельзя, что сериализация не
    // спотыкается о масштабе (и о чужие кавычки в названиях).
    const QVector<SourceStation> saved =
        IcecastYpSource::deserializeIndex(IcecastYpSource::serializeIndex(found));
    REQUIRE(saved.size() == found.size());
    int drift = 0;
    for (int i = 0; i < saved.size(); ++i)
        if (saved[i].id != found[i].id || saved[i].url != found[i].url
            || saved[i].name != found[i].name || saved[i].bitrate != found[i].bitrate)
            ++drift;
    CHECK(drift == 0);
}

TEST_CASE("Живые channels.json: каждый канал, у которого есть плейлист") {
    const QByteArray path = qgetenv("GMPC_QT_TEST_SOMAFM_JSON");
    if (path.isEmpty()) {
        MESSAGE("GMPC_QT_TEST_SOMAFM_JSON не задан — проверка живым ответом пропущена");
        return;
    }
    QFile file(QString::fromUtf8(path));
    REQUIRE(file.open(QIODevice::ReadOnly));

    QHash<QString, QString> playlists;
    const QVector<SourceStation> channels = SomaFmSource::parseChannels(file.readAll(),
                                                                       &playlists);
    // 51 канал на 2026-11-29; нижняя граница — чтобы каталог, отдавший вместо
    // списка заглушку, не назывался успехом.
    REQUIRE(channels.size() >= 40);
    // Адреса потока в этом ответе нет ни у одного канала — он в .pls, и это
    // утверждение о форме живого ответа, а не о convenience нашего парсера.
    int withUrl = 0;
    for (const SourceStation &s : channels)
        if (!s.url.isEmpty())
            ++withUrl;
    CHECK(withUrl == 0);
    // Плейлист есть у каждого канала живого списка; тот, у кого его нет, в
    // карте оказаться не должен (иначе .pls спросим по пустому адресу).
    CHECK(playlists.size() == channels.size());
    int missing = 0;
    for (const SourceStation &s : channels)
        if (!playlists.contains(s.id) || s.name.isEmpty() || s.id.isEmpty())
            ++missing;
    CHECK(missing == 0);
    MESSAGE("каналов " << channels.size() << ", плейлистов " << playlists.size());
}
