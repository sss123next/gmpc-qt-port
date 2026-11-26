#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "trompeloeil-doctest.hpp"

/**
 * @file test-mpd-commands.cpp
 * @brief Unit tests for MpdCommands addStreamUrl / addUrlSmart.
 *
 * Tests suffix detection (playlist vs single stream) and error handling
 * without a real MPD connection. Uses trompeloeil mocks for Connection
 * and MpdCommands.
 */

#include <QApplication>

#include "core/mpd-commands.h"
#include "core/connection.h"

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QApplication app(argc, &argv);

// ── Mock Connection ─────────────────────────────────────────────────────────

class MockConnection : public Connection {
public:
    MAKE_MOCK4(connectToServer, bool(const QString &, int, const QString &, int));
    MAKE_CONST_MOCK0(isConnected, bool());
    MAKE_MOCK0(fetchStatus, Connection::Status());
    MAKE_MOCK0(nextEntity, mpd_entity *());
    MAKE_MOCK0(raw, mpd_connection *());
};

// ── Mock Commands (overrides addUrl + addStreamUrl; addUrlSmart is real) ────

class MockCommands : public MpdCommands {
public:
    explicit MockCommands(Connection *conn) : MpdCommands(conn) {}
    MAKE_MOCK1(addUrl, void(const QString &));
    MAKE_MOCK1(addStreamUrl, int(const QString &));
};

// ── Tests ───────────────────────────────────────────────────────────────────

TEST_CASE("addUrlSmart: playlist suffix goes through addUrl (load)")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    // Allow any isConnected calls — return true.
    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    // Expect addUrl to be called exactly once for .m3u
    REQUIRE_CALL(cmds, addUrl("http://example.com/playlist.m3u"))
        .TIMES(1);

    const auto result = cmds.addUrlSmart("http://example.com/playlist.m3u");
    CHECK(result.ok);
    CHECK(result.songId == -1);  // load path doesn't set songId
}

TEST_CASE("addUrlSmart: .pls suffix goes through addUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addUrl("http://example.com/stations.pls"))
        .TIMES(1);

    const auto result = cmds.addUrlSmart("http://example.com/stations.pls");
    CHECK(result.ok);
}

TEST_CASE("addUrlSmart: .xspf suffix goes through addUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addUrl("http://example.com/tracks.xspf"))
        .TIMES(1);

    const auto result = cmds.addUrlSmart("http://example.com/tracks.xspf");
    CHECK(result.ok);
}

TEST_CASE("addUrlSmart: .asx suffix goes through addUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addUrl("http://example.com/stream.asx"))
        .TIMES(1);

    const auto result = cmds.addUrlSmart("http://example.com/stream.asx");
    CHECK(result.ok);
}

TEST_CASE("addUrlSmart: .rss suffix goes through addUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addUrl("http://example.com/feed.rss"))
        .TIMES(1);

    const auto result = cmds.addUrlSmart("http://example.com/feed.rss");
    CHECK(result.ok);
}

TEST_CASE("addUrlSmart: .mp3 stream goes through addStreamUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addStreamUrl("http://example.com/stream.mp3"))
        .TIMES(1)
        .RETURN(42);  // mock returns song id 42

    const auto result = cmds.addUrlSmart("http://example.com/stream.mp3");
    CHECK(result.ok);
    CHECK(result.songId == 42);
}

TEST_CASE("addUrlSmart: .ogg stream goes through addStreamUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addStreamUrl("http://example.com/radio.ogg"))
        .TIMES(1)
        .RETURN(7);

    const auto result = cmds.addUrlSmart("http://example.com/radio.ogg");
    CHECK(result.ok);
    CHECK(result.songId == 7);
}

TEST_CASE("addUrlSmart: plain URL without extension goes through addStreamUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addStreamUrl("http://example.com/stream"))
        .TIMES(1)
        .RETURN(99);

    const auto result = cmds.addUrlSmart("http://example.com/stream");
    CHECK(result.ok);
    CHECK(result.songId == 99);
}

TEST_CASE("addUrlSmart: case-insensitive suffix detection")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    // .M3U (uppercase) should still route to addUrl
    REQUIRE_CALL(cmds, addUrl("http://example.com/playlist.M3U"))
        .TIMES(1);

    const auto result = cmds.addUrlSmart("http://example.com/playlist.M3U");
    CHECK(result.ok);
}

TEST_CASE("addUrlSmart: not connected returns error")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(false);

    const auto result = cmds.addUrlSmart("http://example.com/stream.mp3");
    CHECK_FALSE(result.ok);
    CHECK(result.songId == -1);
    // Should have an error detail when not connected
    CHECK_FALSE(result.errorDetail.isEmpty());
}

TEST_CASE("addUrlSmart: both suffix and no-suffix paths are covered")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    // Two calls in one test to verify the branching works repeatedly
    {
        REQUIRE_CALL(cmds, addUrl("http://x.com/list.pls"))
            .TIMES(1);

        auto r = cmds.addUrlSmart("http://x.com/list.pls");
        CHECK(r.ok);
    }
    {
        REQUIRE_CALL(cmds, addStreamUrl("http://x.com/stream"))
            .TIMES(1)
            .RETURN(33);

        auto r = cmds.addUrlSmart("http://x.com/stream");
        CHECK(r.ok);
        CHECK(r.songId == 33);
    }
}
