#pragma once

/**
 * @file mpd-server-reads.h
 * @brief Разбор ответов сервера о самом себе и агрегатов по тегам поверх сырого handle.
 *
 * libmpdclient не потокобезопасна: одно соединение обслуживает один поток. GUI-потоку
 * служит Connection, фоновым загрузкам — собственный handle того же сервера. Два
 * парсера одной команды разошлись бы в мелочах (кавычки MPD в значениях тегов, граница
 * группы в `decoders`), поэтому разбор живёт здесь, а транспорт выбирает вызывающий.
 *
 * Readers **не трогают error-state**: дочитывают ответ и оставляют ошибку на соединении.
 * Снимает её владелец handle — `Connection::ResponseScope` либо drain() ниже. Иначе
 * окно браузера потеряло бы и сообщение об отказе команды, и переподключение.
 */

#include <mpd/tag.h>

#include <functional>
#include <optional>

#include <QString>
#include <QStringList>
#include <QVector>

#include "core/mpd-commands.h"   // ServerStats, MpdDecoder, TagGroupStat, MpdTagConstraint

struct mpd_connection;

namespace mpdread {

/** @brief Дочитать ответ и снять error-state с сырого handle.
 *  @return текст ошибки либо пусто, если сервер не ошибся.
 *
 *  Нужен владельцу соединения вне GUI-потока: Connection проделывает это своим
 *  ResponseScope, и дважды снимать одну ошибку нельзя — второй снимок уже чужой.
 */
QString drain(mpd_connection *conn);

/** @brief Значения тега с числом песен и временем — одним ответом (`count … group`).
 *  @param rows    сюда кладутся группы; вызывающий очищает список сам
 *  @param stop    опрашивается на каждой новой группе, пустой — читать до конца.
 *                 True — прервать чтение; на нём же считают прочитанное для прогресса.
 *  @param error   сюда ляжет текст отказа (может быть nullptr)
 *  @return false, если чтение прервано или сервер ошибся: `rows` тогда — прочитанное
 *          до обрыва, а соединение годится только на закрытие (недочитанный ответ
 *          leaves MPD_ERROR_STATE, который ничем не лечится).
 */
bool groupedCount(mpd_connection *conn, enum mpd_tag_type groupTag,
                  const QVector<MpdTagConstraint> &constraints,
                  QVector<TagGroupStat> &rows,
                  const std::function<bool()> &stop, QString *error);

/// Включённые на сервере теги (`tagtypes`) — вариант списка вместо номера тега.
QVector<enum mpd_tag_type> tagTypes(mpd_connection *conn, QString *error);

/// Схемы, которые сервер открывает как URL (`urlhandlers`).
QStringList urlHandlers(mpd_connection *conn, QString *error);

/** @brief Снимок `stats` вместе с версиями и схемами.
 *  @returns nullopt, если сервер на `stats` не ответил (схемы тогда не запрашиваются).
 *
 *  `urlhandlers` — отдельная команда: в ответе `stats` её нет, а окну нужен один снимок.
 */
std::optional<ServerStats> serverStats(mpd_connection *conn, QString *error);

/// Декодеры сервера (`decoders`) — чем он вообще умеет декодировать.
QVector<MpdDecoder> decoders(mpd_connection *conn, QString *error);

/// `commands` (разрешённые этому соединению) либо `notcommands` (запрещённые).
QStringList commandNames(mpd_connection *conn, bool allowed, QString *error);

/// Партиции сервера (`listpartitions`, MPD 0.23+); пусто — команда неизвестна или закрыта.
QStringList partitions(mpd_connection *conn, QString *error);

/// Партиция этого соединения (`status partition`); пусто — сервер старше 0.23.
QString currentPartition(mpd_connection *conn, QString *error);

/** @brief Несколько файловых URI из `listall` — что сервер вообще считает своей музыкой.
 *  @param limit  сколько файлов собрать, дальше чтение обрывается намеренно
 *  @param files  сюда ложатся URI (не более `limit`), потоки `http://…` тоже
 *  @param error  сюда — текст отказа сервера (может быть nullptr)
 *  @return false только на отказе сервера; при намеренном обрыве тоже true, но
 *          вторая команда на этом handle не отошлётся — ответ оставлен недопитанным.
 *
 *  `config`, единственный источник `music_directory`, требует PERMISSION_ADMIN
 *  (mpd/src/command/AllCommands.cxx:85) и на соединении без пароля отказывает, так что
 *  за файлами идут сюда: `listall` и `lsinfo` стоят в PERMISSION_READ (:110, :125),
 *  т.е. доступны ровно там, где доступен `stats`.
 *
 *  Оговорка, измеренная на MPD 0.25.0: `listall` и `lsinfo` перечисляют **индекс**, а не
 *  файловое дерево. Файл, не попавший в базу, команда не отдаёт (`add` тем же URI
 *  отвечает «No such directory»), свежесложенный появляется только после `update`.
 *  Значит пустой ответ — это «база пуста или её перестраивают», а не «плеер не здесь».
 *
 *  Выборка — начало обхода индекса, а не случайная раздача: у библиотеки, половина
 *  которой лежит на неотмонтированном диске, первые файлы могут быть с той половины,
 *  которая смонтирована.
 */
bool dbFiles(mpd_connection *conn, int limit, QStringList &files, QString *error);

} // namespace mpdread
