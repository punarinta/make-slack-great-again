// The sidebar's "Threads" page (like the official client's Threads
// view): every thread the user follows, newest activity first, as
// cards — the channel name (a click opens it) and a smaller "Open thread"
// beside it over the participants and a
// "New" pill, then in a bordered card the root, "Show N more replies", the
// latest replies (a click on one opens the real thread) and an inline reply
// box ("Reply in thread…" turns into a thread composer). Data comes from
// Backend::loadThreadsView, so the page exists only where
// Capabilities::threadsView does. It sits in the content area in the message
// list's place; the feed has no push, so every open() reloads it, and the
// cards follow replies that reach the Store while it is up. A bar over the
// cards filters them ("Unread only") and reads them all ("Mark all as
// read": every followed thread, the loaded cards and the rest).
#pragma once

#include "screens/shell/composer.h"
#include "screens/shell/overview_page.h"

#include "prim/fn.h"
#include <memory>
#include <string>
#include <vector>

namespace shell {

// "axelvonsydow and you" / "Adam, Patryk and 3 others": the root's author,
// then the reply authors; me as "you", last; a bot root without an author
// shows the bot's name.
std::string threadParticipants(const model::Store &store, const model::Message &root);

class ThreadsPage : public OverviewPage {
public:
    class Card;
    // setupComposer readies a card's reply box (avatars, GIF key) like the
    // shell's own composers.
    ThreadsPage(
        screens::Context          &ctx,
        Avatars                   &avatars,
        DraftStash                &drafts,
        prim::Fn<void(Composer &)> setupComposer
    );

    // (Re)loads the first page. Every time the page is brought to front.
    void open() override;
    // Drops the cards and any load in flight (workspace switch).
    void clear() override;

    // Open the thread and reveal the clicked message, if any.
    prim::Fn<void(model::ConvRef, model::Ts root, model::Ts message)> onOpenThread;
    // The channel's name: the channel, scrolled to the thread's root.
    prim::Fn<void(model::ConvRef, model::Ts root)>                    onOpenChannel;

    // Tests: what the page shows.
    size_t      cardCount() const { return _cards.size(); }
    Card       &card(size_t i) const { return *_cards[i]; }
    void        showMore(); // the next page ("Show more threads", or scrolling near the end)
    // The bar: "Unread only" (shown again, the filter keeps; a card read
    // while it is on stays until the next load or toggle) and "Mark all as
    // read" (live while anything is unread: the Threads entry's count or a
    // card's "New").
    void        setUnreadOnly(bool on);
    bool        unreadOnly() const { return _unreadOnly; }
    void        markAllRead();
    ui::Button *markAllButton() const { return _markAll; }
    // Cards the filter lets through (tests).
    size_t      shownCount() const;
    // A press anywhere in the window (the shell's input filter, before any
    // view): one inside an unread card reads that thread, whatever the
    // press then does there (select text, open a preview, react…).
    void        notePress(ui::PointF windowPos);

private:
    void loadPage(std::string cursor);
    // Keeps the cards live: replies arriving while the page is up, our own
    // sends and their confirmations.
    void onChange(const model::Change &ch) override;
    // With nothing unread to show, applyFilter() says when to go on.
    bool canLoadNext() const override {
        return !_loading && !_nextCursor.empty() && (!_unreadOnly || shownCount());
    }
    void loadNext() override { showMore(); }
    // Hides the cards the filter drops, then the status line; with nothing
    // shown and more pages, the next one comes (a few at most).
    void applyFilter();
    void refreshMarkAll();

    DraftStash                &_drafts;
    prim::Fn<void(Composer &)> _setupComposer;
    ui::Button                *_more       = nullptr;
    ui::CheckBox              *_unreadBox  = nullptr;
    ui::Button                *_markAll    = nullptr;
    bool                       _unreadOnly = false;
    int                        _autoPages  = 0; // pages loaded only to fill the filter
    std::vector<Card *>        _cards;
    std::string                _nextCursor;
    bool                       _loading    = false;
    uint32_t                   _generation = 0; // the load an answer belongs to
};

// One followed thread.
class ThreadsPage::Card : public ui::View {
public:
    Card(ThreadsPage &page, model::Backend::FollowedThread item);

    model::ConvRef conv() const { return _item.conv; }
    model::Ts      root() const { return _item.root.ts; }
    // What it shows (tests).
    bool           unread() const;
    std::string    participants() const;
    size_t         replyRows() const { return _item.latestReplies.size(); }
    ui::View      *replyButton() const { return _replyBtn; }
    Composer      *composer() const { return _composer; }
    ui::View      *newPill() const { return _newPill; }
    // The root's and the replies' message lists (screens::MessageList,
    // fixed; tests).
    ui::View      *rootList() const { return _rootList; }
    ui::View      *replyList() const { return _replies; }
    ui::View      *openThreadLink() const { return _openLink; } // beside the channel name
    ui::View      *channelLink() const { return _channelLink; }

    void showComposer();                    // "Reply in thread…"
    void openThread(model::Ts message = 0); // marks it read, then onOpenThread
    void markRead();                        // up to its newest reply; the pill goes
    // Store changes in this thread (a reply arrived, was confirmed, went).
    void onChange(const model::Change &ch);

private:
    void rebuildReplies();

    ThreadsPage                   &_page;
    model::Backend::FollowedThread _item;
    model::Ts                      _latest = 0; // newest reply shown
    ui::View *_body = nullptr, *_replies = nullptr, *_rootList = nullptr, *_openLink = nullptr,
             *_channelLink = nullptr;
    ui::View   *_newPill   = nullptr;
    ui::Button *_replyBtn  = nullptr;
    Composer   *_composer  = nullptr;
};

} // namespace shell
