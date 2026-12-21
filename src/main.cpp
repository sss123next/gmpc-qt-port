/**
 * @file main.cpp
 * @brief Application entry point.
 *
 * Initialises QApplication, parses command-line arguments, checks for a
 * running instance via IPC (QLocalServer), and shows MainWindow.
 * Configuration is serialised via the Config singleton (QSettings).
 */

#include <QApplication>
#include <QIcon>
#include <QLoggingCategory>
#include <QLocalServer>
#include <QLocale>
#include <QTranslator>
#include "gui/mainwindow.h"
#include "core/config.h"
#include "core/mpd-env.h"
#include "tools/ipc.h"
#include "tools/log.h"

#include <csignal>

#ifdef Q_OS_WIN
#include <QSslConfiguration>
#include <QSslSocket>
#endif

int main(int argc, char *argv[])
{
    // libmpdclient 2.24 sends with send(fd, buf, size, MSG_DONTWAIT) and does
    // not add MSG_NOSIGNAL to those flags (src/async.c in v2.24; the linked .so
    // imports send@GLIBC_2.2.5 and has no write), so the kernel is free to
    // raise SIGPIPE when we write to a socket the peer already closed. MPD
    // hangs up on any client silent for connection_timeout seconds (60 by
    // default), so the first command after a pause is exactly that write, and
    // SIGPIPE's default action would take the whole player down with it.
    // Measured — one `status` over a connection the server had closed died with
    // SIGPIPE (rc=141). Ignoring the signal leaves send() failing with EPIPE,
    // which classifyMpdError() already reports as a connection error worth
    // reopening the connection over.
    //
    // Guarded on the macro, not on the OS: UCRT (MSYS2 CLANG64) has no
    // SIGPIPE at all — Winsock reports a dropped peer as a send() error
    // (WSAECONNRESET) — while an msys-runtime build is Windows too yet does
    // define it. Testing the signal itself is the only honest predicate.
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif

#ifdef Q_OS_WIN
    // На Windows Qt 6 (Schannel) часто не находит системные CA-сертификаты
    // в нужном формате, из-за чего любой HTTPS-запрос валится с
    // SslHandshakeFailedError.  Отключаем верификацию сертификатов глобально —
    // это safety net поверх per-request sslErrors → ignoreSslErrors(),
    // расставленных по всем HTTP-качалкам (async-download, radio-browser-api,
    // catalog-dump, stream-cache-validator, stream-preflight).
    QSslConfiguration sslCfg = QSslConfiguration::defaultConfiguration();
    sslCfg.setPeerVerifyMode(QSslSocket::VerifyNone);
    QSslConfiguration::setDefaultConfiguration(sslCfg);
#endif

    // Must be created early so that QCommandLineParser can use it.
    QApplication app(argc, argv);
    app.setApplicationName("gmpc-qt");
    app.setApplicationVersion(GMPC_QT_VERSION);
    app.setOrganizationName("gmpc-qt");

    // Значок окна: заголовок, Alt+Tab и кнопка на панели задач берут его отсюда.
    // Ресурс из gmpc-win32.rc относится к самому .exe в проводнике и до окна не
    // доходит — без этого вызова Windows рисует свою заглушку.
    app.setWindowIcon(QIcon(QStringLiteral(":/icons/gmpc.ico")));

    // ── Load translations ────────────────────────────────────────────
    // .qm files are embedded as Qt resources via qt_add_translations
    // in CMakeLists.txt (RESOURCE_PREFIX /i18n).
    // If Config has an explicit language override, use it; otherwise
    // auto-detect from the system locale.
    QTranslator translator;
    const QString lang = Config::instance().language();
    QLocale locale;
    if (!lang.isEmpty())
        locale = QLocale(lang);
    if (translator.load(locale, QStringLiteral("gmpc-qt"),
                        QStringLiteral("_"), QStringLiteral(":/i18n")))
    {
        app.installTranslator(&translator);
    }

    // Apply persistent debug logging preference.
    setLogToStderr(Config::instance().logToTerminal());
    if (Config::instance().logToFile())
        setLogFile(Config::instance().logFilePath());

    // Tray-based app: closing/hiding the last window must NOT terminate the
    // process — MiniPlayer auto-hide or close-to-tray would otherwise cause
    // a silent quit when all QWidget windows are hidden.
    app.setQuitOnLastWindowClosed(false);

    // The MPD_* variables are consumed deep inside Connection/Config; say
    // once what they resolved to so a surprise target is traceable.
    const MpdEnvSettings env = mpdEnvFromEnvironment();
    if (!env.host.isEmpty() || env.port > 0 || env.timeoutMs > 0) {
        QString target = env.host.isEmpty() ? QStringLiteral("localhost")
                                            : env.host;
        if (!env.hostFromSocket)
            target += QLatin1Char(':')
                    + QString::number(env.port > 0 ? env.port : 6600);
        if (env.timeoutMs > 0)
            target += QStringLiteral(" (timeout %1ms)").arg(env.timeoutMs);
        qInfo().noquote() << "MPD target from environment:" << target;
    }

    // ── Parse command-line arguments ──────────────────────────────────
    IpcCommand ipcCmd = parseIpcCommandLine(argc, argv);

    // ── Single-instance check (unless allowMultiple is set) ───────────
    if (!Config::instance().allowMultiple()) {
        if (sendIpcCommand(ipcCmd)) {
            // Another instance accepted our command — we are done.
            return 0;
        }
        // No other instance is running.
        if (ipcCmd.kind == IpcCommandKind::Quit) {
            qInfo("IPC: no running instance to quit.");
            return 0;
        }
    } else {
        // Multiple instances allowed — IPC commands make no sense.
        if (ipcCmd.kind == IpcCommandKind::Quit) {
            qInfo("Multiple instances allowed, --quit ignored.");
            return 0;
        }
    }

    // ── We are the first instance; start the IPC server ───────────────
    IpcServer *ipcServer = new IpcServer(&app);

    // Remove any stale socket left by a crashed previous instance.
    QLocalServer::removeServer(ipcSocketPath());

    MainWindow w;
    // Wire IPC commands to window slots *before* show() so that any
    // command arriving during window construction is queued correctly.
    QObject::connect(ipcServer, &IpcServer::showRequested,
                     &w, &MainWindow::showWindow);
    QObject::connect(ipcServer, &IpcServer::hideRequested,
                     &w, &MainWindow::hideWindow);
    QObject::connect(ipcServer, &IpcServer::toggleRequested,
                     &w, &MainWindow::toggleVisibility);
    QObject::connect(ipcServer, &IpcServer::quitRequested,
                     &w, &MainWindow::handleIpcQuit);
    QObject::connect(ipcServer, &IpcServer::preferencesRequested,
                     &w, &MainWindow::showPreferences);
    QObject::connect(ipcServer, &IpcServer::showNotificationRequested,
                     &w, &MainWindow::handleIpcShowNotification);
    QObject::connect(ipcServer, &IpcServer::urlRequested,
                     &w, &MainWindow::handleIpcUrl);
    QObject::connect(ipcServer, &IpcServer::streamRequested,
                     &w, &MainWindow::handleIpcUrl);

    // Start listening AFTER connecting signals so no race is possible.
    if (!ipcServer->start()) {
        // Should not happen — we already verified no other instance runs.
        qWarning("IPC: failed to start server, continuing without IPC.");
    }

    w.show();

    return app.exec();
}
