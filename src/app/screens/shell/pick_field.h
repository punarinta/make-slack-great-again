// The drop-down list under a picker's search field (the forward dialog's
// target, a workflow form's people and channels): rows painted by hand, each
// row's text shaped once, Up/Down move the current row (kept in sight), a
// click or Enter picks.
#pragma once

#include "screens/shell/avatars.h"
#include "ui/ui.h"

#include "prim/fn.h"
#include <memory>
#include <string>
#include <vector>

namespace text {
class Layout;
}

namespace shell {

// The field's form colours (the theme's, as the field), a divider.strong
// border, radius 4; rows padded 6/12, hover surface.highlight, the current
// row accent.subtleBg with replyLink text; at most 6 rows (200 px) tall.
class PickerList final : public ui::Popup {
public:
    // `avatars`/`presence`: empty, or one per `label` (channels pass empty —
    // no leading picture).
    PickerList(
        std::vector<std::string>      labels,
        std::vector<Avatars::Picture> avatars,
        std::vector<Avatar::Presence> presence,
        prim::Fn<void(size_t)>        onPick
    );
    ~PickerList() override;

    ui::SizeF measureContent(float, float) override;
    void      setWidth(float w) { _w = w; }
    void      paint(gfx::Painter &p) override;
    bool      onEvent(ui::Event &e) override;
    uint8_t   cursorAt(ui::PointF p) const override;

    size_t             count() const { return _labels.size(); }
    const std::string &label(size_t i) const { return _labels[i]; }
    // The highlighted row (the first one at the start): what Enter takes.
    size_t             current() const { return size_t(_current); }
    void               step(int d); // Up (-1) / Down (+1)

    // The owner's search field keys: Up/Down step; Escape asks `close`
    // when there is one (none: Escape goes on, the forward dialog closes
    // with its list). True when the key was the list's.
    bool handleKey(const ui::Event &e, const prim::Fn<void()> &close);

private:
    float rowH() const;
    int   rowAt(float y) const;

    std::vector<std::string>                   _labels;
    std::vector<Avatars::Picture>              _avatars;  // empty, or one per label
    std::vector<Avatar::Presence>              _presence; // empty, or one per label
    prim::Fn<void(size_t)>                     _onPick;
    std::vector<std::unique_ptr<text::Layout>> _lines; // by row, shaped as last painted
    std::vector<gfx::Color>                    _lineFg;
    float                                      _w = 300, _scroll = 0;
    float                                      _linesW = -1, _linesScale = 0;
    int                                        _hover = -1, _current = 0;
};

} // namespace shell
