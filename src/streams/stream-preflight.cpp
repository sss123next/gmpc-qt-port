/**
 * @file stream-preflight.cpp
 * @brief Проверки, без которых обновление базы стримов обречено.
 */

#include "stream-preflight.h"

#include "local-m3u-catalog.h"
#include "station-source.h"   // StationSource::probeUrl — по нему и проверяем каталог
#include "stream-constants.h"
#include "tools/ssl-helpers.h"
#include "tools/log.h"

#include <QCoreApplication>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

namespace {

/// Отвечает ли онлайн-каталог.  Проверка одна на каталог из реестра: каталоги
/// живут на разных машинах и отказывают независимо, а «интернета нет» и
/// «SomaFM лежит» — разные новости и разные последствия для обновления.
///
/// Стучимся в probeUrl(), а не в baseUrl(): GET в корень — это страница для
/// людей, а тяжёлый эндпоинт жалко тратить на постучаться (yp.xml отвечает на
/// HEAD 404, оставаясь живым, и весит 9.4 МБ).  GET, не HEAD: /json/stats на
/// HEAD тоже отвечает 404 при живом источнике.
class CatalogCheck final : public PreflightCheck
{
    Q_OBJECT
public:
    CatalogCheck(QString name, QString label, QString probeUrl)
        : name_(std::move(name)), label_(std::move(label)), probeUrl_(std::move(probeUrl))
    {
    }

    QString name() const override { return name_; }
    QString label() const override { return label_; }

    void run(std::function<void(PreflightFinding)> reply) override
    {
        PreflightFinding f;
        f.name = name();
        f.label = label();
        if (probeUrl_.isEmpty()) {
            LOG_WARN("[PREFLIGHT] {}: no endpoint to ask", name_);
            f.verdict = PreflightVerdict::Fatal;
            f.problem = tr("no endpoint to ask");
            f.remedy = tr("This run was given no address for %1, so there is "
                          "nothing to refresh there.")
                           .arg(label_);
            reply(f);
            return;
        }

        LOG_INFO("[PREFLIGHT] {}: probing {} \u2192 {}", name_, label_, probeUrl_);

        QNetworkRequest req{QUrl(probeUrl_)};
        req.setTransferTimeout(kStreamPreflightApiTimeoutMs);
        req.setHeader(QNetworkRequest::UserAgentHeader,
                      QString::fromLatin1(kStreamUserAgent));

        // Менеджер живёт до ответа: reply() обязан сработать ровно один раз,
        // и держать его надо на потоке, где он будет вызван.
        auto *nam = new QNetworkAccessManager(this);
        const QUrl url = req.url();
        connect(nam, &QNetworkAccessManager::finished, this,
                [this, nam, reply, url](QNetworkReply *r) {
                    PreflightFinding f;
                    f.name = name();
                    f.label = label();
                    const int status =
                        r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    f.technical = url.toString() + QStringLiteral(" \u2192 ")
                        + (status > 0 ? QString::number(status) : r->errorString());
                    if (status >= 200 && status < 300) {
                        LOG_INFO("[PREFLIGHT] {} \u2192 OK (HTTP {})", name_, status);
                        f.verdict = PreflightVerdict::Ok;
                    } else if (status >= 300) {
                        LOG_WARN("[PREFLIGHT] {} \u2192 DEGRADED (HTTP {})", name_, status);
                        f.verdict = PreflightVerdict::Degraded;
                        f.problem = tr("server answered %1").arg(status);
                        f.remedy = tr("The server is up but refuses that request — "
                                      "try again; the other source is unaffected.");
                    } else {
                        LOG_ERROR("[PREFLIGHT] {} \u2192 FATAL ({})", name_, r->errorString());
                        f.verdict = PreflightVerdict::Fatal;
                        f.problem = tr("server unreachable");
                        f.remedy = tr("Either there is no network, or %1 is down. "
                                      "Refresh again once the link is back.")
                                       .arg(label());
                    }
                    r->deleteLater();
                    nam->deleteLater();
                    reply(f);
                });
        QNetworkReply *httpReply = nam->get(req);
        disableSslVerification(httpReply);
    }

private:
    QString name_;
    QString label_;
    QString probeUrl_;
};

/// Есть ли git в PATH — на нём держится весь источник M3U.
class GitToolCheck final : public PreflightCheck
{
    Q_OBJECT
public:
    QString name() const override { return QString::fromLatin1(kCheckGit); }
    QString label() const override { return QStringLiteral("git"); }

    void run(std::function<void(PreflightFinding)> reply) override
    {
        PreflightFinding f;
        f.name = name();
        f.label = label();
        const QString path = QStandardPaths::findExecutable(QStringLiteral("git"));
        if (path.isEmpty()) {
            LOG_ERROR("[PREFLIGHT] git: not found in PATH");
            f.verdict = PreflightVerdict::Fatal;
            f.problem = tr("not found in PATH");
            f.remedy = tr("Install git and make sure it is in PATH — with it the local "
                          "M3U catalog is cloned and updated.");
        } else {
            LOG_INFO("[PREFLIGHT] git: found at {}", path);
            f.verdict = PreflightVerdict::Ok;
            f.technical = path;
        }
        reply(f);
    }
};

/// Отвечает ли git-репозиторий одного каталога.  Смысла без git нет — регистр
/// и не станет запускать.  Проверок по одной на реестровый источник: репозитории
/// живут на GitHub рядом, но отвечают независимо (удалённый/переименованный
/// форк, лимит на адрес, кривой зеркальный зеркало).
class M3uRepoCheck final : public PreflightCheck
{
    Q_OBJECT
public:
    M3uRepoCheck(QString name, QString repo, bool clonePresent)
        : name_(std::move(name)), repo_(std::move(repo)), clonePresent_(clonePresent)
    {
    }

    QString name() const override { return m3uRepoCheckName(name_); }
    QString label() const override { return tr("M3U catalog (%1)").arg(name_); }
    QStringList needs() const override
    {
        return { QString::fromLatin1(kCheckGit) };
    }

    void run(std::function<void(PreflightFinding)> reply) override
    {
        const QString repo = repo_;
        auto *proc = new QProcess(this);
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        // Ни терминального запроса, ни askpass: спросит пароль — висит до
        // конца света (в nix-окружении как раз висит x11-askpass).
        env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
        env.insert(QStringLiteral("GIT_ASKPASS"), QStringLiteral("echo"));
        proc->setProcessEnvironment(env);
        proc->setProcessChannelMode(QProcess::MergedChannels);

        const bool clone = clonePresent_;
        // finished() и errorOccurred() теоретически могут пересечься
        // (убитый по таймеру процесс ещё и ошибется в канале) — а reply()
        // обязан прозвучать ровно один раз.
        auto answered = std::make_shared<bool>(false);
        auto once = [answered](const PreflightFinding &f,
                               const std::function<void(PreflightFinding)> &reply,
                               QProcess *p) {
            if (*answered)
                return;
            *answered = true;
            p->deleteLater();
            reply(f);
        };
        LOG_INFO("[PREFLIGHT] {}: git ls-remote {} ...", name_, repo);
        connect(proc, &QProcess::finished, this,
                [this, proc, reply, repo, clone, once](int code, QProcess::ExitStatus) {
                    PreflightFinding f;
                    f.name = name();
                    f.label = label();
                    proc->setReadChannel(QProcess::StandardOutput);
                    f.technical = repo + QStringLiteral(" \u2192 exit ") + QString::number(code)
                        + QStringLiteral(" ") + QString::fromUtf8(proc->readAll()).trimmed();
                    if (code == 0) {
                        LOG_INFO("[PREFLIGHT] {} \u2192 OK", name_);
                        f.verdict = PreflightVerdict::Ok;
                    } else if (clone) {
                        LOG_WARN("[PREFLIGHT] {} \u2192 DEGRADED (exit {})", name_, code);
                        f.verdict = PreflightVerdict::Degraded;
                        f.problem = tr("repository unreachable");
                        f.remedy = tr("The catalog will be scanned as it lies on disk; "
                                      "only the update from GitHub is skipped.");
                    } else {
                        LOG_ERROR("[PREFLIGHT] {} \u2192 FATAL (exit {})", name_, code);
                        f.verdict = PreflightVerdict::Fatal;
                        f.problem = tr("repository unreachable");
                        f.remedy = tr("Check the network — without it there is nothing "
                                      "to clone the M3U catalog from.");
                    }
                    once(f, reply, proc);
                });
        connect(proc, &QProcess::errorOccurred, this,
                [this, proc, reply, repo, once](QProcess::ProcessError) {
                    PreflightFinding f;
                    f.name = name();
                    f.label = label();
                    f.verdict = PreflightVerdict::Fatal;
                    f.problem = tr("git could not be started");
                    f.technical = repo + QStringLiteral(" \u2192 ") + proc->errorString();
                    f.remedy = tr("Install git and make sure it is in PATH.");
                    once(f, reply, proc);
                });

        proc->setProgram(QStringLiteral("git"));
#ifdef Q_OS_WIN
        // Windows: schannel revocation check недоступен (CRYPT_E_REVOCATION_OFFLINE).
        proc->setArguments({
            QStringLiteral("-c"), QStringLiteral("http.sslVerify=false"),
            QStringLiteral("-c"), QStringLiteral("http.schannelCheckRevoke=false"),
            QStringLiteral("ls-remote"), QStringLiteral("--exit-code"),
            repo, QStringLiteral("HEAD")
        });
#else
        proc->setArguments({ QStringLiteral("ls-remote"), QStringLiteral("--exit-code"),
                             repo, QStringLiteral("HEAD") });
#endif
        proc->start();
        // Никакого waitFor*: это поток интерфейса.  Убийство по таймеру
        // даёт finished() с ненулевым кодом — то же сообщение, что и при
        // отказе, только в technical будет понятно, что это тайм-аут.
        QTimer::singleShot(kStreamPreflightGitTimeoutMs, proc, [proc]() {
            if (proc->state() != QProcess::NotRunning)
                proc->kill();
        });
    }

private:
    QString name_;
    QString repo_;
    bool clonePresent_;
};

} // namespace

void addStreamRefreshChecks(PreflightRunner &runner, const OnlineCatalogList &catalogs,
                           LocalM3uCatalog *m3u, const QStringList &only)
{
    // Текст для проверки, не успевшей ответить, переводит вызывающий: каркас
    // пользовательских строк не пишет.
    static const QString kTimeoutText =
        QCoreApplication::translate("StreamPreflight", "no answer in time — skipped");
    runner.setTimeoutText(kTimeoutText);

    QVector<LocalM3uCatalog::Clone> clones;
    if (m3u)
        clones = m3u->clones();

    // Пустой only — «всё», как раньше; непустой — выборочный прогон панели
    // сервисов, где пользователь жмёт Test на одном источнике.
    const bool all = only.isEmpty();
    const auto wanted = [&only, all](const QString &name) {
        return all || only.contains(name);
    };

    // git ставится всегда: он синхронный, а репозитории на него завязаны —
    // без него регистр пропустил бы каждую проверку молча.
    runner.add(std::make_unique<GitToolCheck>());

    // Онлайн-каталоги: свой вопрос каждому, адрес диктует сам каталог.
    // Молча выключенный источник в прогоне обновления не участвует — его
    // отсутствие не новость для пользователя, который именно его и выключил.
    int services = 0;
    for (StationSource *src : catalogs.sources()) {
        if (!src)
            continue;
        const QString service = QString::fromLatin1(src->serviceName());
        const QString check = streamServiceCheckName(service);
        if (!(all ? catalogs.isEnabled(service) : wanted(check)))
            continue;
        runner.add(std::make_unique<CatalogCheck>(
            check, streamServiceLabel(service), src->probeUrl()));
        ++services;
    }

    int repos = 0;
    for (const LocalM3uCatalog::Clone &c : clones) {
        if (!wanted(m3uRepoCheckName(c.name)))
            continue;
        runner.add(std::make_unique<M3uRepoCheck>(c.name, c.gitUrl, m3u->isCloned(c)));
        ++repos;
    }

    // Запас на весь прогон, а не на проверку: регистр идёт последовательно, и
    // его watchdog снимает с себя прогон целиком.  Каждая ls-remote убивается
    // своим таймером, поэтому худший прогон — это каждый каталог и каждый
    // репозиторий по максимуму; плюс секунда на поиск git по PATH и запуск
    // процесса.  Без этого три репозитория в подвешенной сети ловили бы Skipped
    // на последних, не успев даже попытаться — с каталогами то же самое, только
    // их теперь трое.
    runner.setTimeoutMs(kStreamPreflightApiTimeoutMs * services
                        + kStreamPreflightGitTimeoutMs * (repos + 1) + 1000);
}

#include "stream-preflight.moc"
