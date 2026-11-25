/**
 * @file add-url-dialog.cpp
 * @brief Реализация окна «Add URL» с валидацией схемы и обратной связью.
 */

#include "add-url-dialog.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTextBrowser>
#include <QVBoxLayout>

AddUrlDialog::AddUrlDialog(const QStringList &urlSchemes, QWidget *parent)
    : QDialog(parent), entry_(new QLineEdit(this)), urlSchemes_(urlSchemes)
{
    setWindowTitle(tr("Add URL"));

    auto *lay = new QVBoxLayout(this);

    // ── Строка ввода ──────────────────────────────────────────────────────
    lay->addWidget(new QLabel(tr("Enter URL:"), this));

    entry_->setObjectName(QStringLiteral("urlEntry"));
    entry_->setPlaceholderText(tr("http://\u2026 or a playlist name"));
    lay->addWidget(entry_);

    // ── Статус (результат последней операции) ─────────────────────────────
    statusLabel_ = new QLabel(this);
    statusLabel_->setObjectName(QStringLiteral("statusLabel"));
    statusLabel_->setVisible(false);
    statusLabel_->setWordWrap(true);
    lay->addWidget(statusLabel_);

    // ── Панель схем (popup-экспандер) ─────────────────────────────────────
    schemesBtn_ = new QPushButton(tr("Show supported schemes"), this);
    schemesBtn_->setObjectName(QStringLiteral("schemesBtn"));
    schemesBtn_->setCheckable(true);
    schemesBtn_->setVisible(!urlSchemes_.isEmpty());
    lay->addWidget(schemesBtn_);

    schemesPanel_ = new QWidget(this);
    schemesPanel_->setObjectName(QStringLiteral("schemesPanel"));
    schemesPanel_->setVisible(false);
    auto *schemesLay = new QVBoxLayout(schemesPanel_);
    schemesLay->setContentsMargins(0, 0, 0, 0);

    auto *schemesBrowser = new QTextBrowser(schemesPanel_);
    schemesBrowser->setObjectName(QStringLiteral("schemesText"));
    schemesBrowser->setMaximumHeight(120);
    QStringList schemes = urlSchemes_;
    // Приводим к человеческому виду: "http://" → "http", "https://" → "https"
    for (auto &s : schemes) {
        if (s.endsWith("://"))
            s.chop(3);
    }
    schemesBrowser->setText(schemes.join("\n"));
    schemesLay->addWidget(schemesBrowser);
    lay->addWidget(schemesPanel_);

    connect(schemesBtn_, &QPushButton::toggled, this,
            [this](bool checked) { schemesPanel_->setVisible(checked); });

    // ── Кнопки ────────────────────────────────────────────────────────────
    auto *row = new QHBoxLayout;
    row->addStretch();
    closeBtn_ = new QPushButton(tr("Close"), this);
    addBtn_   = new QPushButton(tr("Add"), this);
    closeBtn_->setObjectName(QStringLiteral("closeBtn"));
    addBtn_->setObjectName(QStringLiteral("addBtn"));
    row->addWidget(closeBtn_);
    row->addWidget(addBtn_);
    lay->addLayout(row);

    // ── Сигналы ───────────────────────────────────────────────────────────
    connect(entry_, &QLineEdit::textChanged, this,
            [this] { updateAddButton(); });
    connect(entry_, &QLineEdit::returnPressed, this, [this] {
        if (!url().isEmpty())
            accept();
    });
    connect(closeBtn_, &QPushButton::clicked, this, &AddUrlDialog::reject);
    connect(addBtn_, &QPushButton::clicked, this, [this] {
        if (url().isEmpty())
            return;
        accept();
    });

    updateAddButton();
}

void AddUrlDialog::setUrl(const QString &url)
{
    entry_->setText(url);
    // Сбросить статус при новом URL
    statusLabel_->setVisible(false);
    updateAddButton();
}

const QString AddUrlDialog::url() const
{
    return entry_->text().trimmed();
}

void AddUrlDialog::showResult(bool ok, const QString &detail)
{
    statusLabel_->setVisible(true);
    if (ok) {
        statusLabel_->setStyleSheet(QStringLiteral("color: green;"));
        statusLabel_->setText(detail.isEmpty() ? tr("Added") : detail);
    } else {
        statusLabel_->setStyleSheet(QStringLiteral("color: red;"));
        statusLabel_->setText(detail.isEmpty() ? tr("Failed") : detail);
    }
}

void AddUrlDialog::updateAddButton()
{
    addBtn_->setEnabled(!entry_->text().trimmed().isEmpty());
}
