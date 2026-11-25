/**
 * @file local-m3u-catalog.cpp
 * @brief Parser for local M3U playlists.
 */

#include "local-m3u-catalog.h"
#include "radio-constants.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTextStream>
#include <QRegularExpression>
#include <QDebug>

// ── Construction ─────────────────────────────────────────────────────────────

LocalM3uCatalog::LocalM3uCatalog(QObject *parent)
    : QObject(parent)
{
}

QString LocalM3uCatalog::defaultRootDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
        + QStringLiteral("/radio/m3u");
}

void LocalM3uCatalog::setRootDir(const QString &path)
{
    rootDir_ = path;
}

// ── Git operations ──────────────────────────────────────────────────────────

bool LocalM3uCatalog::ensureClone()
{
    if (rootDir_.isEmpty())
        rootDir_ = defaultRootDir();

    QDir dir(rootDir_);
    if (dir.exists() && dir.exists(QStringLiteral("README.md"))) {
        // Already cloned
        return true;
    }

    emit progress(QStringLiteral("Cloning junguler/m3u-radio-music-playlists..."));

    QProcess git;
    git.setProcessChannelMode(QProcess::MergedChannels);
    git.start(QStringLiteral("git"), {
        QStringLiteral("clone"),
        QStringLiteral("--depth=1"),
        QString::fromLatin1(kRadioM3uDefaultRepo),
        rootDir_
    });

    if (!git.waitForFinished(300000)) {  // 5 min timeout
        qWarning() << "M3U clone: timed out";
        emit progress(QStringLiteral("Clone timed out"));
        return false;
    }

    if (git.exitCode() != 0) {
        qWarning() << "M3U clone failed:" << git.readAll();
        emit progress(QStringLiteral("Clone failed — check network"));
        return false;
    }

    emit progress(QStringLiteral("Clone complete"));
    return true;
}

void LocalM3uCatalog::update()
{
    if (rootDir_.isEmpty() || !QDir(rootDir_).exists())
        return;

    emit progress(QStringLiteral("Updating M3U catalog..."));

    QProcess git;
    git.setProcessChannelMode(QProcess::MergedChannels);
    git.start(QStringLiteral("git"), {
        QStringLiteral("-C"), rootDir_,
        QStringLiteral("pull"), QStringLiteral("--ff-only")
    });

    if (!git.waitForFinished(120000)) {
        qWarning() << "M3U pull: timed out";
        return;
    }

    if (git.exitCode() != 0) {
        qWarning() << "M3U pull failed:" << git.readAll();
    }
}

// ── Scanning ────────────────────────────────────────────────────────────────

QVector<M3uStation> LocalM3uCatalog::scanAll()
{
    QVector<M3uStation> all;
    if (rootDir_.isEmpty() || !QDir(rootDir_).exists())
        return all;

    QDirIterator it(rootDir_, {QStringLiteral("*.m3u"), QStringLiteral("*.m3u8")},
                    QDir::Files, QDirIterator::Subdirectories);

    QVector<QString> files;
    while (it.hasNext())
        files.append(it.next());

    int done = 0;
    for (const auto &filePath : files) {
        const QFileInfo fi(filePath);
        const QString baseName = fi.completeBaseName();  // "rock" from "rock.m3u"

        // Skip aggregate files (---everything-*.m3u, etc.)
        if (baseName.startsWith(QStringLiteral("---"))) {
            ++done;
            emit scanProgress(done, files.size());
            continue;
        }

        const auto stations = scanFile(filePath, baseName);
        all.append(stations);
        ++done;
        emit scanProgress(done, files.size());
    }

    return all;
}

QVector<M3uStation> LocalM3uCatalog::scanFile(const QString &filePath,
                                               const QString &genre) const
{
    QVector<M3uStation> out;

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return out;

    QTextStream stream(&file);
    QString currentName;
    QString currentBitrateAttr;
    static const QRegularExpression kExtinfRe(
        QStringLiteral(R"re(#EXTINF:\s*-?\d+\s*,?\s*(.*))re"));
    static const QRegularExpression kBitrateRe(
        QStringLiteral(R"re(tvg-bitrate\s*=?\s*"?(\d+)"?)re"));
    static const QRegularExpression kRadioParadiseRe(
        QStringLiteral(R"re(radioparadise\.com)re"));

    while (!stream.atEnd()) {
        QString line = stream.readLine().trimmed();

        if (line.startsWith(QLatin1Char('#'))) {
            // #EXTINF line
            auto m = kExtinfRe.match(line);
            if (m.hasMatch()) {
                currentName = m.captured(1).trimmed();

                // Extract bitrate from tvg-bitrate attribute
                auto bm = kBitrateRe.match(line);
                currentBitrateAttr = bm.hasMatch() ? bm.captured(1) : QString();
            }
            continue;
        }

        if (line.isEmpty())
            continue;

        // This line is a URL
        M3uStation s;
        s.url = line;
        s.name = currentName.isEmpty()
                    ? QFileInfo(line).fileName()  // fallback: last path segment
                    : currentName;
        s.genre = genre;
        s.bitrate = currentBitrateAttr.toInt();

        // Determine source
        if (kRadioParadiseRe.match(line).hasMatch())
            s.source = QStringLiteral("radioparadise");
        else
            s.source = QStringLiteral("junguler");

        // Guess codec from URL extension
        if (line.contains(QStringLiteral(".mp3"), Qt::CaseInsensitive))
            s.codec = QStringLiteral("MP3");
        else if (line.contains(QStringLiteral(".aac"), Qt::CaseInsensitive) ||
                 line.contains(QStringLiteral(".m4a"), Qt::CaseInsensitive))
            s.codec = QStringLiteral("AAC");
        else if (line.contains(QStringLiteral(".ogg"), Qt::CaseInsensitive) ||
                 line.contains(QStringLiteral(".vorbis"), Qt::CaseInsensitive))
            s.codec = QStringLiteral("OGG");
        else if (line.contains(QStringLiteral(".flac"), Qt::CaseInsensitive))
            s.codec = QStringLiteral("FLAC");
        else if (line.contains(QStringLiteral(".opus"), Qt::CaseInsensitive))
            s.codec = QStringLiteral("OPUS");
        else if (line.contains(QStringLiteral(".wma"), Qt::CaseInsensitive))
            s.codec = QStringLiteral("WMA");
        else
            s.codec = QStringLiteral("?");

        out.append(s);

        // Reset for next entry
        currentName.clear();
        currentBitrateAttr.clear();
    }

    return out;
}
