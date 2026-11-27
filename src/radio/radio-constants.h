#pragma once

/**
 * @file radio-constants.h
 * @brief Shared constants for the radio browser module.
 */

#include <QString>
#include <QStringList>

/// User-Agent for all HTTP requests from the radio module.
inline constexpr auto kRadioUserAgent =
    "gmpc-qt/0.5.0 (https://github.com/LLLrrrrrrrr/gmpc-qt)";

/// Default base URL for Radio-Browser API.
inline constexpr auto kRadioBrowserDefaultBase = "https://de1.api.radio-browser.info";

/// Default delay between API requests (ms). ~5 req/s max.
inline constexpr int kRadioApiMinDelayMs = 200;

/// Max retries for a single API request.
inline constexpr int kRadioApiMaxRetries = 2;

/// Default limit per stations search query.
inline constexpr int kRadioStationQueryLimit = 5000;

/// How old a cached station must be (seconds) before the validator re-checks it.
inline constexpr int kRadioValidatorMinAgeSec = 6 * 3600;  // 6 hours

/// How many stations to validate in one batch.
inline constexpr int kRadioValidatorBatchSize = 500;

/// Max consecutive failures before marking a station dead.
inline constexpr int kRadioMaxConsecutiveFailures = 3;

/// Purge dead stations older than this many days.
inline constexpr int kRadioPurgeDeadDays = 30;

/// TTL for stream-derived metadata cache entries (cover, lyrics) in days.
inline constexpr int kRadioStreamMetadataTtlDays = 7;

/// GitHub URL for junguler/m3u-radio-music-playlists.
inline constexpr auto kRadioM3uDefaultRepo =
    "https://github.com/junguler/m3u-radio-music-playlists.git";

/// Minimum stations a facet must have to appear in the tree by default.
inline constexpr int kRadioFacetMinStations = 5;

/// Blacklisted tag substrings for "music only" filter.
inline constexpr auto kRadioMusicBlacklist = {
    "talk", "news", "sports", "comedy", "audio books",
    "government", "religion", "public service",
};
