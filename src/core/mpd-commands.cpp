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

/// Wrapper: run an mpd_run_update or mpd_run_rescan on a worker connection.
static void runDatabaseUpdate(const MpdEndpoint &ep,
                              MpdCommands *cmds,
                              bool rescan)
{
    // Use lambda + QFutureWatcher to get the jobId back on the GUI thread.
    auto *watcher = new QFutureWatcher<int>(cmds);
    QObject::connect(watcher, &QFutureWatcher<int>::finished, cmds,
                     [cmds, watcher, rescan]() {
                         const int jobId = watcher->result();
                         emit cmds->databaseUpdateStarted(jobId, rescan);
                         watcher->deleteLater();
                     });
    watcher->setFuture(QtConcurrent::run([ep, rescan]() -> int {
        mpd_connection *c = openMpdConnection(ep);
        if (!c) return -1;
        int jobId;
        if (rescan) {
#if defined(MPD_VERSION_MAJOR) && (MPD_VERSION_MAJOR >= 2 && MPD_VERSION_MINOR >= 12)
            jobId = mpd_run_rescan(c, nullptr);
#else
            jobId = mpd_run_update(c, nullptr);
#endif
        } else {
            jobId = mpd_run_update(c, nullptr);
        }
        mpd_connection_free(c);
        return jobId;
    }));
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
//  Queue manipulation (fire-and-forget)
// -------------------------------------------------------------------

void MpdCommands::addUri(const QString &uri)
{
    if (!conn_->isConnected()) return;
    const QByteArray u = uri.toUtf8();
    runAsync(conn_->endpoint(), [u](mpd_connection *c) {
        mpd_run_add(c, u.constData());
    });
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

void MpdCommands::requestSongForUri(const QString &uri)
{
    if (!conn_->isConnected() || uri.isEmpty()) {
        emit songForUriReady(uri, SongEntry{});
        return;
    }

    const MpdEndpoint ep = conn_->endpoint();
    const QByteArray u = uri.toUtf8();

    auto *watcher = new QFutureWatcher<QPair<QString, SongEntry>>(this);
    connect(watcher, &QFutureWatcher<QPair<QString, SongEntry>>::finished, this,
            [this, watcher]() {
                const auto pair = watcher->result();
                emit songForUriReady(pair.first, pair.second);
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run([ep, u, uri]() -> QPair<QString, SongEntry> {
        mpd_connection *c = openMpdConnection(ep);
        if (!c) return {uri, {}};

        if (!mpd_search_db_songs(c, true)
            || !mpd_search_add_uri_constraint(c, MPD_OPERATOR_DEFAULT, u.constData())
            || !mpd_search_commit(c)) {
            mpd_search_cancel(c);
            mpd_connection_free(c);
            return {uri, {}};
        }

        SongEntry result;
        result.id = -1;
        while (struct mpd_song *song = mpd_recv_song(c)) {
            if (result.id < 0)
                result = songEntryFromMpd(song);
            mpd_song_free(song);
        }
        mpd_response_finish(c);
        mpd_connection_free(c);
        return {uri, result};
    }));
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

void MpdCommands::requestCurrentSong()
{
    const MpdEndpoint ep = conn_->endpoint();
    if (!ep.isValid()) {
        emit currentSongReady(SongEntry{});
        return;
    }

    auto *watcher = new QFutureWatcher<SongEntry>(this);
    connect(watcher, &QFutureWatcher<SongEntry>::finished, this,
            [this, watcher]() {
                emit currentSongReady(watcher->result());
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run([ep]() -> SongEntry {
        mpd_connection *c = openMpdConnection(ep);
        if (!c) return {};

        struct mpd_song *song = mpd_run_current_song(c);
        if (!song) {
            mpd_connection_free(c);
            return {};
        }

        SongEntry e = songEntryFromMpd(song);
        mpd_song_free(song);
        mpd_connection_free(c);
        return e;
    }));
}

void MpdCommands::activateUri(const QString &uri) {
    if (!conn_->isConnected() || uri.isEmpty()) {
        emit uriActivated(uri, false);
        return;
    }

    const MpdEndpoint ep = conn_->endpoint();
    const QByteArray u = uri.toUtf8();

    // Entire logic runs on a worker MPD connection: search queue, then
    // play existing or add-and-play.  No GUI thread blocking.
    auto *watcher = new QFutureWatcher<bool>(this);
    connect(watcher, &QFutureWatcher<bool>::finished, this,
            [this, watcher, uri]() {
                emit uriActivated(uri, watcher->result());
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run([ep, u]() -> bool {
        mpd_connection *c = openMpdConnection(ep);
        if (!c) return false;

        // 1. Search queue for this URI (exact match)
        bool found = false;
        if (mpd_search_queue_songs(c, true)
            && mpd_search_add_uri_constraint(c, MPD_OPERATOR_DEFAULT, u.constData())
            && mpd_search_commit(c)) {
            while (struct mpd_song *song = mpd_recv_song(c)) {
                if (!found && mpd_song_get_id(song) > 0) {
                    mpd_run_play_id(c, mpd_song_get_id(song));
                    found = true;
                }
                mpd_song_free(song);
            }
            mpd_response_finish(c);
        } else {
            mpd_search_cancel(c);
        }

        // 2. Not in queue → add then play
        if (!found) {
            const unsigned added = mpd_run_add_id(c, u.constData());
            if (added > 0)
                mpd_run_play_id(c, added);
        }

        mpd_connection_free(c);
        return true;
    }));
}

void MpdCommands::playPos(int pos)
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [pos](mpd_connection *c) {
        mpd_run_play_pos(c, static_cast<unsigned>(pos));
    });
}

void MpdCommands::clearQueue()
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [](mpd_connection *c) { mpd_run_clear(c); });
}

void MpdCommands::removeSongIds(const QList<int> &ids)
{
    if (!conn_->isConnected()) return;
    QList<int> clean = ids;
    clean.erase(std::remove_if(clean.begin(), clean.end(), [](int id) { return id < 0; }),
                clean.end());
    runAsync(conn_->endpoint(), [clean](mpd_connection *c) {
        for (int id : clean)
            mpd_run_delete_id(c, static_cast<unsigned>(id));
    });
}

void MpdCommands::moveQueueBlock(int fromPos, int count, int toPos)
{
    if (!conn_->isConnected()) return;
    if (fromPos < 0 || count <= 0 || toPos < 0) return;
    runAsync(conn_->endpoint(), [fromPos, count, toPos](mpd_connection *c) {
        mpd_run_move_range(c, static_cast<unsigned>(fromPos),
                           static_cast<unsigned>(fromPos + count - 1),
                           static_cast<unsigned>(toPos));
    });
}

void MpdCommands::saveQueueAs(const QString &name)
{
    if (!conn_->isConnected()) return;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty()) return;
    runAsync(conn_->endpoint(), [n](mpd_connection *c) {
        mpd_run_save(c, n.constData());
    });
}

// -------------------------------------------------------------------
//  Stored playlists / search-based queue additions
// -------------------------------------------------------------------

void MpdCommands::findAddSongs(const QVector<MpdTagConstraint> &constraints) {
    if (!conn_->isConnected() || constraints.isEmpty())
        return;

    const MpdEndpoint ep = conn_->endpoint();
    runAsync(ep, [constraints](mpd_connection *c) {
        if (!mpd_search_add_db_songs(c, true))
            return;

        bool ok = true;
        for (const MpdTagConstraint &con : constraints) {
            const QByteArray v = con.value.toUtf8();
            ok = ok && mpd_search_add_tag_constraint(c, MPD_OPERATOR_DEFAULT,
                                                     con.tag, v.constData());
        }
        ok = ok && mpd_search_commit(c);
        if (!ok)
            mpd_search_cancel(c);
    });
}

void MpdCommands::loadStoredPlaylist(const QString &name)
{
    if (!conn_->isConnected()) return;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty()) return;
    runAsync(conn_->endpoint(), [n](mpd_connection *c) {
        mpd_run_load(c, n.constData());
    });
}

void MpdCommands::addUrl(const QString &url)
{
    if (!conn_->isConnected()) return;
    const QByteArray u = url.toUtf8();
    if (u.isEmpty()) return;
    runAsync(conn_->endpoint(), [u](mpd_connection *c) {
        mpd_run_load(c, u.constData());
    });
}

void MpdCommands::addStreamUrl(const QString &url) {
    if (!conn_->isConnected() || url.isEmpty()) {
        emit streamUrlAdded(url, -1, tr("Not connected"));
        return;
    }

    const MpdEndpoint ep = conn_->endpoint();
    const QByteArray u = url.toUtf8();

    auto *watcher = new QFutureWatcher<QPair<int, QString>>(this);
    connect(watcher, &QFutureWatcher<QPair<int, QString>>::finished, this,
            [this, watcher, url]() {
                const auto pair = watcher->result();
                emit streamUrlAdded(url, pair.first, pair.second);
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run([ep, u]() -> QPair<int, QString> {
        mpd_connection *c = openMpdConnection(ep);
        if (!c) return {-1, QStringLiteral("Connection failed")};

        const unsigned id = mpd_run_add_id(c, u.constData());
        if (id > 0) {
            mpd_connection_free(c);
            return {static_cast<int>(id), {}};
        }

        QString err;
        if (mpd_connection_get_error(c) == MPD_ERROR_SERVER)
            err = QString::fromUtf8(mpd_connection_get_error_message(c));
        else
            err = QStringLiteral("Connection error");
        mpd_connection_free(c);
        return {-1, err};
    }));
}

void MpdCommands::addUrlSmart(const QString &url) {
    if (!conn_->isConnected() || url.isEmpty()) {
        emit streamUrlAdded(url, -1, tr("Not connected to MPD"));
        return;
    }

    // 1. Playlist extensions → fire-and-forget load
    static const QStringList playlistExts = {
        QStringLiteral(".m3u"), QStringLiteral(".pls"),
        QStringLiteral(".xspf"), QStringLiteral(".asx"),
        QStringLiteral(".rss")
    };
    for (const QString &ext : playlistExts) {
        if (url.endsWith(ext, Qt::CaseInsensitive)) {
            addUrl(url);
            emit streamUrlAdded(url, -1, QString());
            return;
        }
    }

    // 2. Single stream → async addid
    addStreamUrl(url);
}

void MpdCommands::deletePlaylistPosition(const QString &name, int position)
{
    if (!conn_->isConnected()) return;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty() || position < 0) return;
    runAsync(conn_->endpoint(), [n, position](mpd_connection *c) {
        mpd_run_playlist_delete(c, n.constData(), static_cast<unsigned>(position));
    });
}

void MpdCommands::appendToStoredPlaylist(const QString &name, const QString &uri)
{
    if (!conn_->isConnected()) return;
    const QByteArray n = name.toUtf8();
    const QByteArray u = uri.toUtf8();
    if (n.isEmpty() || u.isEmpty()) return;
    runAsync(conn_->endpoint(), [n, u](mpd_connection *c) {
        mpd_run_playlist_add(c, n.constData(), u.constData());
    });
}

void MpdCommands::createEmptyStoredPlaylist(const QString &name)
{
    if (!conn_->isConnected()) return;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty()) return;
    runAsync(conn_->endpoint(), [n](mpd_connection *c) {
        mpd_run_save(c, n.constData());
        mpd_run_playlist_clear(c, n.constData());
    });
}

void MpdCommands::movePlaylistBlock(const QString &name, int fromPos, int count, int toPos)
{
    if (!conn_->isConnected()) return;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty() || fromPos < 0 || count <= 0 || toPos < 0) return;
    runAsync(conn_->endpoint(), [n, fromPos, count, toPos](mpd_connection *c) {
        if (count == 1) {
            mpd_run_playlist_move(c, n.constData(),
                                  static_cast<unsigned>(fromPos),
                                  static_cast<unsigned>(toPos));
        } else {
            mpd_run_playlist_move_range(c, n.constData(),
                                        static_cast<unsigned>(fromPos),
                                        static_cast<unsigned>(fromPos + count),
                                        static_cast<unsigned>(toPos));
        }
    });
}

void MpdCommands::removePlaylistPositions(const QString &name, int firstRow, int lastRow)
{
    if (!conn_->isConnected()) return;
    const QByteArray n = name.toUtf8();
    if (n.isEmpty() || firstRow < 0 || lastRow < firstRow) return;
    runAsync(conn_->endpoint(), [n, firstRow, lastRow](mpd_connection *c) {
        mpd_run_playlist_delete_range(c, n.constData(),
                                      static_cast<unsigned>(firstRow),
                                      static_cast<unsigned>(lastRow + 1));
    });
}

// -------------------------------------------------------------------
//  Playback modes (fire-and-forget)
// -------------------------------------------------------------------

void MpdCommands::setRepeat(bool o)
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [o](mpd_connection *c) { mpd_run_repeat(c, o); });
}

void MpdCommands::setRandom(bool o)
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [o](mpd_connection *c) { mpd_run_random(c, o); });
}

void MpdCommands::setSingle(bool o)
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [o](mpd_connection *c) { mpd_run_single(c, o); });
}

void MpdCommands::setConsume(bool o)
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [o](mpd_connection *c) { mpd_run_consume(c, o); });
}

void MpdCommands::toggleRepeat()
{
    if (!conn_->isConnected()) return;
    const bool cur = conn_->fetchStatus().repeat;
    runAsync(conn_->endpoint(), [cur](mpd_connection *c) { mpd_run_repeat(c, !cur); });
}

void MpdCommands::toggleRandom()
{
    if (!conn_->isConnected()) return;
    const bool cur = conn_->fetchStatus().random;
    runAsync(conn_->endpoint(), [cur](mpd_connection *c) { mpd_run_random(c, !cur); });
}

void MpdCommands::toggleSingle()
{
    if (!conn_->isConnected()) return;
    const bool cur = conn_->fetchStatus().single;
    runAsync(conn_->endpoint(), [cur](mpd_connection *c) { mpd_run_single(c, !cur); });
}

void MpdCommands::toggleConsume()
{
    if (!conn_->isConnected()) return;
    const bool cur = conn_->fetchStatus().consume;
    runAsync(conn_->endpoint(), [cur](mpd_connection *c) { mpd_run_consume(c, !cur); });
}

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

void MpdCommands::requestUrlSchemes()
{
    if (!conn_->isConnected()) {
        emit urlSchemesReady({});
        return;
    }

    const MpdEndpoint ep = conn_->endpoint();
    auto *watcher = new QFutureWatcher<QStringList>(this);
    connect(watcher, &QFutureWatcher<QStringList>::finished, this,
            [this, watcher]() {
                emit urlSchemesReady(watcher->result());
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run([ep]() -> QStringList {
        mpd_connection *c = openMpdConnection(ep);
        if (!c) return {};
        // mpdread::urlHandlers reads the response and finishes it via
        // mpd_response_finish. No ResponseScope needed on a throwaway connection.
        QStringList result = mpdread::urlHandlers(c, nullptr);
        mpd_connection_free(c);
        return result;
    }));
}

std::optional<QString> MpdCommands::musicDirectory() const
{
    if (!conn_->isConnected())
        return std::nullopt;

    Connection::ResponseScope scope(*conn_, "config");
    if (!mpd_send_command(MPD, "config", NULL)) {
        // Отказ не должен молчать: `config` отдаётся только локальному клиенту
        // (SO_PEERCRED на unix-сокете), поэтому над TCP он не проходит всегда — и на
        // Windows, где unix-сокетов у libmpdclient нет вовсе, это единственный его
        // ответ. Без строки в логе пустой каталог выглядит нашей ошибкой.
        LOG_INFO("config: сервер не отдал music_directory: {}",
                 QString::fromUtf8(mpd_connection_get_error_message(MPD)));
        return std::nullopt;
    }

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

void MpdCommands::requestMusicDirectory()
{
    if (!conn_->isConnected()) {
        emit musicDirectoryReady({}, false);
        return;
    }

    const MpdEndpoint ep = conn_->endpoint();
    auto *watcher = new QFutureWatcher<QPair<QString, bool>>(this);
    connect(watcher, &QFutureWatcher<QPair<QString, bool>>::finished, this,
            [this, watcher]() {
                const auto pair = watcher->result();
                emit musicDirectoryReady(pair.first, pair.second);
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run([ep]() -> QPair<QString, bool> {
        mpd_connection *c = openMpdConnection(ep);
        if (!c) return {{}, false};

        if (!mpd_send_command(c, "config", NULL)) {
            // См. musicDirectory(): отказ ожидаемый и обязан быть слышен — иначе
            // пустой каталог в Preferences выглядит багом приложения, а не тем, чем
            // он является для TCP-подключения.
            LOG_INFO("config: сервер не отдал music_directory: {}",
                     QString::fromUtf8(mpd_connection_get_error_message(c)));
            mpd_connection_free(c);
            return {{}, false};
        }

        QString result;
        struct mpd_pair *pair;
        while ((pair = mpd_recv_pair(c)) != NULL) {
            if (pair->name && QLatin1String(pair->name) == QLatin1String("music_directory")) {
                result = QString::fromUtf8(pair->value);
                mpd_return_pair(c, pair);
                break;
            }
            mpd_return_pair(c, pair);
        }
        mpd_response_finish(c);
        mpd_connection_free(c);
        return {result, !result.isEmpty()};
    }));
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

void MpdCommands::requestSupportedTags()
{
    if (!conn_->isConnected()) {
        emit supportedTagsReady({});
        return;
    }

    const MpdEndpoint ep = conn_->endpoint();
    auto *watcher = new QFutureWatcher<QVector<enum mpd_tag_type>>(this);
    connect(watcher, &QFutureWatcher<QVector<enum mpd_tag_type>>::finished, this,
            [this, watcher]() {
                emit supportedTagsReady(watcher->result());
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run([ep]() -> QVector<enum mpd_tag_type> {
        mpd_connection *c = openMpdConnection(ep);
        if (!c) return {};
        QVector<enum mpd_tag_type> result = mpdread::tagTypes(c, nullptr);
        mpd_connection_free(c);
        return result;
    }));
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
//  Async songsForConstraints
// -------------------------------------------------------------------

void MpdCommands::requestSongsForConstraints(
    const QVector<MpdTagConstraint> &constraints, int limit)
{
    if (!conn_->isConnected()) {
        cachedSongsForConstraints_.clear();
        emit songsForConstraintsReady();
        return;
    }

    const MpdEndpoint ep = conn_->endpoint();
    auto *watcher = new QFutureWatcher<QVector<DbSong>>(this);
    connect(watcher, &QFutureWatcher<QVector<DbSong>>::finished, this,
            [this, watcher]() {
                cachedSongsForConstraints_ = watcher->result();
                emit songsForConstraintsReady();
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run(
        [ep, constraints, limit]() -> QVector<DbSong> {
            mpd_connection *c = openMpdConnection(ep);
            QVector<DbSong> out;
            if (!c) return out;

            if (!mpd_search_db_songs(c, true)) {
                mpd_connection_free(c);
                return out;
            }
            for (const MpdTagConstraint &ct : constraints) {
                const QByteArray value = ct.value.toUtf8();
                if (!mpd_search_add_tag_constraint(c, MPD_OPERATOR_DEFAULT,
                                                   ct.tag, value.constData())) {
                    mpd_search_cancel(c);
                    mpd_connection_free(c);
                    return out;
                }
            }
            const int window = std::clamp(limit, 1, kDatabaseTrackWindow * 4);
            if (!mpd_search_add_window(c, 0, static_cast<unsigned>(window))
                || !mpd_search_commit(c)) {
                mpd_search_cancel(c);
                mpd_connection_free(c);
                return out;
            }
            while (struct mpd_song *song = mpd_recv_song(c)) {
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
            mpd_response_finish(c);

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

            mpd_connection_free(c);
            return out;
        }));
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

void MpdCommands::requestGroupedCount(
    enum mpd_tag_type groupTag, const QVector<MpdTagConstraint> &constraints)
{
    if (!conn_->isConnected()) {
        cachedGroupedCount_.clear();
        cachedGroupedTag_ = groupTag;
        cachedGroupedConstraints_ = constraints;
        emit groupedCountReady();
        return;
    }

    const MpdEndpoint ep = conn_->endpoint();
    auto *watcher = new QFutureWatcher<QVector<TagGroupStat>>(this);

    // Захватываем копии groupTag/constraints — они нужны для кэша в момент
    // готовности, а не вызова.
    connect(watcher, &QFutureWatcher<QVector<TagGroupStat>>::finished, this,
            [this, watcher, groupTag, constraints]() {
                cachedGroupedCount_ = watcher->result();
                cachedGroupedTag_ = groupTag;
                cachedGroupedConstraints_ = constraints;
                emit groupedCountReady();
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run(
        [ep, groupTag, constraints]() -> QVector<TagGroupStat> {
            mpd_connection *c = openMpdConnection(ep);
            QVector<TagGroupStat> out;
            if (!c) return out;

            mpdread::groupedCount(c, groupTag, constraints, out, nullptr, nullptr);
            mpd_connection_free(c);
            return out;
        }));
}

void MpdCommands::requestOutputs()
{
    if (!conn_->isConnected()) {
        cachedOutputs_.clear();
        emit outputsReady();
        return;
    }

    const MpdEndpoint ep = conn_->endpoint();
    auto *watcher = new QFutureWatcher<QVector<MpdOutput>>(this);
    connect(watcher, &QFutureWatcher<QVector<MpdOutput>>::finished, this,
            [this, watcher]() {
                cachedOutputs_ = watcher->result();
                emit outputsReady();
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run([ep]() -> QVector<MpdOutput> {
        mpd_connection *c = openMpdConnection(ep);
        QVector<MpdOutput> out;
        if (!c) return out;

        mpd_send_outputs(c);
        while (struct mpd_output *dev = mpd_recv_output(c)) {
            MpdOutput o;
            o.id = static_cast<int>(mpd_output_get_id(dev));
            if (const char *name = mpd_output_get_name(dev))
                o.name = QString::fromUtf8(name);
            o.enabled = mpd_output_get_enabled(dev) != 0;
            out << o;
            mpd_output_free(dev);
        }
        mpd_response_finish(c);
        mpd_connection_free(c);
        return out;
    }));
}

void MpdCommands::setOutputEnabled(int id, bool on)
{
    if (!conn_->isConnected()) return;
    if (id < 0) return;
    runAsync(conn_->endpoint(), [id, on](mpd_connection *c) {
        if (on) mpd_run_enable_output(c, static_cast<unsigned>(id));
        else    mpd_run_disable_output(c, static_cast<unsigned>(id));
    });
}

int MpdCommands::crossfadeSeconds()
{
    if (!conn_->isConnected())
        return -1;

    const Connection::Status st = conn_->cachedStatus();
    // Отказ fetchStatus даёт состояние UNKNOWN: «нет ответа» не должно выглядеть
    // как выключенный crossfade, иначе окно настроек молча покажет ноль.
    if (st.state == MPD_STATE_UNKNOWN)
        return -1;
    return st.crossfade;
}

void MpdCommands::setCrossfade(int seconds)
{
    if (!conn_->isConnected()) return;
    runAsync(conn_->endpoint(), [seconds](mpd_connection *c) {
        mpd_run_crossfade(c, static_cast<unsigned>(qMax(0, seconds)));
    });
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

void MpdCommands::requestReplayGainMode()
{
    if (!conn_->isConnected()) {
        emit replayGainModeReady(-1);
        return;
    }

    const MpdEndpoint ep = conn_->endpoint();
    auto *watcher = new QFutureWatcher<int>(this);
    connect(watcher, &QFutureWatcher<int>::finished, this,
            [this, watcher]() {
                emit replayGainModeReady(watcher->result());
                watcher->deleteLater();
            });
    watcher->setFuture(QtConcurrent::run([ep]() -> int {
        mpd_connection *c = openMpdConnection(ep);
        if (!c) return -1;
        const enum mpd_replay_gain_mode mode = mpd_run_replay_gain_status(c);
        mpd_connection_free(c);
        return mode == MPD_REPLAY_UNKNOWN ? -1 : static_cast<int>(mode);
    }));
}

void MpdCommands::setReplayGainMode(int mode)
{
    if (!conn_->isConnected()) return;
    if (mode < 0 || mode > static_cast<int>(MPD_REPLAY_AUTO)) return;
    runAsync(conn_->endpoint(), [mode](mpd_connection *c) {
        mpd_run_replay_gain_mode(c, static_cast<enum mpd_replay_gain_mode>(mode));
    });
}

void MpdCommands::muteToggle()
{
    if (!conn_->isConnected()) return;
    static int prevVol = 50;
    const int vol = conn_->fetchStatus().volume;
    const int prev = prevVol;
    if (vol > 0) {
        prevVol = vol;
        runAsync(conn_->endpoint(), [](mpd_connection *c) { mpd_run_set_volume(c, 0); });
    } else {
        runAsync(conn_->endpoint(), [prev](mpd_connection *c) {
            mpd_run_set_volume(c, prev);
        });
    }
}

// -------------------------------------------------------------------
//  Database management
// -------------------------------------------------------------------

void MpdCommands::updateDatabase()
{
    if (!conn_->isConnected()) {
        emit databaseUpdateStarted(-1, false);
        return;
    }
    runDatabaseUpdate(conn_->endpoint(), this, false);
}

void MpdCommands::rescanDatabase()
{
    if (!conn_->isConnected()) {
        emit databaseUpdateStarted(-1, true);
        return;
    }
    runDatabaseUpdate(conn_->endpoint(), this, true);
}
