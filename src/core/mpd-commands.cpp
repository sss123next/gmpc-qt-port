/**
 * @file mpd-commands.cpp
 * @brief Implementation of MPD player-command wrappers.
 *
 * Each function uses the CHECK prelude (returns silently if not connected)
 * and the MPD macro (expands to conn_->raw() → mpd_connection*).  RUN wraps the
 * call with Connection::consumeError(): libmpdclient leaves the connection in
 * error state after any rejected command, so without it one failed command
 * wedges every later one.
 */

#include "mpd-commands.h"
#include "core/mpd-endpoint.h"
#include "core/mpd-server-reads.h"
#include "tools/log.h"

#include <QtConcurrent>
#include <algorithm>
#include <climits>

MpdCommands::MpdCommands(Connection *conn, QObject *parent)
    : QObject(parent), conn_(conn)
{}

// -------------------------------------------------------------------
//  Internal helpers
// -------------------------------------------------------------------

/// Guard: return silently if the underlying MPD connection is gone.
#define CHECK do { if (!conn_->isConnected()) return; } while(0)

/// Shorthand: expand to the raw mpd_connection* pointer.
#define MPD conn_->raw()

/// Выполняет mpd_run_… и сразу разбирается с error-state (см. consumeError()).
#define RUN(what, ...) \
    do { __VA_ARGS__; conn_->consumeError(what); } while(0)

/** @brief Run a fire-and-forget MPD command on QThreadPool.
 *
 *  Opens a temporary connection (using the stored endpoint), invokes @p cmd
 *  on it, and closes it.  The GUI thread is never blocked by network I/O.
 *  Errors are silently ignored — fire-and-forget commands are best-effort;
 *  the next status poll will reveal any discrepancy. */
static void runAsync(const MpdEndpoint &ep,
                     std::function<void(mpd_connection *)> cmd)
{
    if (!ep.isValid())
        return;
    (void)QtConcurrent::run([ep, cmd = std::move(cmd)]() {
        mpd_connection *c = openMpdConnection(ep);
        if (!c)
            return;
        cmd(c);
        mpd_connection_free(c);
    });
}

// -------------------------------------------------------------------
//  Transport (fire-and-forget, runs on QThreadPool)
// -------------------------------------------------------------------

void MpdCommands::play()
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [](mpd_connection *c) { mpd_run_play(c); });
}

void MpdCommands::pause()
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [](mpd_connection *c) { mpd_run_pause(c, true); });
}

void MpdCommands::togglePause()
{
    if (!conn_->isConnected()) return;
    // Fetch status synchronously — it's needed for the toggle decision, and
    // status is already cached on the Connection's poll timer so this is
    // a local read, not a network round-trip.
    const int state = conn_->fetchStatus().state;
    runAsync(conn_->endpoint(), [state](mpd_connection *c) {
        mpd_run_pause(c, state != MPD_STATE_PAUSE);
    });
}

void MpdCommands::stop()
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [](mpd_connection *c) { mpd_run_stop(c); });
}

void MpdCommands::next()
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [](mpd_connection *c) { mpd_run_next(c); });
}

void MpdCommands::previous()
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [](mpd_connection *c) { mpd_run_previous(c); });
}

// -------------------------------------------------------------------
//  Seeking (fire-and-forget)
// -------------------------------------------------------------------

void MpdCommands::seek(int s)
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [s](mpd_connection *c) {
        mpd_run_seek_current(c, s, false);
    });
}

void MpdCommands::seekRelative(int d)
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [d](mpd_connection *c) {
        mpd_run_seek_current(c, d, true);
    });
}

// -------------------------------------------------------------------
//  Volume (fire-and-forget)
// -------------------------------------------------------------------

void MpdCommands::setVolume(int v)
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [v](mpd_connection *c) {
        mpd_run_set_volume(c, v);
    });
}

void MpdCommands::volumeUp(int step)
{
    if (!conn_->isConnected()) return;
    // Use the cached status from Connection's poll timer — no network I/O.
    const int vol = conn_->fetchStatus().volume;
    runAsync(conn_->endpoint(), [vol, step](mpd_connection *c) {
        mpd_run_set_volume(c, qBound(0, vol + step, 100));
    });
}

void MpdCommands::volumeDown(int step)
{
    if (!conn_->isConnected()) return;
    const int vol = conn_->fetchStatus().volume;
    runAsync(conn_->endpoint(), [vol, step](mpd_connection *c) {
        mpd_run_set_volume(c, qBound(0, vol - step, 100));
    });
}

// -------------------------------------------------------------------
//  Queue manipulation
// -------------------------------------------------------------------

void MpdCommands::addUri(const QString &uri) {
    CHECK;
    const QByteArray u = uri.toUtf8();
    RUN("add", mpd_run_add(MPD, u.constData()));
}

int MpdCommands::queueSongIdForUri(const QString &uri) const {
    if (!conn_->isConnected())
        return -1;

    const QByteArray u = uri.toUtf8();
    Connection::ResponseScope scope(*conn_, "playlistfind");

    // Ограничение по URI: в enum mpd_tag_type тега FILENAME нет, для него в
    // libmpdclient отдельный вызов — он ставит фильтр `filename "…"`. Совпадение точное
    // и регистрозависимое (замерено на MPD 0.25: очередь из «a1.flac» не отвечает ни на
    // «a1», ни на «1.flac», ни на «A1.FLAC»), поэтому подстрока не годится — «Karcev-Itak»
    // не матчит «Karcev-Itak_remix».
    if (!mpd_search_queue_songs(MPD, true))
        return -1;

    bool ok = mpd_search_add_uri_constraint(MPD, MPD_OPERATOR_DEFAULT, u.constData());
    ok = ok && mpd_search_commit(MPD);
    if (!ok) {
        mpd_search_cancel(MPD);
        return -1;
    }

    int id = -1;
    while (struct mpd_song *song = mpd_recv_song(MPD)) {
        const unsigned songId = mpd_song_get_id(song);
        mpd_song_free(song);
        // Один и тот же файл может стоять в очереди несколько раз — играем первый.
        if (id < 0 && songId > 0)
            id = static_cast<int>(songId);
    }
    return id;   // ResponseScope завершит ответ и снимет error-state
}

std::optional<SongEntry> MpdCommands::songForUri(const QString &uri) const {
    if (!conn_->isConnected() || uri.isEmpty())
        return std::nullopt;

    const QByteArray u = uri.toUtf8();
    Connection::ResponseScope scope(*conn_, "search");

    // По базе, а не по очереди: строку выбирают и в дереве БД/файлов, где трэк может
    // вовсе не стоять в очередь. Ограничение точное (как filename-фильтр, замер 10).
    if (!mpd_search_db_songs(MPD, true))
        return std::nullopt;

    bool ok = mpd_search_add_uri_constraint(MPD, MPD_OPERATOR_DEFAULT, u.constData());
    ok = ok && mpd_search_commit(MPD);
    if (!ok) {
        mpd_search_cancel(MPD);
        return std::nullopt;
    }

    std::optional<SongEntry> found;
    // Ответ вычитывается до конца: брошенный список оставил бы соединение в error-state.
    while (struct mpd_song *song = mpd_recv_song(MPD)) {
        if (!found)
            found = songEntryFromMpd(song);
        mpd_song_free(song);
    }
    return found;   // ResponseScope завершит ответ и снимет error-state
}

std::optional<SongEntry> MpdCommands::currentSong() const {
    if (!conn_->isConnected())
        return std::nullopt;

    // `mpd_run_current_song()` — короткая форма send+recv, поэтому ответ надо
    // завершить целиком: брошенный список оставил бы соединение в error-state.
    Connection::ResponseScope scope(*conn_, "currentsong");

    struct mpd_song *song = mpd_run_current_song(MPD);
    if (!song)
        return std::nullopt;   // ошибка либо ничего не играет

    const SongEntry e = songEntryFromMpd(song);
    mpd_song_free(song);
    return e;
}

void MpdCommands::activateUri(const QString &uri) {
    CHECK;
    if (uri.isEmpty())
        return;

    const int existing = queueSongIdForUri(uri);
    if (existing >= 0) {
        RUN("playid", mpd_run_play_id(MPD, static_cast<unsigned>(existing)));
        return;
    }

    // addid отдаёт идентификатор новой строки (0 — ошибка): играть надо именно её,
    // а не последнюю позицию, которая могла сдвинуться чужим клиентом.
    const QByteArray u = uri.toUtf8();
    const unsigned added = mpd_run_add_id(MPD, u.constData());
    conn_->consumeError("addid");
    if (added > 0)
        RUN("playid", mpd_run_play_id(MPD, added));
}

void MpdCommands::playPos(int pos) {
    CHECK;
    RUN("playid", mpd_run_play_pos(MPD, static_cast<unsigned>(pos)));
}

void MpdCommands::clearQueue() {
    CHECK;
    RUN("clear", mpd_run_clear(MPD));
}

void MpdCommands::removeSongIds(const QList<int> &ids) {
    CHECK;
    // deleteid принимает ровно один идентификатор (в libmpdclient 2.24 нет формы
    // со списком id), поэтому пачка идёт по одному: на unix-сокете это доли
    // миллисекунды на трек, а id устойчив к сдвигам очереди.
    for (int id : ids) {
        if (id < 0)
            continue;
        RUN("deleteid", mpd_run_delete_id(MPD, static_cast<unsigned>(id)));
    }
}

void MpdCommands::moveQueueBlock(int fromPos, int count, int toPos) {
    CHECK;
    if (fromPos < 0 || count <= 0 || toPos < 0)
        return;
    RUN("move_range", mpd_run_move_range(MPD, static_cast<unsigned>(fromPos),
                                         static_cast<unsigned>(fromPos + count - 1),
                                         static_cast<unsigned>(toPos)));
}

void MpdCommands::saveQueueAs(const QString &name) {
    CHECK;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty())
        return;
    RUN("save", mpd_run_save(MPD, n.constData()));
}

// -------------------------------------------------------------------
//  Stored playlists / search-based queue additions
// -------------------------------------------------------------------

void MpdCommands::findAddSongs(const QVector<MpdTagConstraint> &constraints) {
    CHECK;
    if (constraints.isEmpty())
        return;   // findadd без фильтра — это «вся база», а не «ничего»

    Connection::ResponseScope scope(*conn_, "findadd");

    // exact=true: точное совпадение по тегу. Иначе «Abba» притянула бы и трибьюты,
    // а добавление альбома собрало бы чужие трэки. Фильтр собирает libmpdclient —
    // экранирование кавычек на протоколе двойное, руками его писать нельзя.
    if (!mpd_search_add_db_songs(MPD, true))
        return;

    bool ok = true;
    for (const MpdTagConstraint &c : constraints) {
        const QByteArray v = c.value.toUtf8();
        ok = ok && mpd_search_add_tag_constraint(MPD, MPD_OPERATOR_DEFAULT,
                                                 c.tag, v.constData());
    }
    ok = ok && mpd_search_commit(MPD);

    if (!ok)
        mpd_search_cancel(MPD);
}

void MpdCommands::loadStoredPlaylist(const QString &name) {
    CHECK;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty())
        return;
    RUN("load", mpd_run_load(MPD, n.constData()));
}

void MpdCommands::addUrl(const QString &url) {
    CHECK;
    const QByteArray u = url.toUtf8();
    if (u.isEmpty())
        return;

    // Та же команда `load`, что и у списка: адрес разворачивает сервер своим
    // обработчиком схемы (`urlhandlers` из stats), а клиент ничего не качает —
    // ровно путь оригинала для MPD ≥ 0.16.
    RUN("load", mpd_run_load(MPD, u.constData()));
}

int MpdCommands::addStreamUrl(const QString &url) {
    if (!conn_->isConnected())
        return -1;

    const QByteArray u = url.toUtf8();
    if (u.isEmpty())
        return -1;

    const unsigned id = mpd_run_add_id(MPD, u.constData());
    conn_->consumeError("addid");
    return id > 0 ? static_cast<int>(id) : -1;
}

AddUrlResult MpdCommands::addUrlSmart(const QString &url) {
    AddUrlResult r;

    if (!conn_->isConnected()) {
        r.errorDetail = tr("Not connected to MPD");
        return r;
    }

    // 1. Определяем плейлист по расширению
    static const QStringList playlistExts = {
        QStringLiteral(".m3u"), QStringLiteral(".pls"),
        QStringLiteral(".xspf"), QStringLiteral(".asx"),
        QStringLiteral(".rss")
    };
    for (const QString &ext : playlistExts) {
        if (url.endsWith(ext, Qt::CaseInsensitive)) {
            addUrl(url);   // существующий load-путь
            r.ok = true;
            return r;
        }
    }

    // 2. Одиночный стрим → addid
    const int id = addStreamUrl(url);
    if (id >= 0) {
        r.ok = true;
        r.songId = id;
        return r;
    }

    // 3. Ошибка — достаём детали
    r.ok = false;
    if (conn_->isConnected()) {
        const mpd_error err = mpd_connection_get_error(MPD);
        if (err == MPD_ERROR_SERVER) {
            r.errorDetail = QString::fromUtf8(mpd_connection_get_error_message(MPD));
        } else {
            r.errorDetail = tr("Connection error");
        }
    } else {
        r.errorDetail = tr("Not connected");
    }
    return r;
}

void MpdCommands::deletePlaylistPosition(const QString &name, int position) {
    CHECK;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty() || position < 0)
        return;
    RUN("playlistdelete", mpd_run_playlist_delete(MPD, n.constData(),
                                                  static_cast<unsigned>(position)));
}

void MpdCommands::appendToStoredPlaylist(const QString &name, const QString &uri) {
    CHECK;
    const QByteArray n = name.toUtf8();
    const QByteArray u = uri.toUtf8();
    if (n.isEmpty() || u.isEmpty())
        return;

    // Каталог сервер разворачивает сам (`playlistadd "список" "sub"` → строка sub/c1.flac,
    // замер 17), поэтому отдельной ветки для папок не нужно. Дубликаты он пропускает —
    // список из двух одинаковых строк это норма, а не ошибка (замер 16).
    RUN("playlistadd", mpd_run_playlist_add(MPD, n.constData(), u.constData()));
}

void MpdCommands::createEmptyStoredPlaylist(const QString &name) {
    CHECK;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty())
        return;

    // `playlistclear` по имени без файла отвечает ACK 50 No such playlist и списка не
    // создаёт, а команды «создать пустой» у MPD нет вовсе. Поэтому save текущей очереди
    // под этим именем (файл появляется или перезаписывается) плюс clear — очередь
    // пользователя при этом остаётся на месте.
    RUN("save", mpd_run_save(MPD, n.constData()));
    RUN("playlistclear", mpd_run_playlist_clear(MPD, n.constData()));
}

void MpdCommands::movePlaylistBlock(const QString &name, int fromPos, int count, int toPos) {
    CHECK;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty() || fromPos < 0 || count <= 0 || toPos < 0)
        return;

    // TO — координата в списке без вынутого блока: MPD сначала убирает блок, потом
    // вставляет его по указанному индексу (замер 16). Граница `to ≤ len−count` —
    // это «в конец»; большее значение сервер отвергает ACK 2 Bad range.
    if (count == 1) {
        RUN("playlistmove", mpd_run_playlist_move(MPD, n.constData(),
                                                  static_cast<unsigned>(fromPos),
                                                  static_cast<unsigned>(toPos)));
        return;
    }
    RUN("playlistmovelrange",
        mpd_run_playlist_move_range(MPD, n.constData(), static_cast<unsigned>(fromPos),
                                    static_cast<unsigned>(fromPos + count),   // end — исключающий
                                    static_cast<unsigned>(toPos)));
}

void MpdCommands::removePlaylistPositions(const QString &name, int firstRow, int lastRow) {
    CHECK;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty() || firstRow < 0 || lastRow < firstRow)
        return;

    // Диапазонная форма принимает полуинтервал [start; end), поэтому к последней строке
    // прибавляется единица. Сырое «playlistdelete name start end» сервер не понимает
    // («wrong number of arguments», замер 17) — работает именно библиотечная обёртка.
    RUN("playlistdelrange",
        mpd_run_playlist_delete_range(MPD, n.constData(),
                                      static_cast<unsigned>(firstRow),
                                      static_cast<unsigned>(lastRow + 1)));
}

// -------------------------------------------------------------------
//  Playback modes
// -------------------------------------------------------------------

void MpdCommands::setRepeat(bool o) { CHECK; RUN("repeat", mpd_run_repeat(MPD, o)); }
void MpdCommands::setRandom(bool o) { CHECK; RUN("random", mpd_run_random(MPD, o)); }
void MpdCommands::setSingle(bool o) { CHECK; RUN("single", mpd_run_single(MPD, o)); }
void MpdCommands::setConsume(bool o){ CHECK; RUN("consume", mpd_run_consume(MPD, o)); }

void MpdCommands::toggleRepeat()    { CHECK; auto st = conn_->fetchStatus(); RUN("repeat", mpd_run_repeat(MPD, !st.repeat)); }
void MpdCommands::toggleRandom()    { CHECK; auto st = conn_->fetchStatus(); RUN("random", mpd_run_random(MPD, !st.random)); }
void MpdCommands::toggleSingle()    { CHECK; auto st = conn_->fetchStatus(); RUN("single", mpd_run_single(MPD, !st.single)); }
void MpdCommands::toggleConsume()   { CHECK; auto st = conn_->fetchStatus(); RUN("consume", mpd_run_consume(MPD, !st.consume)); }

// -------------------------------------------------------------------
//  Статистика сервера (окно «Server Information»)
// -------------------------------------------------------------------

QString formatSpan(quint64 seconds)
{
    if (seconds == 0)
        return QStringLiteral("0 s");

    const quint64 d = seconds / 86400;
    const quint64 h = (seconds % 86400) / 3600;
    const quint64 m = (seconds % 3600) / 60;
    const quint64 s = seconds % 60;

    QStringList parts;
    if (d > 0)
        parts << QStringLiteral("%1 d").arg(d);
    if (h > 0)
        parts << QStringLiteral("%1 h").arg(h);
    if (m > 0)
        parts << QStringLiteral("%1 m").arg(m);
    // Секунды показываем, только когда они не ноль: «1 h» точнее и короче, чем
    // «1 h 0 s». Полностью нулевое время уже отсечено выше.
    if (s > 0)
        parts << QStringLiteral("%1 s").arg(s);
    return parts.join(QLatin1Char(' '));
}

QStringList MpdCommands::urlSchemes() const
{
    if (!conn_->isConnected())
        return {};

    // Разбор общий с фоновым чтением окна статистики; дочитать ответ и снять
    // error-state обязан scope — читатель оставляют ошибку на соединении.
    Connection::ResponseScope scope(*conn_, "urlhandlers");
    return mpdread::urlHandlers(MPD, nullptr);
}

std::optional<QString> MpdCommands::musicDirectory() const
{
    if (!conn_->isConnected())
        return std::nullopt;

    Connection::ResponseScope scope(*conn_, "config");
    if (!mpd_send_command(MPD, "config", NULL))
        return std::nullopt;

    struct mpd_pair *pair;
    while ((pair = mpd_recv_pair(MPD)) != NULL) {
        const bool matched = pair->name
            && QLatin1String(pair->name) == QLatin1String("music_directory");
        const QString value = QString::fromUtf8(pair->value);
        mpd_return_pair(MPD, pair);
        if (matched)
            return value;
    }
    return std::nullopt;
}

QVector<enum mpd_tag_type> MpdCommands::supportedTags() const
{
    QVector<enum mpd_tag_type> out;
    if (!conn_->isConnected())
        return out;

    Connection::ResponseScope scope(*conn_, "tagtypes");
    out = mpdread::tagTypes(MPD, nullptr);
    return out;   // ResponseScope завершит ответ и снимет error-state
}

namespace {

/// Первое целое в строке («3/12» → 3); нечисловое — большое число, чтобы уйти в конец.
int leadingNumber(const QString &text)
{
    int value = 0;
    bool any = false;
    for (const QChar c : text) {
        if (!c.isDigit())
            break;
        any = true;
        value = value * 10 + c.digitValue();
    }
    return any ? value : INT_MAX;
}

} // namespace

QVector<TagGroupStat> MpdCommands::groupedCount(
    enum mpd_tag_type groupTag, const QVector<MpdTagConstraint> &constraints) const
{
    QVector<TagGroupStat> out;
    if (!conn_->isConnected())
        return out;

    // Ответ читается целиком и сразу: дереву браузера нужны все строки узла до
    // отрисовки. Окно статистики за тем же агрегатом ходит своим соединением — там
    // он порциями, чтобы не держать GUI в ожидании всей базы.
    Connection::ResponseScope scope(*conn_, "count");
    mpdread::groupedCount(MPD, groupTag, constraints, out, nullptr, nullptr);
    return out;   // ResponseScope завершит ответ и снимет error-state
}

QVector<DbSong> MpdCommands::songsForConstraints(
    const QVector<MpdTagConstraint> &constraints, int limit) const
{
    QVector<DbSong> out;
    if (!conn_->isConnected())
        return out;

    Connection::ResponseScope scope(*conn_, "find");
    // Точное совпадение: подстрока притянула бы в альбом чужие трэки.
    if (!mpd_search_db_songs(MPD, true))
        return out;

    for (const MpdTagConstraint &c : constraints) {
        const QByteArray value = c.value.toUtf8();
        if (!mpd_search_add_tag_constraint(MPD, MPD_OPERATOR_DEFAULT,
                                           c.tag, value.constData())) {
            mpd_search_cancel(MPD);
            return out;
        }
    }

    const int window = std::clamp(limit, 1, kDatabaseTrackWindow * 4);
    if (!mpd_search_add_window(MPD, 0, static_cast<unsigned>(window))
        || !mpd_search_commit(MPD)) {
        mpd_search_cancel(MPD);
        return out;
    }

    while (struct mpd_song *song = mpd_recv_song(MPD)) {
        DbSong row;
        if (const char *uri = mpd_song_get_uri(song))
            row.uri = QString::fromUtf8(uri);
        const auto tagValue = [song](enum mpd_tag_type t) -> QString {
            const char *v = mpd_song_get_tag(song, t, 0);
            return v ? QString::fromUtf8(v) : QString();
        };
        row.title    = tagValue(MPD_TAG_TITLE);
        row.artist   = tagValue(MPD_TAG_ARTIST);
        row.album    = tagValue(MPD_TAG_ALBUM);
        row.disc     = tagValue(MPD_TAG_DISC);
        row.track    = tagValue(MPD_TAG_TRACK);
        row.duration = static_cast<int>(mpd_song_get_duration(song));
        out.append(row);
        mpd_song_free(song);
    }

    // Порядок сервера не определён без sort: раскладываем по альбому, диску,
    // номеру и названию сами — одним запросом дешевле, чем тремя сортировками.
    std::stable_sort(out.begin(), out.end(), [](const DbSong &a, const DbSong &b) {
        const int album = QString::compare(a.album, b.album, Qt::CaseInsensitive);
        if (album != 0)
            return album < 0;
        const int discA = leadingNumber(a.disc), discB = leadingNumber(b.disc);
        if (discA != discB)
            return discA < discB;
        const int trackA = leadingNumber(a.track), trackB = leadingNumber(b.track);
        if (trackA != trackB)
            return trackA < trackB;
        return QString::compare(a.title, b.title, Qt::CaseInsensitive) < 0;
    });

    return out;   // ResponseScope завершит ответ и снимет error-state
}

// -------------------------------------------------------------------
//  Серверные настройки: fading, выходы, ReplayGain
// -------------------------------------------------------------------

QVector<MpdOutput> MpdCommands::outputs() const
{
    QVector<MpdOutput> out;
    if (!conn_->isConnected())
        return out;
    // Это чтение, а не команда: без handle'а libmpdclient падает на NULL, а флаг
    // «подключено» ничего не гарантирует (см. Connection::hasHandle()).  До меню
    // «Server» outputs() вызывало только окно настроек, которое сначала бьёт
    // пробой по статусу — проверка здесь оставалась невостребованной и молчала.
    if (!conn_->hasHandle())
        return out;

    Connection::ResponseScope scope(*conn_, "outputs");
    mpd_send_outputs(MPD);
    while (struct mpd_output *dev = mpd_recv_output(MPD)) {
        MpdOutput o;
        // Идентификатор, а не имя: два вывода могут зваться одинаково.
        o.id      = static_cast<int>(mpd_output_get_id(dev));
        if (const char *name = mpd_output_get_name(dev))
            o.name = QString::fromUtf8(name);
        o.enabled = mpd_output_get_enabled(dev) != 0;
        out << o;
        mpd_output_free(dev);
    }
    return out;   // ResponseScope завершит ответ и снимет error-state
}

void MpdCommands::setOutputEnabled(int id, bool on)
{
    CHECK;
    if (id < 0)
        return;
    RUN(on ? "enableoutput" : "disableoutput",
        (on ? mpd_run_enable_output(MPD, static_cast<unsigned>(id))
            : mpd_run_disable_output(MPD, static_cast<unsigned>(id))));
}

int MpdCommands::crossfadeSeconds()
{
    if (!conn_->isConnected())
        return -1;

    const Connection::Status st = conn_->fetchStatus();
    // Отказ fetchStatus даёт состояние UNKNOWN: «нет ответа» не должно выглядеть
    // как выключенный crossfade, иначе окно настроек молча покажет ноль.
    if (st.state == MPD_STATE_UNKNOWN)
        return -1;
    return st.crossfade;
}

void MpdCommands::setCrossfade(int seconds)
{
    CHECK;
    RUN("crossfade", mpd_run_crossfade(MPD, static_cast<unsigned>(qMax(0, seconds))));
}

int MpdCommands::replayGainMode()
{
    if (!conn_->isConnected())
        return -1;

    Connection::ResponseScope scope(*conn_, "replay_gain_status");
    const enum mpd_replay_gain_mode mode = mpd_run_replay_gain_status(MPD);
    // UNKNOWN приходит и на ошибке, и на неизвестном режиме — для окна это одно
    // «не знаю», а не валидный индекс списка.
    return mode == MPD_REPLAY_UNKNOWN ? -1 : static_cast<int>(mode);
}

void MpdCommands::setReplayGainMode(int mode)
{
    CHECK;
    if (mode < 0 || mode > static_cast<int>(MPD_REPLAY_AUTO))
        return;
    RUN("replay_gain_mode",
        mpd_run_replay_gain_mode(MPD, static_cast<enum mpd_replay_gain_mode>(mode)));
}

void MpdCommands::muteToggle() {
    CHECK;
    static int prevVol = 50;
    auto st = conn_->fetchStatus();
    if (st.volume > 0) {
        prevVol = st.volume;
        RUN("setvol", mpd_run_set_volume(MPD, 0));
    } else {
        RUN("setvol", mpd_run_set_volume(MPD, prevVol));
    }
}

// -------------------------------------------------------------------
//  Database management
// -------------------------------------------------------------------

int MpdCommands::updateDatabase()
{
    if (!conn_->isConnected())
        return -1;
    // mpd_run_update returns the job id; consumeError clears any error state.
    if (!conn_->hasHandle())
        return -1;
    int jobId = mpd_run_update(MPD, nullptr);
    conn_->consumeError("update");
    return jobId;
}

int MpdCommands::rescanDatabase()
{
    if (!conn_->isConnected())
        return -1;
    if (!conn_->hasHandle())
        return -1;
    // mpd_run_rescan is available since libmpdclient 2.12.
    // If the symbol is missing (older library), fall back to update.
    int jobId = -1;
#if defined(MPD_VERSION_MAJOR) && (MPD_VERSION_MAJOR >= 2 && MPD_VERSION_MINOR >= 12)
    jobId = mpd_run_rescan(MPD, nullptr);
#else
    jobId = mpd_run_update(MPD, nullptr);
#endif
    conn_->consumeError("rescan");
    return jobId;
}
