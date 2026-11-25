#pragma once

/**
 * @file local-m3u-catalog.h
 * @brief Parser for local M3U playlists (junguler/m3u-radio-music-playlists,
 *        Pulham, Radio Paradise).
 *
 * Integrates with git to clone/update the junguler repository.
 */

#include <QObject>
#include <QString>
#include <QVector>

/// One station parsed from a local M3U file.
struct M3uStation {
    QString name;
    QString url;
    QString genre;     ///< derived from the file stem (e.g. "rock" from rock.m3u)
    QString source;    ///< "junguler" / "radioparadise" / "pulham"
    QString codec;     ///< guessed from URL extension or empty
    int bitrate = 0;   ///< from tvg-bitrate attribute or 0
};

/// Parser for local M3U/EXTM3U playlist files.
class LocalM3uCatalog : public QObject {
    Q_OBJECT
public:
    explicit LocalM3uCatalog(QObject *parent = nullptr);

    /// Set the repository root directory.
    void setRootDir(const QString &path);
    QString rootDir() const { return rootDir_; }

    /// Default cache path for the M3U clone.
    static QString defaultRootDir();

    /// Ensure the local git clone exists (clone if missing).
    /// @returns true if directory is ready for scanning.
    bool ensureClone();

    /// Update the clone via git pull (or re-clone).
    void update();

    /// Scan all .m3u files (except ---everything-*.m3u) in rootDir_.
    /// Returns parsed stations.
    QVector<M3uStation> scanAll();

    /// Scan a single file.
    QVector<M3uStation> scanFile(const QString &filePath,
                                 const QString &genre) const;

signals:
    /// Emitted during clone/pull for UI feedback.
    void progress(const QString &message);
    /// Emitted during scanning.
    void scanProgress(int filesDone, int totalFiles);

private:
    QString rootDir_;
};
