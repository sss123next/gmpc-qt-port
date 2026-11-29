#pragma once

/**
 * @file stream-preflight.h
 * @brief Предпроверка обновления базы стримов: чем его вообще делать.
 *
 * Обновление висит на двух независимых источниках (radio-browser API и git
 * с каталогом M3U) и на одной внешней программе — git.  Проверяем каждый
 * источник отдельно: «сети нет вообще» и «radio-browser лежит» — разные
 * новости для пользователя и разные последствия.
 *
 * Проверки регистрируются в PreflightRunner; каркас в core о стримах ничего
 * не знает, а имена ниже — единственное, чем от этот отчёт отличает источник.
 */

#include "core/preflight.h"

class LocalM3uCatalog;

/// Имена проверок для verdictOf().
inline constexpr auto kCheckRadioBrowserApi = "radio-browser-api";
inline constexpr auto kCheckGit = "git";
inline constexpr auto kCheckM3uRepo = "m3u-repo";

/// Имя проверки одного репозитория: «m3u-repo-junguler».  Реестр источников
/// диктует и число проверок — «GitHub не отвечает по одному адресу» не должен
/// вычёркивать каталоги, которые отвечают.
inline QString m3uRepoCheckName(const QString &name)
{
    return QString::fromLatin1(kCheckM3uRepo) + QLatin1Char('-') + name;
}

/// Ставит в @p runner набор проверок, нужных для обновления каталога.
/// @param apiBaseUrl  база radio-browser API (пусто — источник не настроен)
/// @param m3u         каталог M3U, nullptr — источник выключен; на каждый его
///                    клон приходится своя проверка, и наличие клона на диске
///                    меняет приговор именно там: без сети скан того, что
///                    лежит, всё ещё возможен.
/// @param only        если непусто — только эти имена проверок. Проверка git
///                    добавляется в любом случае: она синхронная и дешёвая, а
///                    без неё регистр отметит каждый репозиторий Skipped —
///                    «Test» обязан ответить, а не промолчать.
void addStreamRefreshChecks(PreflightRunner &runner, const QString &apiBaseUrl,
                            LocalM3uCatalog *m3u, const QStringList &only = {});
