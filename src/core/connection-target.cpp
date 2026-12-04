/**
 * @file connection-target.cpp
 * @brief Резолвинг адреса MPD и решение о переподключении.
 */

#include "connection-target.h"

#include "core/config.h"
#include "core/connection.h"

namespace {

/// Путь это unix-сокета или имя хоста — то же правило, что в mpd-env.cpp:
/// libmpdclient по первым символам `host` выбирает домен сокета.
bool looksLikeSocket(const QString &host)
{
#ifdef Q_OS_WIN
    // Windows: named pipes или путь с буквой диска считаются сокетом;
    // локальный TCP localhost — нет.
    if (host.startsWith(QLatin1Char('\\')))
        return true;
    if (host.length() >= 2 && host.at(1) == QLatin1Char(':')
        && (host.length() == 2 || host.at(2) == QLatin1Char('\\')))
        return true;
#endif
    return host.startsWith(QLatin1Char('/'))
        || host.startsWith(QLatin1Char('@'));
}

/// Адрес из разрешения — одна форма для сравнений и для доп. соединений.
MpdEndpoint endpointOf(const MpdResolvedSettings &r)
{
    return MpdEndpoint{ r.host(), r.port(), r.password(), r.timeoutMs() };
}

} // namespace

ConnectionTarget::ConnectionTarget(Connection *conn, QObject *parent)
    : QObject(parent), conn_(conn)
{
}

bool ConnectionTarget::hasProfile(const QString &name) const
{
    if (name.isEmpty())
        return false;

    const auto profiles = Config::instance().profiles();
    for (const auto &p : profiles)
        if (p.name == name)
            return true;

    return false;
}

QStringList ConnectionTarget::profileNames() const
{
    QStringList names;
    const auto profiles = Config::instance().profiles();
    names.reserve(profiles.size());
    for (const auto &p : profiles)
        names.append(p.name);

    return names;
}

QString ConnectionTarget::activeProfile() const
{
    auto &cfg = Config::instance();
    const QString stored = cfg.activeProfile();

    // Окружение — владелец, а не отсутствие выбора: иначе ни меню, ни настройки
    // не показали бы, чей адрес подключён сейчас.
    if (stored == environmentOwnerName())
        return stored;

    // Осиротевшая ссылка (профиль удалили или переименовали) — не адрес:
    // ручные настройки честнее подключения в никуда.
    if (!stored.isEmpty())
        return hasProfile(stored) ? stored : QString();

    // Выбора не было совсем — Ok в настройках записал бы и «ручные настройки»
    // пустой строкой. Если MPD_* называют сервер, владельцем по умолчанию
    // становится окружение: именно так поступают mpc и ncmpcpp, и именно этого
    // ждут от приложения, запущенного из скрипта с вынесенным MPD_HOST.
    return cfg.hasActiveProfile() || !environmentDefinesAddress()
        ? QString()
        : environmentOwnerName();
}

bool ConnectionTarget::activeProfileData(ConnectionProfile &out) const
{
    const QString name = activeProfile();
    // Резервное имя — владелец, а не профиль, кем бы ещё оно ни встречалось в
    // списке (ручная правка INI ему доступна): иначе у одного значения `active`
    // было бы два смысла — адрес из `MPD_*` и флаг автоподключения профиля.
    if (name.isEmpty() || name == environmentOwnerName())
        return false;

    const auto profiles = Config::instance().profiles();
    for (const auto &p : profiles) {
        if (p.name == name) {
            out = p;
            return true;
        }
    }
    return false;
}

MpdResolvedSettings ConnectionTarget::resolve() const
{
    auto &cfg = Config::instance();

    if (activeProfile() == environmentOwnerName()) {
        // Адрес целиком принадлежит окружению: сохранённые host/port/socket не
        // участвуют вовсе — иначе «Environment» был бы ещё одной вилкой
        // приоритета, а не владельцем. Таймаут остаётся нашим: MPD_TIMEOUT —
        // подсказка, а не адрес, и явная настройка важнее неё, как и везде.
        return MpdResolvedSettings::fromConfig(QString(), 0, QString(), QString(),
                                              cfg.connectionTimeout(), true);
    }

    ConnectionProfile profile;
    if (activeProfileData(profile)) {
        // Профиль — явная цель: его host/port/password/socket не перекрываются
        // окружением, MPD_TIMEOUT остаётся единственной подсказкой извне.
        return MpdResolvedSettings::fromConfig(profile.host, profile.port,
                                              profile.password,
                                              profile.socketPath,
                                              cfg.connectionTimeout(), false);
    }

    return MpdResolvedSettings::fromConfig(cfg.host(), cfg.port(),
                                          cfg.password(), cfg.socketPath(),
                                          cfg.connectionTimeout());
}

MpdEndpoint ConnectionTarget::endpoint() const
{
    return endpointOf(resolve());
}

QString ConnectionTarget::describe() const
{
    return describeEndpoint(endpoint());
}

QString ConnectionTarget::describeEndpoint(const MpdEndpoint &endpoint)
{
    // Пустой host означает «ни в настройках, ни в окружении ничего»: его
    // разрешает сама библиотека, и дефолт ей — localhost:6600.
    if (endpoint.host.isEmpty())
        return QStringLiteral("localhost:6600");

    if (looksLikeSocket(endpoint.host))
        return endpoint.host;

    return QStringLiteral("%1:%2").arg(endpoint.host)
        .arg(endpoint.port > 0 ? endpoint.port : 6600);
}

QString ConnectionTarget::describeProfile(const ConnectionProfile &profile)
{
    MpdEndpoint e;
    // Непустой путь сокета перекрывает host:port — то же правило, что при
    // открытии соединения (MpdResolvedSettings::fromConfig).
    const bool socket = !profile.socketPath.trimmed().isEmpty();
    e.host = socket ? profile.socketPath.trimmed() : profile.host.trimmed();
    e.port = socket ? 0 : profile.port;
    e.password = profile.password;

    return describeEndpoint(e);
}

QString ConnectionTarget::environmentOwnerName()
{
    // Зарезервировано за владельцем: `$` в начале не позволит случайному имени
    // профиля занять чужой ключ INI.
    return QStringLiteral("$environment");
}

bool ConnectionTarget::environmentDefinesAddress()
{
    const MpdEnvSettings env = mpdEnvFromEnvironment();
    // Один MPD_TIMEOUT адресом не считается: он не говорит, куда подключаться.
    return !env.host.isEmpty() || env.port > 0 || !env.password.isEmpty();
}

QString ConnectionTarget::describeEnvironment()
{
    const MpdEnvSettings env = mpdEnvFromEnvironment();
    MpdEndpoint e;
    e.host = env.host;
    // Порт у unix-сокета спрашивать не у чего — та же форма, что у подключения.
    e.port = env.hostFromSocket ? 0 : env.port;
    e.password = env.password;

    return describeEndpoint(e);
}

bool ConnectionTarget::autoConnect() const
{
    ConnectionProfile profile;
    if (activeProfileData(profile))
        return profile.autoConnect;

    return Config::instance().autoConnect();
}

bool ConnectionTarget::selectProfile(const QString &name)
{
    // Резервное имя владельца — не профиль, но выбор вполне настоящий; пускать
    // его надо по тому же правилу, что и существующий профиль: неизвестное имя
    // означало бы подключение в никуда.
    if (!name.isEmpty() && !hasProfile(name) && name != environmentOwnerName())
        return false;

    const MpdEndpoint before = endpoint();
    Config::instance().setActiveProfile(name);

    // Клик по уже выбранному профилю обязан показать галку, но не разорвать
    // играющий стрим: адрес не изменился — соединение троить не за что.
    if (attemptedValid_ && endpoint() == before)
        return false;

    apply();
    return true;
}

bool ConnectionTarget::apply()
{
    const MpdResolvedSettings resolved = resolve();
    attempted_ = endpointOf(resolved);
    attemptedValid_ = true;

    if (conn_ == nullptr)
        return false;

    // Гасим ожидающую попытку до открытия нового соединения: она ведёт на
    // прошлый адрес, а `connectToServer()` снимает таймер только пока сокет жив.
    // В простое между попытками сокета нет — старый backoff дожил бы до нового
    // адреса и подключился бы туда, откуда пользователь только что ушёл.
    conn_->disconnect();

    return conn_->connectToServer(resolved.host(), resolved.port(),
                                 resolved.password(), resolved.timeoutMs());
}

bool ConnectionTarget::reconnectIfChanged()
{
    if (!attemptedValid_ || endpoint() == attempted_)
        return false;

    apply();
    return true;
}
