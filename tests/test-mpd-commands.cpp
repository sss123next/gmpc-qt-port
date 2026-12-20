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
 *
 * Since addUrlSmart is now async (signal-based), the tests verify that
 * the correct virtual method is dispatched (addUrl for playlists,
 * addStreamUrl for streams) and that the streamUrlAdded signal fires
 * with appropriate parameters.
 */

#include <QApplication>
#include <QSignalSpy>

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
    MAKE_MOCK1(addStreamUrl, void(const QString &));
};

// ── Tests ───────────────────────────────────────────────────────────────────

TEST_CASE("addUrlSmart: playlist suffix goes through addUrl (load)")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addUrl("http://example.com/playlist.m3u"))
        .TIMES(1);

    QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
    cmds.addUrlSmart("http://example.com/playlist.m3u");
    CHECK_EQ(spy.size(), 1);
    CHECK_EQ(spy[0][0].toString(), QString("http://example.com/playlist.m3u"));
    CHECK_EQ(spy[0][1].toInt(), -1);           // no song id for playlists
    CHECK(spy[0][2].toString().isEmpty());     // no error
}

TEST_CASE("addUrlSmart: .pls suffix goes through addUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addUrl("http://example.com/stations.pls"))
        .TIMES(1);

    QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
    cmds.addUrlSmart("http://example.com/stations.pls");
    CHECK_EQ(spy.size(), 1);
}

TEST_CASE("addUrlSmart: .xspf suffix goes through addUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addUrl("http://example.com/tracks.xspf"))
        .TIMES(1);

    QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
    cmds.addUrlSmart("http://example.com/tracks.xspf");
    CHECK_EQ(spy.size(), 1);
}

TEST_CASE("addUrlSmart: .asx suffix goes through addUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addUrl("http://example.com/stream.asx"))
        .TIMES(1);

    QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
    cmds.addUrlSmart("http://example.com/stream.asx");
    CHECK_EQ(spy.size(), 1);
}

TEST_CASE("addUrlSmart: .rss suffix goes through addUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addUrl("http://example.com/feed.rss"))
        .TIMES(1);

    QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
    cmds.addUrlSmart("http://example.com/feed.rss");
    CHECK_EQ(spy.size(), 1);
}

TEST_CASE("addUrlSmart: .mp3 stream goes through addStreamUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addStreamUrl("http://example.com/stream.mp3"))
        .TIMES(1);

    // addStreamUrl is async; the signal will be emitted by the real
    // implementation (not in this mock test). We just verify dispatch.
    QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
    cmds.addUrlSmart("http://example.com/stream.mp3");
    // No immediate signal — async dispatch via QFutureWatcher
    CHECK_EQ(spy.size(), 0);
}

TEST_CASE("addUrlSmart: .ogg stream goes through addStreamUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addStreamUrl("http://example.com/radio.ogg"))
        .TIMES(1);

    QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
    cmds.addUrlSmart("http://example.com/radio.ogg");
    CHECK_EQ(spy.size(), 0);
}

TEST_CASE("addUrlSmart: plain URL without extension goes through addStreamUrl")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addStreamUrl("http://example.com/stream"))
        .TIMES(1);

    QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
    cmds.addUrlSmart("http://example.com/stream");
    CHECK_EQ(spy.size(), 0);
}

TEST_CASE("addUrlSmart: case-insensitive suffix detection")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(true);

    REQUIRE_CALL(cmds, addUrl("http://example.com/playlist.M3U"))
        .TIMES(1);

    QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
    cmds.addUrlSmart("http://example.com/playlist.M3U");
    CHECK_EQ(spy.size(), 1);
}

TEST_CASE("addUrlSmart: not connected emits error signal")
{
    MockConnection conn;
    MockCommands cmds(&conn);

    ALLOW_CALL(conn, isConnected())
        .RETURN(false);

    QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
    cmds.addUrlSmart("http://example.com/stream.mp3");
    CHECK_EQ(spy.size(), 1);
    CHECK_EQ(spy[0][0].toString(), QString("http://example.com/stream.mp3"));
    CHECK_EQ(spy[0][1].toInt(), -1);
    CHECK_FALSE(spy[0][2].toString().isEmpty());  // error detail present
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

        QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
        cmds.addUrlSmart("http://x.com/list.pls");
        CHECK_EQ(spy.size(), 1);
    }
    {
        REQUIRE_CALL(cmds, addStreamUrl("http://x.com/stream"))
            .TIMES(1);

        QSignalSpy spy(&cmds, &MpdCommands::streamUrlAdded);
        cmds.addUrlSmart("http://x.com/stream");
        CHECK_EQ(spy.size(), 0);
    }
}
