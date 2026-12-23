// The agent-workspace dialogs (Claude Code):
//
//   Session finder "Find a session": every
//                  session the agent has, from every folder, like Claude
//                  Code's /resume — a search field ("Search for sessions"),
//                  "Create a session", the close button; rows with the
//                  agent's picture, the title, "folder · when · last
//                  prompt", "In the list" for those listed already.
//   Session picker "Ask agent…" (agent thread links): the finder over the
//                  Claude Code workspace, most recent first, no "Create".
//   Teammate       "Add a teammate" / "Edit teammate": Name, Description, Picture (a glyph on a
//                  colour), Instructions, the hint; [Restore default] Cancel /
//                  Add teammate | Save.
//   Remove teammate "Remove the %1 from the team? …", Cancel / Remove.
//
// BrowseList is the list the finder, the teammate
// page, "Find a channel" and the members popup share: 60-px rows (36-px
// avatar or a channel's hash / lock, bold title, a muted subtitle, a badge on
// the right), hover and keyboard selection, a substring filter.
#pragma once

#include "screens/common/context.h"
#include "screens/shell/avatars.h"
#include "ui/ui.h"

#include "prim/fn.h"
#include <string>
#include <string_view>
#include <vector>

namespace shell {

class BrowseList;

// The list's rows, in a base so they exist before the VirtualList asks the
// adapter for its count. Only the rows on screen are views: a workspace's
// thousands of people cost a screenful of avatars, not all of them.
struct BrowseListData {
    struct Item {
        std::string id, title, subtitle, avatar, badge;
        std::string searchKey;                              // lower-case, what the filter matches
        bool        badgeStrong                    = false; // bold, primary text ("2 new")
        bool        badgeCheck                     = true; // a check mark before it ("In the list")
        // A channel's row: no picture, this icon (Hash / Lock) before the title.
        uint16_t    titleIcon                      = 0xffff;
        bool        operator==(const Item &) const = default;
    };
    struct Rows final : ui::VirtualList::Adapter {
        BrowseListData           *data = nullptr;
        int                       count() const override { return int(data->shown.size()); }
        std::unique_ptr<ui::View> create(int kind) override;
        void                      bind(ui::View &row, int index) override;
        float                     estimateHeight(int index) const override;
    };
    BrowseListData() { rows.data = this; }
    Rows                rows;
    std::vector<Item>   items;
    std::vector<size_t> shown; // indices into items passing the filter
};

class BrowseList : private BrowseListData, public ui::VirtualList {
public:
    using Item                   = BrowseListData::Item;
    static constexpr float kRowH = 60; // every row's height
    // What the members popup does differently from the dialogs.
    struct Options {
        float rowInset = 24;   // the rows' side padding
        bool  wrap     = true; // Up / Down wrap around the ends (else stop there)
        // A row activates on press; else on click, its press washed as
        // strongly as the selection.
        bool  onPress  = true;
        bool  fill     = true; // paints its own background (else its parent's shows)
        bool  initials = true; // the first letter on a picture still missing
        // Multi-select: a check box at the row's end, and a click toggles the
        // row (picked()) instead of activating it.
        bool  multi    = false;
    };
    explicit BrowseList(Avatars &avatars);
    ~BrowseList() override;

    void setItems(std::vector<Item> items);
    // The same list with what changed since (an unfiltered one, as the
    // teammate page's): nothing happens when nothing did, and the list stays
    // scrolled where it was.
    void refreshItems(std::vector<Item> items);
    // Rows whose searchKey contains the (trimmed, lower-cased) query.
    void applyFilter(std::string_view query);
    // On the content surface (the teammate page) instead of a dialog's card.
    void setOnContentSurface(bool on) { _onContent = on; }
    void setAvatarRadius(float r) { _radius = r; } // < 0: round (the default)
    void setOptions(const Options &o) { _opt = o; }

    size_t      count() const { return items.size(); }
    size_t      visibleCount() const { return shown.size(); }
    const Item &visibleItem(size_t row) const { return items[shown[row]]; }
    int         selectedRow() const { return _selected; }
    void        setSelectedRow(int row); // -1: none
    void        moveSelection(int delta);
    void        activateSelected();
    // A search field's keys for the list: Down / Up move the selection,
    // Enter opens it (true); any other key is the field's (false).
    bool        navKey(const ui::Event &e);
    prim::Fn<void(const std::string &id)> onActivated;

    // Multi-select (Options::multi): the ids picked so far, in the order they
    // were picked; onPickedChanged runs after a click toggled one, for the
    // button a dialog labels with the count.
    const std::vector<std::string> &picked() const { return _picked; }
    void                            clearPicked();
    prim::Fn<void()>                onPickedChanged;

    void paint(gfx::Painter &p) override;

private:
    friend struct BrowseListData;
    void bindRow(ui::View &row, int index);
    void togglePicked(int index);

    Avatars                 &_avatars;
    Options                  _opt;
    int                      _selected  = -1;
    float                    _radius    = -1;
    bool                     _onContent = false;
    std::vector<std::string> _picked;
};

// The finders' close button (32 px, a 14 px cross).
ui::Clickable *addDialogCloseButton(ui::View *parent);
// A finder's top bar: a row with the search field (`search`) first, `bottom`
// px of padding under it. The caller adds its buttons, then the close button.
ui::View *
addFinderBar(ui::View *content, float bottom, const char *placeholder, ui::TextField *&search);
// The bar's primary button (it takes no focus from the search field): closes
// `dialog`, then calls `then`.
ui::Button *
addFinderButton(ui::Dialog &dialog, ui::View *bar, const char *label, prim::Fn<void()> then);

// "Find a session". pick(id) after a row was chosen (the dialog is closed),
// create() after "Create a session".
ui::Popup *showSessionFinder(
    screens::Context                   &ctx,
    ui::Window                         &w,
    Avatars                            &avatars,
    prim::Fn<void(const std::string &)> pick,
    prim::Fn<void()>                    create
);

// An external agent (Settings → AI assistance): a Bash command that reads
// what it is asked on its standard input.
struct ExternalAgent {
    std::string name, command;
};
// The setting's text, one agent to a line: "Name: command". Lines without
// both are skipped.
std::vector<ExternalAgent>        parseExternalAgents(std::string_view text);
// The picker's id of external[i]: this prefix, then i.
inline constexpr std::string_view kExternalAgentId = "external:";

// "Ask agent…": `external` first, then the finder over `agents` (the
// Claude Code workspace's backend, which needn't be the open one; none: the
// external agents alone), the most recently active sessions first, without
// "Create a session". pick(id) as the finder's.
ui::Popup *showSessionPicker(
    screens::Context                   &ctx,
    ui::Window                         &w,
    Avatars                            &avatars,
    model::Backend                     *agents,
    const std::vector<ExternalAgent>   &external,
    prim::Fn<void(const std::string &)> pick
);

// `prompt` to edit, with question presets. Send runs the agent's command with
// the text on its standard input (up to 30 s); exit 0 closes the dialog.
ui::Popup *showExternalAgentDialog(ui::Window &w, const ExternalAgent &agent, std::string prompt);

// "Add a teammate" (role.id empty) / "Edit teammate". done(role, false) after
// Save, done({}, true) after "Restore default".
ui::Popup *showTeammateDialog(
    ui::Window                                                     &w,
    const model::Backend::AgentRole                                &role,
    prim::Fn<void(const model::Backend::AgentRole &, bool restore)> done
);

// "Remove teammate": remove() after Remove.
ui::Popup *
showRemoveTeammateDialog(ui::Window &w, const std::string &name, prim::Fn<void()> remove);

// A person's row: `name` over "@handle" (when that differs), their picture.
BrowseList::Item userItem(const model::User &u, const std::string &name);

// The finder's row for a session;
// `home` is replaced by "~".
BrowseList::Item
foundSessionItem(const model::Backend::FoundSession &s, const std::string &home, int64_t nowSecs);

} // namespace shell
