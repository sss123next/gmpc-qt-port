#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-host-affinity.cpp
 * @brief Принадлежит ли адрес подключённого MPD этой машине.
 *
 * Решение проверяется на готовых фактах (`Facts`): разведка — сеть, интерфейсы —
 * из теста вынесена нарочно, иначе ожидания зависели бы от того, что стоит у
 * разработчика. Знак подсказочный (см. host-affinity.h), поэтому здесь важно и
 * обратное: когда фактов нет, вердикта быть не должно.
 */

#include <QCoreApplication>
#include <QHostAddress>

#include "core/host-affinity.h"

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QCoreApplication app(argc, &argv);

namespace {

hostaffinity::Facts facts(const QString &host)
{
    hostaffinity::Facts f;
    f.host = host;
    return f;
}

} // namespace

// ── Что считается путём к сокету ─────────────────────────────────────────────

TEST_CASE("isSocketPath: сокет, канал и диск — не сетевой адрес")
{
    CHECK(hostaffinity::isSocketPath(QStringLiteral("/run/mpd/socket")));
    CHECK(hostaffinity::isSocketPath(QStringLiteral("@/abstract-mpd")));
    CHECK(hostaffinity::isSocketPath(QStringLiteral("\\\\.\\pipe\\mpd_socket")));
    CHECK(hostaffinity::isSocketPath(QStringLiteral("C:/mpd/mpd.sock")));
    CHECK(hostaffinity::isSocketPath(QStringLiteral("D:\\mpd\\mpd.sock")));
}

TEST_CASE("isSocketPath: адреса и имена сокетом не притворяются")
{
    CHECK_FALSE(hostaffinity::isSocketPath(QString()));
    CHECK_FALSE(hostaffinity::isSocketPath(QStringLiteral("localhost")));
    CHECK_FALSE(hostaffinity::isSocketPath(QStringLiteral("127.0.0.1")));
    CHECK_FALSE(hostaffinity::isSocketPath(QStringLiteral("192.168.0.20")));
    // «::1» начинается не с буквы — букву диска в нём видеть нельзя.
    CHECK_FALSE(hostaffinity::isSocketPath(QStringLiteral("::1")));
    CHECK_FALSE(hostaffinity::isSocketPath(QStringLiteral("[::1]")));
    CHECK_FALSE(hostaffinity::isSocketPath(QStringLiteral("mpd.example.com")));
}

// ── Решение ──────────────────────────────────────────────────────────────────

TEST_CASE("classify: сокет — это всегда эта машина")
{
    // Отдалённо открыть сокет нельзя в принципе: он лежит на местной файловой
    // системе, поэтому адрес проверять нечем и незачем.
    CHECK(hostaffinity::classify(facts(QStringLiteral("/run/mpd/socket")))
          == HostAffinity::SameHost);
    CHECK(hostaffinity::classify(facts(QStringLiteral("\\\\.\\pipe\\mpd_socket")))
          == HostAffinity::SameHost);
}

TEST_CASE("classify: localhost и имя машины")
{
    CHECK(hostaffinity::classify(facts(QStringLiteral("localhost")))
          == HostAffinity::SameHost);
    CHECK(hostaffinity::classify(facts(QStringLiteral("LOCALHOST")))
          == HostAffinity::SameHost);

    auto f = facts(QStringLiteral("workstation"));
    f.localNames << QStringLiteral("Workstation") << QStringLiteral("workstation.lan");
    CHECK(hostaffinity::classify(f) == HostAffinity::SameHost);

    // FQDN — тоже своё: к себе обращаются и полным именем (предполагая, что
    // QHostInfo::fromName(localHostName) включила бы его в localNames).
    auto fq = facts(QStringLiteral("workstation.lan"));
    fq.localNames << QStringLiteral("workstation") << QStringLiteral("workstation.lan");
    CHECK(hostaffinity::classify(fq) == HostAffinity::SameHost);

    // Пустое имя в списке не должно превращаться в совпадение с чем попало.
    auto other = facts(QStringLiteral("nas"));
    other.localNames << QString() << QStringLiteral("workstation");
    CHECK(hostaffinity::classify(other) == HostAffinity::Unknown);
}

TEST_CASE("classify: петля своя всегда, даже без списка интерфейсов")
{
    // Прав на перечисление интерфейсов может не быть (контейнер, тест), а
    // 127.0.0.1 принадлежит этой машине при любом раскладе.
    CHECK(hostaffinity::classify(facts(QStringLiteral("127.0.0.1")))
          == HostAffinity::SameHost);
    CHECK(hostaffinity::classify(facts(QStringLiteral("::1")))
          == HostAffinity::SameHost);
    // IPv6 в скобках — так его пишут вместе с портом.
    CHECK(hostaffinity::classify(facts(QStringLiteral("[::1]")))
          == HostAffinity::SameHost);
    // Пробелы вокруг адреса — дело вкуса настроек, не повод потерять вердикт.
    CHECK(hostaffinity::classify(facts(QStringLiteral("  127.0.0.1  ")))
          == HostAffinity::SameHost);
}

TEST_CASE("classify: литеральный адрес сравнивается с интерфейсами")
{
    auto own = facts(QStringLiteral("192.168.0.10"));
    own.localAddresses << QHostAddress(QStringLiteral("192.168.0.10"))
                       << QHostAddress(QStringLiteral("127.0.0.1"));
    CHECK(hostaffinity::classify(own) == HostAffinity::SameHost);

    auto foreign = facts(QStringLiteral("10.0.0.5"));
    foreign.localAddresses << QHostAddress(QStringLiteral("192.168.0.10"));
    CHECK(hostaffinity::classify(foreign) == HostAffinity::DifferentHost);
}

TEST_CASE("classify: имя разрешается во что-то из этого или нет")
{
    auto own = facts(QStringLiteral("salon.example.com"));
    own.resolved << QHostAddress(QStringLiteral("192.168.0.30"));
    own.localAddresses << QHostAddress(QStringLiteral("192.168.0.30"));
    CHECK(hostaffinity::classify(own) == HostAffinity::SameHost);

    // Имя может отдавать несколько адресов — достаточно одного своего.
    auto multi = facts(QStringLiteral("salon.example.com"));
    multi.resolved << QHostAddress(QStringLiteral("10.0.0.9"))
                   << QHostAddress(QStringLiteral("192.168.0.30"));
    multi.localAddresses << QHostAddress(QStringLiteral("192.168.0.30"));
    CHECK(hostaffinity::classify(multi) == HostAffinity::SameHost);

    auto foreign = facts(QStringLiteral("nas.example.com"));
    foreign.resolved << QHostAddress(QStringLiteral("10.0.0.9"));
    foreign.localAddresses << QHostAddress(QStringLiteral("192.168.0.30"));
    CHECK(hostaffinity::classify(foreign) == HostAffinity::DifferentHost);
}

TEST_CASE("classify: нечем проверить — вердикта нет")
{
    // Имя не разрезолвилось. Угадать «своё» по тому, что оно короткое, — однажды
    // назвать своим адрес чужой машины и читать её файлы с местного диска.
    CHECK(hostaffinity::classify(facts(QStringLiteral("nas"))) == HostAffinity::Unknown);
    CHECK(hostaffinity::classify(facts(QString())) == HostAffinity::Unknown);
    CHECK(hostaffinity::classify(facts(QStringLiteral("   "))) == HostAffinity::Unknown);

    auto dnsDead = facts(QStringLiteral("gone.example.com"));
    dnsDead.localAddresses << QHostAddress(QStringLiteral("192.168.0.30"));
    CHECK(hostaffinity::classify(dnsDead) == HostAffinity::Unknown);
}

TEST_CASE("describe: у каждого вердикта своя подпись")
{
    CHECK_EQ(QString::fromUtf8(hostaffinity::describe(HostAffinity::SameHost)),
             QStringLiteral("same host"));
    CHECK_EQ(QString::fromUtf8(hostaffinity::describe(HostAffinity::DifferentHost)),
             QStringLiteral("different host"));
    CHECK_FALSE(QString::fromUtf8(hostaffinity::describe(HostAffinity::Unknown)).isEmpty());
}
