#pragma once

/**
 * @file stream-meta.h
 * @brief Разбор того, что MPD реально сообщает о живом потоке.
 *
 * Набор данных о стриме урезан: весь ICY StreamTitle приходит одним тегом
 * `Title` (Artist и Album отсутствуют как класс — проверено на живом MPD),
 * а `status` отдаёт только битрейт и формат декодированного вывода, без имени
 * кодека. Отсюда три помощника: распознать поток, разобрать StreamTitle и
 * достать имя кодека из тех данных, что станция передаёт сама.
 */

#include <QString>

struct SongEntry;

namespace StreamMeta {

/** @brief Сетевые схемы, которыми станция отдаёт звук (в т.ч. icy/mms,
 *  доходящие из m3u-плейлистов). */
bool isStreamUri(const QString &uri);

/** @brief Разобрать ICY StreamTitle вида «Artist - Track».
 *
 *  MPD складывает весь StreamTitle в `Title`, поэтому Artist остаётся пустым
 *  и ни кэш (`lyrics:artist:title`), ни онлайновые провайдеры не могут ничего
 *  найти. Делим по первому разделителю — заголовок с дефисом внутри
 *  («Bohemian Rhapsody - Remastered») теряет в точности ту же часть, что и
 *  любой другой клиент.
 *
 *  Заполненные теги не трогаем; без разделителя с обеих сторон тоже.
 *  @returns true, если поля изменены.
 */
bool splitStreamTitle(SongEntry &song);

/** @brief Имя кодека из URL: токен в пути или параметрах — `/aac-128`,
 *  `radio.mp3`, `;type=audio/ogg`. Не найден — пустая строка, без догадок по
 *  частоте дискретизации. */
QString codecFromUri(const QString &uri);

/** @brief Имя кодека из названия станции (ICY `Name`): станции пишут формат
 *  в скобках — «Radio Paradise (128k aac)». Сначала скобки, затем всё имя. */
QString codecFromStationName(const QString &name);

} // namespace StreamMeta
