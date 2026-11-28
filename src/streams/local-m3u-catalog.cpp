/**
 * @file local-m3u-catalog.cpp
 * @brief Parser for local M3U playlists.
 *
 * Three-phase scanning architecture:
 *   1. Aggregate files (---everything-full-repo*.m3u) — raw parser, ~600 ms
 *   2. Root genre files (rock.m3u, pop.m3u, …) — raw parser, ~16 ms
 *   3. Deep scan subdirectories — background, chunked, deduped
 */

#include "local-m3u-catalog.h"
#include "stream-constants.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTextStream>
#include <QRegularExpression>
#include <QTimer>
#include <QDebug>

#include <memory>

// ══════════════════════════════════════════════════════════════════════════════
// ── Construction ─────────────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

LocalM3uCatalog::LocalM3uCatalog(QObject *parent)
    : QObject(parent)
{
}

QString LocalM3uCatalog::defaultRootDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
        + QStringLiteral("/streams/m3u");
}

void LocalM3uCatalog::setRootDir(const QString &path)
{
    rootDir_ = path;
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Git operations ──────────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

bool LocalM3uCatalog::ensureClone()
{
    if (rootDir_.isEmpty())
        rootDir_ = defaultRootDir();

    QDir dir(rootDir_);
    if (dir.exists() && dir.exists(QStringLiteral("README.md"))) {
        return true;
    }

    emit progress(QStringLiteral("Cloning junguler/m3u-radio-music-playlists..."));

    QProcess git;
    git.setProcessChannelMode(QProcess::MergedChannels);
    git.start(QStringLiteral("git"), {
        QStringLiteral("clone"),
        QStringLiteral("--depth=1"),
        QString::fromLatin1(kStreamM3uDefaultRepo),
        rootDir_
    });

    if (!git.waitForFinished(300000)) {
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

namespace {

/** @brief Run one git command through the event loop.
 *
 *  QProcess::waitForFinished() would park the GUI thread for the whole run —
 *  fatal here, because a depth-one clone of the catalog is ~2.4 GB.  @p done
 *  fires once on the caller's thread; kill() on timeout also raises
 *  errorOccurred, hence the once-guard.
 *  @param onOutput Optional: newest output line, for progress reporting. */
void runGitAsync(QObject *parent, const QStringList &args, int timeoutMs,
                 std::function<void(bool ok, QString message)> done,
                 std::function<void(QString line)> onOutput = {})
{
    auto *git = new QProcess(parent);
    git->setProcessChannelMode(QProcess::MergedChannels);

    auto settled = std::make_shared<bool>(false);
    auto timedOut = std::make_shared<bool>(false);
    // Reading the pipe for progress drains it, so keep the tail around: on
    // failure the reason ("fatal: …") is what the caller has to log.
    auto tail = std::make_shared<QString>();
    auto finish = [git, done, settled, timedOut, tail](int exitCode,
                                                      QProcess::ExitStatus status) {
        if (*settled)
            return;
        *settled = true;
        const bool ok = (exitCode == 0 && status == QProcess::NormalExit);
        QString message = *timedOut ? QStringLiteral("timed out")
                                    : QString::fromUtf8(git->readAll()).trimmed();
        if (message.isEmpty())
            message = tail->trimmed();
        if (message.isEmpty() && !ok)
            message = git->errorString();
        if (done)
            done(ok, std::move(message));
        git->deleteLater();
    };

    if (onOutput) {
        // Git redraws one progress line with '\r'; with MergedChannels its
        // stderr arrives on the stdout pipe.  Show only the newest redraw.
        QObject::connect(git, &QProcess::readyReadStandardOutput, git,
            [git, onOutput, tail]() {
                const QString out = QString::fromUtf8(git->readAllStandardOutput());
                *tail += out;
                if (tail->size() > 4096)
                    *tail = tail->right(4096);
                const int cut = qMax(out.lastIndexOf(QLatin1Char('\r')),
                                     out.lastIndexOf(QLatin1Char('\n')));
                const QString line = (cut >= 0 ? out.mid(cut + 1) : out).trimmed();
                if (!line.isEmpty())
                    onOutput(line);
            });
    }

    QObject::connect(git, &QProcess::finished, git, finish);
    QObject::connect(git, &QProcess::errorOccurred, git,
        [git, finish](QProcess::ProcessError) {
            finish(-1, QProcess::CrashExit);
        });
    QTimer::singleShot(timeoutMs, git, [git, timedOut]() {
        if (git->state() != QProcess::NotRunning) {
            *timedOut = true;
            git->kill();
        }
    });

    git->setProgram(QStringLiteral("git"));
    git->setArguments(args);
    git->start();
}

} // namespace

bool LocalM3uCatalog::isCloned() const
{
    if (rootDir_.isEmpty())
        return false;
    QDir dir(rootDir_);
    return dir.exists() && dir.exists(QStringLiteral("README.md"));
}

void LocalM3uCatalog::cloneAsync(std::function<void(bool ok, QString message)> done)
{
    if (rootDir_.isEmpty())
        rootDir_ = defaultRootDir();
    if (isCloned()) {
        if (done) done(true, rootDir_);
        return;
    }

    emit progress(QStringLiteral("Cloning junguler/m3u-radio-music-playlists..."));

    // 30 min: the repo is 2.4 GB, so half an hour on a slow link is plausible.
    // --progress forces the redraw even though stderr is a pipe here.
    runGitAsync(this,
        {QStringLiteral("clone"), QStringLiteral("--depth=1"),
         QStringLiteral("--progress"),
         QString::fromLatin1(kStreamM3uDefaultRepo), rootDir_},
        1800000,
        [this, done](bool ok, QString message) {
            if (!ok)
                qWarning() << "M3U clone failed:" << message;
            emit progress(ok ? QStringLiteral("Clone complete")
                             : QStringLiteral("Clone failed — check network"));
            if (done)
                done(ok, std::move(message));
        },
        [this](const QString &line) { emit progress(line); });
}

void LocalM3uCatalog::pullAsync(std::function<void(bool ok, QString message)> done)
{
    if (!isCloned()) {
        if (done) done(false, QStringLiteral("no clone"));
        return;
    }

    emit progress(QStringLiteral("Updating M3U catalog..."));

    runGitAsync(this,
        {QStringLiteral("-C"), rootDir_,
         QStringLiteral("pull"), QStringLiteral("--ff-only"),
         QStringLiteral("--progress")},
        900000,
        [this, done](bool ok, QString message) {
            if (!ok)
                qWarning() << "M3U pull failed:" << message;
            if (done)
                done(ok, std::move(message));
        },
        [this](const QString &line) { emit progress(line); });
}


// ══════════════════════════════════════════════════════════════════════════════
// ── Git hash tracking ────────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

QString LocalM3uCatalog::getHeadHash() const
{
    if (rootDir_.isEmpty() || !QDir(rootDir_).exists())
        return {};

    QProcess git;
    git.setProcessChannelMode(QProcess::MergedChannels);
    git.start(QStringLiteral("git"), {
        QStringLiteral("-C"), rootDir_,
        QStringLiteral("rev-parse"), QStringLiteral("HEAD")
    });

    if (!git.waitForFinished(10000) || git.exitCode() != 0)
        return {};

    return QString::fromUtf8(git.readAllStandardOutput()).trimmed();
}

bool LocalM3uCatalog::hasAggregateFiles() const
{
    if (rootDir_.isEmpty()) return false;
    return QFileInfo::exists(
        rootDir_ + QStringLiteral("/---everything-full-repo.m3u"));
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Core raw parser (no QString, no QRegularExpression) ──────────────────────
// ══════════════════════════════════════════════════════════════════════════════

QByteArray LocalM3uCatalog::urlToFileName(const QByteArray &url)
{
    // Fast last-segment extraction without QString conversion
    int lastSlash = url.lastIndexOf('/');
    if (lastSlash >= 0 && lastSlash + 1 < url.size())
        return url.mid(lastSlash + 1);
    return url;
}

// ── URL-to-filename fallback (file-static helper, not a class member) ──────

static QByteArray extractUrlFileName(const QByteArray &url)
{
    int lastSlash = url.lastIndexOf('/');
    if (lastSlash >= 0 && lastSlash + 1 < url.size())
        return url.mid(lastSlash + 1);
    return url;
}

// ── Core parsing engine (shared by vector and callback overloads) ───────────
//
// Scans @p content line by line; for each URL line encountered, builds a
// RawStation and calls @p emitStation(RawStation &).  The EXTINF state
// (name, bitrate) is carried across consecutive lines within one file.
template <typename EmitFn>
static void parseContentImpl(const QByteArray &content, EmitFn &&emitStation)
{
    const char *p = content.constData();
    const char *end = p + content.size();

    QByteArray currentName;
    int currentBitrate = 0;
    bool hasExtinf = false;

    while (p < end) {
        // Find end of line
        const char *nl = static_cast<const char *>(memchr(p, '\n', end - p));
        if (!nl) nl = end;

        // Skip \r before \n
        int len = (nl > p && nl[-1] == '\r') ? (nl - 1 - p) : (nl - p);

        if (len > 0) {
            if (p[0] == '#') {
                // ── #EXTINF line ──────────────────────────────────
                if (len > 8 && memcmp(p, "#EXTINF:", 8) == 0) {
                    // Find comma after optional duration
                    const char *comma = static_cast<const char *>(
                        memchr(p + 8, ',', len - 8));
                    if (comma) {
                        int nameLen = len - (comma - p) - 1;
                        currentName = QByteArray(comma + 1, nameLen).trimmed();
                        hasExtinf = true;
                    }

                    // tvg-bitrate attribute
                    const QByteArray line(p, len);
                    int tvgPos = line.indexOf("tvg-bitrate", 8);
                    if (tvgPos >= 0) {
                        currentBitrate = 0;
                        // Scan after "tvg-bitrate" for digits
                        const QByteArray after = line.mid(tvgPos + 11);
                        int si = 0;
                        while (si < after.size() &&
                               (after[si] == '=' || after[si] == '"' ||
                                after[si] == ' '))
                            ++si;
                        while (si < after.size() && after[si] >= '0' &&
                               after[si] <= '9') {
                            currentBitrate = currentBitrate * 10 +
                                             (after[si] - '0');
                            ++si;
                        }
                    }
                }
            } else {
                // ── URL line ──────────────────────────────────────
                QByteArray url(p, len);
                url = url.trimmed();
                if (!url.isEmpty() && url[0] != '#') {
                    RawStation rs;
                    rs.url = url;
                    rs.name = hasExtinf && !currentName.isEmpty()
                                  ? currentName
                                  : extractUrlFileName(url);
                    rs.bitrate = currentBitrate;

                    // Codec from URL suffix
                    if (url.contains(".mp3"))             rs.codec = "MP3";
                    else if (url.contains(".aac") ||
                             url.contains(".m4a"))        rs.codec = "AAC";
                    else if (url.contains(".ogg") ||
                             url.contains(".vorbis"))     rs.codec = "OGG";
                    else if (url.contains(".flac"))       rs.codec = "FLAC";
                    else if (url.contains(".opus"))       rs.codec = "OPUS";
                    else if (url.contains(".wma"))        rs.codec = "WMA";
                    else                                  rs.codec = "?";

                    // Source detection (Radioparadise vs default)
                    if (url.contains("radioparadise.com"))
                        rs.source = "radioparadise";
                    else
                        rs.source = "junguler";

                    emitStation(rs);
                    hasExtinf = false;
                    currentName.clear();
                    currentBitrate = 0;
                }
            }
        }
        p = nl + 1;
    }
}

// ── Vector-based overload (original API, used by tests) ───────────────────

QVector<RawStation> LocalM3uCatalog::parseContent(const QByteArray &content)
{
    QVector<RawStation> out;
    parseContentImpl(content, [&out](RawStation &rs) {
        out.append(std::move(rs));
    });
    return out;
}

// ── Streaming overload (memory-efficient for large aggregate files) ──────

void LocalM3uCatalog::parseContent(const QByteArray &content,
                                   StationCallback callback)
{
    parseContentImpl(content, std::move(callback));
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Phase 1: Aggregate files (fast, ~600 ms, no genre) ──────────────────────
// ══════════════════════════════════════════════════════════════════════════════

M3uParseResult LocalM3uCatalog::scanAggregateFiles()
{
    M3uParseResult result;
    if (rootDir_.isEmpty() || !QDir(rootDir_).exists())
        return result;

    const QStringList aggFiles = {
        QStringLiteral("---everything-full-repo.m3u"),
        QStringLiteral("---everything-full-repo2.m3u"),
    };

    QSet<QByteArray> seen;

    for (const auto &filename : aggFiles) {
        const QString path = rootDir_ + QLatin1Char('/') + filename;
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly))
            continue;

        QByteArray content = f.readAll();
        f.close();

        auto raw = parseContent(content);
        for (auto &rs : raw) {
            if (seen.contains(rs.url))
                continue;
            seen.insert(rs.url);
            // genre left empty — unknown for aggregate files
            result.stations.append(rs);
        }
    }

    result.seenUrls = std::move(seen);
    return result;
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Phase 2: Root genre files (fast, ~16 ms, genre from filename) ──────────
// ══════════════════════════════════════════════════════════════════════════════

M3uParseResult LocalM3uCatalog::scanRootGenreFiles()
{
    M3uParseResult result;
    if (rootDir_.isEmpty() || !QDir(rootDir_).exists())
        return result;

    QDirIterator it(rootDir_, {QStringLiteral("*.m3u")}, QDir::Files);
    QSet<QByteArray> seen;

    while (it.hasNext()) {
        const QString fp = it.next();
        const QFileInfo fi(fp);
        const QString baseName = fi.completeBaseName();

        // Skip aggregate/auxiliary files
        if (baseName.startsWith(QLatin1String("---")) ||
            baseName.startsWith(QLatin1Char('+')))
            continue;

        const QByteArray genre = baseName.toUtf8().toLower();

        QFile f(fp);
        if (!f.open(QIODevice::ReadOnly))
            continue;
        QByteArray content = f.readAll();
        f.close();

        auto raw = parseContent(content);
        for (auto &rs : raw) {
            if (seen.contains(rs.url))
                continue;
            seen.insert(rs.url);
            rs.genre = genre;
            result.stations.append(rs);
        }
    }

    result.seenUrls = std::move(seen);
    return result;
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Phase 3: Deep scan (file list, dedup against existing) ──────────────────
// ══════════════════════════════════════════════════════════════════════════════

M3uParseResult LocalM3uCatalog::scanFiles(const QVector<QString> &filePaths,
                                           QSet<QByteArray> &seenUrls)
{
    M3uParseResult result;

    for (const auto &fp : filePaths) {
        QFile f(fp);
        if (!f.open(QIODevice::ReadOnly))
            continue;
        QByteArray content = f.readAll();
        f.close();

        auto raw = parseContent(content);
        for (auto &rs : raw) {
            if (seenUrls.contains(rs.url))
                continue;
            seenUrls.insert(rs.url);

            // Genre from filename — for subdir files this is often
            // the source dir name (e.g. "app_radio-fm") rather than
            // a real genre, but keep it for searchability.
            const QString baseName = QFileInfo(fp).completeBaseName();
            if (!baseName.startsWith(QLatin1String("---")) &&
                !baseName.startsWith(QLatin1Char('+')))
                rs.genre = baseName.toUtf8().toLower();

            result.stations.append(rs);
        }
    }

    result.seenUrls = seenUrls;  // ref back to caller's set
    return result;
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Legacy scanning (slow, backwards compat) ─────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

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
        const QString baseName = fi.completeBaseName();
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
            auto m = kExtinfRe.match(line);
            if (m.hasMatch()) {
                currentName = m.captured(1).trimmed();
                auto bm = kBitrateRe.match(line);
                currentBitrateAttr = bm.hasMatch() ? bm.captured(1) : QString();
            }
            continue;
        }

        if (line.isEmpty())
            continue;

        M3uStation s;
        s.url = line;
        s.name = currentName.isEmpty()
                    ? QFileInfo(line).fileName()
                    : currentName;
        s.genre = genre;
        s.bitrate = currentBitrateAttr.toInt();

        if (kRadioParadiseRe.match(line).hasMatch())
            s.source = QStringLiteral("radioparadise");
        else
            s.source = QStringLiteral("junguler");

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
        currentName.clear();
        currentBitrateAttr.clear();
    }

    return out;
}
