#pragma once

/**
 * @file stream-constants.h
 * @brief Shared constants for the streams module.
 */

#include <QString>
#include <QStringList>

#include <array>

/// User-Agent for all HTTP requests from the streams module.
inline constexpr auto kStreamUserAgent =
    "gmpc-qt/0.5.1 (https://github.com/LLLrrrrrrrr/gmpc-qt)";

/// Default base URL for Radio-Browser API.
inline constexpr auto kRadioBrowserDefaultBase = "https://de1.api.radio-browser.info";

/// Default delay between API requests (ms). ~5 req/s max.
inline constexpr int kStreamApiMinDelayMs = 200;

/// Max retries for a single API request.
inline constexpr int kStreamApiMaxRetries = 2;

/// Default limit per stations search query.
inline constexpr int kStreamStationQueryLimit = 5000;

/// Rows per request while paging through the whole radio-browser index. The
/// server honours big limits (limit=50000 answers with 50000 objects), but
/// smaller pages keep each reply parseable and give the UI progress ticks.
inline constexpr int kStreamApiPageSize = 5000;

/// Ceiling for a full index dump. The orchestrator accumulates every page
/// before writing, so this also bounds memory (~80 MB at this ceiling; the
/// live index was ~53k stations).
inline constexpr int kStreamApiMaxStations = 200000;

/** @brief Value of RadioBrowserApi::SearchParams::limit that leaves `limit`
 *         out of the request, so the server answers with its own page.
 *
 *  radio-browser caps an unpaged request at 10000 rows, which is therefore the
 *  widest answer a saved search can hold.  A snapshot is served from SQLite
 *  after the first ask (StreamBrowser::SearchMode::CacheFirst), so the width is
 *  paid for once per query rather than once per glance, and cutting it down is
 *  a client-side filter that costs no request. */
inline constexpr int kStreamApiNoLimit = -1;

/// How old a cached station must be (seconds) before the validator re-checks it.
inline constexpr int kStreamValidatorMinAgeSec = 6 * 3600;  // 6 hours

/// How many stations to validate in one batch.
inline constexpr int kStreamValidatorBatchSize = 500;

/// Max consecutive failures before marking a station dead.
inline constexpr int kStreamMaxConsecutiveFailures = 3;

/// Timeout of the HEAD the validator sends per station.
inline constexpr int kStreamHeadProbeTimeoutMs = 10000;

/// Timeout of the GET that repeats a probe whose HEAD answered 405/501.  The
/// connection is cut as soon as the headers are in, so this only bounds a
/// server that accepts the request and then never answers it.
inline constexpr int kStreamGetProbeTimeoutMs = 5000;

/// Timeout of the pre-flight GET to /json/stats.  Measured live: 0.39 s, so
/// five seconds is a generous ceiling for a cold DNS cache.
inline constexpr int kStreamPreflightApiTimeoutMs = 5000;

/// Timeout of `git ls-remote` in the pre-flight.  Measured: 0.67 s live,
/// 3.8 s when GitHub answers with 401 and git gives up on the prompt.
inline constexpr int kStreamPreflightGitTimeoutMs = 20000;

/// Purge dead stations older than this many days.
inline constexpr int kStreamPurgeDeadDays = 30;

/// TTL for stream-derived metadata cache entries (cover, lyrics) in days.
inline constexpr int kStreamMetadataTtlDays = 7;

/// One local M3U repository: cloned, pulled and parsed as a unit.
struct M3uSource {
    const char *name;    ///< tag written to stations.source; names the clone dir
    const char *gitUrl;  ///< remote to clone and pull
};

/// M3U repositories, in clone order.  Adding one costs a clone and a scan;
/// `name` is both the directory under the M3U root and the value stored in
/// stations.source, so renaming one re-parses the clone and leaves the rows it
/// already wrote behind — dropping one does the same.  Removal is therefore a
/// migration, not an edit of this list.
inline constexpr std::array<M3uSource, 3> kM3uSources = {{
    {"junguler", "https://github.com/junguler/m3u-radio-music-playlists.git"},
    {"pulham", "https://github.com/Pulham/Internet-Radio-HQ-URL-playlists.git"},
    {"deroverda", "https://github.com/deroverda/recommended-radio-streams.git"},
}};

/// source_meta key holding the HEAD a clone was last parsed at.
inline QString m3uHeadHashKey(const QString &name)
{
    return QStringLiteral("m3u_head_hash_") + name;
}

/// Playlists whose stem is a roll-up, not a genre: parsed for stations, never
/// tagged with the file name.  junguler marks these `---`/`+`; deroverda keeps
/// `all-stations.m3u` next to its genre files, and without this its stations
/// would each gain an "all-stations" facet.
inline constexpr std::array<const char *, 1> kM3uNonGenreFiles = {{
    "all-stations",
}};

/// Minimum stations a facet must have to appear in the tree by default.
inline constexpr int kStreamFacetMinStations = 5;

/// One online station directory the tree can search.
struct OnlineService {
    const char *name;        ///< written to searches.service and search_stations.source
    const char *description; ///< what the services panel shows about it
};

/// Online directories a search asks, in ask order.  Only radio-browser is wired
/// up today; the list exists so the search loop and the services panel read one
/// registry instead of each hard-coding the single host.
inline constexpr std::array<OnlineService, 1> kOnlineServices = {{
    {"radio-browser", "Free radio station directory"},
}};

/** @brief Hours after which a saved search is drawn as stale.
 *
 *  The tree cannot know the service forgot the query; all it knows is that
 *  nobody asked for a while.  So "stale" is a shade of grey and a tooltip, not
 *  an error — and the threshold is a courtesy, not a fact. */
inline constexpr int kStreamSearchStaleHours = 24;

/// Lines the services panel keeps in its log; older ones fall out.  A full
/// refresh is a few hundred requests, so the log is a window over the last
/// one rather than an archive nobody reads.
inline constexpr int kStreamServicesLogLines = 500;

/// Blacklisted tag substrings for "music only" filter.
inline constexpr auto kStreamMusicBlacklist = {
    "talk", "news", "sports", "comedy", "audio books",
    "government", "religion", "public service",
};
