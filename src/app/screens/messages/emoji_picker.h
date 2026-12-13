// The emoji picker (reactions and the composer):
// a 354×460 card with the category bar (Frequently used, Smileys & people …
// Flags, Custom), "Search all emoji", a sectioned 9-column grid painted
// virtually (only the rows on screen), and the "Skin tone" selector.
// Typing filters into one "Search results" section with the top hit
// selected; the arrows move a selection (Up/Down by rows, Left/Right at the
// ends of the text) and Enter picks it. A pick is the shortcode, with
// "::skin-tone-N" when a tone is set and the emoji has variants.
#pragma once

#include "app/screens/messages/context_fwd.h"

#include <functional>
#include <map>
#include <string>
#include <vector>
#include "prim/fn.h"

namespace screens {

class EmojiGrid;

class EmojiPicker : public ui::Popup {
public:
    using Pick = prim::Fn<void(const std::string &shortcode)>;
    EmojiPicker(Context &ctx, Pick onPick);
    ~EmojiPicker() override;
    // Shows it above `anchor` (window coordinates), focused on the search.
    static EmojiPicker *show(ui::Window &w, ui::RectF anchor, Context &ctx, Pick onPick);

    void                     filter(std::string_view query);
    // `query` typed into the search: its results shown, the top hit selected
    // (a pick away: Enter or a click).
    void                     search(std::string_view query);
    void                     pick(const std::string &name);
    int                      selected() const; // index into the shown cells, -1 = none
    size_t                   cellCount() const;
    const std::string       &cellName(size_t i) const;
    // Section headers top to bottom ("Frequently used", "Smileys & people" …).
    std::vector<std::string> sections() const;
    // The category tabs (one per section with an icon; hidden while searching).
    size_t                   tabCount() const { return _tabs.size(); }
    gfx::Icon                tabIcon(size_t i) const;
    int                      activeTab() const;
    void                     setSkinTone(int tone); // 0 default, 2-6
    int                      skinTone() const;
    // The recent emoji, search usage and skin tone: the shell hands back what it
    // saved, and is told whenever a pick or a tone changes either.
    using Usage = std::map<std::string, int, std::less<>>;
    using StateObserver =
        prim::Fn<void(const std::vector<std::string> &recent, int tone, const Usage &usage)>;
    static void      restoreState(std::vector<std::string> recent, int tone, Usage usage = {});
    static void      setStateObserver(StateObserver fn);
    // An emoji by shortcode in `parent`, `size` px: a workspace emoji's
    // picture, else its character (":name:" cut to `size` when unknown).
    static ui::View *addGlyph(ui::View *parent, Context &ctx, const std::string &name, float size);
    // `name` in the chosen skin tone, as a pick would send it ("+1" →
    // "+1::skin-tone-3"); a name with a tone already, or one without
    // variants, comes back as it is.
    static std::string withSkinTone(const std::string &name);
    // Off: a pick is not added to "Frequently used" (a setting's choice
    // rather than a use).
    void               setRemembersPicks(bool on) { _remember = on; }
    // "Add emoji" (null where the workspace can't take custom emoji; tests).
    ui::Clickable     *addEmojiButton() const { return _addEmoji; }
    bool               onEvent(ui::Event &e) override;

private:
    bool searchKey(const ui::Event &e);
    void syncTabs();

    Context                     &_ctx;
    Pick                         _onPick;
    ui::View                    *_catBar = nullptr, *_toneRow = nullptr, *_skinBtn = nullptr;
    ui::TextEdit                *_search = nullptr;
    ui::ScrollView              *_scroll = nullptr;
    EmojiGrid                   *_grid   = nullptr;
    std::vector<ui::Clickable *> _tabs;
    std::vector<int>             _tabSection;
    ui::Clickable               *_addEmoji = nullptr; // "Add emoji" (see addEmojiButton)
    // The workspace's custom emoji as last shown: a change while open (one
    // just added) shows the search again.
    uint64_t                     _shownRev = 0;
    uint32_t                     _observer = 0;
    // The workspace emoji names folded, by Store::customEmojiImages index,
    // for the search (rebuilt only when the workspace's set changes).
    std::vector<std::string>     _customFolded;
    uint64_t                     _customRev = ~uint64_t(0);
    bool                         _searching = false;
    bool                         _remember  = true;
};

} // namespace screens
