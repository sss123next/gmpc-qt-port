/**
 * @file mpd-server-reads.cpp
 * @brief Разбор ответов `stats`, `tagtypes`, `urlhandlers`, `decoders`, `commands`,
 *        `notcommands`, `listpartitions`, `lsinfo` и `count … group` поверх сырого handle.
 *
 * Отсюда у каждого читателя две непреложные правила: дочитывать ответ до конца (иначе
 * соединение падает в MPD_ERROR_STATE, который не лечится ничем) и не снимать
 * error-state — это привилегия владельца handle, который знает, куда сообщить об
 * отказе: GUI-поток в Connection::commandFailed, фоновый worker — в свой сигнал.
 */

#include "mpd-server-reads.h"

#include <mpd/client.h>

#include <QByteArray>

namespace {

/// Текст ошибки соединения, **не снимая** error-state.
QString peekError(struct mpd_connection *conn)
{
    const enum mpd_error code = mpd_connection_get_error(conn);
    if (code == MPD_ERROR_SUCCESS)
        return {};

    QString message = QString::fromUtf8(mpd_connection_get_error_message(conn));
    // get_server_error() валиден только для MPD_ERROR_SERVER — вне его он утверждает
    // ассертом.
    if (code == MPD_ERROR_SERVER) {
        message = QStringLiteral("MPD error %1: %2")
                      .arg(static_cast<int>(mpd_connection_get_server_error(conn)))
                      .arg(message);
    }
    return message;
}

/// Первая ошибка важнее последующих: снимок идёт несколькими командами подряд.
void setError(QString *out, const QString &text)
{
    if (out != nullptr && out->isEmpty() && !text.isEmpty())
        *out = text;
}

QString noConnection()
{
    return QStringLiteral("MPD: no connection");
}

/// Освобождает mpd_stats на любом выходе из блока — в т.ч. по раннему return.
struct StatsGuard {
    struct mpd_stats *s;
    ~StatsGuard() { if (s != nullptr) mpd_stats_free(s); }
};

/** @brief Значение пары без кавычек MPD.
 *
 *  Сервер заключает в кавычки пустую строку (и значения со спецсимволами) и
 *  экранирует внутри `\`/`"`. Кавычки — часть протокола, а не тега: без разбора
 *  артист «» стал бы отдельной группой с именем из двух кавычек.
 */
QString unquoteMpdValue(const char *raw)
{
    if (!raw)
        return {};
    const QByteArray v(raw);
    if (v.size() < 2 || !v.startsWith('"') || !v.endsWith('"'))
        return QString::fromUtf8(v);

    QByteArray out;
    for (int i = 1; i + 1 < v.size(); ++i) {
        const char c = v.at(i);
        if (c == '\\' && i + 2 < v.size())
            out.append(v.at(++i));
        else
            out.append(c);
    }
    return QString::fromUtf8(out);
}

} // namespace

namespace mpdread {

QString drain(mpd_connection *conn)
{
    if (conn == nullptr)
        return noConnection();

    // Всегда дочитываем ответ, а не только при ошибке: недочитанный ответ — единственная
    // причина безвозвратного MPD_ERROR_STATE (замеры rf_probe.c). На уже прочитанном или
    // не начатом ответе mpd_response_finish() — no-op.
    mpd_response_finish(conn);

    const QString message = peekError(conn);
    if (!message.isEmpty())
        mpd_connection_clear_error(conn);
    return message;
}

bool groupedCount(mpd_connection *conn, enum mpd_tag_type groupTag,
                  const QVector<MpdTagConstraint> &constraints,
                  QVector<TagGroupStat> &rows,
                  const std::function<bool()> &stop, QString *error)
{
    if (conn == nullptr) {
        setError(error, noConnection());
        return false;
    }

    // `group` — единственный способ получить объёмы всех значений одним ответом.
    if (!mpd_count_db_songs(conn)) {
        setError(error, peekError(conn));
        return false;
    }

    for (const MpdTagConstraint &c : constraints) {
        const QByteArray value = c.value.toUtf8();
        if (!mpd_search_add_tag_constraint(conn, MPD_OPERATOR_DEFAULT, c.tag,
                                           value.constData())) {
            mpd_search_cancel(conn);   // черновик запроса, error-state не остаётся
            setError(error, peekError(conn));
            return false;
        }
    }

    if (!mpd_search_add_group_tag(conn, groupTag)) {
        mpd_search_cancel(conn);
        setError(error, peekError(conn));
        return false;
    }
    if (!mpd_search_commit(conn)) {
        setError(error, peekError(conn));
        return false;
    }

    // Имя групповой пары — имя тега (libmpdclient отрезает двоеточие); остальные
    // поля относятся к последней встреченной группе и приходят после неё.
    const QByteArray groupName(mpd_tag_name(groupTag));
    TagGroupStat current;
    bool pending = false;

    while (struct mpd_pair *pair = mpd_recv_pair(conn)) {
        const QByteArray name(pair->name ? pair->name : "");
        if (name == groupName) {
            if (pending)
                rows.append(current);
            current = TagGroupStat{};
            current.value = unquoteMpdValue(pair->value);
            pending = true;
            // Здесь же опрашивается и отмена, и прогресс: новая группа — единственная
            // граница, на которой читатель знает, сколько значений уже набралось.
            if (stop && stop()) {
                mpd_return_pair(conn, pair);
                // Отмена — не ошибка: error остаётся пустой. Ответ при этом брошен
                // недочитанным, и drain() честно вернёт MPD_ERROR_STATE — соединение
                // отменяющей стороне всё равно остаётся только закрыть.
                return false;
            }
        } else if (pending && name == "songs") {
            current.songs = pair->value ? QByteArray(pair->value).toInt() : 0;
        } else if (pending && name == "playtime") {
            current.playTimeSec =
                pair->value ? static_cast<quint64>(QByteArray(pair->value).toULongLong()) : 0;
        }
        mpd_return_pair(conn, pair);
    }

    if (pending)
        rows.append(current);

    // Конец списка и ошибка — одно и то же `mpd_recv_pair() == NULL`, поэтому ответ
    // держим в локальной переменной: через `error == nullptr` об отказе не узнать.
    const QString readError = peekError(conn);
    setError(error, readError);
    return readError.isEmpty();
}

QVector<enum mpd_tag_type> tagTypes(mpd_connection *conn, QString *error)
{
    QVector<enum mpd_tag_type> out;
    if (conn == nullptr) {
        setError(error, noConnection());
        return out;
    }

    // `list tagtypes` — только включённые теги; имя разбираем тем же парсером, что и
    // сервер в своих ответах (регистр не наш).
    if (!mpd_send_list_tag_types(conn)) {
        setError(error, peekError(conn));
        return out;
    }
    while (struct mpd_pair *pair = mpd_recv_tag_type_pair(conn)) {
        const enum mpd_tag_type tag =
            pair->value ? mpd_tag_name_parse(pair->value) : MPD_TAG_UNKNOWN;
        if (tag != MPD_TAG_UNKNOWN && !out.contains(tag))
            out << tag;
        mpd_return_pair(conn, pair);
    }
    setError(error, peekError(conn));
    return out;
}

QStringList urlHandlers(mpd_connection *conn, QString *error)
{
    QStringList out;
    if (conn == nullptr) {
        setError(error, noConnection());
        return out;
    }

    if (!mpd_send_list_url_schemes(conn)) {
        setError(error, peekError(conn));
        return out;
    }
    while (struct mpd_pair *pair = mpd_recv_url_scheme_pair(conn)) {
        const QString scheme = pair->value ? QString::fromUtf8(pair->value) : QString();
        if (!scheme.isEmpty() && !out.contains(scheme))
            out << scheme;
        mpd_return_pair(conn, pair);
    }
    setError(error, peekError(conn));
    return out;
}

std::optional<ServerStats> serverStats(mpd_connection *conn, QString *error)
{
    if (conn == nullptr) {
        setError(error, noConnection());
        return std::nullopt;
    }

    struct mpd_stats *raw = mpd_run_stats(conn);
    if (raw == nullptr) {
        setError(error, peekError(conn));
        return std::nullopt;
    }
    const StatsGuard guard{raw};

    ServerStats out;
    // Версия из приветствия сервера («OK MPD 0.25.6») — то же, что показывал оригинал
    // через mpd_server_get_version(). В самом ответе `stats` её нет.
    if (const unsigned *v = mpd_connection_get_server_version(conn))
        out.version = QStringLiteral("%1.%2.%3").arg(v[0]).arg(v[1]).arg(v[2]);

    out.uptimeSec     = mpd_stats_get_uptime(raw);
    out.playtimeSec   = mpd_stats_get_play_time(raw);
    out.dbPlaytimeSec = mpd_stats_get_db_play_time(raw);
    // `db_update` — unix-время последней переиндексации. Сервер, который базу ещё
    // не сканировал, отдаёт ноль; отличить «ни разу» от «не сообщил» нечем.
    out.dbUpdatedSec  = static_cast<qint64>(mpd_stats_get_db_update_time(raw));
    // Аксессоры отдают unsigned long; в int кладём осознанно — миллиарда песен не бывает.
    out.artists       = static_cast<int>(mpd_stats_get_number_of_artists(raw));
    out.albums        = static_cast<int>(mpd_stats_get_number_of_albums(raw));
    out.songs         = static_cast<int>(mpd_stats_get_number_of_songs(raw));

    // Отдельная команда: в ответе `stats` схем нет, а окну они нужны той же строкой.
    out.urlHandlers = urlHandlers(conn, error);
    return out;
}

QVector<MpdDecoder> decoders(mpd_connection *conn, QString *error)
{
    QVector<MpdDecoder> out;
    if (conn == nullptr) {
        setError(error, noConnection());
        return out;
    }

    // Обёртки над `decoders` в libmpdclient 2.24 нет, поэтому читаем пары сырьём.
    // Группа не размечена ничем, кроме начала: `plugin:` открывает декодер, а
    // `suffix`/`mime_type` дописываются в последний открытый, пока не пришёл следующий.
    if (!mpd_send_command(conn, "decoders", nullptr)) {
        setError(error, peekError(conn));
        return out;
    }
    while (struct mpd_pair *pair = mpd_recv_pair(conn)) {
        const QLatin1String name(pair->name ? pair->name : "");
        const QString value = pair->value ? QString::fromUtf8(pair->value) : QString();
        if (name == QLatin1String("plugin")) {
            out.append(MpdDecoder{value, {}, {}});
        } else if (!out.isEmpty()) {
            if (name == QLatin1String("suffix"))
                out.last().suffixes << value;
            else if (name == QLatin1String("mime_type"))
                out.last().mimeTypes << value;
        }
        mpd_return_pair(conn, pair);
    }
    setError(error, peekError(conn));
    return out;
}

QStringList commandNames(mpd_connection *conn, bool allowed, QString *error)
{
    QStringList out;
    if (conn == nullptr) {
        setError(error, noConnection());
        return out;
    }

    const bool sent = allowed ? mpd_send_allowed_commands(conn)
                              : mpd_send_disallowed_commands(conn);
    if (!sent) {
        setError(error, peekError(conn));
        return out;
    }
    while (struct mpd_pair *pair = mpd_recv_command_pair(conn)) {
        const QString name = pair->value ? QString::fromUtf8(pair->value) : QString();
        if (!name.isEmpty())
            out << name;
        mpd_return_pair(conn, pair);
    }
    setError(error, peekError(conn));
    return out;
}

QStringList partitions(mpd_connection *conn, QString *error)
{
    QStringList out;
    if (conn == nullptr) {
        setError(error, noConnection());
        return out;
    }

    if (!mpd_send_listpartitions(conn)) {
        setError(error, peekError(conn));   // сервер старше 0.23: команды нет
        return out;
    }
    while (struct mpd_partition *part = mpd_recv_partition(conn)) {
        if (const char *name = mpd_partition_get_name(part))
            out << QString::fromUtf8(name);
        mpd_partition_free(part);
    }
    setError(error, peekError(conn));
    return out;
}

QString currentPartition(mpd_connection *conn, QString *error)
{
    if (conn == nullptr) {
        setError(error, noConnection());
        return {};
    }

    struct mpd_status *st = mpd_run_status(conn);
    if (st == nullptr) {
        setError(error, peekError(conn));
        return {};
    }

    QString name;
    // Поля `partition` в статусе нет до 0.23 — тогда это пустая строка, а не «default».
    if (const char *part = mpd_status_get_partition(st))
        name = QString::fromUtf8(part);
    mpd_status_free(st);
    setError(error, peekError(conn));
    return name;
}

bool dbFiles(mpd_connection *conn, int limit, QStringList &files, QString *error)
{
    if (conn == nullptr) {
        setError(error, noConnection());
        return false;
    }

    // Голое `listall` (NULL у mpd_send_command означает конец аргументов, а не пустую
    // строку-аргумент) — обход индекса от корня, рекурсивно и одним ответом. Спускаться
    // по `lsinfo` самому значит платить round trip за каждый уровень дерева.
    if (!mpd_send_list_all(conn, nullptr)) {
        setError(error, peekError(conn));
        return false;
    }

    for (;;) {
        struct mpd_entity *entity = mpd_recv_entity(conn);
        if (entity == nullptr)
            break;   // ответ дочитан либо сервер ошибся — различим ниже по mpd_error

        // Каталоги нас не интересуют: рекурсию делает сервер, до файла он дойдёт сам.
        if (mpd_entity_get_type(entity) == MPD_ENTITY_TYPE_SONG)
            if (const struct mpd_song *song = mpd_entity_get_song(entity))
                if (const char *uri = mpd_song_get_uri(song))
                    files << QString::fromUtf8(uri);
        mpd_entity_free(entity);

        // Хватит: нужны пару реальных URI, а не база целиком. Обрыв намеренный —
        // ответ остаётся недопитанным, и вторая команда на handle уже не уйдёт; по
        // этой ветке выборка собрана, поэтому её и не отправляют.
        if (files.size() >= limit)
            return true;
    }

    // Сюда приходят и пустые базы: это не отказ, а ответ («файлов нет»), он годится
    // для вывода о локальности.
    const QString message = peekError(conn);
    if (!message.isEmpty()) {
        setError(error, message);
        return false;
    }
    return true;
}

} // namespace mpdread
