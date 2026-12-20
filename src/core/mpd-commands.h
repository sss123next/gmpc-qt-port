#pragma once

/**
 * @file mpd-commands.h
 * @brief Convenience wrapper around MPD player commands.
 *
 * Each public slot maps directly to one or two libmpdclient
 * mpd_run_*() calls.  The raw libmpdclient handle is accessed
 * through Connection::raw() via the MPD macro.
 */

#include <optional>

#include <QCoreApplication>
#include <QFutureWatcher>
#include <QObject>
#include <QStringList>
#include <QVector>
#include <mpd/tag.h>
#include "connection.h"
#include "core/playlist-model.h"   // SongEntry — тип возврата songForUri()

/// Точное ограничение «тег == значение» для findadd (добавление группы/альбома).
struct MpdTagConstraint {
    enum mpd_tag_type tag;
    QString value;
};

/** @brief Предел окна выборки трэков правой панели Database.
 *  В базе из 65 тыс. позиций самая большая группа — меньше тысячи; потолок
 *  страхует чужие библиотеки, где «Various Artists» может быть больше. */
inline constexpr int kDatabaseTrackWindow = 1500;

/** @brief Снимок ответа сервера на команду `stats` — содержимое окна «Server Information».
 *
 *  Всё, кроме version и urlHandlers, приходит одним ответом: сервер сам считает аптайм
 *  и суммарную длительность базы. Числа держим в quint64 — секунды аптайма демона,
 *  работающего месяцами, перерастают int.
 */
struct ServerStats {
    QString version;           ///< версия протокола сервера («0.25.6»); пусто, если не сообщена
    quint64 uptimeSec = 0;     ///< сколько работает сам демон
    quint64 playtimeSec = 0;   ///< сколько он играл
    quint64 dbPlaytimeSec = 0; ///< суммарная длительность всей базы
    qint64 dbUpdatedSec = 0;   ///< unix-время последней переиндексации (`db_update`); 0 — сервер молчит
    int artists = 0;
    int albums = 0;
    int songs = 0;
    QStringList urlHandlers;   ///< схемы («http://»…); пусто — сервер их не объявил
};

/** @brief Один декодер сервера (`decoders`) — плагин и то, что он принимает.
 *
 *  Ответ `decoders` плоский: группы идут подряд, и границу группы размечает только
 *  начало с `plugin:` — ни идентификатора, ни закрывающей пары у неё нет.
 */
struct MpdDecoder {
    QString plugin;      ///< имя плагина («mad», «opus»…); открывает каждую группу
    QStringList suffixes;   ///< расширения без точки («mp3», «ogg»…)
    QStringList mimeTypes;  ///< MIME-типы, если плагин их объявил
};

/** @brief Выходное аудиоустройство сервера (команда `outputs`) — строка окна
 *  настроек и пункт подменю «Server ▸ Audio Outputs». */
struct MpdOutput {
    int id = -1;        ///< идентификатор устройства: имена дублируются, он уникален
    QString name;
    bool enabled = false;

    /// Название для показа: сервер обязан выдать `name`, но молчавший выход иначе
    /// слился бы с безымянным соседом пустой строкой.  Окно настроек и меню зовут
    /// его одинаково, поэтому перевод живёт в одном контексте, а не в двух — и
    /// правится в одном месте.
    QString displayName() const
    {
        return name.isEmpty() ? QCoreApplication::translate("MpdOutput", "(unnamed)")
                              : name;
    }
};

Q_DECLARE_METATYPE(MpdOutput)
Q_DECLARE_METATYPE(QVector<MpdOutput>)

/** @brief Строка `count … group <тег>`: одно значение и его объём.
 *
 *  Пустое значение — легальная группа (файлы без тега); отображает её вызывающий,
 *  а в ограничениях оно остаётся пустой строкой.
 */
struct TagGroupStat {
    QString value;
    int songs = 0;
    quint64 playTimeSec = 0;
};

/** @brief Трэк базы для правой панели Database (без songid: очередь не при чём). */
struct DbSong {
    QString uri;        ///< путь относительно music_directory
    QString title;
    QString artist;
    QString album;
    QString disc;
    QString track;
    int duration = 0;   ///< секунды
};

/** @brief Секунды в компактную подпись («2 m 5 s», «1 d 1 h»).
 *
 *  Оригинал печатал локализованную прозу (`format_time_real`), у нас фиксированный
 *  набор единиц: разбор не должен зависеть от языка. Нулевые компоненты опускаются,
 *  полностью нулевое время — «0 s».
 */
[[nodiscard]] QString formatSpan(quint64 seconds);

/** @brief Result of a smart URL add (playlist vs single stream detection).
 *
 *  Returned by addUrlSmart() so the caller can react differently:
 *  playlist loads have no song id; single-stream adds have one.
 */
struct AddUrlResult {
    bool ok = false;           ///< true if the server accepted the command.
    int  songId = -1;          ///< For single-stream adds (addid). -1 = N/A or error.
    QString errorDetail;       ///< Human-readable error from the server, if any.
};

/// Stateless set of player-command slots that operate on a Connection.
class MpdCommands : public QObject {
    Q_OBJECT
public:
    /** @brief Construct with an existing (possibly disconnected) connection.
     *  @param conn    Owning Connection — must outlive this object.
     *  @param parent  Qt parent.
     */
    explicit MpdCommands(Connection *conn, QObject *parent = nullptr);

signals:
    // -- async results ------------------------------------------------------
    /** @brief Emitted when an activateUri async operation completes. */
    void uriActivated(const QString &uri, bool ok);

    /** @brief Result of an addStreamUrl or addUrlSmart operation. */
    void streamUrlAdded(const QString &url, int songId, const QString &error);

    /** @brief Database update/rescan started, carrying the job ID. */
    void databaseUpdateStarted(int jobId, bool isRescan);

    /** @brief Result of an async currentSong() request.
     *  song.id == -1 means not found or error. */
    void currentSongReady(const SongEntry &song);

    /** @brief Result of an async songForUri() request.
     *  song.id == -1 means not found or error. */
    void songForUriReady(const QString &uri, const SongEntry &song);

    /** @brief Result of an async urlSchemes() request. */
    void urlSchemesReady(const QStringList &schemes);

    /** @brief Result of an async musicDirectory() request. */
    void musicDirectoryReady(const QString &path, bool valid);

    /** @brief Result of an async supportedTags() request. */
    void supportedTagsReady(const QVector<enum mpd_tag_type> &tags);

    /** @brief Async outputs request completed; read cachedOutputs() for the result. */
    void outputsReady();

    /** @brief Result of an async replayGainMode() request.
     *  mode == -1 means error / not connected. */
    void replayGainModeReady(int mode);

    /** @brief Async groupedCount() completed; read cachedGroupedCount() for result. */
    void groupedCountReady();

    /** @brief Async songsForConstraints() completed; read cachedSongsForConstraints() for result. */
    void songsForConstraintsReady();

public slots:
    // -- transport ----------------------------------------------------------
    virtual void play();
    virtual void pause();
    virtual void togglePause();
    virtual void stop();
    virtual void next();
    virtual void previous();

    // -- seeking ------------------------------------------------------------
    /** @brief Seek to an absolute position.
     *  @param seconds  Target position.
     */
    virtual void seek(int seconds);

    /** @brief Seek relative to current position.
     *  @param delta  Signed offset in seconds.
     */
    virtual void seekRelative(int delta);

    // -- volume -------------------------------------------------------------
    /** @brief Set volume (0–100). */
    virtual void setVolume(int vol);
    virtual void volumeUp(int step = 5);
    virtual void volumeDown(int step = 5);

    // -- queue manipulation -------------------------------------------------
    /** @brief Add a URI (song or directory) to the queue. */
    virtual void addUri(const QString &uri);

    /** @brief Воспроизвести трэк, добавив его в очередь, если там его нет.
     *  @param uri  файл из базы (не каталог).
     *
     *  Семантика play_path() оригинального gmpc (`Tools/mpdinteraction.c:477`):
     *  трэк уже в очереди → `playid` существующего идентификатора, иначе `addid` +
     *  `playid`. Очередь не очищается — двойной клик в браузере не имеет права
     *  выбрасывать то, что пользователь собрал раньше.
     *
     *  Runs entirely on a worker MPD connection; emits uriActivated() when done.
     */
    virtual void activateUri(const QString &uri);

    /** @brief Play a specific queue position. */
    virtual void playPos(int pos);

    /** @brief Clear the entire queue (current playlist). */
    virtual void clearQueue();

    /** @brief Удалить из очереди треки по их идентификаторам.
     *  @param ids  songid'ы; отрицательные пропускаются.
     *
     *  Идентификаторы, а не позиции: очередь могла сдвинуться, пока пользователь
     *  выбирал строки (другой клиент, consume-режим).
     */
    virtual void removeSongIds(const QList<int> &ids);

    /** @brief Переместить блок строк очереди на новую позицию.
     *  @param fromPos  Первая позиция блока.
     *  @param count    Длина блока.
     *  @param toPos    Позиция первой строки блока ПОСЛЕ перемещения — именно так
     *                  MPD трактует аргумент TO: очередь в момент перестановки уже
     *                  без переносимых строк.
     */
    virtual void moveQueueBlock(int fromPos, int count, int toPos);

    /** @brief Сохранить текущую очередь как список воспроизведения.
     *  @param name  Имя в каталоге плейлистов MPD; существующее перезаписывается.
     */
    virtual void saveQueueAs(const QString &name);

    // -- списки воспроизведения (сохранённые) --------------------------------
    /** @brief Добавить в очередь все трэки базы под ограничениями (`findadd`).
     *  @param constraints  Пары «тег == значение»; точное совпадение.
     *
     *  Пустой список ограничений — намеренный no-op: `findadd` без фильтра это
     *  «всю базу в очередь», а не «ничего».
     *
     *  Runs on a worker MPD connection (fire-and-forget).
     */
    virtual void findAddSongs(const QVector<MpdTagConstraint> &constraints);

    /** @brief Дописать сохранённый список воспроизведения в очередь (`load`).
     *
     *  Именно дописывает, а не заменяет (замерено на MPD 0.25: очередь из 7 строк после
     *  `load` списка той же длины стала 14). Очередь пользователя двойной клик выбрасывать
     *  не имеет права.
     */
    virtual void loadStoredPlaylist(const QString &name);

    /** @brief Отдать серверу произвольный адрес (`load <адрес>`) — пункт «Add URL».
     *
     *  Оригинал (`Tools/url-fetcher.c:555`, `url_start_real()`) на сервере ≥ 0.16
     *  отдавал адрес самому MPD и только при его отказе качал клиентом своим
     *  фетчером; клентского фетчера у нас нет, поэтому отказ виден в логе
     *  (`consumeError`) — врать «добавлено» на него не будем.
     *
     *  Используется для playlist-подобных адресов (.m3u/.pls/.xspf/.asx/.rss).
     *  Для одиночных потоков см. addStreamUrl() или addUrlSmart().
     *
     *  @param url адрес схемы (`http://…`), имя сохранённого списка или путь
     */
    virtual void addUrl(const QString &url);

    /** @brief Добавить одиночный URL-поток в очередь (`addid`).
     *
     *  Runs on a worker MPD connection; emits streamUrlAdded() when done.
     */
    virtual void addStreamUrl(const QString &url);

    /** @brief Умное добавление адреса: определяет плейлист по суффиксу.
     *
     *  Логика ветвления:
     *    - .m3u / .pls / .xspf / .asx / .rss → load (addUrl)
     *    - всё остальное → addStreamUrl (addid)
     *
     *  Runs on a worker MPD connection; emits streamUrlAdded() when done.
     */
    virtual void addUrlSmart(const QString &url);

    /** @brief Удалить позицию из сохранённого списка воспроизведения.
     *  @param name      Имя списка, как его отдаёт `listplaylists`.
     *  @param position  Номер строки в этом списке (не в очереди).
     *
     *  Очередь не меняется: `playlistdelete` правит файл списка на сервере (замерено).
     */
    virtual void deletePlaylistPosition(const QString &name, int position);

    /** @brief Дописать URI в сохранённый список (`playlistadd`).
     *  @param name  Имя списка; файла нет — он создаётся (замерено на MPD 0.25).
     *  @param uri   Трэк или каталог: каталог сервер разворачивает сам.
     *
     *  Дубликаты разрешены (замер 16): две одинаковые строки в списке — норма, а не
     *  ошибка. Несуществующий URI → ACK [50@0] No such directory (замер 17).
     */
    virtual void appendToStoredPlaylist(const QString &name, const QString &uri);

    /** @brief Создать пустой сохранённый список по имени.
     *
     *  Одной команды «создать» у MPD нет: `playlistclear` требует существующий файл
     *  (ACK [50@0] {playlistclear} No such playlist, замер 15). Поэтому два шага —
     *  `save` текущей очереди под именем (создаёт или перезаписывает) и `playlistclear`
     *  (обнуляет); очередь при этом не трогается.
     */
    virtual void createEmptyStoredPlaylist(const QString &name);

    /** @brief Переместить блок позиций сохранённого списка (`playlistmove`).
     *  @param name      Имя списка.
     *  @param fromPos   Первая строка блока в файле списка.
     *  @param count     Длина блока.
     *  @param toPos     Позиция первой строки ПОСЛЕ перемещения — координаты без
     *                   вынутого блока, как у `move_range` очереди (замер 16:
     *                   допустимо `to ≤ len−count`, иначе ACK 2 Bad range).
     */
    virtual void movePlaylistBlock(const QString &name, int fromPos, int count, int toPos);

    /** @brief Удалить подряд идущий блок позиций сохранённого списка.
     *  @param name      Имя списка.
     *  @param firstRow  Первая удаляемая строка (включительно).
     *  @param lastRow   Последняя удаляемая строка (включительно) — переводится в
     *                   полуинтервал, как требует диапазонная форма `playlistdelete`.
     *
     *  Один вызов вместо цикла: сырая форма «start end» серверу не нравится
     *  («wrong number of arguments», замер 17), а библиотечная работает и экономит
     *  round-trip на каждой строке. Несмежное выделение всё равно требует по вызову
     *  на блок — см. PlaylistEditor::removalBlocks().
     */
    virtual void removePlaylistPositions(const QString &name, int firstRow, int lastRow);

    // -- playback modes -----------------------------------------------------
    virtual void setRepeat(bool on);
    virtual void setRandom(bool on);
    virtual void setSingle(bool on);
    virtual void setConsume(bool on);

    virtual void toggleRepeat();
    virtual void toggleRandom();
    virtual void toggleSingle();
    virtual void toggleConsume();

    /// Toggle mute: remembers the last non-zero volume.
    virtual void muteToggle();

    /** @brief Теги трэка по точному URI из базы — для окна «Song Info».
     *
     *  Синхронная версия, блокирует GUI-поток. Для нового кода используйте
     *  requestSongForUri() + сигнал songForUriReady.
     */
    [[nodiscard]] std::optional<SongEntry> songForUri(const QString &uri) const;

    /** @brief Асинхронно запросить теги трэка по URI.
     *
     *  Результат придёт через сигнал songForUriReady().
     */
    virtual void requestSongForUri(const QString &uri);

    /** @brief Теги играющего сейчас трэка (`currentsong`).
     *
     *  Синхронная версия, блокирует GUI-поток. Для нового кода используйте
     *  requestCurrentSong() + сигнал currentSongReady.
     */
    virtual std::optional<SongEntry> currentSong() const;

    /** @brief Асинхронно запросить текущий трэк.
     *
     *  Результат придёт через сигнал currentSongReady().
     */
    virtual void requestCurrentSong();

    // -- статистика сервера (окно «Server Information») ----------------------
    /** @brief Схемы, которые сервер умеет открывать как URL (`urlhandlers`).
     *
     *  Синхронная версия. Для нового кода используйте requestUrlSchemes() + сигнал.
     */
    virtual QStringList urlSchemes() const;

    /** @brief Асинхронно запросить список URL-схем сервера.
     *  Результат придёт через сигнал urlSchemesReady(). */
    virtual void requestUrlSchemes();

    /** @brief MPD music_directory из команды `config`.
     *
     *  Позволяет найти локальные обложки без ручной настройки.
     *  Синхронная версия. Для нового кода используйте requestMusicDirectory().
     */
    [[nodiscard]] virtual std::optional<QString> musicDirectory() const;

    /** @brief Асинхронно запросить music_directory сервера.
     *  Результат придёт через сигнал musicDirectoryReady(). */
    virtual void requestMusicDirectory();

    /** @brief Теги, включённые на сервере (`tagtypes`).
     *
     *  Синхронная версия. Для нового кода используйте requestSupportedTags().
     */
    virtual QVector<enum mpd_tag_type> supportedTags() const;

    /** @brief Асинхронно запросить список включённых тегов сервера.
     *  Результат придёт через сигнал supportedTagsReady(). */
    virtual void requestSupportedTags();

    /** @brief Значения тега с числом песен и временем (`count … group`).
     *  Синхронная версия. Для нового кода используйте requestGroupedCount(). */
    [[nodiscard]] virtual QVector<TagGroupStat> groupedCount(
        enum mpd_tag_type groupTag,
        const QVector<MpdTagConstraint> &constraints) const;

    /** @brief Асинхронно запросить значения тега с числом песен и временем.
     *  Результат придёт через сигнал groupedCountReady(); после чего
     *  cachedGroupedCount()/cachedGroupedTag()/cachedGroupedConstraints()
     *  содержат актуальные данные. */
    virtual void requestGroupedCount(enum mpd_tag_type groupTag,
                                     const QVector<MpdTagConstraint> &constraints);

    /** @brief Результат последнего async groupedCount. */
    QVector<TagGroupStat> cachedGroupedCount() const { return cachedGroupedCount_; }
    enum mpd_tag_type cachedGroupedTag() const { return cachedGroupedTag_; }
    QVector<MpdTagConstraint> cachedGroupedConstraints() const { return cachedGroupedConstraints_; }

    /** @brief Последний результат async songsForConstraints. */
    QVector<DbSong> cachedSongsForConstraints() const { return cachedSongsForConstraints_; }

    /** @brief Трэки базы под ограничениями — содержимое правой панели Database.
     *
     *  Окно обязательно: группа «Various Artists» бывает в сотни строк, а ответ
     *  читается целиком. Сортировка — на стороне вызывающего (MPD умеет только
     *  одну колонку за запрос). Пустой список ограничений сервер отвергает
     *  («Incorrect number of filter arguments») — это no-op, как и пустой findadd.
     */
    [[nodiscard]] virtual QVector<DbSong> songsForConstraints(
        const QVector<MpdTagConstraint> &constraints,
        int limit = kDatabaseTrackWindow) const;

    /** @brief Асинхронно запросить трэки базы под ограничениями.
     *  Результат придёт через сигнал songsForConstraintsReady(); после чего
     *  cachedSongsForConstraints() содержит актуальные данные. */
    virtual void requestSongsForConstraints(
        const QVector<MpdTagConstraint> &constraints,
        int limit = kDatabaseTrackWindow);

    // -- серверные настройки: fading, выходы, ReplayGain ---------------------
    /** @brief Выходные устройства сервера (`outputs`); пусто вне соединения.
     *  Синхронная версия. Для нового кода используйте requestOutputs(). */
    [[nodiscard]] virtual QVector<MpdOutput> outputs() const;

    /** @brief Асинхронно запросить список выходов.
     *  Результат придёт через сигнал outputsReady(); после чего cachedOutputs()
     *  содержит актуальные данные (читайте на GUI-потоке). */
    virtual void requestOutputs();

    /** @brief Последний кэшированный список выходов (из async requestOutputs). */
    QVector<MpdOutput> cachedOutputs() const { return cachedOutputs_; }

    /** @brief Включить или выключить выход.
     *
     *  По идентификатору, а не по имени: имена дублируются (несколько «null output»
     *  в конфигурации — норма), уникален только id. Состояние сервер меняет сам,
     *  локальной копии у нас нет.
     */
    virtual void setOutputEnabled(int id, bool on);

    /** @brief Текущий crossfade из статуса; -1 вне соединения (0 — это «выключен»).
     *
     *  Возврат int, а не unsigned: различать «ноль секунд» и «нет ответа» обязательно.
     */
    [[nodiscard]] virtual int crossfadeSeconds();

    /// Установить crossfade в секундах; 0 выключает (команда `crossfade`).
    virtual void setCrossfade(int seconds);

    /** @brief Режим ReplayGain сервера (`replay_gain_status`) как значение
     *  enum mpd_replay_gain_mode: Off/Track/Album/Auto — индексы выпадающего списка.
     *  -1 вне соединения либо при неизвестном режиме.
     *  Синхронная версия. Для нового кода используйте requestReplayGainMode(). */
    [[nodiscard]] virtual int replayGainMode();

    /** @brief Асинхронно запросить режим ReplayGain.
     *  Результат придёт через сигнал replayGainModeReady(). */
    virtual void requestReplayGainMode();

    /// Установить режим ReplayGain (значение enum mpd_replay_gain_mode).
    virtual void setReplayGainMode(int mode);

    // -- database management -------------------------------------------------
    /** @brief Trigger a database update (rescan for new/changed files).
     *
     *  Runs on a worker MPD connection; emits databaseUpdateStarted() when done.
     */
    virtual void updateDatabase();

    /** @brief Trigger a full database rescan.
     *
     *  Requires libmpdclient ≥ 2.12 / MPD ≥ 0.20.  Falls back to update
     *  when the command is not available.
     *
     *  Runs on a worker MPD connection; emits databaseUpdateStarted(isRescan=true)
     *  when done.
     */
    virtual void rescanDatabase();

protected:
    // Cached async results (written on GUI thread in watcher callbacks).
    QVector<MpdOutput> cachedOutputs_;
    QVector<TagGroupStat> cachedGroupedCount_;
    enum mpd_tag_type cachedGroupedTag_ = MPD_TAG_ARTIST;
    QVector<MpdTagConstraint> cachedGroupedConstraints_;

    /// Result of the last async requestSongsForConstraints().
    QVector<DbSong> cachedSongsForConstraints_;

private:
    /** @brief Идентификатор трэка в очереди по точному совпадению URI.
     *  @returns songid или -1, если трэка в очереди нет (и вне соединения).
     */
    int queueSongIdForUri(const QString &uri) const;

    Connection *conn_ = nullptr;
};

