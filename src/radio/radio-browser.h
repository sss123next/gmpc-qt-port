#pragma once

/**
 * @file radio-browser.h
 * @brief Radio Browser tab — browse, search, and queue internet radio stations.
 *
 * Facet tree (genres / countries / languages) on the left, station table on
 * the right, search bar and refresh/validate buttons in the toolbar.
 */

#include "browsers/browser-widget.h"
#include "browsers/browser-intent.h"
#include "core/connection.h"

#include <QVector>

class MpdCommands;
class RadioCache;
class RadioBrowserApi;
class LocalM3uCatalog;
class RadioCacheValidator;
class RadioBrowserModel;
class RadioBrowserStationModel;

class QTreeView;
class QTableView;
class QLineEdit;
class QComboBox;
class QPushButton;
class QSplitter;
class QLabel;
class QSortFilterProxyModel;

/// Radio station browser tab.
class RadioBrowser : public BrowserWidget {
    Q_OBJECT
public:
    /** @brief Construct the radio browser.
     *  @param conn   MPD connection (for connection state).
     *  @param cmds   MPD commands (for queueing stations).
     *  @param cache  Shared radio station cache.
     *  @param api    Radio-browser.info API client.
     *  @param m3u    Local M3U catalog scanner.
     *  @param parent Qt parent widget. */
    explicit RadioBrowser(Connection *conn, MpdCommands *cmds,
                          RadioCache *cache, RadioBrowserApi *api,
                          LocalM3uCatalog *m3u,
                          QWidget *parent = nullptr);
    ~RadioBrowser() override;

    QString title() const override { return tr("Radio"); }
    QString iconName() const override { return QStringLiteral("radio"); }

    void onActivate() override;
    void onDeactivate() override;
    void onConnectionChanged(bool connected) override;

    /// Station intents from the right-panel selection (for context menu).
    QVector<BrowserIntent> stationIntents() const;

    /// The station table view (for context menu setup).
    QTableView *stationView() const { return stationView_; }

signals:
    /// Emitted when a station wants to show its info panel.
    void infoRequested(const QString &uri, const QString &name);

private slots:
    void onFacetSelected(const QModelIndex &proxyIndex);
    void onStationDoubleClicked(const QModelIndex &index);
    void onSearchTextChanged(const QString &text);
    void onRefreshClicked();
    void onValidateClicked();
    void onValidationProgress(int checked, int total);
    void onValidationFinished();
    void onSourceFilterChanged(int index);

private:
    void setupUi();
    void loadStationsForFacet(const QString &kind, const QString &value);
    void refreshCacheFromAllSources();
    void updateStatusText();

    Connection *conn_;
    MpdCommands *cmds_;
    RadioCache *cache_;
    RadioBrowserApi *api_;
    LocalM3uCatalog *m3u_;

    // Models
    RadioBrowserModel *treeModel_;
    RadioBrowserStationModel *stationModel_;
    QSortFilterProxyModel *treeProxy_;
    QSortFilterProxyModel *stationProxy_;

    // Views
    QTreeView *treeView_;
    QTableView *stationView_;
    QSplitter *splitter_;

    // Toolbar
    QLineEdit *searchEdit_;
    QComboBox *sourceCombo_;
    QPushButton *refreshBtn_;
    QPushButton *validateBtn_;
    QLabel *statusLabel_;

    // Validator
    RadioCacheValidator *validator_;

    // Track whether we've loaded data this session
    bool dataLoaded_ = false;

    // Source filter values
    QStringList sourceFilterValues_;
};
