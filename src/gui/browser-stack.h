#pragma once

/**
 * @file browser-stack.h
 * @brief Lifecycle owner for the browser panels of MainWindow's stack.
 *
 * A browser may only be usable while MPD is connected, and it must learn when
 * it becomes visible (to load its data lazily) or hidden (to stop working).
 * Keeping that decision here rather than inside MainWindow makes it testable
 * without an MPD connection: the previous code disabled every browser in its
 * constructor and never re-enabled it.
 *
 * «Visible» means on screen, not merely the current page of the stack: a window
 * that was hidden to the tray shows nothing, so its page is closed the same way
 * as on a tab switch, and reopened when the window comes back.  Without that,
 * the page would return to the screen holding whatever it drew before it was
 * hidden — the track changed while only the mini-player was watching.
 */

#include <QList>
#include <QObject>
#include <QStackedWidget>

class BrowserWidget;

/// Enables browsers on connect and drives onActivate()/onDeactivate().
class BrowserStack : public QObject {
    Q_OBJECT
public:
    /** @param stack  The widget showing one browser at a time (not owned). */
    explicit BrowserStack(QStackedWidget *stack, QObject *parent = nullptr);

    /// Append @a browser to the stack and start tracking it.
    void addBrowser(BrowserWidget *browser);

    int count() const { return browsers_.size(); }
    /// Tracked browser at @a index (same order as the stack), or nullptr.
    BrowserWidget *browserAt(int index) const;
    /// The visible browser, or nullptr while the stack is empty.
    BrowserWidget *activeBrowser() const { return active_; }
    bool isConnected() const { return connected_; }

public slots:
    /** @brief Enable every browser on connect, disable them on disconnect.
     *
     *  On connect the visible browser is activated; on disconnect it is
     *  deactivated first so that it can release whatever it started loading.
     */
    void setConnected(bool connected);

    /// Make @a index the visible browser, deactivating the previous one.
    void setActiveIndex(int index);

private:
    void switchActiveTo(BrowserWidget *next);
    /** @brief Закрывает активную страницу и возвращает освободившееся ядру.
     *
     *  Освобождает данные сама страница (`onDeactivate`), а обратно ядру их
     *  отдаёт нить, в которой они умирали, — то есть эта. Почему именно здесь,
     *  а не в каждой странице: см. BrowserStack::deactivateActive().
     */
    void deactivateActive();
    /** @brief Открывает активную страницу, если показывать её есть кому.
     *
     *  Единственная точка, где страница получает `onActivate()`: здесь же и
     *  решение, что страница действительно на экране и сервер жив.
     */
    void activateActive();
    /// Активная страница действительно видна пользователю (а не спрятана в трей).
    bool shownOnScreen() const;
    /// Приводит активацию в соответствие с тем, что сейчас на экране.
    void syncWithWindow();

    /** @brief Qt раздаёт Show/Hide окна всем вложенным виджетам — слушаем стек.
     *
     *  Скрыть окно в трей — не то же самое, что уйти на другую вкладку:
     *  `currentChanged` при этом молчит.
     */
    bool eventFilter(QObject *watched, QEvent *event) override;

    QStackedWidget *stack_ = nullptr;
    QList<BrowserWidget *> browsers_;
    BrowserWidget *active_ = nullptr;
    bool activated_ = false;   ///< active_ has an open onActivate() call.
    bool connected_ = false;
};
