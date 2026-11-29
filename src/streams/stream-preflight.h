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
class QString;

/// Имена проверок для verdictOf().
inline constexpr auto kCheckRadioBrowserApi = "radio-browser-api";
inline constexpr auto kCheckGit = "git";
inline constexpr auto kCheckM3uRepo = "m3u-repo";

/// Ставит в @p runner набор проверок, нужных для обновления каталога.
/// @param apiBaseUrl  база radio-browser API (пусто — источник не настроен)
/// @param m3u         каталог M3U, nullptr — источник выключен
/// @param clonePresent есть ли уже клон на диске (меняет приговор git-remote:
///                    без сети скан локальных файлов всё ещё возможен)
void addStreamRefreshChecks(PreflightRunner &runner, const QString &apiBaseUrl,
                            LocalM3uCatalog *m3u, bool clonePresent);
