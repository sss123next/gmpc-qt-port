#pragma once

/**
 * @file stream-constants.h
 * @brief Shared constants for the streams module.
 */

#include <QString>
#include <QStringList>

/// User-Agent for all HTTP requests from the streams module.
inline constexpr auto kStreamUserAgent =
    "gmpc-qt/0.5.0 (https://github.com/LLLrrrrrrrr/gmpc-qt)";

/// Default base URL for Radio-Browser API.
inline constexpr auto kRadioBrowserDefaultBase = "https://de1.api.radio-browser.info";

/// Default delay between API requests (ms). ~5 req/s max.
inline constexpr int kRadioApiMinDelayMs = 200;

/// Max retries for a single API request.
inline constexpr int kRadioApiMaxRetries = 2;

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

/// GitHub URL for junguler/m3u-radio-music-playlists.
inline constexpr auto kStreamM3uDefaultRepo =
    "https://github.com/junguler/m3u-radio-music-playlists.git";

/// Minimum stations a facet must have to appear in the tree by default.
inline constexpr int kStreamFacetMinStations = 5;

/// Blacklisted tag substrings for "music only" filter.
inline constexpr auto kStreamMusicBlacklist = {
    "talk", "news", "sports", "comedy", "audio books",
    "government", "religion", "public service",
};
