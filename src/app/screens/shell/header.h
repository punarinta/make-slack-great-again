// The conversation header and its tab strip, with the header avatar and the
// members popup:
//
//   [avatar] #name ······ [jobs] [people 9] [headphones] [star] [search]
//   Messages | Design crit — week 38                    (or "Add canvas")
//
// 48 px tall, 16 px in on the left, 8 on the right. A DM shows the peer's
// avatar with its presence dot, a group DM its stacked member avatars and
// count (a click lists them); a channel shows the members button (a click
// opens the searchable member list). The huddle button shows only where the
// service has huddles. On macOS the header is the unified title bar's
// content instead: the name centred, the
// actions on the right, as tall as the title bar.
// [jobs]: an agent session's background jobs (header_jobs.h). The name gives
// way first, down to 120 px; then the jobs fold into rings, then a count.
#pragma once

#include "screens/common/context.h"
#include "screens/shell/avatars.h"
#include "ui/ui.h"

#include "prim/fn.h"
#include <string>
#include <unordered_set>
#include <vector>

namespace shell {

class HeaderAvatar;
class JobsButton;
class StarButton;

class ConvHeader : public ui::View {
public:
    ConvHeader(screens::Context &ctx, Avatars &avatars);

    void           show(model::ConvRef conv); // kNoConv: nothing
    void           refresh();                 // re-read the Store
    model::ConvRef conv() const { return _conv; }

    ui::Label     *title() const { return _title; }
    ui::Clickable *avatar() const;
    ui::Clickable *members() const { return _members; }
    ui::Label     *memberCount() const { return _count; }
    ui::Clickable *huddle() const { return _huddle; }
    ui::Clickable *star() const;
    ui::Clickable *search() const { return _search; }
    JobsButton    *jobs() const { return _jobs; }
    bool           starred() const;
    int            avatarPresence() const; // tests: a DM's Avatar::Presence, else -1

    // SEARCH HOOK: the search button (toggling the message search). Shell
    // routes it to Shell::openSearch, where the message
    // search lands; the header itself does nothing more.
    prim::Fn<void()>               onSearch;
    // "Add people" in the member list (a channel's, where people can be added).
    prim::Fn<void(model::ConvRef)> onAddPeople;
    // The member list: shown under `anchor` (window rect).
    void                           openMembers(ui::RectF anchor);

    void layout() override;

private:
    screens::Context &_ctx;
    Avatars          &_avatars;
    HeaderAvatar     *_avatar = nullptr;
    ui::Label        *_title = nullptr, *_count = nullptr;
    ui::Clickable    *_members = nullptr, *_huddle = nullptr, *_search = nullptr;
    StarButton       *_star = nullptr;
    JobsButton       *_jobs = nullptr;
#ifdef __APPLE__
    ui::View *_blank = nullptr, *_actions = nullptr; // the unified header's side columns
#endif
    model::ConvRef                  _conv = model::kNoConv;
    std::unordered_set<std::string> _membersAsked; // group DMs whose members were asked for
};

// Where the huddle button sends a conversation.
std::string huddleJoinUrl(const model::Store &st, model::ConvRef conv);

// A row of tabs: 38 px (the bottom divider included), tabs 16 px in, each
// an icon (or none) and its text, the active one bold with a 2 px underline
// over the divider. A click on another tab activates it and calls onSelect.
class TabStrip : public ui::View {
public:
    TabStrip();
    // Appends a tab (an icon and its text, or the text alone); returns its
    // index.
    int            addTab(gfx::Icon icon, std::string text);
    int            addTab(std::string text);
    void           setActive(int tab);
    int            active() const { return _active; }
    size_t         tabCount() const { return _tabs.size(); }
    ui::Clickable *tab(int i) const { return _tabs[size_t(i)]; }
    std::string    tabText(int i) const;
    // The Activity look: the underline in the accent color, and each tab's
    // hover box as far from the strip's top as from the underline.
    void           setAccentLook();

    prim::Fn<void(int tab)> onSelect;

    void paint(gfx::Painter &p) override;
    void paintOver(gfx::Painter &p) override;

protected:
    int                          addTab(gfx::Icon icon, bool hasIcon, std::string text);
    void                         setTab(int i, gfx::Icon icon, std::string text);
    std::vector<ui::Clickable *> _tabs;
    int                          _active = 0;
    bool                         _accent = false;
};

// The conversation tabs: Messages, the canvas, Files, Bookmarks, then
// Workflows.
class ConvTabs : public TabStrip {
public:
    enum : int { kMessages = 0, kCanvas = 1, kFiles = 2, kBookmarks = 3, kWorkflows = 4 };
    ConvTabs();
    // hasCanvas: the second tab names the canvas (title, "Untitled"), else
    // offers "Add canvas"; visible = false hides it.
    void             setCanvas(bool visible, bool hasCanvas, std::string title);
    // The files shared in the conversation (where the service lists them).
    void             setFiles(bool visible);
    // Shown while the conversation has bookmarks. A click doesn't switch
    // tabs: it calls onBookmarks (the shell's menu of them under the tab).
    void             setBookmarks(bool visible);
    prim::Fn<void()> onBookmarks;
    // Shown while the conversation offers workflows (featured or
    // bookmarked). A click calls onWorkflows (the shell's menu of them).
    void             setWorkflows(bool visible);
    prim::Fn<void()> onWorkflows;
    // Files, Bookmarks and Workflows as icons alone (the strip is too
    // narrow for all).
    bool             compact() const;

    void layout() override;
};

} // namespace shell
