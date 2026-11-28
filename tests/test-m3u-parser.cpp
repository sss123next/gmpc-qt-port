/**
 * @file test-m3u-parser.cpp
 * @brief Fuzz / edge-case tests for LocalM3uCatalog::parseContent().
 *
 * Exercises the memchr-based raw parser with valid M3U data, malformed
 * EXTINF tags, binary garbage, empty inputs, and various corner cases.
 */

#include "streams/local-m3u-catalog.h"   // RawStation, parseContent

#include <QByteArray>
#include <QFile>
#include <QTemporaryDir>
#include <QVector>

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

// ── Helpers ──────────────────────────────────────────────────────────────────

/// Parse content and return the number of stations.
static int countStations(const QByteArray &content) {
    return LocalM3uCatalog::parseContent(content).size();
}

/// Parse content and return the first station (or a null-ish one if empty).
static RawStation firstStation(const QByteArray &content) {
    auto v = LocalM3uCatalog::parseContent(content);
    if (v.isEmpty()) return {};
    return v.first();
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Smoke: valid inputs ──────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("parseContent: single URL without EXTINF") {
    auto v = LocalM3uCatalog::parseContent(
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].url == "http://example.com/stream.mp3");
    // Without EXTINF the name falls back to urlToFileName (= last path segment)
    CHECK(v[0].name == "stream.mp3");
    CHECK(v[0].codec == "MP3");
}

TEST_CASE("parseContent: EXTINF with name and URL") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF: -1,My Cool Station\n"
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "My Cool Station");
    CHECK(v[0].url  == "http://example.com/stream.mp3");
    CHECK(v[0].codec == "MP3");
}

TEST_CASE("parseContent: multiple entries") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF: -1,Rock Radio\n"
        "http://example.com/rock.mp3\n"
        "#EXTINF: -1,Jazz FM\n"
        "http://example.com/jazz.aac\n");
    REQUIRE(v.size() == 2);
    CHECK(v[0].name == "Rock Radio");
    CHECK(v[0].url  == "http://example.com/rock.mp3");
    CHECK(v[1].name == "Jazz FM");
    CHECK(v[1].url  == "http://example.com/jazz.aac");
}

TEST_CASE("parseContent: EXTINF with tvg-bitrate") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF: -1 tvg-bitrate=\"128\",Pop Music\n"
        "http://example.com/pop.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "Pop Music");
    CHECK(v[0].bitrate == 128);
}

TEST_CASE("parseContent: codec detection") {
    struct { const char *url; const char *expected; } cases[] = {
        {"http://x.com/s.mp3",    "MP3"},
        {"http://x.com/s.aac",    "AAC"},
        {"http://x.com/s.m4a",    "AAC"},
        {"http://x.com/s.ogg",    "OGG"},
        {"http://x.com/s.vorbis", "OGG"},
        {"http://x.com/s.flac",   "FLAC"},
        {"http://x.com/s.opus",   "OPUS"},
        {"http://x.com/s.wma",    "WMA"},
        {"http://x.com/s.wav",    "?"},
        {"http://x.com/stream",   "?"},
    };
    for (const auto &c : cases) {
        CAPTURE(c.url);
        QByteArray m3u = QByteArray(c.url) + "\n";
        auto v = LocalM3uCatalog::parseContent(m3u);
        CHECK(v.size() == 1);
        CHECK(v[0].codec == c.expected);
    }
}

TEST_CASE("parseContent: source detection") {
    auto v = LocalM3uCatalog::parseContent(
        "http://radioparadise.com/listen.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].source == "radioparadise");

    v = LocalM3uCatalog::parseContent(
        "http://other-station.com/stream.ogg\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].source == "junguler");
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Edge: empty / minimal inputs ─────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("parseContent: empty content returns no stations") {
    CHECK(countStations(QByteArray()) == 0);
}

TEST_CASE("parseContent: only newlines returns no stations") {
    CHECK(countStations("\n\n\n") == 0);
}

TEST_CASE("parseContent: only whitespace returns no stations") {
    CHECK(countStations("   \t  \n  \n") == 0);
}

TEST_CASE("parseContent: only comments returns no stations") {
    CHECK(countStations("# comment line\n# another comment\n") == 0);
}

TEST_CASE("parseContent: URL without trailing newline") {
    auto v = LocalM3uCatalog::parseContent(
        "http://example.com/stream.mp3");
    REQUIRE(v.size() == 1);
    CHECK(v[0].url == "http://example.com/stream.mp3");
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Edge: malformed EXTINF ──────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("parseContent: EXTINF without comma — no name extracted") {
    // No comma → hasExtinf stays false → name = urlToFileName(url)
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1\n"
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "stream.mp3");
}

TEST_CASE("parseContent: EXTINF with empty name (nothing after comma)") {
    // Comma exists but name part is zero-length → currentName is empty
    // hasExtinf=true, but currentName.isEmpty() → falls back to urlToFileName
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,\n"
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "stream.mp3");
}

TEST_CASE("parseContent: EXTINF with only comma, no duration") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:,\n"
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "stream.mp3");
}

TEST_CASE("parseContent: EXTINF-like but wrong prefix (not parsed)") {
    // #extinf (lowercase) does NOT match #EXTINF (case-sensitive memcmp)
    // → hasExtinf stays false → name = urlToFileName(url)
    auto v = LocalM3uCatalog::parseContent(
        "#extinf:-1,Wrong Case\n"
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "stream.mp3");
}

TEST_CASE("parseContent: EXTINF with leading whitespace — line is a URL") {
    // Leading space makes the line start with ' ', not '#'.  The parser
    // treats it as a URL, trims it, then rejects it because the trimmed
    // result starts with '#' → the entire line is silently skipped.
    auto v = LocalM3uCatalog::parseContent(
        "  #EXTINF:-1,Station Name\n"
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].url == "http://example.com/stream.mp3");
    // The "Station Name" was lost — this is expected parser behaviour.
    CHECK(v[0].name == "stream.mp3");  // fallback
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Edge: line endings ──────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("parseContent: Windows CRLF endings") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,Rock Radio\r\n"
        "http://example.com/rock.mp3\r\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "Rock Radio");
    CHECK(v[0].url  == "http://example.com/rock.mp3");
}

TEST_CASE("parseContent: mixed line endings") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,First\n"
        "http://first.mp3\r\n"
        "#EXTINF:-1,Second\r\n"
        "http://second.aac\n");
    REQUIRE(v.size() == 2);
    CHECK(v[0].name == "First");
    CHECK(v[1].name == "Second");
}

TEST_CASE("parseContent: bare CR without LF") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,Radio\r"
        "http://radio.mp3\r");
    // CR without LF is NOT treated as newline → single long line
    // "#EXTINF:-1,Radiohttp://radio.mp3" which starts with '#' → comment
    CHECK(v.size() == 0);
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Edge: binary / garbage data ─────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("parseContent: null bytes in content") {
    // Null byte is not a newline delimiter → parser sees one long line
    // up to the first \n, which includes the null + everything after it.
    QByteArray garbage("http://x.com/s.mp3\0#EXTINF:-1,Name\nhttp://y.com\n", 45);
    auto v = LocalM3uCatalog::parseContent(garbage);
    // First "line": "http://x.com/s.mp3\0#EXTINF:-1,Name" → valid URL.
    // Second "line": "http://y.c" (truncated at length 45) → valid URL.
    REQUIRE(v.size() == 2);
    CHECK(v[0].url.startsWith("http://x.com/"));
    CHECK(v[1].url == "http://y.c");
}

TEST_CASE("parseContent: binary garbage") {
    // Random binary data that doesn't start with '#' and doesn't contain
    // newlines — should be treated as one huge URL line.
    QByteArray garbage;
    garbage.resize(256);
    for (int i = 0; i < 256; ++i)
        garbage[i] = static_cast<char>((i * 17 + 43) & 0xFF);
    // Ensure no newline bytes in the garbage
    for (int i = 0; i < 256; ++i)
        if (garbage[i] == '\n' || garbage[i] == '\r')
            garbage[i] = 'X';

    auto v = LocalM3uCatalog::parseContent(garbage);
    // Should produce one station with this "URL" and codec "?"
    CHECK(v.size() == 1);
    CHECK(v[0].codec == "?");
}

TEST_CASE("parseContent: extremely long URL") {
    QByteArray url = "http://x.com/";
    url.append(QByteArray(4000, 'a')); // 4K path
    url.append(".mp3");

    auto v = LocalM3uCatalog::parseContent(url + "\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].url.size() == url.size());
    CHECK(v[0].codec == "MP3");
    // Name falls back to urlToFileName = last path segment
    CHECK(v[0].name == QByteArray(4000, 'a') + ".mp3");
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Edge: URL / name corner cases ───────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("parseContent: URL with query parameters") {
    auto v = LocalM3uCatalog::parseContent(
        "http://example.com/stream?param=value&other=123\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].url == "http://example.com/stream?param=value&other=123");
    CHECK(v[0].codec == "?");  // no .ext in URL
}

TEST_CASE("parseContent: Unicode station name") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,Радио Рок\n"
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == QByteArray("Радио Рок"));  // UTF-8 encoded
}

TEST_CASE("parseContent: duplicate URLs are NOT deduped") {
    // parseContent is a pure parser — it does NOT dedup.
    // Each call returns everything it parsed.
    auto v = LocalM3uCatalog::parseContent(
        "http://example.com/same.mp3\n"
        "http://example.com/same.mp3\n");
    // Both lines produce stations even though URLs are identical.
    // Dedup is the caller's responsibility (scanRootGenreFiles, etc.).
    REQUIRE(v.size() == 2);
    CHECK(v[0].url == v[1].url);
}

TEST_CASE("parseContent: EXTINF applies only to the immediately following URL") {
    // The parser resets hasExtinf after each URL line, so the name is
    // NOT inherited by subsequent URLs without their own EXTINF.
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,First\n"
        "http://first.mp3\n"
        "http://also-first.mp3\n");   // ← name resets, falls back to filename
    REQUIRE(v.size() == 2);
    CHECK(v[0].name == "First");
    CHECK(v[1].name == "also-first.mp3");  // not inherited
}

TEST_CASE("parseContent: EXTINF name trimmed") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,   Spaced Out   \n"
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "Spaced Out");  // trimmed
}

TEST_CASE("parseContent: empty URL line after EXTINF is skipped") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,Name\n"
        "\n"                           // empty line → skipped
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "Name");
    CHECK(v[0].url  == "http://example.com/stream.mp3");
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Edge: #EXTINF variations ────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("parseContent: EXTINF with negative and zero duration") {
    // Both -1 and 0 are common in M3U files; parser ignores duration value.
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,Station A\nhttp://a.mp3\n"
        "#EXTINF:0,Station B\nhttp://b.mp3\n");
    REQUIRE(v.size() == 2);
    CHECK(v[0].name == "Station A");
    CHECK(v[1].name == "Station B");
}

TEST_CASE("parseContent: multiple tvg attributes") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1 tvg-id=\"rock1\" tvg-bitrate=\"320\" tvg-logo=\"x.png\",Rock 320\n"
        "http://example.com/rock.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "Rock 320");
    CHECK(v[0].bitrate == 320);
}

TEST_CASE("parseContent: EXTINF with special characters") {
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,100% Rock & Roll! [HQ] (24/7)\n"
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "100% Rock & Roll! [HQ] (24/7)");
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Edge: weird but technically valid M3U ────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("parseContent: URL with IP address and port") {
    auto v = LocalM3uCatalog::parseContent(
        "http://192.168.1.1:8000/radio.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].url == "http://192.168.1.1:8000/radio.mp3");
    CHECK(v[0].codec == "MP3");
}

TEST_CASE("parseContent: HTTPS URL") {
    auto v = LocalM3uCatalog::parseContent(
        "https://example.com/secure.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].url == "https://example.com/secure.mp3");
}

TEST_CASE("parseContent: icy:// URL") {
    auto v = LocalM3uCatalog::parseContent(
        "icy://example.com:8000/stream\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].url == "icy://example.com:8000/stream");
    CHECK(v[0].codec == "?");  // no .ext
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Fuzz: stress test with systematic garbage generation ────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("parseContent: pure ASCII noise of varying lengths") {
    for (int len = 1; len <= 64; ++len) {
        QByteArray noise;
        noise.resize(len);
        for (int i = 0; i < len; ++i)
            noise[i] = static_cast<char>('!' + (i % 90));  // printable ASCII
        // Never crashes
        auto v = LocalM3uCatalog::parseContent(noise);
        // May produce a station or not — just must not crash
        CHECK(v.size() <= 1);
    }
}

TEST_CASE("parseContent: all bytes 0x01-0xFF without newlines") {
    QByteArray all;
    for (int b = 1; b <= 255; ++b) {
        if (b == '\n' || b == '\r') continue;
        all.append(static_cast<char>(b));
    }
    auto v = LocalM3uCatalog::parseContent(all);
    // One blob — treated as a single URL line
    CHECK(v.size() == 1);
}

TEST_CASE("parseContent: parser is stateless (calling twice yields same)") {
    QByteArray data(
        "#EXTINF:-1,Test\n"
        "http://example.com/t.mp3\n");
    auto v1 = LocalM3uCatalog::parseContent(data);
    auto v2 = LocalM3uCatalog::parseContent(data);
    REQUIRE(v1.size() == 1);
    REQUIRE(v2.size() == 1);
    CHECK(v1[0].url == v2[0].url);
    CHECK(v1[0].name == v2[0].name);
}

// ══════════════════════════════════════════════════════════════════════════════
// ── urlToFileName is private — tested indirectly via parseContent fallback ──
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("parseContent: name fallback to urlToFileName when no EXTINF") {
    // Without EXTINF, the station name falls back to the last path segment.
    auto v = LocalM3uCatalog::parseContent(
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    // urlToFileName extracts "stream.mp3" from the URL.
    // parseContent sets name = "" (no EXTINF), but the RawStation
    // name field should be what urlToFileName returns.
    // Actually, looking at the parser: when hasExtinf is false,
    // it uses urlToFileName(url) as name. Let's verify.
    CHECK(v[0].name == "stream.mp3");
}

TEST_CASE("parseContent: name fallback with nested paths") {
    auto v = LocalM3uCatalog::parseContent(
        "http://example.com/music/rock/station.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "station.mp3");
}

TEST_CASE("parseContent: name fallback with trailing slash") {
    // urlToFileName: trailing slash means lastSlash+1 == url.size() →
    // the condition is false → returns the full URL (!).  This is an
    // existing quirk of urlToFileName, not a parser bug.
    auto v = LocalM3uCatalog::parseContent(
        "http://example.com/station/\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "http://example.com/station/");
}

TEST_CASE("parseContent: multiple #EXTINF lines without URLs in between") {
    // If two EXTINF lines appear back-to-back, the second overwrites/clears
    // the first's name — then the following URL gets the second name.
    auto v = LocalM3uCatalog::parseContent(
        "#EXTINF:-1,First Name\n"
        "#EXTINF:-1,Second Name\n"
        "http://example.com/stream.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].name == "Second Name");
}

TEST_CASE("parseContent: comment-only file with #EXTINF-looking lines") {
    // Lines starting with # are always treated as comments, not URLs.
    // Even if they look like URLs after the #.
    auto v = LocalM3uCatalog::parseContent(
        "#http://evil.com/trap.mp3\n"
        "#EXTINF:-1,trapped\n"
        "http://real.com/real.mp3\n");
    REQUIRE(v.size() == 1);
    CHECK(v[0].url == "http://real.com/real.mp3");
}

TEST_CASE("isCloned: only a checked-out working tree counts") {
    // Refresh branches on this: false asks the user about a 2.4 GB clone,
    // true goes straight to pull.  A stray or empty directory must not be
    // mistaken for a clone.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    LocalM3uCatalog cat;

    cat.setRootDir({});
    CHECK_FALSE(cat.isCloned());

    cat.setRootDir(dir.path() + QStringLiteral("/missing"));
    CHECK_FALSE(cat.isCloned());

    cat.setRootDir(dir.path());
    CHECK_FALSE(cat.isCloned());                     // empty, but exists

    QFile readme(dir.path() + QStringLiteral("/README.md"));
    REQUIRE(readme.open(QIODevice::WriteOnly));
    readme.write("# m3u-radio-music-playlists\n");
    readme.close();
    CHECK(cat.isCloned());
}
