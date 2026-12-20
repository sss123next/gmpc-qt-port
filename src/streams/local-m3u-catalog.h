#pragma once

/**
 * @file local-m3u-catalog.h
 * @brief The local clones of every M3U repository in kM3uSources.
 *
 * One object owns all clones: a registry source lives in `<base>/<name>`, and
 * the clone that predates the registry keeps living in `<base>` itself (see
 * clones()).  Scanning happens in two passes over the sources that changed:
 *   1. Fast: root genre files (rock.m3u, pop.m3u, …) — ~16 ms, genre from the
 *      file stem
 *   2. Deep (background, in the caller's pipeline): the rest — for junguler the
 *      aggregate roll-ups, for the others the subdirectory playlists
 * Git HEAD hash is tracked per clone so an unchanged clone is not re-parsed.
 */

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QByteArray>
#include <functional>

// ── Forward declarations ────────────────────────────────────────────────────

struct CachedStation;  // from stream-cache.h

// ── Data structures ─────────────────────────────────────────────────────────

/// One station parsed via the fast raw parser (QByteArray, no QString alloc).
struct RawStation {
    QByteArray name;
    QByteArray url;
    QByteArray genre;     ///< from filename or empty for aggregate files
    QByteArray source;    ///< the M3U repository tag (e.g. "junguler")
    QByteArray codec;
    int bitrate = 0;
};

/// Result of a fast parse.
struct M3uParseResult {
    QVector<RawStation> stations;
};

// ── Catalog class ───────────────────────────────────────────────────────────

class LocalM3uCatalog : public QObject {
    Q_OBJECT
public:
    /// One registry entry with its directory resolved.  Everything that
    /// touches git or the filesystem takes one of these.
    struct Clone {
        QString name;    ///< registry tag — what lands in stations.source
        QString gitUrl;  ///< remote the clone is made from and pulled
        QString dir;     ///< working tree; need not exist yet
    };

    explicit LocalM3uCatalog(QObject *parent = nullptr);

    /// Directory the clones live in.  Empty means defaultBaseDir().
    void setBaseDir(const QString &path);
    QString baseDir() const { return baseDir_; }

    /// Default base directory (used when the setting is empty).
    static QString defaultBaseDir();

    /** @brief The registry with directories resolved, in clone order.
     *
     *  Recomputed per call: a clone's directory exists the moment the clone
     *  lands, and the pre-registry layout is decided by what is on disk.
     *
     *  Sources the user switched off are not in the list.  Everything that
     *  touches the network or the disk iterates this one function — the
     *  refresh, the pre-flight and the services panel — so switching a source
     *  off there stops all three at once, and none of them can disagree about
     *  whether the source is in use. */
    QVector<Clone> clones() const;

    /** @brief Registry names the user switched off (see @ref clones).
     *  Applies to the next refresh; a run already under way finishes what it
     *  was asked to do. */
    void setDisabledSources(const QStringList &names);
    QStringList disabledSources() const { return disabled_; }
    /// @c false when the user switched @p name off.  Unknown names are on.
    bool isSourceEnabled(const QString &name) const;

    /// True when @p c's directory looks like a checked-out working tree.
    /// Refresh keys on this: with a tree on disk, git is only needed to update
    /// the clone, not to read it.
    bool isCloned(const Clone &c) const;

    /// @returns @p c's HEAD hash (empty if there is no clone or git is silent).
    QString headHash(const Clone &c) const;

    /** @brief Async version of headHash — does not block the GUI thread.
     *
     *  Runs `git rev-parse HEAD` in the background via the event loop
     *  (same mechanism as cloneAsync / pullAsync).  @p done is called on
     *  this object's thread with the hash (empty on error / no clone). */
    void headHashAsync(const Clone &c,
                       std::function<void(QString hash)> done) const;

    /** @brief `git clone --depth=1 <gitUrl> <dir>` without blocking the GUI.
     *  @param done Called on this object's thread with ok and a message. */
    void cloneAsync(const Clone &c,
                    std::function<void(bool ok, QString message)> done);

    /** @brief `git -C <dir> pull --ff-only` without blocking the GUI.
     *  @param done Called with ok and a message; a missing clone is reported
     *              as not ok so the caller can fall back to cloning. */
    void pullAsync(const Clone &c,
                   std::function<void(bool ok, QString message)> done);

    /** @brief Root-level genre playlists of @p c (rock.m3u, pop.m3u, …).
     *  Fast: ~16 ms, ~25K stations, genre from the file stem. */
    M3uParseResult scanRootGenreFiles(const Clone &c) const;

    /** @brief Playlists @p c contributes to the deep scan.
     *
     *  A repository with aggregate roll-ups (junguler) is parsed through those
     *  alone — they already hold every station it has.  Without them the
     *  playlists below the root are walked instead.
     *
     *  Files belonging to another clone are left out: the pre-registry layout
     *  keeps the first working tree in the very directory the other clones are
     *  created in, and a recursive walk would tag their stations as junguler's.
     */
    QStringList collectDeepScanFiles(const Clone &c) const;

    /// @c true when @p fileName (a path or a bare name) names a roll-up rather
    /// than a genre: its stem must never become a genre of its own, and it is
    /// the file the deep scan reads.  Both scans and the deep-scan parser ask
    /// this the same question, so it lives here.
    static bool isRollUpPlaylist(const QString &fileName);

    // ── Parsing ──────────────────────────────────────────────────────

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

private:
    /// Fast fallback: extract filename from URL without QString.
    static QByteArray urlToFileName(const QByteArray &url);

    /// Directory @p name should be cloned into / already lives in.
    QString dirFor(const QString &name, const QString &gitUrl) const;

    QString baseDir_;
    QStringList disabled_;   ///< registry names switched off in preferences
};
