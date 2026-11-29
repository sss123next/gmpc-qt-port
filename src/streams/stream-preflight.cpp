/**
 * @file stream-preflight.cpp
 * @brief Проверки, без которых обновление базы стримов обречено.
 */

#include "stream-preflight.h"

#include "local-m3u-catalog.h"
#include "stream-constants.h"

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

/// Жив ли radio-browser.  GET, не HEAD: на /json/stats HEAD отвечает 404,
/// а источник при этом совершенно живой.
class RadioBrowserCheck final : public PreflightCheck
{
    Q_OBJECT
public:
    explicit RadioBrowserCheck(QString baseUrl) : baseUrl_(std::move(baseUrl)) {}

    QString name() const override { return QString::fromLatin1(kCheckRadioBrowserApi); }
    QString label() const override { return tr("Radio-Browser API"); }

    void run(std::function<void(PreflightFinding)> reply) override
    {
        PreflightFinding f;
        f.name = name();
        f.label = label();
        if (baseUrl_.isEmpty()) {
            f.verdict = PreflightVerdict::Fatal;
            f.problem = tr("no endpoint to ask");
            f.remedy = tr("This run was given no radio-browser address, so there is "
                          "nothing to refresh there.");
            reply(f);
            return;
        }

        QNetworkRequest req{QUrl(baseUrl_ + QStringLiteral("/json/stats"))};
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
                        f.verdict = PreflightVerdict::Ok;
                    } else if (status >= 300) {
                        // Сервер отвечает — значит путь до него есть; ход
                        // станций может вполне пройти, не отказываем.
                        f.verdict = PreflightVerdict::Degraded;
                        f.problem = tr("server answered %1").arg(status);
                        f.remedy = tr("The server is up but refuses that request — "
                                      "try again; the other source is unaffected.");
                    } else {
                        f.verdict = PreflightVerdict::Fatal;
                        f.problem = tr("server unreachable");
                        f.remedy = tr("Either there is no network, or radio-browser.info "
                                      "is down. Refresh again once the link is back.");
                    }
                    r->deleteLater();
                    nam->deleteLater();
                    reply(f);
                });
        nam->get(req);
    }

private:
    QString baseUrl_;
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
            f.verdict = PreflightVerdict::Fatal;
            f.problem = tr("not found in PATH");
            f.remedy = tr("Install git and make sure it is in PATH — with it the local "
                          "M3U catalog is cloned and updated.");
        } else {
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
        connect(proc, &QProcess::finished, this,
                [this, proc, reply, repo, clone, once](int code, QProcess::ExitStatus) {
                    PreflightFinding f;
                    f.name = name();
                    f.label = label();
                    proc->setReadChannel(QProcess::StandardOutput);
                    f.technical = repo + QStringLiteral(" \u2192 exit ") + QString::number(code)
                        + QStringLiteral(" ") + QString::fromUtf8(proc->readAll()).trimmed();
                    if (code == 0) {
                        f.verdict = PreflightVerdict::Ok;
                    } else if (clone) {
                        // Клон на диске — значит есть что сканировать и без сети.
                        f.verdict = PreflightVerdict::Degraded;
                        f.problem = tr("repository unreachable");
                        f.remedy = tr("The catalog will be scanned as it lies on disk; "
                                      "only the update from GitHub is skipped.");
                    } else {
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
        proc->setArguments({ QStringLiteral("ls-remote"), QStringLiteral("--exit-code"),
                             repo, QStringLiteral("HEAD") });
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

void addStreamRefreshChecks(PreflightRunner &runner, const QString &apiBaseUrl,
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
    if (wanted(QString::fromLatin1(kCheckRadioBrowserApi)))
        runner.add(std::make_unique<RadioBrowserCheck>(apiBaseUrl));

    int repos = 0;
    for (const LocalM3uCatalog::Clone &c : clones) {
        if (!wanted(m3uRepoCheckName(c.name)))
            continue;
        runner.add(std::make_unique<M3uRepoCheck>(c.name, c.gitUrl, m3u->isCloned(c)));
        ++repos;
    }

    // Запас на весь прогон, а не на проверку: регистр идёт последовательно, и
    // его watchdog снимает с себя прогон целиком.  Каждая ls-remote убивается
    // своим таймером, поэтому худший прогон — это API плюс каждый репозиторий
    // по максимуму; плюс секунда на поиск git по PATH и запуск процесса.
    // Без этого три репозитория в подвешенной сети ловили бы Skipped на
    // последних, не успев даже попытаться.
    runner.setTimeoutMs(kStreamPreflightApiTimeoutMs
                        + kStreamPreflightGitTimeoutMs * (repos + 1) + 1000);
}

#include "stream-preflight.moc"
