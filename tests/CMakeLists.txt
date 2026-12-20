# ── Test suite for gmpc-qt ────────────────────────────────────────────────────
# Uses doctest (header-only) + trompeloeil (header-only mocks).
# Each test is a separate executable (no shared main).

# All test targets inherit the single-source-of-truth version string.
add_compile_definitions(GMPC_QT_VERSION="${PROJECT_VERSION}")

find_package(doctest REQUIRED)
find_package(trompeloeil REQUIRED)

# ── Helper: add a single test ─────────────────────────────────────────────────
function(add_qt_test name target_lib)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE
        Qt6::Core
        Qt6::Gui
        Qt6::Widgets
        Qt6::Test
        ${target_lib}
    )
    doctest_register_test(${name})
endfunction()

# ── Core library (alias: collect all sources into an OBJECT lib) ──────────────
# We reuse the existing sources but compile them into a convenience library
# so tests can link against them without building the main gmpc-qt binary.

add_library(testcore OBJECT
    ${CMAKE_SOURCE_DIR}/src/core/config.cpp
    ${CMAKE_SOURCE_DIR}/src/core/connection.cpp
    ${CMAKE_SOURCE_DIR}/src/core/connection-target.cpp
    ${CMAKE_SOURCE_DIR}/src/core/media-source.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mpd-error.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mpd-endpoint.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mpd-commands.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mpd-server-reads.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mpd-process.cpp
    ${CMAKE_SOURCE_DIR}/src/core/host-affinity.cpp
    ${CMAKE_SOURCE_DIR}/src/core/server-info-loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/player-locality.cpp
    ${CMAKE_SOURCE_DIR}/src/core/idle-watcher.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mpd-env.cpp
    ${CMAKE_SOURCE_DIR}/src/core/search-engine.cpp
    ${CMAKE_SOURCE_DIR}/src/core/playlist-model.cpp
    ${CMAKE_SOURCE_DIR}/src/core/track-key.cpp
    ${CMAKE_SOURCE_DIR}/src/core/queue-diff.cpp
    ${CMAKE_SOURCE_DIR}/src/core/queue-sync.cpp
    ${CMAKE_SOURCE_DIR}/src/core/stream-meta.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/music-database-model.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/file-system-model.cpp
    # Общий слой намерений нужен и браузерным тестам, и меню очереди: он линкуется с
    # testcore, а не копируется в каждый тестовый исполняемый файл.
    ${CMAKE_SOURCE_DIR}/src/browsers/browser-intent.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/log.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/mem.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/browser-widget.h
)
target_include_directories(testcore PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(testcore PUBLIC Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Concurrent Qt6::Network PkgConfig::LIBMPDCLIENT)

# ── Individual tests ──────────────────────────────────────────────────────────

add_executable(test-log test-log.cpp)
target_link_libraries(test-log PRIVATE testcore doctest::doctest)
target_include_directories(test-log PRIVATE ${CMAKE_SOURCE_DIR}/src)

add_executable(test-config test-config.cpp)
target_link_libraries(test-config PRIVATE testcore Qt6::Widgets doctest::doctest)
target_include_directories(test-config PRIVATE ${CMAKE_SOURCE_DIR}/src)

add_executable(test-playlist-model test-playlist-model.cpp)
target_link_libraries(test-playlist-model PRIVATE testcore Qt6::Widgets Qt6::Test doctest::doctest)
target_include_directories(test-playlist-model PRIVATE ${CMAKE_SOURCE_DIR}/src)

# ── Database browser test (uses trompeloeil mocks) ────────────────────────────

add_executable(test-db-browser test-db-browser.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/database-browser.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/database-track-model.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/column-chooser-dialog.cpp
    # Шапка держит CoverWidget: без менеджера метаданных он не линкуется.
    ${CMAKE_SOURCE_DIR}/src/widgets/cover-widget.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/cover-viewer.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/metadata-manager.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/track-album-resolver.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/tag-reader.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cover-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrdb.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrics-ovh.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/discogs.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/apple-music.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrc-red.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrcmux.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/unison.cpp
)
target_link_libraries(test-db-browser PRIVATE testcore Qt6::Widgets Qt6::Network
    PkgConfig::SQLITE3 PkgConfig::TAGLIB
    doctest::doctest trompeloeil::trompeloeil)
target_include_directories(test-db-browser PRIVATE ${CMAKE_SOURCE_DIR}/src)

# ── Register with CTest ───────────────────────────────────────────────────────
include(CTest)
enable_testing()
add_test(NAME test-log COMMAND test-log)
add_test(NAME test-config COMMAND test-config)
add_test(NAME test-playlist-model COMMAND test-playlist-model)
add_test(NAME test-db-browser COMMAND test-db-browser)

# ── File browser test ─────────────────────────────────────────────────────────

add_executable(test-file-browser test-file-browser.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/file-browser.cpp
)
target_link_libraries(test-file-browser PRIVATE testcore Qt6::Widgets doctest::doctest trompeloeil::trompeloeil)
target_include_directories(test-file-browser PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-file-browser COMMAND test-file-browser)

# ── Search browser test ───────────────────────────────────────────────────────

add_executable(test-search-browser test-search-browser.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/search-browser.cpp
)
target_link_libraries(test-search-browser PRIVATE testcore Qt6::Widgets doctest::doctest trompeloeil::trompeloeil)
target_include_directories(test-search-browser PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-search-browser COMMAND test-search-browser)

# ── Playlist editor test ──────────────────────────────────────────────────────

add_executable(test-playlist-editor test-playlist-editor.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/playlist-editor.cpp
)
target_link_libraries(test-playlist-editor PRIVATE testcore Qt6::Widgets doctest::doctest trompeloeil::trompeloeil)
target_include_directories(test-playlist-editor PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-playlist-editor COMMAND test-playlist-editor)

# ── Preferences dialog test ────────────────────────────────────────────────────

add_executable(test-preferences-dialog test-preferences-dialog.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/preferences-dialog.cpp)
target_link_libraries(test-preferences-dialog PRIVATE testcore Qt6::Widgets doctest::doctest)
target_include_directories(test-preferences-dialog PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-preferences-dialog COMMAND test-preferences-dialog)

# ── Окно «Add URL»: поле адреса и гаснущая на пустоте кнопка Add ───────────
# Транспорт не участвует: окно отдаёт лишь строку, а команду шлёт вызвавший.

add_executable(test-add-url-dialog test-add-url-dialog.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/add-url-dialog.cpp)
target_link_libraries(test-add-url-dialog PRIVATE Qt6::Widgets doctest::doctest)
target_include_directories(test-add-url-dialog PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-add-url-dialog COMMAND test-add-url-dialog)

# ── Выбор колонок очереди: окно и применение раскладки видом ─────────────────

add_executable(test-column-chooser-dialog test-column-chooser-dialog.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/column-chooser-dialog.cpp)
target_link_libraries(test-column-chooser-dialog PRIVATE Qt6::Widgets doctest::doctest)
target_include_directories(test-column-chooser-dialog PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-column-chooser-dialog COMMAND test-column-chooser-dialog)

add_executable(test-current-playlist-columns test-current-playlist-columns.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/current-playlist.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/column-chooser-dialog.cpp)
target_link_libraries(test-current-playlist-columns PRIVATE testcore Qt6::Widgets doctest::doctest)
target_include_directories(test-current-playlist-columns PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-current-playlist-columns COMMAND test-current-playlist-columns)

# ── Low Memory Mode: lifecycle страницы очереди ───────────────────────────────
# BrowserStack обязателен: он двигает onActivate()/onDeactivate(). Без него
# проверка свелась бы к вызову двух слотов руками, минуя решение, когда их звать.

add_executable(test-low-memory test-low-memory.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/current-playlist.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/column-chooser-dialog.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/browser-stack.cpp)
target_link_libraries(test-low-memory PRIVATE testcore Qt6::Widgets doctest::doctest)
target_include_directories(test-low-memory PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-low-memory COMMAND test-low-memory)

# ── Widget tests ──────────────────────────────────────────────────────────────

add_executable(test-volume-widget test-volume-widget.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/volume-widget.cpp)
target_link_libraries(test-volume-widget PRIVATE Qt6::Widgets doctest::doctest)
target_include_directories(test-volume-widget PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-volume-widget COMMAND test-volume-widget)

add_executable(test-progress-slider test-progress-slider.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/progress-slider.cpp)
target_link_libraries(test-progress-slider PRIVATE Qt6::Widgets Qt6::Test doctest::doctest)
target_include_directories(test-progress-slider PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-progress-slider COMMAND test-progress-slider)

add_executable(test-song-info test-song-info.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/song-info.cpp)
target_link_libraries(test-song-info PRIVATE Qt6::Widgets doctest::doctest)
target_include_directories(test-song-info PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-song-info COMMAND test-song-info)

# ── CacheSqlite test ───────────────────────────────────────────────────────────

add_executable(test-cache-sqlite test-cache-sqlite.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp)
target_link_libraries(test-cache-sqlite PRIVATE Qt6::Core Qt6::Gui PkgConfig::SQLITE3 doctest::doctest)
target_include_directories(test-cache-sqlite PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-cache-sqlite COMMAND test-cache-sqlite)

# ── Cover widget test ─────────────────────────────────────────────────────────

add_executable(test-cover-widget test-cover-widget.cpp
    ${CMAKE_SOURCE_DIR}/src/core/config.cpp
    ${CMAKE_SOURCE_DIR}/src/core/stream-meta.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/cover-widget.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cover-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/tag-reader.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/metadata-manager.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/track-album-resolver.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrdb.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrics-ovh.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/discogs.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/apple-music.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrc-red.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrcmux.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/unison.cpp)
target_link_libraries(test-cover-widget PRIVATE Qt6::Widgets Qt6::Network Qt6::Concurrent
    PkgConfig::SQLITE3 PkgConfig::TAGLIB
    doctest::doctest)
target_include_directories(test-cover-widget PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-cover-widget COMMAND test-cover-widget)

# ── DeezerProvider test (contract tests, seam-based) ─────────────────────────

add_executable(test-deezer-provider test-deezer-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/core/config.cpp
    # cover-provider.cpp спрашивает схему у StreamMeta, а testcore сюда не линкуется.
    ${CMAKE_SOURCE_DIR}/src/core/stream-meta.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cover-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/tag-reader.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/discogs.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/apple-music.cpp)
target_link_libraries(test-deezer-provider PRIVATE Qt6::Core Qt6::Gui Qt6::Network Qt6::Concurrent
    PkgConfig::SQLITE3 PkgConfig::TAGLIB
    doctest::doctest)
target_include_directories(test-deezer-provider PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-deezer-provider COMMAND test-deezer-provider)

# ── Tag-Reader fuzz / stress (битые файлы, SQL-инъекция в кеш) ───────────
# Скармливает readEmbeddedCover/readEmbeddedLyrics бинарные данные всех
# возможных форматов, в том числе заведомо битые / злонамеренные.

add_executable(test-tag-reader-fuzz test-tag-reader-fuzz.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/tag-reader.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp)
target_link_libraries(test-tag-reader-fuzz PRIVATE Qt6::Core Qt6::Gui
    PkgConfig::SQLITE3 PkgConfig::TAGLIB
    doctest::doctest)
target_include_directories(test-tag-reader-fuzz PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-tag-reader-fuzz COMMAND test-tag-reader-fuzz)

# ── DiscogsProvider test ────────────────────────────────────────────────────

add_executable(test-discogs-provider test-discogs-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/discogs.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp)
target_link_libraries(test-discogs-provider PRIVATE Qt6::Core Qt6::Gui Qt6::Network
    doctest::doctest)
target_include_directories(test-discogs-provider PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-discogs-provider COMMAND test-discogs-provider)

# ── Парсеры сетевых провайдеров — fuzz / stress (без сети) ────────────────
# Скармливает битые JSON-ответы прямо в onReply() через testInject*() швы.
# Собирает ВСЕ provider-файлы, чтобы сигналы шли в настоящую реализацию.

add_executable(test-provider-parsers test-provider-parsers.cpp
    ${CMAKE_SOURCE_DIR}/src/core/config.cpp
    ${CMAKE_SOURCE_DIR}/src/core/stream-meta.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/discogs.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrdb.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrics-ovh.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cover-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/tag-reader.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/apple-music.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrc-red.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrcmux.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/unison.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp)
target_link_libraries(test-provider-parsers PRIVATE Qt6::Core Qt6::Gui Qt6::Network Qt6::Concurrent
    PkgConfig::SQLITE3 PkgConfig::TAGLIB
    doctest::doctest)
target_include_directories(test-provider-parsers PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-provider-parsers COMMAND test-provider-parsers)

# ── MPD_* environment variable test ───────────────────────────────────────

add_executable(test-mpd-env test-mpd-env.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mpd-env.cpp)
target_link_libraries(test-mpd-env PRIVATE Qt6::Core doctest::doctest)
target_include_directories(test-mpd-env PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-mpd-env COMMAND test-mpd-env)

# ── Данные живых потоков: ICY StreamTitle и имя кодека ───────────────────────

add_executable(test-stream-meta test-stream-meta.cpp
    ${CMAKE_SOURCE_DIR}/src/core/stream-meta.cpp)
target_link_libraries(test-stream-meta PRIVATE Qt6::Core doctest::doctest)
target_include_directories(test-stream-meta PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-stream-meta COMMAND test-stream-meta)

# ── Релиз стрима по трэку: iTunes entity=song → collectionName ──────────────

add_executable(test-track-album-resolver test-track-album-resolver.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/track-album-resolver.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp)
target_link_libraries(test-track-album-resolver PRIVATE
    Qt6::Core Qt6::Network doctest::doctest)
target_include_directories(test-track-album-resolver PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-track-album-resolver COMMAND test-track-album-resolver)

# ── Browser lifecycle (enable on connect / activate on show) ────────────────

add_executable(test-browser-stack test-browser-stack.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/browser-stack.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/browser-widget.h
    # Стек сворачивает страницу и возвращает ядру то, что она отпустила, — отсюда
    # флаг Low Memory Mode (config.cpp) и сам trim (mem.cpp).
    ${CMAKE_SOURCE_DIR}/src/core/config.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/mem.cpp)
target_link_libraries(test-browser-stack PRIVATE Qt6::Widgets doctest::doctest)
target_include_directories(test-browser-stack PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-browser-stack COMMAND test-browser-stack)

# ── Ошибки libmpdclient и имена путей MPD ────────────────────────────────────

add_executable(test-mpd-error test-mpd-error.cpp)
target_link_libraries(test-mpd-error PRIVATE testcore Qt6::Widgets Qt6::Test
    doctest::doctest PkgConfig::LIBMPDCLIENT)
target_include_directories(test-mpd-error PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-mpd-error COMMAND test-mpd-error)

# ── Fuzz / stress тесты протокола MPD (битые пути, коды ошибок, env) ──────

add_executable(test-mpd-fuzz test-mpd-fuzz.cpp)
target_link_libraries(test-mpd-fuzz PRIVATE testcore Qt6::Core Qt6::Widgets Qt6::Test
    doctest::doctest PkgConfig::LIBMPDCLIENT)
target_include_directories(test-mpd-fuzz PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-mpd-fuzz COMMAND test-mpd-fuzz)

# ── Движок поиска (сборка шагов протокола, отмена устаревших ответов) ───────

add_executable(test-search-engine test-search-engine.cpp)
target_link_libraries(test-search-engine PRIVATE testcore Qt6::Widgets Qt6::Test
    doctest::doctest PkgConfig::LIBMPDCLIENT)
target_include_directories(test-search-engine PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-search-engine COMMAND test-search-engine)

# ── Слушатель событий idle (разбор маски, жизненный цикл, живое событие) ────

add_executable(test-idle-watcher test-idle-watcher.cpp)
target_link_libraries(test-idle-watcher PRIVATE testcore Qt6::Core Qt6::Test
    doctest::doctest PkgConfig::LIBMPDCLIENT)
target_include_directories(test-idle-watcher PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-idle-watcher COMMAND test-idle-watcher)

# ── Слияние plchanges и синхронизатор очереди ────────────────────────────────
# Чистые кейсы проходят без сервера; интеграционные включаются переменной
# GMPC_QT_TEST_MPD (сокет), а мутационная — дополнительно GMPC_QT_TEST_MPD_MUTATE
# и требует одноразового сервера: она добавляет и удаляет трэки.

add_executable(test-queue-diff test-queue-diff.cpp)
target_link_libraries(test-queue-diff PRIVATE testcore Qt6::Core Qt6::Test
    doctest::doctest PkgConfig::LIBMPDCLIENT)
target_include_directories(test-queue-diff PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-queue-diff COMMAND test-queue-diff)

# ── Владелец адреса MPD: резолвинг, выбор профиля, переподключение ───────────
# Адрес читается и из QSettings, и из MPD_* — и то, и другое обвязка выносит из
# окружения машины (connection-fixture.h), иначе сохранённый профиль разработчика
# или MPD_HOST из его shell переписывают половину ожиданий. Разрешение проверяется
# без сокета, переподключение — на настоящем: момент «сервера нет» / «сервер есть»
# выбирает тест, дождаться его иначе было бы нечем.

add_executable(test-connection-target test-connection-target.cpp)
target_link_libraries(test-connection-target PRIVATE testcore Qt6::Core
    doctest::doctest PkgConfig::LIBMPDCLIENT)
target_include_directories(test-connection-target PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-connection-target COMMAND test-connection-target)

add_executable(test-connection-reconnect test-connection-reconnect.cpp)
target_link_libraries(test-connection-reconnect PRIVATE testcore Qt6::Core Qt6::Test
    doctest::doctest PkgConfig::LIBMPDCLIENT)
target_include_directories(test-connection-reconnect PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-connection-reconnect COMMAND test-connection-reconnect)
set_tests_properties(test-connection-reconnect PROPERTIES TIMEOUT 180)

# ── Команды двойного клика (7.3): play_path / findadd / load / playlistdelete ─
# Без сервера кейсы лишь сообщают о пропуске; мутационные требуют одноразовый
# сервер — они играют очередь, дописывают трэки и правят сохранённый список.

add_executable(test-browser-activation test-browser-activation.cpp)
target_link_libraries(test-browser-activation PRIVATE testcore Qt6::Core
    doctest::doctest PkgConfig::LIBMPDCLIENT)
target_include_directories(test-browser-activation PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-browser-activation COMMAND test-browser-activation)

# ── Контекстные меню браузеров (7.4): состав меню и локальные пути ──────────
# Меню строится из намерений, поэтому проверяется без MPD: что доступно строке, где
# берётся путь для «открыть папку» и в каком порядке удаляются позиции списка.

add_executable(test-browser-menu test-browser-menu.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/playlist-editor.cpp)
target_link_libraries(test-browser-menu PRIVATE testcore Qt6::Widgets
    doctest::doctest trompeloeil::trompeloeil)
target_include_directories(test-browser-menu PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-browser-menu COMMAND test-browser-menu)

# ── Меню «Server»: один построитель на строку меню и на трей ─────────────────
# Строит QMenu, поэтому требует виджетов и платформенной темы; сборка — offscreen
# (qputenv в самом тесте), MPD не нужен: команды замкнутся на отсутствии handle'а.

add_executable(test-server-menu test-server-menu.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/server-menu.cpp)
target_link_libraries(test-server-menu PRIVATE testcore Qt6::Widgets Qt6::Test
    doctest::doctest trompeloeil::trompeloeil)
target_include_directories(test-server-menu PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-server-menu COMMAND test-server-menu)

# ── M3U raw parser fuzz / edge-case tests ────────────────────────────────────
# Exercises parseContent() with valid M3U, malformed EXTINF tags, binary
# garbage, empty inputs, unicode, and systematic noise.

add_executable(test-m3u-parser test-m3u-parser.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/local-m3u-catalog.cpp)
target_link_libraries(test-m3u-parser PRIVATE testcore
    doctest::doctest)
target_include_directories(test-m3u-parser PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-m3u-parser COMMAND test-m3u-parser)

# ── MpdCommands: addStreamUrl / addUrlSmart ──────────────────────────────────
# MockConnection + MockCommands проверяют ветвление (суффикс плейлиста → load,
# иначе → addid) без реального MPD. addUrlSmart остаётся реальным методом,
# addUrl/addStreamUrl подменены через trompeloeil.
add_executable(test-mpd-commands test-mpd-commands.cpp)
target_link_libraries(test-mpd-commands PRIVATE testcore Qt6::Widgets Qt6::Test
    doctest::doctest trompeloeil::trompeloeil)
target_include_directories(test-mpd-commands PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-mpd-commands COMMAND test-mpd-commands)

# ── Редактор сохранённых списков (7.5): последовательности команд ───────────
# MpdCommands виртуальный, поэтому мок ловит именно то, что панель отправляет серверу;
# ни одно соединение не нужно — команды подменены.

add_executable(test-playlist-editor-commands test-playlist-editor-commands.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/playlist-editor.cpp)
target_link_libraries(test-playlist-editor-commands PRIVATE testcore Qt6::Widgets
    doctest::doctest trompeloeil::trompeloeil)
target_include_directories(test-playlist-editor-commands PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-playlist-editor-commands COMMAND test-playlist-editor-commands)

# ── Страница «Now Playing» (8.1): теги, обложка и приход лирики ─────────────
# Менеджер метаданных не поднимается: без него страница живёт на одних тегах,
# а ответ провайдера подаётся прямо в слот — сеть в кейсах не участвует.
# BrowserStack нужен сквозным кейсам про возврат окна: открыта страница или нет
# решает он, и без него проверка свелась бы к вызову onActivate() руками.

add_executable(test-now-playing test-now-playing.cpp
    ${CMAKE_SOURCE_DIR}/src/browsers/now-playing.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/browser-stack.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/cover-widget.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/cover-viewer.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/metadata-manager.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/track-album-resolver.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/tag-reader.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cover-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrdb.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrics-ovh.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/discogs.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/apple-music.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrc-red.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrcmux.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/unison.cpp)
target_link_libraries(test-now-playing PRIVATE testcore Qt6::Widgets Qt6::Network
    PkgConfig::SQLITE3 PkgConfig::TAGLIB
    doctest::doctest trompeloeil::trompeloeil)
target_include_directories(test-now-playing PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-now-playing COMMAND test-now-playing)

# ── Окно «Song Info» (8.2): теги выбранного трэка и его лирика ───────────────
# Менеджер метаданных в кейсах не поднимается: без него окно живёт на одних тегах,
# а приход текста подаётся прямо в слот. Живой кейс проверяет songForUri по
# GMPC_QT_TEST_MPD — единственный путь достать теги строки.

add_executable(test-song-info-dialog test-song-info-dialog.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/song-info-dialog.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/metadata-manager.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/track-album-resolver.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/tag-reader.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cover-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrdb.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrics-ovh.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/discogs.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/apple-music.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrc-red.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrcmux.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/unison.cpp)
target_link_libraries(test-song-info-dialog PRIVATE testcore Qt6::Widgets
    Qt6::Network PkgConfig::SQLITE3 PkgConfig::TAGLIB
    doctest::doctest trompeloeil::trompeloeil
    PkgConfig::LIBMPDCLIENT)
target_include_directories(test-song-info-dialog PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-song-info-dialog COMMAND test-song-info-dialog)

# ── Окно «Server Information» (8.3): снимок stats и время по значениям тега ──
# Транспорт подменяется наследником MpdCommands — сервер нужен только живому кейсу
# (GMPC_QT_TEST_MPD), который проверяет разбор настоящих `stats` и `list <tag>`.

add_executable(test-server-info-dialog test-server-info-dialog.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/server-info-dialog.cpp)
target_link_libraries(test-server-info-dialog PRIVATE testcore Qt6::Widgets
    doctest::doctest trompeloeil::trompeloeil PkgConfig::LIBMPDCLIENT)
target_include_directories(test-server-info-dialog PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-server-info-dialog COMMAND test-server-info-dialog)

# ── MPRIS `Metadata`: теги трэка в карте внешнего интерфейса ────────────────
# Сбока полей — чистая функция без DBus: сьюту не нужен ни сессионный шина,
# ни сервер, поэтому он идёт первым из тех, что проверяют MPRIS.

add_executable(test-mpris-metadata test-mpris-metadata.cpp
    ${CMAKE_SOURCE_DIR}/src/mpris/metadata-map.cpp)
target_link_libraries(test-mpris-metadata PRIVATE Qt6::Widgets doctest::doctest)
target_include_directories(test-mpris-metadata PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-mpris-metadata COMMAND test-mpris-metadata)

# ── IPC: локальный roundtrip через QLocalSocket ─────────────────────────────
# Не зависит от testcore — только QLocalServer/QLocalSocket, Qt::Test для spy.

add_executable(test-ipc test-ipc.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/ipc.cpp)
target_link_libraries(test-ipc PRIVATE Qt6::Core Qt6::Network Qt6::Test
    doctest::doctest)
target_include_directories(test-ipc PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-ipc COMMAND test-ipc)

# ── Cover load leak stress-test: 100 cycles with real QPixmap ──────────────
# Exercises the full path: CoverWidget → MetadataManager → CoverProvider
# cascade (local file or network fail) → QPixmap decode → render → clear.
# Run under ASan detect_leaks=1.

add_executable(test-cover-load-leak test-cover-load-leak.cpp
    ${CMAKE_SOURCE_DIR}/src/core/config.cpp
    ${CMAKE_SOURCE_DIR}/src/core/stream-meta.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/cover-widget.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/metadata-manager.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/track-album-resolver.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cover-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/tag-reader.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/discogs.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrdb.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrics-ovh.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/apple-music.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrc-red.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrcmux.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/unison.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp)
target_link_libraries(test-cover-load-leak PRIVATE Qt6::Widgets Qt6::Network Qt6::Concurrent
    PkgConfig::SQLITE3 PkgConfig::TAGLIB
    doctest::doctest)
target_include_directories(test-cover-load-leak PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-cover-load-leak COMMAND test-cover-load-leak)

# ── Leak stress-test: 100 track changes through the metadata pipeline ──────
# No network access, no real files — cascade fails fast at every step.
# Run under ASan (detect_leaks=1) to verify zero per-cycle growth.

add_executable(test-metadata-leak test-metadata-leak.cpp
    ${CMAKE_SOURCE_DIR}/src/core/config.cpp
    ${CMAKE_SOURCE_DIR}/src/core/stream-meta.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/metadata-manager.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/track-album-resolver.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cover-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/tag-reader.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/discogs.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrdb.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrics-ovh.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/apple-music.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrc-red.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrcmux.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/unison.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp)
target_link_libraries(test-metadata-leak PRIVATE Qt6::Core Qt6::Gui Qt6::Network Qt6::Concurrent
    PkgConfig::SQLITE3 PkgConfig::TAGLIB
    doctest::doctest)
target_include_directories(test-metadata-leak PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-metadata-leak COMMAND test-metadata-leak)

# ── StreamCache stress / leak test ──────────────────────────────────────────
# 100 cycles of write/read/maintenance through all public methods of StreamCache.
# Run under ASan detect_leaks=1 to verify zero per-cycle growth.

add_executable(test-stream-cache-leak test-stream-cache-leak.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-cache.cpp)
target_link_libraries(test-stream-cache-leak PRIVATE Qt6::Core Qt6::Gui Qt6::Concurrent
    PkgConfig::SQLITE3
    doctest::doctest)
target_include_directories(test-stream-cache-leak PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-stream-cache-leak COMMAND test-stream-cache-leak)

# ── StreamCache concurrency / synchronisation stress tests ───────────────────

add_executable(test-stream-cache-sync test-stream-cache-sync.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-cache.cpp)
target_link_libraries(test-stream-cache-sync PRIVATE Qt6::Core Qt6::Gui Qt6::Concurrent
    PkgConfig::SQLITE3
    doctest::doctest)
target_include_directories(test-stream-cache-sync PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-stream-cache-sync COMMAND test-stream-cache-sync)

# ── StreamCacheValidator unit tests ──────────────────────────────────────────

add_executable(test-stream-cache-validator test-stream-cache-validator.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-cache.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-cache-validator.cpp)
target_link_libraries(test-stream-cache-validator PRIVATE Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Network Qt6::Test
    PkgConfig::SQLITE3
    doctest::doctest)
target_include_directories(test-stream-cache-validator PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-stream-cache-validator COMMAND test-stream-cache-validator)

# ── Каркас предпроверок: порядок, зависимости, тайм-аут ──────────────────────

add_executable(test-preflight test-preflight.cpp
    ${CMAKE_SOURCE_DIR}/src/core/preflight.cpp)
target_link_libraries(test-preflight PRIVATE Qt6::Core
    doctest::doctest)
target_include_directories(test-preflight PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-preflight COMMAND test-preflight)

# ── Предпроверка обновления стримов сквозь настоящий интерфейс ───────────────
# Тот же каркас, но проверенный на живом StreamBrowser: нажатие кнопки, отчёт
# регистра и текст модального диалога. Источники стримов линкуются целиком —
# браузер без них не собирается; внешней сети тест не трогает (см. комментарий
# в самом файле).

add_executable(test-stream-preflight test-stream-preflight.cpp
    ${CMAKE_SOURCE_DIR}/src/core/preflight.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-browser.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-browser-model.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-browser-station-model.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-cache.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-cache-validator.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/radio-browser-api.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/radio-browser-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/station-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/catalog-dump.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/somafm-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/icecast-yp-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/local-m3u-catalog.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-preflight.cpp
)
target_link_libraries(test-stream-preflight PRIVATE testcore
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::Concurrent
    PkgConfig::SQLITE3 doctest::doctest)
target_include_directories(test-stream-preflight PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-stream-preflight COMMAND test-stream-preflight)

# ── Онлайн-поиск стримов: кэш вместо повторного запроса, фильтр снимка ────────
# Источники те же, что у пробы предпроверки: браузер без модуля стримов не
# собирается. Сервер — локальный сокет, поэтому «во внешнюю сеть не ходим»
# здесь не надежда, а свойство конструкции (см. комментарий в самом файле).

add_executable(test-stream-online-search test-stream-online-search.cpp
    ${CMAKE_SOURCE_DIR}/src/core/preflight.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-browser.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-browser-model.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-browser-station-model.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-cache.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-cache-validator.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/radio-browser-api.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/radio-browser-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/station-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/catalog-dump.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/somafm-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/icecast-yp-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/local-m3u-catalog.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-preflight.cpp
)
target_link_libraries(test-stream-online-search PRIVATE testcore
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::Concurrent Qt6::Test
    PkgConfig::SQLITE3 doctest::doctest)
target_include_directories(test-stream-online-search PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-stream-online-search COMMAND test-stream-online-search)
# Проба про гонку читалок заводит снимок в 20000 строк и полтора секунды
# подсматривает в таблицу, пока запоздалый ответ долетит; плюс локальные
# HTTP-серверы с запасом на ответ в 8 с. В норме весь бинарник укладывается в
# секунды — потолок нужен, чтобы зависшая (а не медленная) читалка повесила
# сьют здесь, а не на всю CI-почку без таймаута.
set_tests_properties(test-stream-online-search PROPERTIES TIMEOUT 120)

# ── Вкладка источников стримов ───────────────────────────────────────────────
# Строки, приговоры и кольцо лога. Кнопок Test / Check all тест не касается:
# они зовут git ls-remote и radio-browser, а это уже не юнит.

add_executable(test-stream-services-panel test-stream-services-panel.cpp
    ${CMAKE_SOURCE_DIR}/src/core/preflight.cpp
    # browser-widget.h сюда не перечислять: он с Q_OBJECT, и его moc уже лежит в
    # testcore — вторая копия дала бы «повторное определение staticMetaObject».
    ${CMAKE_SOURCE_DIR}/src/streams/stream-services-panel.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-preflight.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/radio-browser-api.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/radio-browser-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/station-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/catalog-dump.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/somafm-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/icecast-yp-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/local-m3u-catalog.cpp
)
target_link_libraries(test-stream-services-panel PRIVATE testcore
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::Concurrent
    PkgConfig::SQLITE3 doctest::doctest)
target_include_directories(test-stream-services-panel PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-stream-services-panel COMMAND test-stream-services-panel)

# ── Разборщики чужих форматов ────────────────────────────────────────────────
# Чистые парсеры без сети и виджетов: чужой ответ (channels.json, .pls, yp.xml)
# подаётся готовым текстом, повторяющим живую раскладку полей.  Именно здесь
# поймалось, что yp.xml не разбирался вовсе, — сетевой тест этого проверить не
# мог: его фикстура и парсер спорили друг с другом, а не с каталогом.

add_executable(test-stream-catalog-parsers test-stream-catalog-parsers.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/station-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/catalog-dump.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/somafm-source.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/icecast-yp-source.cpp
)
target_link_libraries(test-stream-catalog-parsers PRIVATE
    Qt6::Core Qt6::Gui Qt6::Network doctest::doctest)
target_include_directories(test-stream-catalog-parsers PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-stream-catalog-parsers COMMAND test-stream-catalog-parsers)

# ── Дерево потоков: кто чем окрашен и когда считается устаревшим ─────────────
# Кэш линкуется настоящий: возраст сохранённого запроса сдвигается SQL'ом, тем же
# datetime('now'), что пишет его saveSearch, — подделанный TreeNode проверил бы
# только арифметику, а не то, как время приходит из базы.

add_executable(test-stream-browser-model test-stream-browser-model.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-browser-model.cpp
    ${CMAKE_SOURCE_DIR}/src/streams/stream-cache.cpp)
target_link_libraries(test-stream-browser-model PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Concurrent
    PkgConfig::SQLITE3 doctest::doctest)
target_include_directories(test-stream-browser-model PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-stream-browser-model COMMAND test-stream-browser-model)

# ── StatusBar / ControlBar: различие файла и потока в интерфейсе ─────────────
# Оба теста про виджеты, но без сети и MPD: состояние подаётся готовым Status.

add_executable(test-status-bar test-status-bar.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/statusbar.cpp
    # Подсказка говорит, чей вердикт показан, — а подпись адреса живёт здесь.
    ${CMAKE_SOURCE_DIR}/src/core/host-affinity.cpp)
target_link_libraries(test-status-bar PRIVATE Qt6::Widgets Qt6::Network
    doctest::doctest PkgConfig::LIBMPDCLIENT)
target_include_directories(test-status-bar PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-status-bar COMMAND test-status-bar)

# ── Проба «тот ли это компьютер»: вердикт и путь к нему ────────────────────
# Классификатор проверяется без сервера — на нём главный обман (каталог с тем же
# именем, но другой базой). Проба целиком идёт через игрушечный MPD: видно, что
# выборка берётся из `lsinfo`, уходит в подкаталог и не путает отказ с чужим деревом.

add_executable(test-player-locality test-player-locality.cpp)
target_link_libraries(test-player-locality PRIVATE testcore Qt6::Widgets Qt6::Test
    doctest::doctest PkgConfig::LIBMPDCLIENT)
target_include_directories(test-player-locality PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-player-locality COMMAND test-player-locality)

# ── Привязка адреса сервера к этой машине ────────────────────────────────────
# Решение проверяется на подставных фактах: разведку (интерфейсы, DNS) из теста
# убрали нарочно, иначе ожидания зависели бы от сети разработчика.

add_executable(test-host-affinity test-host-affinity.cpp
    ${CMAKE_SOURCE_DIR}/src/core/host-affinity.cpp)
target_link_libraries(test-host-affinity PRIVATE Qt6::Core Qt6::Network doctest::doctest)
target_include_directories(test-host-affinity PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-host-affinity COMMAND test-host-affinity)

# ── Конфиг процесса MPD как источник music_directory ──────────────────────────
# Разбор argv и mpd.conf — чистые функции; обход процессов проверяется на фиктивном
# дереве, устроенном как /proc (см. discoverInProc).

add_executable(test-mpd-process test-mpd-process.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mpd-process.cpp)
target_link_libraries(test-mpd-process PRIVATE Qt6::Core doctest::doctest)
target_include_directories(test-mpd-process PRIVATE ${CMAKE_SOURCE_DIR}/src)
if(WIN32)
    target_link_libraries(test-mpd-process PRIVATE advapi32)
endif()
add_test(NAME test-mpd-process COMMAND test-mpd-process)

add_executable(test-control-bar test-control-bar.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/controlbar.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/progress-slider.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/song-info.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/volume-widget.cpp)
target_link_libraries(test-control-bar PRIVATE testcore Qt6::Widgets
    doctest::doctest)
target_include_directories(test-control-bar PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-control-bar COMMAND test-control-bar)

# ── Mini player: показ окна — привилегия воспроизведения, а не смены тегов ───
# Остановка потока сдвигает revision (живой `currentsong` не читается, неделимый
# StreamTitle возвращается), и окно выпрыгивало над замолчавшим плеером. Вне
# воспроизведения MainWindow зовёт updateContent() — он обязан остаться без окна.

add_executable(test-mini-player test-mini-player.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/mini-player.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/cover-widget.cpp
    ${CMAKE_SOURCE_DIR}/src/widgets/cover-viewer.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/metadata-manager.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/track-album-resolver.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/tag-reader.cpp
    ${CMAKE_SOURCE_DIR}/src/tools/async-download.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cover-provider.cpp
    ${CMAKE_SOURCE_DIR}/src/metadata/cache-sqlite.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrdb.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lyrics-ovh.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/discogs.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/apple-music.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrc-red.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/lrcmux.cpp
    ${CMAKE_SOURCE_DIR}/src/providers/unison.cpp)
target_link_libraries(test-mini-player PRIVATE testcore Qt6::Widgets Qt6::Network
    PkgConfig::SQLITE3 PkgConfig::TAGLIB
    doctest::doctest)
target_include_directories(test-mini-player PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test-mini-player COMMAND test-mini-player)
