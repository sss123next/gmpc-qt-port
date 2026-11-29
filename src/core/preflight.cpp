#include "core/preflight.h"

#include <QTimer>

// Ответ проверки летит через сигнал с пользовательским типом и, если
// проверка отвечает из чужого потока, — очередью; очередь требует мета-типа.
static const int kPreflightFindingMetaType =
    qRegisterMetaType<PreflightFinding>("PreflightFinding");

// Каркас живёт в core и не знает, что такое стримы: отчёт — только данные,
// тексты пишут проверки и вызывающий.

void PreflightReport::add(PreflightFinding finding)
{
    findings_.append(std::move(finding));
}

PreflightVerdict PreflightReport::verdictOf(const QString &name) const
{
    for (const PreflightFinding &f : findings_) {
        if (f.name == name)
            return f.verdict;
    }
    return PreflightVerdict::Skipped;
}

QStringList PreflightReport::problemLines() const
{
    QStringList lines;
    for (const PreflightFinding &f : findings_) {
        if (f.verdict == PreflightVerdict::Ok)
            continue;
        const QString detail = f.problem.isEmpty() ? f.technical : f.problem;
        if (f.verdict == PreflightVerdict::Skipped && detail.isEmpty())
            continue; // лучше не стало — не о чём и сказать
        QString line = QStringLiteral("• ") + (f.label.isEmpty() ? f.name : f.label);
        if (!detail.isEmpty())
            line += QStringLiteral(": ") + detail;
        if (!f.remedy.isEmpty())
            line += QStringLiteral(" — ") + f.remedy;
        lines << line;
    }
    return lines;
}

QStringList PreflightReport::okLines() const
{
    QStringList lines;
    for (const PreflightFinding &f : findings_) {
        if (f.verdict == PreflightVerdict::Ok)
            lines << QStringLiteral("✓ ") + (f.label.isEmpty() ? f.name : f.label);
    }
    return lines;
}

// ── Регистр ─────────────────────────────────────────────────────────────────

/// Страховой таймер.  Вынесен в класс, чтобы его можно было оборвать, не
/// трогая очередь событий чужих объектов.
class PreflightRunner::Watchdog final : public QObject
{
    Q_OBJECT
public:
    explicit Watchdog(PreflightRunner *owner) : owner_(owner) {}

public slots:
    void fire() { owner_->onTimeout(); }

private:
    PreflightRunner *owner_;
};

PreflightRunner::PreflightRunner(QObject *parent) : QObject(parent) {}

PreflightRunner::~PreflightRunner()
{
    if (watchdog_)
        watchdog_->deleteLater();
}

void PreflightRunner::add(std::unique_ptr<PreflightCheck> check)
{
    if (!check)
        return;
    Entry e;
    e.check = std::move(check);
    e.finding.name = e.check->name();
    e.finding.label = e.check->label();
    checks_.push_back(std::move(e));
}

void PreflightRunner::start()
{
    if (running_)
        return;
    running_ = true;
    index_ = 0;
    runningSlot_ = -1;
    report_ = PreflightReport();
    if (timeoutMs_ > 0) {
        watchdog_ = new Watchdog(this);
        QTimer::singleShot(timeoutMs_, watchdog_, &Watchdog::fire);
    }
    runNext();
}

void PreflightRunner::runNext()
{
    if (!running_)
        return;
    while (index_ < count()) {
        Entry &e = checks_[index_];
        const QStringList need = e.check->needs();
        bool blocked = false;
        for (const QString &dep : need) {
            if (report_.verdictOf(dep) != PreflightVerdict::Ok) {
                blocked = true;
                break;
            }
        }
        PreflightCheck *check = e.check.get();
        const int slot = index_;
        ++index_;
        if (blocked) {
            e.finding.verdict = PreflightVerdict::Skipped;
            report_.add(e.finding);
            continue;
        }
        // Колбэк проверки вправе прилететь из чужого потока — находку всё
        // равно надо registeringровать на потоке регистра.
        connect(check, &PreflightCheck::completed, this,
                [this, slot](PreflightFinding f) {
                    if (!running_ || slot >= count())
                        return;
                    if (f.name.isEmpty())
                        f.name = checks_[slot].finding.name;
                    if (f.label.isEmpty())
                        f.label = checks_[slot].finding.label;
                    checks_[slot].finding = f;
                    report_.add(f);
                    runningSlot_ = -1;
                    runNext();
                },
                Qt::QueuedConnection);
        runningSlot_ = slot;
        check->run([check](PreflightFinding f) { emit check->completed(std::move(f)); });
        return; // продолжим, когда проверка ответит
    }
    finish();
}

void PreflightRunner::onTimeout()
{
    if (!running_)
        return;
    // Всё, что не успело доложить о себе, — Skipped; сработавшее раньше
    // осталось в отчёте как есть.
    const int from = runningSlot_ >= 0 ? runningSlot_ : index_;
    for (int i = from; i < count(); ++i) {
        const QString name = checks_[i].finding.name;
        bool reported = false;
        for (const PreflightFinding &f : report_.findings()) {
            if (f.name == name) {
                reported = true;
                break;
            }
        }
        if (reported)
            continue;
        checks_[i].finding.verdict = PreflightVerdict::Skipped;
        checks_[i].finding.problem = timeoutText_;
        report_.add(checks_[i].finding);
    }
    finish();
}

void PreflightRunner::finish()
{
    if (!running_)
        return;
    running_ = false;
    runningSlot_ = -1;
    emit finished();
}

#include "preflight.moc"
