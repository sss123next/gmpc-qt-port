/**
 * @file stream-services-panel.cpp
 * @brief Список сетевых источников стримов, их состояние и лог API-клиента.
 */

#include "stream-services-panel.h"

#include "core/preflight.h"
#include "local-m3u-catalog.h"
#include "radio-browser-api.h"
#include "station-source.h"
#include "stream-constants.h"
#include "stream-preflight.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTextDocument>
#include <QTime>
#include <QVBoxLayout>

namespace {

/// Значок приговора. Текст, а не иконка: строка должна читаться и в теме без
/// иконочного набора, и в захваченном на скриншот тесте.
const char *glyphFor(PreflightVerdict verdict)
{
    switch (verdict) {
    case PreflightVerdict::Ok:       return "\u2713";   // ✓
    case PreflightVerdict::Degraded: return "!";
    case PreflightVerdict::Fatal:    return "\u2717";   // ✗
    case PreflightVerdict::Skipped:  return "\u2013";   // –
    }
    return "\u00b7";                                    // ·
}

} // namespace

StreamServicesPanel::StreamServicesPanel(OnlineCatalogList *catalogs,
                                         RadioBrowserApi *api, LocalM3uCatalog *m3u,
                                         QWidget *parent)
    : BrowserWidget(parent)
    , catalogs_(catalogs)
    , api_(api)
    , m3u_(m3u)
{
    auto *outer = new QVBoxLayout(this);

    auto *head = new QHBoxLayout;
    head->addWidget(new QLabel(tr("Online Services"), this));
    head->addStretch();
    checkAllBtn_ = new QPushButton(tr("Check all"), this);
    head->addWidget(checkAllBtn_);
    auto *clearBtn = new QPushButton(tr("Clear log"), this);
    head->addWidget(clearBtn);
    outer->addLayout(head);

    // ── Строки источников ───────────────────────────────────────────────
    // Онлайн-сервисы: строка на каждый каталог этого запуска, включая
    // выключенный — «выключен» и «такого нет» для пользователя разные новости,
    // и проверить, жив ли выключенный, можно его же кнопкой Test.  Имя и
    // описание берутся из реестра как есть: это данные, а не строки интерфейса,
    // и lupdate их всё равно не увидит.
    if (catalogs_ && !catalogs_->isEmpty()) {
        addSection(tr("Online services"));
        for (StationSource *src : catalogs_->sources()) {
            if (!src)
                continue;
            const QString service = QString::fromLatin1(src->serviceName());
            const OnlineService *rec = findOnlineService(service);
            const QString about = rec ? QString::fromUtf8(rec->description)
                                      : tr("no description in the registry");
            addRow(streamServiceCheckName(service), streamServiceLabel(service),
                   QStringLiteral("%1\n%2").arg(src->baseUrl(), about), service);
        }
        setDisabledSources(catalogs_->disabled());
    }

    if (m3u_) {
        addSection(tr("M3U repositories"));
        for (const LocalM3uCatalog::Clone &c : m3u_->clones()) {
            const QString where = m3u_->isCloned(c) ? tr("on disk")
                                                    : tr("not cloned yet");
            addRow(m3uRepoCheckName(c.name), c.name,
                   QStringLiteral("%1\n%2").arg(c.gitUrl, where));
        }
        // git — не источник, а орудие: без него ни один репозиторий не
        // проверить, и пропуск этой проверки в отчёте выглядит как победа.
        addSection(tr("Local tools"));
        addRow(QString::fromLatin1(kCheckGit), QStringLiteral("git"),
               tr("needed to clone and update the catalogs"));
    }

    log_ = new QPlainTextEdit(this);
    log_->setReadOnly(true);
    // Кольцо делает сам виджет: лишние блоки выпадают сверху, и чистить их
    // вручную не приходится.
    log_->setMaximumBlockCount(kStreamServicesLogLines);
    outer->addWidget(log_, /*stretch=*/1);

    connect(checkAllBtn_, &QPushButton::clicked, this, &StreamServicesPanel::checkAll);
    connect(clearBtn, &QPushButton::clicked, this, &StreamServicesPanel::clearLog);

    // Тот же канал, что слушает браузер: панель не заводит второй источник
    // правды об API.
    if (api_) {
        connect(api_, &RadioBrowserApi::apiError, this,
                [this](const QString &m) { appendLog(tr("radio-browser: %1").arg(m)); });
        connect(api_, &RadioBrowserApi::apiRetry, this,
                [this](const QString &m) { appendLog(tr("retry: %1").arg(m)); });
        connect(api_, &RadioBrowserApi::rateLimitHit, this, [this]() {
            appendLog(tr("rate limited"));
        });
    }
}

void StreamServicesPanel::onConnectionChanged(bool)
{
    // Доступность онлайн-источников не зависит от MPD; когда сервера нет,
    // спросить «сеть-то жива?» даже полезнее, чем обычно.
    setEnabled(true);
}

// ── Строки ───────────────────────────────────────────────────────────────────

void StreamServicesPanel::addSection(const QString &text)
{
    auto *label = new QLabel(text, this);
    label->setStyleSheet(QStringLiteral("font-weight: bold;"));
    qobject_cast<QVBoxLayout *>(layout())->addWidget(label);
}

void StreamServicesPanel::addRow(const QString &checkName, const QString &name,
                                 const QString &detail, const QString &service)
{
    rows_.append(ServiceRow{});   // тип явный: append({}) неоднозначен
    ServiceRow &row = rows_.last();
    row.checkName = checkName;
    row.service = service;
    row.lastDetail = detail;

    auto *line = new QHBoxLayout;
    row.status = new QLabel(QStringLiteral("\u00b7"), this);   // · — ещё не проверяли
    line->addWidget(row.status);

    auto *texts = new QVBoxLayout;
    row.name = new QLabel(name, this);
    row.detail = new QLabel(detail, this);
    row.detail->setStyleSheet(QStringLiteral("color: palette(disabled, text);"));
    texts->addWidget(row.name);
    texts->addWidget(row.detail);
    line->addLayout(texts, /*stretch=*/1);

    row.test = new QPushButton(tr("Test"), this);
    line->addWidget(row.test);

    qobject_cast<QVBoxLayout *>(layout())->addLayout(line);
    const QString target = checkName;
    connect(row.test, &QPushButton::clicked, this,
            [this, target]() { checkOne(target); });
}

QString StreamServicesPanel::detailText(const ServiceRow &row) const
{
    if (!row.off)
        return row.lastDetail;
    // Пометка о выключенном — не приговор: «выключен» пользователь решил сам,
    // и отвечает ли каталог, — отдельный вопрос, на который у строки есть Test.
    return QStringLiteral("%1\n%2").arg(row.lastDetail,
                                        tr("turned off in preferences"));
}

void StreamServicesPanel::setDisabledSources(const QStringList &off)
{
    for (ServiceRow &row : rows_) {
        if (row.service.isEmpty())
            continue;   // M3U-репозиторий и git на эту настройку не завязаны
        const bool now = off.contains(row.service);
        if (row.off == now)
            continue;
        row.off = now;
        if (row.detail)
            row.detail->setText(detailText(row));
    }
}

ServiceRow *StreamServicesPanel::rowFor(const QString &checkName)
{
    for (ServiceRow &row : rows_)
        if (row.checkName == checkName)
            return &row;
    return nullptr;
}

QString StreamServicesPanel::statusOf(const QString &checkName) const
{
    for (const ServiceRow &row : rows_)
        if (row.checkName == checkName)
            return row.status ? row.status->text() : QString();
    return {};
}

QString StreamServicesPanel::detailOf(const QString &checkName) const
{
    for (const ServiceRow &row : rows_)
        if (row.checkName == checkName)
            return row.detail ? row.detail->text() : QString();
    return {};
}

QString StreamServicesPanel::nameOf(const QString &checkName) const
{
    for (const ServiceRow &row : rows_)
        if (row.checkName == checkName)
            return row.name ? row.name->text() : QString();
    return {};
}

// ── Лог ──────────────────────────────────────────────────────────────────────

void StreamServicesPanel::appendLog(const QString &line)
{
    if (line.isEmpty())
        return;
    log_->appendPlainText(QStringLiteral("%1  %2")
                              .arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")),
                                   line));
}

void StreamServicesPanel::clearLog()
{
    log_->clear();
}

QString StreamServicesPanel::logText() const
{
    return log_->toPlainText();
}

int StreamServicesPanel::logLineCount() const
{
    // Пустой документ QTextDocument — это один пустой блок, а не ноль: без
    // проверки тест считал бы пустой лог содержащим строку.
    if (log_->toPlainText().isEmpty())
        return 0;
    return log_->document()->blockCount();
}

// ── Проверки ─────────────────────────────────────────────────────────────────

void StreamServicesPanel::checkAll()
{
    startRun({});
}

void StreamServicesPanel::checkOne(const QString &checkName)
{
    startRun({ checkName });
}

void StreamServicesPanel::startRun(const QStringList &onlyNames)
{
    if (running_) {
        appendLog(tr("a check is already running"));
        return;
    }
    running_ = true;

    const bool all = onlyNames.isEmpty();
    for (ServiceRow &row : rows_)
        if (all || onlyNames.contains(row.checkName))
            setBusy(row.checkName, true);

    // Новый регистр на каждый прогон: набор проверок у «Check all» и у «Test»
    // разный, а проверки, добавленные в прошлый раз, PreflightRunner помнит.
    auto *runner = new PreflightRunner(this);
    static const OnlineCatalogList kNone;
    addStreamRefreshChecks(*runner, catalogs_ ? *catalogs_ : kNone, m3u_, onlyNames);
    connect(runner, &PreflightRunner::finished, this, [this, runner]() {
        reportFindings(runner->report().findings());
        runner->deleteLater();
    });
    runner->start();
}

void StreamServicesPanel::setBusy(const QString &checkName, bool busy)
{
    ServiceRow *row = rowFor(checkName);
    if (!row)
        return;
    row->status->setText(busy ? QStringLiteral("\u21bb")          // ⟳
                              : QStringLiteral("\u00b7"));        // ·
    row->status->setStyleSheet(QString());
    if (row->test)
        row->test->setEnabled(!busy);
    if (checkAllBtn_)
        checkAllBtn_->setEnabled(!busy);
}

void StreamServicesPanel::applyFinding(const PreflightFinding &finding)
{
    ServiceRow *row = rowFor(finding.name);
    if (!row)
        return;   // проверка, которой в реестре панели нет — не наша

    row->status->setText(QString::fromUtf8(glyphFor(finding.verdict)));
    const char *color = nullptr;
    switch (finding.verdict) {
    case PreflightVerdict::Ok:       color = "green"; break;
    case PreflightVerdict::Degraded: color = "orange"; break;
    case PreflightVerdict::Fatal:    color = "red"; break;
    case PreflightVerdict::Skipped:  break;
    }
    row->status->setStyleSheet(color ? QStringLiteral("color: %1;").arg(color)
                                     : QString());

    QString shortNews = finding.problem;
    if (shortNews.isEmpty())
        shortNews = finding.technical.isEmpty() ? tr("ok") : finding.technical;
    row->detail->setText(QStringLiteral("%1  \u2014  %2").arg(detailText(*row), shortNews));

    QString tip = finding.problem;
    if (!finding.remedy.isEmpty())
        tip += QStringLiteral("\n") + finding.remedy;
    if (!finding.technical.isEmpty())
        tip += QStringLiteral("\n") + finding.technical;
    row->name->setToolTip(tip.trimmed());
}

void StreamServicesPanel::reportFindings(const QVector<PreflightFinding> &findings)
{
    for (const PreflightFinding &f : findings) {
        applyFinding(f);
        // Ok в лог идёт одной короткой строкой: пустой лог значит «не
        // проверяли», и это не то же самое, что «проверили, всё в порядке».
        QString line = QStringLiteral("%1: %2").arg(f.label,
            f.verdict == PreflightVerdict::Ok ? tr("ok") : f.problem);
        if (f.verdict != PreflightVerdict::Ok && !f.technical.isEmpty())
            line += QStringLiteral(" (%1)").arg(f.technical);
        appendLog(line);
    }

    running_ = false;
    for (ServiceRow &row : rows_)
        if (row.status && row.status->text() == QStringLiteral("\u21bb"))
            setBusy(row.checkName, false);
}
