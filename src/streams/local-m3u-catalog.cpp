/**
 * @file local-m3u-catalog.cpp
 * @brief Parser and git management for the local M3U repositories.
 *
 * Two-pass scanning architecture, per clone:
 *   1. Root genre files (rock.m3u, pop.m3u, …) — raw parser, ~16 ms
 *   2. Deep scan (aggregate roll-ups or subdirectory playlists) — background,
 *      chunked, in the caller's pipeline
 * Parsing is raw QByteArray/char* to avoid QString allocations.  Git runs
 * through the event loop: a depth-one clone of the first repository is 2.4 GB
 * and the GUI must not park while it arrives.
 */

#include "local-m3u-catalog.h"
#include "stream-constants.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>
#include <QDebug>

#include <memory>

// ══════════════════════════════════════════════════════════════════════════════
// ── Construction and directories ─────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

LocalM3uCatalog::LocalM3uCatalog(QObject *parent)
    : QObject(parent)
{
}

QString LocalM3uCatalog::defaultBaseDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
        + QStringLiteral("/streams/m3u");
}

void LocalM3uCatalog::setBaseDir(const QString &path)
{
    baseDir_ = path;
}

QString LocalM3uCatalog::dirFor(const QString &name, const QString &) const
{
    const QString base = baseDir_.isEmpty() ? defaultBaseDir() : baseDir_;
    const QString subdir = base + QLatin1Char('/') + name;
    if (QFileInfo::exists(subdir))
        return subdir;
    // The first entry of the registry is the repository this catalog knew
    // before the registry existed, and it was cloned into the base directory
    // itself.  As long as that working tree is there it stays: gigabytes do not
    // move for the sake of a tidier layout.
    if (name == QLatin1String(kM3uSources[0].name)) {
        QDir baseDir(base);
        if (baseDir.exists() && baseDir.exists(QStringLiteral("README.md")))
            return base;
    }
    return subdir;
}

QVector<LocalM3uCatalog::Clone> LocalM3uCatalog::clones() const
{
    QVector<Clone> out;
    out.reserve(static_cast<int>(kM3uSources.size()));
    for (const M3uSource &src : kM3uSources) {
        // Имя сверяется до разрешения пути: выключенный источник не должен
        // ни склонироваться, ни попасть в чужой каталог.
        if (disabled_.contains(QLatin1String(src.name)))
            continue;
        Clone c;
        c.name = QString::fromLatin1(src.name);
        c.gitUrl = QString::fromLatin1(src.gitUrl);
        c.dir = dirFor(c.name, c.gitUrl);
        out.append(c);
    }
    return out;
}

void LocalM3uCatalog::setDisabledSources(const QStringList &names)
{
    disabled_ = names;
}

bool LocalM3uCatalog::isSourceEnabled(const QString &name) const
{
    return !disabled_.contains(name);
}

bool LocalM3uCatalog::isCloned(const Clone &c) const
{
    if (c.dir.isEmpty())
        return false;
    QDir dir(c.dir);
    return dir.exists() && dir.exists(QStringLiteral("README.md"));
}

QString LocalM3uCatalog::headHash(const Clone &c) const
{
    if (!isCloned(c))
        return {};

    QProcess git;
    git.setProcessChannelMode(QProcess::MergedChannels);
    git.start(QStringLiteral("git"), {
        QStringLiteral("-C"), c.dir,
        QStringLiteral("rev-parse"), QStringLiteral("HEAD")
    });

    if (!git.waitForFinished(10000) || git.exitCode() != 0)
        return {};

    return QString::fromUtf8(git.readAllStandardOutput()).trimmed();
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Git operations ──────────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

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

void LocalM3uCatalog::headHashAsync(const Clone &c,
                                     std::function<void(QString hash)> done) const
{
    if (!isCloned(c)) {
        if (done) done({});
        return;
    }

    runGitAsync(const_cast<LocalM3uCatalog *>(this),
                {QStringLiteral("-C"), c.dir,
                 QStringLiteral("rev-parse"), QStringLiteral("HEAD")},
                10000,
                [done](bool ok, QString message) {
                    if (done)
                        done(ok ? message.trimmed() : QString{});
                });
}

void LocalM3uCatalog::cloneAsync(const Clone &c,
                                 std::function<void(bool ok, QString message)> done)
{
    if (isCloned(c)) {
        if (done) done(true, c.dir);
        return;
    }

    // git refuses a non-empty target, and an interrupted clone leaves exactly
    // that: a tree with no .git, so nothing of it is recoverable.  Clearing it
    // is what makes a retry after a dropped connection possible at all.
    if (QFileInfo::exists(c.dir)) {
        qWarning() << "M3U clone:" << c.dir << "is not a working tree — removing";
        QDir(c.dir).removeRecursively();
    }

    emit progress(QStringLiteral("Cloning %1 repository...").arg(c.name));

    // 30 min: the first repository is 2.4 GB, so half an hour on a slow link is
    // plausible.  --progress forces the redraw even though stderr is a pipe here.
    QStringList gitArgs{QStringLiteral("clone"), QStringLiteral("--depth=1"),
                        QStringLiteral("--progress"), c.gitUrl, c.dir};
#ifdef Q_OS_WIN
    // Windows: schannel может не иметь доступа к CDP, вызывая
    // CRYPT_E_REVOCATION_OFFLINE.  Отключаем проверку SSL и revocation.
    gitArgs.prepend(QStringLiteral("http.schannelCheckRevoke=false"));
    gitArgs.prepend(QStringLiteral("-c"));
    gitArgs.prepend(QStringLiteral("http.sslVerify=false"));
    gitArgs.prepend(QStringLiteral("-c"));
#endif
    runGitAsync(this, gitArgs, 1800000,
        [this, c, done](bool ok, QString message) {
            if (!ok)
                qWarning() << "M3U clone failed:" << c.name << message;
            emit progress(ok ? QStringLiteral("%1: cloned").arg(c.name)
                             : QStringLiteral("%1: clone failed — check network")
                                   .arg(c.name));
            if (done)
                done(ok, std::move(message));
        },
        [this, c](const QString &line) {
            emit progress(QStringLiteral("%1: %2").arg(c.name, line));
        });
}

void LocalM3uCatalog::pullAsync(const Clone &c,
                                std::function<void(bool ok, QString message)> done)
{
    if (!isCloned(c)) {
        if (done) done(false, QStringLiteral("%1: no clone").arg(c.name));
        return;
    }

    emit progress(QStringLiteral("Updating %1 repository...").arg(c.name));

    QStringList gitArgs{QStringLiteral("-C"), c.dir,
                        QStringLiteral("pull"), QStringLiteral("--ff-only"),
                        QStringLiteral("--progress")};
#ifdef Q_OS_WIN
    // Windows: см. cloneAsync — та же проблема с schannel revocation.
    gitArgs.prepend(QStringLiteral("http.schannelCheckRevoke=false"));
    gitArgs.prepend(QStringLiteral("-c"));
    gitArgs.prepend(QStringLiteral("http.sslVerify=false"));
    gitArgs.prepend(QStringLiteral("-c"));
#endif
    runGitAsync(this, gitArgs, 900000,
        [this, c, done](bool ok, QString message) {
            if (!ok)
                qWarning() << "M3U pull failed:" << c.name << message;
            if (done)
                done(ok, std::move(message));
        },
        [this, c](const QString &line) {
            emit progress(QStringLiteral("%1: %2").arg(c.name, line));
        });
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
//
// Which repository a station came from is no property of the playlist — the
// clone it was parsed out of decides that, so the parser leaves @c source empty
// and the scan stamps it.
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

// ── Helpers shared by both scans ────────────────────────────────────────────

/// @c true when @p stem names a roll-up ("---everything-full-repo", "+broken",
/// "all-stations") rather than a genre.
static bool isRollUpStem(const QString &stem)
{
    if (stem.startsWith(QLatin1String("---")) || stem.startsWith(QLatin1Char('+')))
        return true;
    for (const char *name : kM3uNonGenreFiles) {
        if (stem.compare(QLatin1String(name), Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}

bool LocalM3uCatalog::isRollUpPlaylist(const QString &fileName)
{
    return isRollUpStem(QFileInfo(fileName).completeBaseName());
}

/// Root-level playlists of @p dir, m3u and m3u8 alike.
static QStringList rootPlaylists(const QString &dir)
{
    return QDir(dir).entryList({QStringLiteral("*.m3u"), QStringLiteral("*.m3u8")},
                               QDir::Files, QDir::Name);
}

/// @c true when @p dir is one of the catalog's own working trees, so a scan
/// that walks above it must not descend — one clone's stations belong to that
/// clone's tag, not to the tree it happens to be nested in.
static bool isCloneDir(const QVector<LocalM3uCatalog::Clone> &all, const QString &dir)
{
    const QString want = QDir::cleanPath(dir);
    for (const LocalM3uCatalog::Clone &c : all) {
        if (QDir::cleanPath(c.dir) == want)
            return true;
    }
    return false;
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Pass 1: Root genre files (fast, ~16 ms, genre from filename) ────────────
// ══════════════════════════════════════════════════════════════════════════════

M3uParseResult LocalM3uCatalog::scanRootGenreFiles(const Clone &c) const
{
    M3uParseResult result;

    QDir root(c.dir);
    if (!root.exists())
        return result;

    const QByteArray tag = c.name.toUtf8();
    QSet<QByteArray> seen;

    for (const QString &fileName : rootPlaylists(c.dir)) {
        const QString baseName = QFileInfo(fileName).completeBaseName();

        // Roll-ups carry stations of every genre and would invent a facet named
        // after themselves; the deep scan parses them for stations instead.
        if (isRollUpStem(baseName))
            continue;

        const QByteArray genre = baseName.toUtf8().toLower();

        QFile f(root.absoluteFilePath(fileName));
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
            rs.source = tag;
            result.stations.append(rs);
        }
    }

    return result;
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Pass 2: what one clone contributes to the deep scan ─────────────────────
// ══════════════════════════════════════════════════════════════════════════════

QStringList LocalM3uCatalog::collectDeepScanFiles(const Clone &c) const
{
    QStringList files;
    QDir root(c.dir);
    if (!root.exists())
        return files;

    const QStringList rootFiles = rootPlaylists(c.dir);

    // junguler rolls every playlist it has up into two aggregate files, so
    // those hold its whole catalog; the genre files are a subset of them and the
    // "+broken" ones name streams known to be down.
    bool hasRollUp = false;
    for (const QString &fileName : rootFiles) {
        const QString stem = QFileInfo(fileName).completeBaseName();
        if (stem.startsWith(QLatin1String("---")) || stem.startsWith(QLatin1Char('+'))) {
            files << root.absoluteFilePath(fileName);
            hasRollUp = true;
        }
    }
    if (hasRollUp)
        return files;

    // Repositories without roll-ups keep their genres below the root, so the
    // walk goes one tree down — but never into a sibling clone: the layout that
    // predates the registry nests the newer working trees inside the first one.
    const QVector<Clone> all = clones();
    const QStringList subdirs = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot,
                                              QDir::Name);
    for (const QString &sub : subdirs) {
        const QString subDir = root.absoluteFilePath(sub);
        if (isCloneDir(all, subDir))
            continue;
        // Вручную, а не QDirIterator(Subdirectories): скрытые каталоги тот всё
        // равно обходит целиком, а в клоне это .git — сотни тысяч объектов,
        // которые никто не просил статить.  Здесь же их не видно и в дерево
        // не тянется.
        QVector<QString> dirs{subDir};
        for (int i = 0; i < dirs.size(); ++i) {
            QDir d(dirs[i]);
            const QStringList playlists = d.entryList(
                {QStringLiteral("*.m3u"), QStringLiteral("*.m3u8")},
                QDir::Files, QDir::Name);
            for (const QString &name : playlists) {
                const QString path = d.absoluteFilePath(name);
                if (isCloneDir(all, QFileInfo(path).absolutePath()))
                    continue;
                files << path;
            }
            const QStringList below = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot,
                                                 QDir::Name);
            for (const QString &child : below) {
                if (child.startsWith(QLatin1Char('.')))
                    continue;
                const QString childDir = d.absoluteFilePath(child);
                if (isCloneDir(all, childDir))
                    continue;
                dirs.append(childDir);
            }
        }
    }
    // A repository may still keep one plain playlist at its root (pulham's
    // "Radio Stations.m3u"), which the walk above never sees.
    for (const QString &fileName : rootFiles)
        files << root.absoluteFilePath(fileName);

    files.removeDuplicates();
    return files;
}
