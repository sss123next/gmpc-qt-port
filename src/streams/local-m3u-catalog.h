#pragma once

/**
 * @file local-m3u-catalog.h
 * @brief Parser for local M3U playlists (junguler/m3u-radio-music-playlists,
 *        Pulham, Radio Paradise).
 *
 * Three-phase scanning:
 *   1. Fast: aggregate files (---everything-full-repo*.m3u) — ~600 ms, 1M stations
 *   2. Fast: root genre files (rock.m3u, pop.m3u, …) — ~16 ms, adds genre metadata
 *   3. Deep (background): subdirectory files, deduped, chunked
 *
 * Git HEAD hash is tracked so re-parsing is skipped entirely when nothing changed.
 */

#include <QObject>
#include <QString>
#include <QVector>
#include <QSet>
#include <QByteArray>
#include <functional>

// ── Forward declarations ────────────────────────────────────────────────────

struct CachedStation;  // from stream-cache.h

// ── Data structures ─────────────────────────────────────────────────────────

/// One station parsed from a local M3U file (legacy).
struct M3uStation {
    QString name;
    QString url;
    QString genre;     ///< derived from the file stem (e.g. "rock" from rock.m3u)
    QString source;    ///< "junguler" / "radioparadise" / "pulham"
    QString codec;     ///< guessed from URL extension or empty
    int bitrate = 0;   ///< from tvg-bitrate attribute or 0
};

/// One station parsed via the fast raw parser (QByteArray, no QString alloc).
struct RawStation {
    QByteArray name;
    QByteArray url;
    QByteArray genre;     ///< from filename or empty for aggregate files
    QByteArray source;    ///< "junguler" / "radioparadise"
    QByteArray codec;
    int bitrate = 0;
};

/// Result of a fast parse — stations + dedup set of seen URLs.
struct M3uParseResult {
    QVector<RawStation> stations;
    QSet<QByteArray> seenUrls;  ///< all unique URLs from this batch
};

// ── Catalog class ───────────────────────────────────────────────────────────

class LocalM3uCatalog : public QObject {
    Q_OBJECT
public:
    explicit LocalM3uCatalog(QObject *parent = nullptr);

    void setRootDir(const QString &path);
    QString rootDir() const { return rootDir_; }

    /// Default cache path for the M3U clone.
    static QString defaultRootDir();

    /// Ensure the local git clone exists (clone if missing).
    /// Blocks the calling thread for the whole clone — prefer cloneAsync().
    /// @returns true if directory is ready for scanning.
    bool ensureClone();

    /// Update the clone via git pull (or re-clone).
    /// Blocks the calling thread — prefer pullAsync().
    void update();

    /// True if the clone directory looks like the checked-out repo.
    bool isCloned() const;

    /** @brief `git clone --depth=1 <repo> <rootDir>` without blocking the GUI.
     *  @param done Called on this object's thread with ok and a message. */
    void cloneAsync(std::function<void(bool ok, QString message)> done);

    /** @brief `git -C <rootDir> pull --ff-only` without blocking the GUI.
     *  @param done Called with ok and a message; a missing clone is reported
     *              as not ok so the caller can fall back to cloning. */
    void pullAsync(std::function<void(bool ok, QString message)> done);

    // ── Fast parsing API (Phases 1-2) ────────────────────────────────

    /** @brief Parse aggregate files (---everything-full-repo*.m3u at root).
     *  Fast: ~600 ms, 1M+ stations, genre left empty. */
    M3uParseResult scanAggregateFiles();

    /** @brief Parse root-level genre .m3u files (rock.m3u, pop.m3u, …).
     *  Fast: ~16 ms, ~25K stations, genre from filename. */
    M3uParseResult scanRootGenreFiles();

    /** @brief Parse arbitrary file list, dedup against existing URLs.
     *  @param filePaths  Files to parse.
     *  @param seenUrls   IN/OUT: set of already-known URLs (updated with new ones).
     *  @returns Newly-seen stations only. */
    M3uParseResult scanFiles(const QVector<QString> &filePaths,
                             QSet<QByteArray> &seenUrls);

    // ── Git hash tracking ────────────────────────────────────────────

    /// @returns current HEAD hash of the M3U repo (empty if unavailable).
    QString getHeadHash() const;

    /// True if aggregate files exist in the repo.
    bool hasAggregateFiles() const;

    // ── Legacy API (used by older tests) ──────────────────────────────

    /// Scan all .m3u files — SLOW (for backwards compat).
    QVector<M3uStation> scanAll();
    /// Scan a single file.
    QVector<M3uStation> scanFile(const QString &filePath,
                                 const QString &genre) const;

    /// Core raw parser: process complete file content into RawStations.
    static QVector<RawStation> parseContent(const QByteArray &content);

    /** @brief Streaming parser — calls @p callback for each URL line found.
     *
     *  Does NOT allocate a QVector<RawStation>; the callback receives each
     *  parsed RawStation immediately.  Use this for large files (aggregate
     *  files, >1M stations) to keep peak memory bounded.
     *
     *  The callback signature is:
     *    void(RawStation &rs)
     *  `rs` is valid only during the call — copy or move fields out. */
    using StationCallback = std::function<void(RawStation&)>;
    static void parseContent(const QByteArray &content, StationCallback callback);

signals:
    void progress(const QString &message);
    void scanProgress(int filesDone, int totalFiles);

private:
    /// Fast fallback: extract filename from URL without QString.
    static QByteArray urlToFileName(const QByteArray &url);

    QString rootDir_;
};
