/**
 * @file server-info-dialog.cpp
 * @brief Реализация окна «Server Information».
 *
 * Секции Server/Database приходят одним снимком `stats`, секция Connection — ещё
 * четырьмя редкими командами (декодеры, разрешённые и запрещённые команды, партиции),
 * а таблица времени по тегам — потоком из одного `count group <тег>`. Всё это читается
 * по открытии окна и по кнопке, но не здесь: окно только принимает ответы фоновой
 * загрузки, потому что `count group` по большой базе стоит секунд, а вставка десятков
 * тысяч строк — не единицы микросекунд.
 */

#include "server-info-dialog.h"

#include <algorithm>

#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QSet>
#include <QSignalBlocker>
#include <QTableWidgetItem>
#include <QTextEdit>
#include <QVBoxLayout>
#include <mpd/tag.h>

#include "core/mpd-commands.h"

namespace {

/// Метка-значение с именем — тесты ищут поля по objectName.
QLabel *valueLabel(const char *name)
{
    auto *label = new QLabel;
    label->setObjectName(QString::fromLatin1(name));
    // Цифры из этого окна пересылают в баг-репорт об отказе сервера.
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return label;
}

/// Строки в подсказке: три тысячи исполнителей никто не станет листать в тултипе.
constexpr int kTooltipItems = 80;

/// Список для подсказки: первые @p max строк, остаток — одной подписью.
QString tooltipOf(const QStringList &items, int max = kTooltipItems)
{
    QStringList shown = items;
    if (shown.size() > max) {
        const int hidden = shown.size() - max;
        shown = shown.mid(0, max);
        shown << QStringLiteral("… +%1").arg(hidden);
    }
    return shown.join(QStringLiteral(", "));
}

/// Имена тегов теми словами, что и сервер («Artist», а не номер).
QStringList tagDisplayNames(const QVector<enum mpd_tag_type> &tags)
{
    QStringList out;
    out.reserve(tags.size());
    for (const enum mpd_tag_type tag : tags) {
        const char *name = mpd_tag_name(tag);
        out << QString::fromUtf8(name ? name : "?");
    }
    return out;
}

/** @brief Ячейка с числовым порядком при человекочитаемой подписи.
 *
 *  Сортировать колонку времени по тексту нельзя: «9 h» оказывается больше «10 h», и
 *  дописывать значение в Qt::UserRole бесполезно — QTableWidget сравнивает DisplayRole
 *  и роль не смотрит (проверено на qtbase 6.8.2). Собственный operator< — единственный
 *  способ оставить в ячейке «1 d 4 h», а порядок взять по секундам.
 */
class NumericItem : public QTableWidgetItem {
public:
    using QTableWidgetItem::QTableWidgetItem;

    bool operator<(const QTableWidgetItem &other) const override
    {
        // Сравниваем роли, а не своё поле: так же сортируется и колонка доли, где
        // в UserRole лежит процент, и соседняя ячейка без нашего класса (роль пустая — 0).
        return data(Qt::UserRole).toULongLong() < other.data(Qt::UserRole).toULongLong();
    }
};

/// Диалог с markdown-текстом для копирования: подпись в заголовке,
/// тело в QTextEdit (только для чтения, markdown-рендеринг, выделение мышью).
class TextPreviewDialog : public QDialog {
public:
    static void display(const QString &title, const QString &markdown, QWidget *parent)
    {
        auto *dlg = new TextPreviewDialog(title, markdown, parent);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        dlg->QDialog::show();
    }

private:
    TextPreviewDialog(const QString &title, const QString &markdown, QWidget *parent)
        : QDialog(parent)
    {
        setWindowTitle(title);
        setMinimumSize(400, 300);
        resize(600, 450);

        auto *lay = new QVBoxLayout(this);
        auto *text = new QTextEdit;
        text->setReadOnly(true);
        text->setMarkdown(markdown);
        text->setTextInteractionFlags(Qt::TextSelectableByMouse
                                      | Qt::TextSelectableByKeyboard);
        lay->addWidget(text);

        auto *btnLay = new QHBoxLayout;
        btnLay->addStretch();
        auto *copyBtn = new QPushButton(tr("Copy"));
        auto *closeBtn = new QPushButton(tr("Close"));
        btnLay->addWidget(copyBtn);
        btnLay->addWidget(closeBtn);
        lay->addLayout(btnLay);

        connect(copyBtn, &QPushButton::clicked, this, [text] {
            QApplication::clipboard()->setText(text->toPlainText());
        });
        connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    }
};

} // namespace

ServerInfoDialog::ServerInfoDialog(ServerInfoLoader *loader, QWidget *parent)
    : QDialog(parent), loader_(loader)
{
    setWindowTitle(tr("Server Information"));
    setAttribute(Qt::WA_DeleteOnClose);
    setupUi();

    resize(560, 660);

    if (loader_ != nullptr) {
        connect(loader_, &ServerInfoLoader::snapshotReady, this,
                &ServerInfoDialog::applySnapshot);
        connect(loader_, &ServerInfoLoader::tagProgress, this,
                &ServerInfoDialog::showTagProgress);
        connect(loader_, &ServerInfoLoader::tagRows, this,
                &ServerInfoDialog::appendTagRows);
    }

    // Первичное чтение — здесь, а не по таймеру: до этого окна у секции не было
    // ни одного вызова, и она жила ровно до первого `idle database`.
    refresh();
}

ServerInfoDialog::~ServerInfoDialog()
{
    // Закрытое окно не вправе держать worker у ответа на десятки тысяч строк.
    if (loader_ != nullptr)
        loader_->cancel();
}

void ServerInfoDialog::setupUi()
{
    auto *root = new QVBoxLayout(this);

    hint_ = valueLabel("hintLabel");
    root->addWidget(hint_);

    // ── Сервер: то, что меняется само по себе ───────────────────────────
    auto *serverForm = new QFormLayout;
    version_   = valueLabel("version");    serverForm->addRow(tr("Version"), version_);
    uptime_    = valueLabel("uptime");     serverForm->addRow(tr("Uptime"), uptime_);
    playtime_  = valueLabel("playtime");   serverForm->addRow(tr("Time playing"), playtime_);
    lastScan_  = valueLabel("lastScan");   serverForm->addRow(tr("Last database scan"), lastScan_);

    serverBox_ = new QGroupBox(tr("Server"));
    serverBox_->setLayout(serverForm);
    root->addWidget(serverBox_);

    // ── База: размеры меняются только вместе с базой ────────────────────
    auto *dbForm = new QFormLayout;
    dbPlaytime_ = valueLabel("dbPlaytime");  dbForm->addRow(tr("Total playtime"), dbPlaytime_);
    artists_    = valueLabel("artists");     dbForm->addRow(tr("Number of artists"), artists_);
    albums_     = valueLabel("albums");      dbForm->addRow(tr("Number of albums"), albums_);
    songs_      = valueLabel("songs");       dbForm->addRow(tr("Number of songs"), songs_);

    auto *dbBox = new QGroupBox(tr("Database"));
    dbBox->setLayout(dbForm);
    root->addWidget(dbBox);

    // ── О себе сервер говорит отдельно от базы: набор декодеров и прав
    //    зависит от сборки демона и выданного пароля, а не от файлов.
    auto *connForm = new QFormLayout;
    urlHandlers_ = valueLabel("urlHandlers");  connForm->addRow(tr("URL handlers"), urlHandlers_);
    tagTypes_    = valueLabel("tagTypes");     connForm->addRow(tr("Tag types"), tagTypes_);
    decoders_    = valueLabel("decoders");     connForm->addRow(tr("Decoders"), decoders_);
    formats_     = valueLabel("formats");      connForm->addRow(tr("Supported formats"), formats_);
    commands_    = valueLabel("commands");     connForm->addRow(tr("Commands"), commands_);
    partition_   = valueLabel("partition");    connForm->addRow(tr("Partition"), partition_);

    auto *connBox = new QGroupBox(tr("Connection"));
    connBox->setLayout(connForm);
    root->addWidget(connBox);

    // ── Время по значениям тега: один `count group` на всю таблицу
    auto *tagBox = new QGroupBox(tr("Tag statistics"));
    auto *tagLay = new QVBoxLayout(tagBox);

    tagCombo_ = new QComboBox;
    tagCombo_->setObjectName(QStringLiteral("tagCombo"));
    connect(tagCombo_, qOverload<int>(&QComboBox::currentIndexChanged), this,
            &ServerInfoDialog::reloadTagStats);
    tagLay->addWidget(tagCombo_);

    scanHint_ = valueLabel("scanHint");
    tagLay->addWidget(scanHint_);

    tagFilterEdit_ = new QLineEdit;
    tagFilterEdit_->setObjectName(QStringLiteral("tagFilter"));
    tagFilterEdit_->setPlaceholderText(tr("Filter values…"));
    tagFilterEdit_->setClearButtonEnabled(true);
    tagLay->addWidget(tagFilterEdit_);

    filterTimer_ = new QTimer(this);
    filterTimer_->setSingleShot(true);

    table_ = new QTableWidget;
    table_->setObjectName(QStringLiteral("statsTable"));
    table_->setColumnCount(3);
    table_->setHorizontalHeaderLabels({tr("Value"), tr("Play time"), tr("Share")});
    table_->verticalHeader()->setVisible(false);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    // Значение тега — единственная колонка, которую читают глазами; две остальных
    // короткие и пусть стоят по ширине текста.
    // Флаг ниже — чтобы так оно и было: `stretchLastSection` по умолчанию включён,
    // а свободная ширина делится между тянущимися секциями поровну — вместе с
    // последней, чей режим при этом `ResizeToContents`. Замер пробы на 3 колонках
    // и вьюпорте 894 px: «Share» стоит 397 px вместо 78 по своему же режиму и
    // `resizeSection` её не берёт. Выключенный флаг отдаёт весь избыток «Value».
    table_->horizontalHeader()->setStretchLastSection(false);
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    // Порядок задаёт worker (по убыванию времени); индикатор говорим сразу, чтобы
    // подпись «longest first» не расходилась с шапкой.
    table_->horizontalHeader()->setSortIndicator(1, Qt::DescendingOrder);
    tagLay->addWidget(table_);

    root->addWidget(tagBox, 1);

    auto *buttons = new QHBoxLayout;
    buttons->addStretch();
    refreshButton_ = new QPushButton(tr("Refresh"));
    refreshButton_->setObjectName(QStringLiteral("refreshButton"));
    auto *closeButton = new QPushButton(tr("Close"));
    buttons->addWidget(refreshButton_);
    buttons->addWidget(closeButton);
    root->addLayout(buttons);

    connect(refreshButton_, &QPushButton::clicked, this, &ServerInfoDialog::refresh);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::accept);

    // При клике на блок «Server» или любое его поле — окно со всей информацией
    // о сервере (кроме содержимого базы и статистики).
    serverBox_->installEventFilter(this);
    for (QObject *child : serverBox_->children())
        child->installEventFilter(this);

    // Поля секции Connection: клик вместо тултипа — окно с полным содержимым.
    for (QLabel *field : {urlHandlers_, tagTypes_, decoders_, formats_, commands_,
                          partition_}) {
        field->installEventFilter(this);
    }

    // Режим фильтра по умолчанию: returnPressed (как в остальных браузерах).
    setSearchAsType(false);
}

void ServerInfoDialog::applySnapshot(quint64 requestId, const ServerInfoSnapshot &snapshot,
                                     const QString &error)
{
    if (requestId != request_)
        return;   // ответ прежнего запроса: окно уже перечитывает другое

    // Приземлился свежий снимок — предупреждение «устарело» больше не о чем.
    hint_->setText(error.isEmpty() ? QString() : error);
    snapshotSeen_ = true;
    currentSnapshot_ = snapshot;

    const ServerStats &stats = snapshot.stats;
    version_->setText(stats.version.isEmpty() ? QStringLiteral("—") : stats.version);
    uptime_->setText(formatSpan(stats.uptimeSec));
    playtime_->setText(formatSpan(stats.playtimeSec));
    dbPlaytime_->setText(formatSpan(stats.dbPlaytimeSec));
    artists_->setText(QString::number(stats.artists));
    albums_->setText(QString::number(stats.albums));
    songs_->setText(QString::number(stats.songs));

    // Схем всегда единицы-десятки, поэтому они и стоят в строке; пустой список — не
    // «ноль схем», а молчание сервера: так и пишем, как оригинал.
    urlHandlers_->setText(stats.urlHandlers.isEmpty()
                              ? tr("N/A")
                              : stats.urlHandlers.join(QStringLiteral(", ")));
    urlHandlers_->setToolTip(tooltipOf(stats.urlHandlers));

    // `db_update` — unix-время: показываем момент целиком, «сколько назад» прячем
    // в подсказку, где оно не спорит с шириной строки.
    if (stats.dbUpdatedSec <= 0) {
        lastScan_->setText(tr("N/A"));
        lastScan_->setToolTip(QString());
    } else {
        // Дата и время — двумя вызовами: у `QLocale::toString(QDateTime, ShortFormat)`
        // короткое формат — это только дата, а «переиндексировано 29.11» без часов
        // бесполезно ровно тогда, когда перестройка и была сегодня.
        const QLocale here;
        const QDateTime when = QDateTime::fromSecsSinceEpoch(stats.dbUpdatedSec);
        lastScan_->setText(QStringLiteral("%1 %2")
                               .arg(here.toString(when.date(), QLocale::ShortFormat),
                                    here.toString(when.time(), QLocale::ShortFormat)));
        const qint64 ago = QDateTime::currentSecsSinceEpoch() - stats.dbUpdatedSec;
        lastScan_->setToolTip(ago >= 0 ? tr("%1 ago").arg(formatSpan(static_cast<quint64>(ago)))
                                       : QString());
    }

    fillConnectionInfo(snapshot);
    rebuildTagCombo(snapshot);
}

void ServerInfoDialog::fillConnectionInfo(const ServerInfoSnapshot &snapshot)
{
    QStringList plugins;
    QSet<QString> formats;
    plugins.reserve(snapshot.decoders.size());
    for (const MpdDecoder &dev : snapshot.decoders) {
        plugins << QStringLiteral("%1: %2").arg(dev.plugin,
                                                dev.suffixes.join(QLatin1Char(' ')));
        formats.unite(QSet<QString>(dev.suffixes.begin(), dev.suffixes.end()));
    }
    decoders_->setText(snapshot.decoders.isEmpty()
                           ? tr("N/A")
                           : tr("%n plugin(s)", "", snapshot.decoders.size()));
    decoders_->setToolTip(tooltipOf(plugins));

    // Расширения суммируем по всем плагинам: один и тот же «ogg» декодируют трое.
    QStringList formatList = QStringList(formats.cbegin(), formats.cend());
    formatList.sort(Qt::CaseInsensitive);
    formats_->setText(formatList.isEmpty() ? tr("N/A")
                                           : tr("%n format(s)", "", formatList.size()));
    formats_->setToolTip(tooltipOf(formatList, 200));

    commands_->setText(tr("%1 allowed · %2 forbidden")
                           .arg(snapshot.allowedCommands.size())
                           .arg(snapshot.restrictedCommands.size()));
    QString tip = tooltipOf(snapshot.allowedCommands);
    if (!snapshot.restrictedCommands.isEmpty()) {
        tip += QStringLiteral("\n%1")
                   .arg(tr("Forbidden: %1").arg(tooltipOf(snapshot.restrictedCommands)));
    }
    commands_->setToolTip(tip);

    // Серверы старше 0.23 не знают ни `listpartitions`, ни поля `partition` в статусе.
    const QStringList &parts = snapshot.partitions;
    if (!snapshot.partition.isEmpty())
        partition_->setText(parts.size() > 1 ? tr("%1 (of %2 partitions)")
                                                   .arg(snapshot.partition).arg(parts.size())
                                             : snapshot.partition);
    else if (parts.size() == 1)
        partition_->setText(parts.first());
    else
        partition_->setText(tr("N/A"));
    partition_->setToolTip(tooltipOf(parts));
}

enum mpd_tag_type ServerInfoDialog::selectedTag() const
{
    // Выбор держим за комбобоксом, а не за полем окна: держать копию означало бы, что
    // смена тега перечитывает прежний и возвращает список на место.
    if (const int at = tagCombo_->currentIndex(); at >= 0)
        return static_cast<enum mpd_tag_type>(tagCombo_->itemData(at).toInt());
    return currentTag_;
}

void ServerInfoDialog::rebuildTagCombo(const ServerInfoSnapshot &snapshot)
{
    const QVector<enum mpd_tag_type> &tags = snapshot.tags;
    if (tags.isEmpty()) {
        tagTypes_->setText(tr("N/A"));
        tagTypes_->setToolTip(QString());
        const QSignalBlocker block(tagCombo_);
        tagCombo_->clear();
        currentTag_ = MPD_TAG_UNKNOWN;
        return;
    }

    const QStringList tagNames = tagDisplayNames(tags);
    tagTypes_->setText(tr("%n type(s)", "", tags.size()));
    tagTypes_->setToolTip(tooltipOf(tagNames));

    // Тег таблицы разрешает worker (он видит список сервера), и подпись списка обязана
    // совпасть с тем, что уже ложится в таблицу.
    currentTag_ = snapshot.tag;
    const QSignalBlocker block(tagCombo_);
    tagCombo_->clear();
    for (int i = 0; i < tags.size(); ++i)
        tagCombo_->addItem(tagNames.at(i), static_cast<int>(tags.at(i)));
    tagCombo_->setCurrentIndex(qMax(0, tags.indexOf(snapshot.tag)));
}

void ServerInfoDialog::showTagProgress(quint64 requestId, int valuesRead)
{
    if (requestId != request_ || !loading_)
        return;

    // Самих строк ещё нет: worker сортирует прочитанное, и показывать алфавитный
    // порядок сервера как готовую таблицу значило бы врать про «longest first».
    scanHint_->setText(tr("Read %1 values…").arg(valuesRead));
}

void ServerInfoDialog::appendTagRows(quint64 requestId, const QVector<TagGroupStat> &rows,
                                     bool lastBatch, const QString &error)
{
    if (requestId != request_)
        return;   // сменили тег или нажали Refresh посреди чтения — строки чужие

    if (!error.isEmpty()) {
        // Сервер не открылся даже на снимок: числа прежнего соединения врать не должны.
        if (!snapshotSeen_)
            showDisconnected();
        endLoad(error);
        return;
    }

    insertTagRows(rows);
    if (lastBatch)
        endLoad(QString());
}

void ServerInfoDialog::insertTagRows(const QVector<TagGroupStat> &rows)
{
    if (rows.isEmpty())
        return;

    const int first = table_->rowCount();
    table_->setRowCount(first + rows.size());

    // Сортировка по колонке выключена всё время вставки: включённая она переставляла бы
    // строки на каждом item, а порядок здесь уже готовый — worker отсортировал свой
    // поток строк вне GUI-потока.
    for (int i = 0; i < rows.size(); ++i) {
        const TagGroupStat &row = rows.at(i);
        const int at = first + i;

        auto *valueItem = new QTableWidgetItem(
            row.value.isEmpty() ? tr("(no value)") : row.value);
        valueItem->setToolTip(tr("%n track(s)", "", static_cast<qsizetype>(row.songs)));
        table_->setItem(at, 0, valueItem);

        auto *timeItem = new NumericItem(formatSpan(row.playTimeSec));
        // Число в роли нужно самому сравнению (см. NumericItem): подпись «10 h» против
        // «9 h» по тексту сортируется навыворот.
        timeItem->setData(Qt::UserRole, static_cast<qulonglong>(row.playTimeSec));
        table_->setItem(at, 1, timeItem);

        // Доля считается от самого большого значения. Порции приходят убывающими, так
        // что максимум известен на самой первой строке; запас на случай, когда порядок
        // нарушен (подставной загрузчик в тестах), — пересчёт на каждом максимуме.
        maxPlay_ = std::max(maxPlay_, row.playTimeSec);
        const int share = maxPlay_ == 0 ? 0
                                        : static_cast<int>((100 * row.playTimeSec) / maxPlay_);
        auto *shareItem = new NumericItem(QStringLiteral("%1 %").arg(share));
        shareItem->setData(Qt::UserRole, share);   // «9 %» иначе сортируется выше «10 %»
        table_->setItem(at, 2, shareItem);
    }

    loadedRows_ += rows.size();
}

void ServerInfoDialog::refresh()
{
    if (loader_ == nullptr)
        return;   // значения подаются снаружи

    // На первом открытии список пуст и тег разрешает сервер; по кнопке перечитывают
    // ровно тот тег, который пользователь выбрал.
    currentTag_ = selectedTag();
    const quint64 id = loader_->reload(currentTag_);
    if (id == 0) {
        showDisconnected();   // адрес сервера не задан — запускать нечего
        return;
    }

    request_ = id;
    beginLoad();
}

void ServerInfoDialog::reloadTagStats()
{
    if (loader_ == nullptr)
        return;

    currentTag_ = selectedTag();
    const quint64 id = loader_->reloadTag(currentTag_);
    if (id == 0) {
        showDisconnected();
        return;
    }

    request_ = id;
    beginLoad();   // снимок сервера от смены тега не устаревает
}

void ServerInfoDialog::beginLoad()
{
    loading_ = true;
    snapshotSeen_ = false;
    loadedRows_ = 0;
    maxPlay_ = 0;

    // Вторая загрузка поверх текущей добавила бы только путаницу: какой из ответов
    // последний, всё равно решает номер запроса.
    refreshButton_->setEnabled(false);

    table_->setSortingEnabled(false);
    table_->clearContents();
    table_->setRowCount(0);
    scanHint_->setText(tr("Loading…"));
}

void ServerInfoDialog::endLoad(const QString &error)
{
    loading_ = false;
    refreshButton_->setEnabled(true);

    // Сортировку включаем один раз, в конце: на заполняемой таблице она работала бы на
    // каждой строке. Для уже упорядоченных строк это ещё и ровно одна перестановка.
    table_->setSortingEnabled(true);

    if (!error.isEmpty()) {
        scanHint_->setText(tr("No values"));
        // Слова сервера, а не наша догадка: их переносят в баг-репорт как есть.
        hint_->setText(error);
        return;
    }

    scanHint_->setText(loadedRows_ == 0
                           ? tr("No values")
                           : tr("%n value(s), longest first", "", loadedRows_));

    // Обновить фильтр: новые строки могли не совпасть с текстом в tagFilterEdit_.
    applyTagFilter();
}

void ServerInfoDialog::showDisconnected()
{
    loading_ = false;
    refreshButton_->setEnabled(true);
    hint_->setText(tr("Not connected"));

    clearFields();

    {
        // Пустой список — это не «пользователь выбрал тег»: перечитывать по этому
        // случаю нечего, а reloadTag() на опустевшем комбобоксе ещё и вернул бы
        // загрузку в пустоту.
        const QSignalBlocker block(tagCombo_);
        tagCombo_->clear();
    }
    currentTag_ = MPD_TAG_UNKNOWN;
    loadedRows_ = 0;
    scanHint_->clear();
    table_->setRowCount(0);
}

void ServerInfoDialog::clearFields()
{
    currentSnapshot_ = ServerInfoSnapshot();
    for (QLabel *field : {version_, uptime_, playtime_, lastScan_, dbPlaytime_, artists_,
                          albums_, songs_, urlHandlers_, tagTypes_, decoders_, formats_,
                          commands_, partition_}) {
        field->clear();
        field->setToolTip(QString());
    }
}

void ServerInfoDialog::markStale()
{
    // Ничего не перечитываем: значения окна обновляются только по воле пользователя,
    // поэтому хотя бы не врите, что они свежие.
    hint_->setText(tr("The database changed — press Refresh"));
}

// ── Окна с полным содержимым (вместо обрезанных тултипов) ───────────────

bool ServerInfoDialog::eventFilter(QObject *obj, QEvent *event)
{
    if (event->type() != QEvent::MouseButtonPress)
        return QDialog::eventFilter(obj, event);

    // Блок «Server»: клик в любом месте — полная информация о сервере (кроме базы и статистики).
    if (serverBox_ != nullptr
        && (obj == serverBox_ || serverBox_->isAncestorOf(qobject_cast<QWidget *>(obj)))) {
        const ServerStats &s = currentSnapshot_.stats;
        const QString version = s.version.isEmpty() ? version_->text() : s.version;
        QString md;
        md += QStringLiteral("### %1\n").arg(tr("Server"));
        md += QStringLiteral("- **%1:** %2\n").arg(tr("Version")).arg(version);
        md += QStringLiteral("- **%1:** %2\n").arg(tr("Uptime")).arg(uptime_->text());
        md += QStringLiteral("- **%1:** %2\n").arg(tr("Time playing")).arg(playtime_->text());
        md += QStringLiteral("- **%1:** %2\n\n").arg(tr("Last database scan")).arg(lastScan_->text());
        md += QStringLiteral("### %1\n").arg(tr("Connection"));
        md += QStringLiteral("- **%1:** %2\n").arg(tr("URL handlers")).arg(urlHandlers_->text());
        md += QStringLiteral("- **%1:** %2\n").arg(tr("Tag types")).arg(tagTypes_->text());
        if (!currentSnapshot_.decoders.isEmpty()) {
            md += QStringLiteral("- **%1:**\n").arg(tr("Decoders"));
            for (const MpdDecoder &d : currentSnapshot_.decoders)
                md += QStringLiteral("  - %1: %2\n").arg(d.plugin,
                                                         d.suffixes.join(QChar::Space));
        } else {
            md += QStringLiteral("- **%1:** %2\n").arg(tr("Decoders")).arg(decoders_->text());
        }
        md += QStringLiteral("- **%1:** %2\n").arg(tr("Supported formats")).arg(formats_->text());
        md += QStringLiteral("- **%1:** %2\n").arg(tr("Commands")).arg(commands_->text());
        md += QStringLiteral("- **%1:** %2").arg(tr("Partition")).arg(partition_->text());
        showTextPreview(tr("Server Information"), md);
        return true;
    }

    // Поля секции Connection: полное содержимое без обрезания тултипа.
    if (obj == urlHandlers_) {
        const QStringList &items = currentSnapshot_.stats.urlHandlers;
        showTextPreview(tr("URL handlers"),
                        items.isEmpty() ? urlHandlers_->text()
                                        : QStringLiteral("- %1")
                                              .arg(items.join(QStringLiteral("\n- "))));
        return true;
    }
    if (obj == tagTypes_) {
        QStringList names;
        for (const enum mpd_tag_type t : currentSnapshot_.tags) {
            if (const char *n = mpd_tag_name(t))
                names << QString::fromUtf8(n);
        }
        showTextPreview(tr("Tag types"),
                        names.isEmpty() ? tagTypes_->text()
                                        : QStringLiteral("- %1")
                                              .arg(names.join(QStringLiteral("\n- "))));
        return true;
    }
    if (obj == decoders_) {
        QStringList lines;
        for (const MpdDecoder &d : currentSnapshot_.decoders)
            lines << QStringLiteral("%1: %2").arg(d.plugin,
                                                  d.suffixes.join(QChar::Space));
        showTextPreview(tr("Decoders"),
                        lines.isEmpty() ? decoders_->text()
                                        : lines.join(QStringLiteral("\n")));
        return true;
    }
    if (obj == formats_) {
        // Форматы собираются из суффиксов всех декодеров; полный список в currentSnapshot_.
        QSet<QString> all;
        for (const MpdDecoder &d : currentSnapshot_.decoders)
            all.unite(QSet<QString>(d.suffixes.begin(), d.suffixes.end()));
        QStringList sorted(all.cbegin(), all.cend());
        sorted.sort(Qt::CaseInsensitive);
        showTextPreview(tr("Supported formats"),
                        sorted.isEmpty() ? formats_->text()
                                         : QStringLiteral("- %1")
                                               .arg(sorted.join(QStringLiteral("\n- "))));
        return true;
    }
    if (obj == commands_) {
        QStringList lines;
        lines << tr("Allowed (%1):").arg(currentSnapshot_.allowedCommands.size());
        for (const QString &c : currentSnapshot_.allowedCommands)
            lines << QStringLiteral("  - %1").arg(c);
        lines << QStringLiteral("");
        lines << tr("Forbidden (%1):").arg(currentSnapshot_.restrictedCommands.size());
        for (const QString &c : currentSnapshot_.restrictedCommands)
            lines << QStringLiteral("  - %1").arg(c);
        showTextPreview(tr("Commands"),
                        lines.isEmpty() ? commands_->text()
                                        : lines.join(QStringLiteral("\n")));
        return true;
    }
    if (obj == partition_) {
        const QStringList &parts = currentSnapshot_.partitions;
        showTextPreview(tr("Partition"),
                        parts.isEmpty() ? partition_->text()
                                        : QStringLiteral("- %1")
                                              .arg(parts.join(QStringLiteral("\n- "))));
        return true;
    }

    return QDialog::eventFilter(obj, event);
}

void ServerInfoDialog::showTextPreview(const QString &title, const QString &markdown)
{
    TextPreviewDialog::display(title, markdown, this);
}

// ── Фильтр таблицы тегов ────────────────────────────────────────────────

void ServerInfoDialog::setSearchAsType(bool on)
{
    searchAsType_ = on;
    if (tagFilterEdit_ == nullptr)
        return;

    disconnect(tagFilterEdit_, &QLineEdit::returnPressed,
               this, &ServerInfoDialog::applyTagFilter);
    disconnect(tagFilterEdit_, &QLineEdit::textChanged, this, nullptr);
    disconnect(filterTimer_, &QTimer::timeout, this, &ServerInfoDialog::applyTagFilter);

    if (on) {
        connect(tagFilterEdit_, &QLineEdit::textChanged, this, [this] {
            filterTimer_->start(200);
        });
        connect(filterTimer_, &QTimer::timeout, this, &ServerInfoDialog::applyTagFilter);
    } else {
        connect(tagFilterEdit_, &QLineEdit::returnPressed,
                this, &ServerInfoDialog::applyTagFilter);
    }
}

void ServerInfoDialog::applyTagFilter()
{
    if (tagFilterEdit_ == nullptr || table_ == nullptr)
        return;

    const QString text = tagFilterEdit_->text().trimmed();
    for (int row = 0; row < table_->rowCount(); ++row) {
        QTableWidgetItem *item = table_->item(row, 0);
        const QString value = item ? item->text() : QString();
        table_->setRowHidden(row, !text.isEmpty()
                                    && !value.contains(text, Qt::CaseInsensitive));
    }
}
