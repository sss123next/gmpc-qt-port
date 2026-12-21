cmake_minimum_required(VERSION 3.20)
project(gmpc-qt VERSION 1.0.12 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fcoroutines")  # GCC needs explicit flag; Clang/MSVC enable coroutines with -std=c++20
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC OFF)  # no .ui files — pure code layout

# ── Dependencies ──────────────────────────────────────────────────────────────
find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network Svg Concurrent LinguistTools)
if(NOT WIN32)
    find_package(Qt6 REQUIRED COMPONENTS DBus)
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBMPDCLIENT REQUIRED IMPORTED_TARGET libmpdclient)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
if(NOT WIN32)
    pkg_check_modules(XCB_KEYSYMS REQUIRED IMPORTED_TARGET xcb-keysyms)
endif()
pkg_check_modules(TAGLIB REQUIRED IMPORTED_TARGET taglib)

# ── Sources ───────────────────────────────────────────────────────────────────
set(CORE_SOURCES
    src/core/connection.cpp
    src/core/connection.h
    src/core/connection-target.cpp
    src/core/connection-target.h
    src/core/media-source.cpp
    src/core/media-source.h
    src/core/mpd-error.cpp
    src/core/mpd-error.h
    src/core/mpd-endpoint.cpp
    src/core/mpd-endpoint.h
    src/core/idle-watcher.cpp
    src/core/idle-watcher.h
    src/core/mpd-commands.cpp
    src/core/mpd-commands.h
    src/core/mpd-server-reads.cpp
    src/core/mpd-server-reads.h
    src/core/mpd-process.cpp
    src/core/mpd-process.h
    src/core/host-affinity.cpp
    src/core/host-affinity.h
    src/core/server-info-loader.cpp
    src/core/server-info-loader.h
    src/core/player-locality.cpp
    src/core/player-locality.h
    src/core/preflight.cpp
    src/core/preflight.h
    src/core/config.cpp
    src/core/config.h
    src/core/mpd-env.cpp
    src/core/mpd-env.h
    src/core/search-engine.cpp
    src/core/search-engine.h
    src/core/playlist-model.cpp
    src/core/playlist-model.h
    src/core/track-key.cpp
    src/core/track-key.h
    src/core/queue-diff.cpp
    src/core/queue-diff.h
    src/core/queue-sync.cpp
    src/core/queue-sync.h
    src/core/stream-meta.cpp
    src/core/stream-meta.h
)

set(GUI_SOURCES
    src/gui/mainwindow.cpp
    src/gui/mainwindow.h
    src/gui/browser-stack.cpp
    src/gui/browser-stack.h
    src/gui/controlbar.cpp
    src/gui/controlbar.h
    src/gui/statusbar.cpp
    src/gui/statusbar.h
    src/gui/trayicon.cpp
    src/gui/trayicon.h
    src/gui/mini-player.cpp
    src/gui/mini-player.h
    src/gui/add-url-dialog.cpp
    src/gui/add-url-dialog.h
    src/gui/column-chooser-dialog.cpp
    src/gui/column-chooser-dialog.h
    src/gui/preferences-dialog.cpp
    src/gui/preferences-dialog.h
    src/gui/server-info-dialog.cpp
    src/gui/server-info-dialog.h
    src/gui/server-menu.cpp
    src/gui/server-menu.h
    src/gui/song-info-dialog.cpp
    src/gui/song-info-dialog.h
    src/gui/track-info-window.cpp
    src/gui/track-info-window.h
)

set(BROWSER_SOURCES
    src/browsers/browser-widget.h
    src/browsers/browser-intent.cpp
    src/browsers/browser-intent.h
    src/browsers/current-playlist.cpp
    src/browsers/current-playlist.h
    src/browsers/file-browser.cpp
    src/browsers/file-browser.h
    src/browsers/database-browser.cpp
    src/browsers/database-browser.h
    src/browsers/music-database-model.cpp
    src/browsers/music-database-model.h
    src/browsers/database-track-model.cpp
    src/browsers/database-track-model.h
    src/browsers/file-system-model.cpp
    src/browsers/file-system-model.h
    src/browsers/search-browser.cpp
    src/browsers/search-browser.h
    src/browsers/now-playing.cpp
    src/browsers/now-playing.h
    src/browsers/playlist-editor.cpp
    src/browsers/playlist-editor.h
)

set(METADATA_SOURCES
    src/metadata/metadata-manager.cpp
    src/metadata/metadata-manager.h
    src/metadata/cache-sqlite.cpp
    src/metadata/cache-sqlite.h
    src/metadata/cover-provider.cpp
    src/metadata/cover-provider.h
    src/metadata/tag-reader.cpp
    src/metadata/tag-reader.h
)

set(PROVIDER_SOURCES
    src/providers/lastfm.cpp
    src/providers/lastfm.h
    src/providers/apple-music.cpp
    src/providers/apple-music.h
    src/providers/track-album-resolver.cpp
    src/providers/track-album-resolver.h
    src/providers/discogs.cpp
    src/providers/discogs.h
    src/providers/lyrdb.cpp
    src/providers/lyrdb.h
    src/providers/lrc-red.cpp
    src/providers/lrc-red.h
    src/providers/lrcmux.cpp
    src/providers/lrcmux.h
    src/providers/lyrics-ovh.cpp
    src/providers/lyrics-ovh.h
    src/providers/musicbrainz.cpp
    src/providers/musicbrainz.h
    src/providers/unison.cpp
    src/providers/unison.h
)

set(WIDGET_SOURCES
    src/widgets/volume-widget.cpp
    src/widgets/volume-widget.h
    src/widgets/progress-slider.cpp
    src/widgets/progress-slider.h
    src/widgets/song-info.cpp
    src/widgets/song-info.h
    src/widgets/cover-widget.cpp
    src/widgets/cover-widget.h
    src/widgets/cover-viewer.cpp
    src/widgets/cover-viewer.h
    src/widgets/track-info-panel.cpp
    src/widgets/track-info-panel.h
)

set(STREAM_SOURCES
    src/streams/stream-cache.cpp
    src/streams/stream-cache.h
    src/streams/stream-cache-validator.cpp
    src/streams/stream-cache-validator.h
    src/streams/radio-browser-api.cpp
    src/streams/radio-browser-api.h
    src/streams/station-source.cpp
    src/streams/station-source.h
    src/streams/radio-browser-source.cpp
    src/streams/radio-browser-source.h
    src/streams/catalog-dump.cpp
    src/streams/catalog-dump.h
    src/streams/somafm-source.cpp
    src/streams/somafm-source.h
    src/streams/icecast-yp-source.cpp
    src/streams/icecast-yp-source.h
    src/streams/stream-browser.cpp
    src/streams/stream-browser.h
    src/streams/stream-browser-model.cpp
    src/streams/stream-browser-model.h
    src/streams/stream-browser-station-model.cpp
    src/streams/stream-browser-station-model.h
    src/streams/local-m3u-catalog.cpp
    src/streams/local-m3u-catalog.h
    src/streams/stream-preflight.cpp
    src/streams/stream-preflight.h
    src/streams/stream-services-panel.cpp
    src/streams/stream-services-panel.h
)

set(TOOL_SOURCES
    src/tools/log.cpp
    src/tools/log.h
    src/tools/mem.cpp
    src/tools/mem.h
    src/tools/async-download.cpp
    src/tools/async-download.h
    src/tools/ipc.cpp
    src/tools/ipc.h
)

set(MPRIS_SOURCES
)
if(NOT WIN32)
    set(MPRIS_SOURCES
        src/mpris/mpris-player.cpp
        src/mpris/mpris-player.h
        # Сборка полей MPRIS `Metadata` — чистая функция, тестируется отдельно от DBus.
        src/mpris/metadata-map.cpp
        src/mpris/metadata-map.h
    )
endif()

set(MAIN_SOURCE
    src/main.cpp
)

# ── Target ────────────────────────────────────────────────────────────────────
qt_add_executable(gmpc-qt WIN32
    ${MAIN_SOURCE}
    ${CORE_SOURCES}
    ${GUI_SOURCES}
    ${BROWSER_SOURCES}
    ${METADATA_SOURCES}
    ${PROVIDER_SOURCES}
    ${WIDGET_SOURCES}
    ${STREAM_SOURCES}
    ${TOOL_SOURCES}
    ${MPRIS_SOURCES}
)

# Windows resource file: application icon (gmpc.ico)
if(WIN32)
    target_sources(gmpc-qt PRIVATE src/resources/gmpc-win32.rc)
endif()

# Тот же значок, но для окна: ресурс из .rc относится к самому .exe в проводнике,
# а заголовок окна, Alt+Tab и панель задач берут QIcon у приложения.
target_sources(gmpc-qt PRIVATE src/resources/icons.qrc)

target_include_directories(gmpc-qt PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gmpc-qt PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Network
    Qt6::Svg
    Qt6::Concurrent
    PkgConfig::LIBMPDCLIENT
    PkgConfig::SQLITE3
    PkgConfig::CURL
    PkgConfig::TAGLIB
)

if(NOT WIN32)
    target_link_libraries(gmpc-qt PRIVATE
        Qt6::DBus
        PkgConfig::XCB_KEYSYMS
    )
else()
    # ImagePath службы mpd из реестра — единственный способ найти конфиг сервисного
    # MPD, когда путь не назван в его аргументах; RegOpenKeyExW живёт в advapi32,
    # линкуем её явно, а не в расчёте на то, что её уже притащил Qt.
    target_link_libraries(gmpc-qt PRIVATE advapi32)
endif()

# Версия приложения: единственный источник — project(VERSION ...) выше.
target_compile_definitions(gmpc-qt PRIVATE
    GMPC_QT_VERSION="${PROJECT_VERSION}"
)

# ── Translations ──────────────────────────────────────────────────────────────
set(TS_FILES
    translations/gmpc-qt_zh_CN.ts
    translations/gmpc-qt_ru.ts
)

qt_add_translations(gmpc-qt
    TS_FILES ${TS_FILES}
    RESOURCE_PREFIX /i18n
)

# ── Install ───────────────────────────────────────────────────────────────────
install(TARGETS gmpc-qt RUNTIME DESTINATION bin)

# ── Tests (opt-in) ────────────────────────────────────────────────────────────
option(BUILD_TESTS "Build tests" OFF)
if(BUILD_TESTS)
    enable_testing()
    find_package(Qt6 REQUIRED COMPONENTS Test)
    find_package(doctest REQUIRED)
    find_package(trompeloeil REQUIRED)
    add_subdirectory(tests)
endif()

# ── Doxygen target (optional) ─────────────────────────────────────────────────
find_program(DOXYGEN doxygen)
if(DOXYGEN)
    configure_file(Doxyfile.in "${CMAKE_CURRENT_BINARY_DIR}/Doxyfile" @ONLY)
    add_custom_target(doc
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/docs/doxygen"
        COMMAND ${DOXYGEN} "${CMAKE_CURRENT_BINARY_DIR}/Doxyfile"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Generating API documentation with Doxygen"
    )
endif()
