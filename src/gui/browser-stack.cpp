/**
 * @file browser-stack.cpp
 * @brief Browser enable/activate logic.
 */

#include "browser-stack.h"

#include "browsers/browser-widget.h"
#include "core/config.h"
#include "tools/mem.h"

BrowserStack::BrowserStack(QStackedWidget *stack, QObject *parent)
    : QObject(parent), stack_(stack)
{
    connect(stack_, &QStackedWidget::currentChanged, this,
            [this](int index) { switchActiveTo(browserAt(index)); });
}

void BrowserStack::addBrowser(BrowserWidget *browser)
{
    if (!browser || browsers_.contains(browser))
        return;
    stack_->addWidget(browser);
    browsers_.append(browser);

    // The first page is the visible one even before the window is shown:
    // QStackedWidget only emits currentChanged() from its show event, which
    // would leave us without an active browser until the app is mapped.
    if (!active_) {
        active_ = browser;
        stack_->setCurrentIndex(0);
    }
}

BrowserWidget *BrowserStack::browserAt(int index) const
{
    if (index < 0 || index >= browsers_.size())
        return nullptr;
    return browsers_[index];
}

void BrowserStack::setActiveIndex(int index)
{
    stack_->setCurrentIndex(index);
}

void BrowserStack::switchActiveTo(BrowserWidget *next)
{
    if (next == active_ && (activated_ || !connected_))
        return;

    if (active_ && activated_)
        deactivateActive();

    active_ = next;
    if (active_ && connected_) {
        active_->onActivate();
        activated_ = true;
    }
}

void BrowserStack::deactivateActive()
{
    active_->onDeactivate();
    activated_ = false;

    // Low Memory Mode: страница свернула свои данные, но `free()` возвращает блоки
    // аллокатору, а не ядру. Страницы glibc снимает только с верхушки арены, а
    // освободившиеся лежат в её середине — замер на очереди в 40 тыс. строк:
    // rowCount() упал с 40 000 до 1, RSS — на 96 КиБ; с этим вызовом — на 26 МиБ
    // из 27. Отсюда и место вызова: освободить строки обязана сама страница (она
    // знает, какие из них её), а отдать страницы ядру должен кто-то один, сразу
    // после любого onDeactivate и в той же нити, — иначе каждая следующая страница
    // просила бы страницы у ядра поверх чужого мусора. Работает и порядком: trim
    // стоит до onActivate() новой страницы, так что страницы возвращаются до того,
    // как её загрузка начнёт их просить.
    //
    // Под флагом: вне Low Memory Mode страницы сворачиваются не все и освобождать
    // нечего, а `malloc_trim(0)` обходит арены бесплатно только когда в них пусто.
    if (Config::instance().lowMemoryMode())
        releaseFreePages();
}

void BrowserStack::setConnected(bool connected)
{
    if (!connected && active_ && activated_)
        deactivateActive();

    for (BrowserWidget *browser : browsers_)
        browser->onConnectionChanged(connected);

    connected_ = connected;

    if (connected && active_ && !activated_) {
        active_->onActivate();
        activated_ = true;
    }
}
