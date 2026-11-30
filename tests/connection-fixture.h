#pragma once
#ifndef GMPCTestConnectionFixtureH
#define GMPCTestConnectionFixtureH

/**
 * @file connection-fixture.h
 * @brief Общая обвязка тестов адреса MPD: чистые `MPD_*` и один профильный набор.
 *
 * Адрес разрешения читает и `QSettings`, и окружение. Первое — общее на машину
 * (сохранённые профили разработчика), второе заводится одной строкой в профиле
 * shell; и то и другое иначе переписывает ожидания посреди прогона. Плюс ни
 * `QSettings`, ни `QTimer` без `QCoreApplication` не живут — приложение заводит
 * сам тест, до первого вызова здесь.
 */

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QString>
#include <QTimer>

#include "core/config.h"

namespace ConnFixture {

/// Четыре `MPD_*` вычищаются и до кейса, и после: `MPD_HOST` из окружения
/// дописывает молчание настроек, и проверка «взялось из настроек» превращается
/// в проверку того, что было в окружении.
class CleanEnv {
public:
    CleanEnv() { clear(); }
    ~CleanEnv() { clear(); }

    CleanEnv(const CleanEnv &) = delete;
    CleanEnv &operator=(const CleanEnv &) = delete;

    static void clear()
    {
        qputenv("MPD_HOST", "");
        qputenv("MPD_PORT", "");
        qputenv("MPD_PASSWORD", "");
        qputenv("MPD_TIMEOUT", "");
    }
    static void host(const char *value)     { qputenv("MPD_HOST", value); }
    static void port(const char *value)     { qputenv("MPD_PORT", value); }
    static void password(const char *value) { qputenv("MPD_PASSWORD", value); }
    static void timeout(const char *value)  { qputenv("MPD_TIMEOUT", value); }
};

/** @brief Одна отправная точка для каждого кейса.
 *
 *  Таймаут нулевой намеренно: nonzero — явное значение, и оно не оставило бы
 *  окружению ничего, кроме как проверить на нём исключение для профилей.
 */
inline void resetConfig()
{
    Config &cfg = Config::instance();
    cfg.setHost(QStringLiteral("10.0.0.1"));
    cfg.setPort(6600);
    cfg.setSocketPath(QString());
    cfg.setPassword(QString());
    cfg.setAutoConnect(true);
    cfg.setConnectionTimeout(0);
    cfg.setProfiles({});
    cfg.setActiveProfile(QString());
    cfg.sync();
}

/// Профиль с заданным адресом; сокет непустой — перекрывает host:port.
inline ConnectionProfile profile(const QString &name, const QString &host, int port,
                                 const QString &socketPath = QString())
{
    ConnectionProfile p;
    p.name = name;
    p.host = host;
    p.port = port;
    p.socketPath = socketPath;
    return p;
}

/** @brief Крутит настоящий вложенный цикл, пока предикат не станет истинным.
 *
 *  Не `processEvents()`: ждём здесь событий от `QTimer` (переподключение), а
 *  таймер живёт только в запущенном цикле — без него тест ждал бы ровно
 *  столько, сколько не дожидается.
 */
template <typename Predicate>
bool waitFor(Predicate ready, int totalMs, int stepMs = 20)
{
    QElapsedTimer clock;
    clock.start();
    QEventLoop loop;
    while (!ready()) {
        const int left = totalMs - static_cast<int>(clock.elapsed());
        if (left <= 0)
            break;
        QTimer::singleShot(qMin(stepMs, left), &loop, &QEventLoop::quit);
        loop.exec();
    }
    return ready();
}

} // namespace ConnFixture

#endif // GMPCTestConnectionFixtureH
