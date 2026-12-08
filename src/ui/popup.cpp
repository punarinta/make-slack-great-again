#include "gfx/icons_generated.h"
#include "ui/scroll.h"
#include "ui/widgets.h"

#include <algorithm>
#include <cmath>
#include "prim/fn.h"

namespace ui {

namespace {
constexpr float kMargin         = 8;  // popups keep this far from the window edge
constexpr float kGap            = 4;  // between the anchor and the popup
constexpr float kShadow         = 12; // blur, also the paint outset
constexpr float kIcon           = 16;
constexpr int   kSubmenuDelayMs = 220; // hover pause before a submenu opens or closes
} // namespace

// ── Popup ───────────────────────────────────────────────────────────────────

Popup::Popup() {
    setRole(Role::Group);
    setPaintOutset(uint8_t(kShadow + 4));
}

Popup::~Popup() = default;

void Popup::setAnchor(RectF r, Place p) {
    _anchor = r;
    _place  = p;
    invalidateLayout();
}

void Popup::close() {
    if (window())
        window()->closePopup(this);
}

RectF Popup::placeIn(SizeF win) {
    if (_place == Place::Fill)
        return {0, 0, win.w, win.h};
    SizeF s       = measure(win.w - 2 * kMargin, win.h - 2 * kMargin);
    s.w           = std::min(s.w, win.w - 2 * kMargin);
    s.h           = std::min(s.h, win.h - 2 * kMargin);
    const RectF a = _anchor;
    float       x = a.x, y = a.y;
    switch (_place) {
    case Place::Below:
    case Place::Above: {
        const float below = a.y + a.h + kGap, above = a.y - kGap - s.h;
        const bool  fitsBelow = below + s.h <= win.h - kMargin, fitsAbove = above >= kMargin;
        y = (_place == Place::Below ? (fitsBelow || !fitsAbove) : (!fitsAbove && fitsBelow))
                ? below
                : above;
        break;
    }
    case Place::Right: {
        const float right = a.x + a.w + kGap, left = a.x - kGap - s.w;
        const bool  fitsRight = right + s.w <= win.w - kMargin, fitsLeft = left >= kMargin;
        x = fitsRight || !fitsLeft ? right : left;
        break;
    }
    case Place::Cursor:
        // Below-right of the anchor; the other side where that leaves the window.
        x = a.x + a.w;
        y = a.y + a.h;
        if (x + s.w > win.w - kMargin && a.x - s.w >= kMargin)
            x = a.x - s.w;
        if (y + s.h > win.h - kMargin && a.y - s.h >= kMargin)
            y = a.y - s.h;
        break;
    case Place::Tip:
        x = a.x + a.w / 2 - s.w / 2;
        y = a.y - 4 - s.h; // a 4-px gap: arrow tip to target
        if (y < kMargin)
            y = a.y + a.h + 4;
        break;
    case Place::Over:
    case Place::Fill:
        break;
    }
    x = std::clamp(x, kMargin, std::max(kMargin, win.w - kMargin - s.w));
    y = std::clamp(y, kMargin, std::max(kMargin, win.h - kMargin - s.h));
    return {std::round(x), std::round(y), s.w, s.h};
}

void Popup::paint(gfx::Painter &p) {
    if (_card) {
        const float r = metric(M::RadiusL);
        p.dropShadow(bounds(), r, kShadow, color(C::Shadow));
        p.fillRoundRect(bounds(), r, color(C::PopupBg));
        p.strokeRoundRect(bounds(), r, 1, color(C::PopupBorder));
    }
    View::paint(p);
}

bool Popup::onEvent(Event &e) {
    if (e.type == EventType::KeyDown && e.key == plat::Key::Escape) {
        close();
        return true;
    }
    // Presses on the card itself must not fall through to what is below.
    return e.type == EventType::PointerDown;
}

// ── Menu ────────────────────────────────────────────────────────────────────
// Metrics, colours and drawing: 36-px rows, 26-px section
// headers, 9-px separators, 12-px side padding, a 16-px check column when
// any row is checked, an 8-px radius card with a soft halo, a faint full-width
// hover wash, and its own palette in both themes.

namespace {
constexpr float kItemH    = 36;
constexpr float kHeaderH  = 26;
constexpr float kMenuSepH = 9;
constexpr float kPadH     = 12;
constexpr float kPadV     = 6;
constexpr float kIconGap  = 8;
constexpr float kCheckW   = 16;
constexpr float kRadius   = 8;
constexpr float kHalo     = 8; // shadow halo width
constexpr float kSlack    = 4; // so the widest label never elides
constexpr float kGapRight = 24;

// The menu's colours (+ the accent and the strong icon colour).
enum MenuColor : uint8_t { Bg, Text, Dim, Danger, Accent, Icon, Hover, Sep, NColors };
constexpr C kMenuColors[NColors] = {
    C::MenuBg,
    C::MenuText,
    C::FormIcon,
    C::MenuDanger,
    C::Accent,
    C::FormIconStrong,
    C::MenuHover,
    C::MenuSeparator,
};

Color menuColor(MenuColor c) {
    return color(kMenuColors[c]);
}

text::Style menuFont(Font f, MenuColor c) {
    text::Style s = font(f);
    s.color       = menuColor(c);
    return s;
}

float rowH(const MenuItem &it) {
    return it.separator ? kMenuSepH : it.header ? kHeaderH : kItemH;
}

bool selectable(const MenuItem &it) {
    return !it.separator && !it.header && it.enabled;
}

// "E", "Del", "Ctrl+C" → the key (and whether Ctrl/Cmd is part of it).
plat::Key hintKey(std::string_view h, bool *primary) {
    *primary = false;
    if (h.size() > 5 && (h.substr(0, 5) == "Ctrl+" || h.substr(0, 5) == "Cmd+")) {
        *primary = true;
        h        = h.substr(h[0] == 'C' && h[1] == 'm' ? 4 : 5);
    }
    if (h == "Del")
        return plat::Key::Delete;
    if (h.size() == 1 && h[0] >= 'A' && h[0] <= 'Z')
        return plat::Key(int(plat::Key::A) + (h[0] - 'A'));
    return plat::Key::Unknown;
}
} // namespace

// The rows' viewport (the menu between its top and bottom padding): holds
// the scroll offset and brings the shared wheel/touchpad/kinetic handling and
// the scrollbar. Only its scrollbar strip takes the pointer; the menu paints
// the rows and forwards Scroll events here.
class Menu::Scroller final : public ScrollArea {
public:
    explicit Scroller(Menu &m) : _menu(m) {
        setRole(Role::None);
        setFlag(ScrollKeys, false); // the menu keeps the focus and its keys
        setHitTransparent(true);    // off the scrollbar, presses reach the menu's rows
    }

    float extent = 0; // the rows' total height

    float contentExtent() const override { return extent; }
    float maxOffset() const { return std::max(0.f, extent - height()); }
    void  clampOffset() { setOffset(_offset); }

protected:
    float scrollPixels(float dy) override {
        const float old = _offset;
        setOffset(_offset + dy);
        return _offset - old;
    }
    void setOffset(float y) override {
        const float old = _offset;
        _offset         = std::clamp(y, 0.f, maxOffset());
        if (_offset != old) {
            _menu.update();
            moved(old, _offset, false);
        }
    }
    float offset() const override { return _offset; }

private:
    Menu &_menu;
    float _offset = 0;
};

MenuItem MenuItem::separatorItem() {
    MenuItem m;
    m.separator = true;
    return m;
}

MenuItem MenuItem::headerItem(std::string text) {
    MenuItem m;
    m.label  = std::move(text);
    m.header = true;
    return m;
}

Menu::Menu(std::vector<MenuItem> items, prim::Fn<void(int)> onSelect)
    : _items(std::move(items)), _onSelect(std::move(onSelect)) {
    setRole(Role::Menu);
    setFocusable(true);
    setCard(false); // painted here, with its own halo
    setPaintOutset(uint8_t(kHalo + 2));
    style().padding(0, kPadV);
    _scroller           = static_cast<Scroller *>(adopt(std::make_unique<Scroller>(*this)));
    _scroller->onScroll = [this] { hoverAfterScroll(); };
    // Separators collapse: no doubled, leading or trailing dividers.
    std::vector<MenuItem> kept;
    for (MenuItem &it : _items)
        if (!it.separator || (!kept.empty() && !kept.back().separator))
            kept.push_back(std::move(it));
    while (!kept.empty() && kept.back().separator)
        kept.pop_back();
    _items = std::move(kept);
}

Menu::~Menu() {
    if (_hoverTimer)
        app()->cancelTimer(_hoverTimer);
}

Menu *Menu::show(
    Window &w, RectF anchor, std::vector<MenuItem> items, prim::Fn<void(int)> onSelect, Place p
) {
    auto m = std::make_unique<Menu>(std::move(items), std::move(onSelect));
    m->setAnchor(anchor, p);
    return static_cast<Menu *>(w.showPopup(std::move(m)));
}

Menu *
Menu::popupAt(Window &w, PointF at, std::vector<MenuItem> items, prim::Fn<void(int)> onSelect) {
    // The menu carries its halo as a transparent margin, so the card
    // sits that far from the click; flipped, it ends that far before it.
    return show(
        w,
        {at.x - kHalo, at.y - kHalo, 2 * kHalo, 2 * kHalo},
        std::move(items),
        std::move(onSelect),
        Place::Cursor
    );
}

void Menu::setMinWidth(float w) {
    _minW = w;
    invalidateLayout();
}

void Menu::willClose() {
    if (_hoverTimer) {
        app()->cancelTimer(_hoverTimer);
        _hoverTimer = 0;
    }
    if (Menu *c = _child) // the submenu first: focus unwinds child → parent → origin
        c->close();
    if (_parent) {
        _parent->_child    = nullptr;
        _parent->_childFor = -1;
        _parent            = nullptr;
    }
}

void Menu::styleChanged() {
    _labels.clear();
    _hints.clear();
    update();
}

bool Menu::anyChecked() const {
    for (const MenuItem &it : _items)
        if (it.checked)
            return true;
    return false;
}

SizeF Menu::measureContent(float, float) {
    const float scale = windowScale();
    if (_labels.size() != _items.size()) {
        _labels.clear();
        _hints.clear();
        for (const MenuItem &it : _items) {
            text::AttributedText t, h;
            if (it.header) {
                t.append(it.label, menuFont(Font::Small, Dim));
            } else if (!it.separator) {
                const MenuColor c  = !it.enabled  ? Dim
                                     : it.danger  ? Danger
                                     : it.checked ? Accent
                                                  : Text;
                text::Style     st = menuFont(Font::Body, c);
                if (it.bold)
                    st.weight = text::Weight::Bold;
                t.append(it.label, st);
                const std::string_view right = !it.hint.empty()  ? std::string_view(it.hint)
                                               : !it.sub.empty() ? std::string_view("\xE2\x80\xBA")
                                                                 : std::string_view();
                h.append(right, menuFont(Font::Small, Dim));
            }
            _labels.push_back(text::Layout::build(std::move(t), {}, scale));
            _hints.push_back(
                h.text.empty() ? nullptr : text::Layout::build(std::move(h), {}, scale)
            );
        }
    }
    const float check = anyChecked() ? kCheckW : 0;
    float       w = _minW, h = 0;
    for (size_t i = 0; i < _items.size(); ++i) {
        const MenuItem &it = _items[i];
        h += rowH(it);
        if (it.separator || it.header)
            continue;
        float rw = kPadH + check + (it.icon != Button::kNoIcon ? kIcon + kIconGap : 0) +
                   std::ceil(_labels[i]->width()) + kSlack + kPadH;
        if (_hints[i])
            rw += kGapRight + std::ceil(_hints[i]->width()) + kPadH;
        w = std::max(w, rw);
    }
    return {std::ceil(w), h};
}

float Menu::rowsHeight() const {
    float h = 0;
    for (const MenuItem &it : _items)
        h += rowH(it);
    return h;
}

float Menu::scrollOffset() const {
    return _scroller->scrollOffset();
}

void Menu::layout() {
    const Style &s    = currentStyle();
    _scroller->extent = rowsHeight();
    _scroller->setFrame({0, s.pad.t, width(), std::max(0.f, height() - s.pad.t - s.pad.b)});
    _scroller->clampOffset(); // the window shrank
    if (_revealPending) {
        _revealPending = false;
        reveal(_current, true);
    }
}

float Menu::itemTop(int index) const {
    float y = currentStyle().pad.t - _scroller->scrollOffset();
    for (int i = 0; i < index && i < int(_items.size()); ++i)
        y += rowH(_items[size_t(i)]);
    return y;
}

RectF Menu::itemRect(std::string_view label) const {
    for (size_t i = 0; i < _items.size(); ++i)
        if (!_items[i].separator && _items[i].label.rfind(label, 0) == 0)
            return {0, itemTop(int(i)), width(), rowH(_items[i])};
    return {};
}

int Menu::itemAt(float y) const {
    const Style &s = currentStyle();
    if (y < s.pad.t || y >= height() - s.pad.b) // rows scrolled under the padding
        return -1;
    float top = s.pad.t - _scroller->scrollOffset();
    for (size_t i = 0; i < _items.size(); ++i) {
        const float h = rowH(_items[i]);
        if (y >= top && y < top + h)
            return _items[i].separator || _items[i].header ? -1 : int(i);
        top += h;
    }
    return -1;
}

void Menu::setCurrent(int index) {
    select(index, true);
}

void Menu::select(int index, bool show) {
    if (index != _current) {
        if (_current >= 0)
            update({0, itemTop(_current), width(), kItemH});
        _current = index;
        if (_current >= 0)
            update({0, itemTop(_current), width(), kItemH});
    }
    if (show)
        reveal(_current, false);
}

// Scrolls the least that shows row `index` (centre: puts it in the middle).
// Before the first layout the viewport has no height yet: done then.
void Menu::reveal(int index, bool center) {
    if (index < 0 || index >= int(_items.size()))
        return;
    if (_scroller->height() <= 0) {
        _revealPending = true;
        return;
    }
    if (_scroller->maxOffset() <= 0)
        return;
    const float top = itemTop(index) - currentStyle().pad.t + _scroller->scrollOffset();
    const float h = rowH(_items[size_t(index)]), view = _scroller->height();
    const float off = _scroller->scrollOffset();
    float       to  = off;
    if (center)
        to = top + h / 2 - view / 2;
    else if (top < off)
        to = top;
    else if (top + h > off + view)
        to = top + h - view;
    _revealing = true;
    _scroller->scrollTo(to);
    _revealing = false;
}

// The rows moved under a still pointer (wheel, touchpad, scrollbar): the
// highlight follows to the row now under it. Not for keyboard reveals.
void Menu::hoverAfterScroll() {
    Window *w = window();
    if (_revealing || !w || !hovered())
        return;
    const PointF p = mapFromWindow(w->pointerPos());
    const RectF  v = _scroller->frame();
    if (v.contains(p) && _scroller->hitTest({p.x - v.x, p.y - v.y})) // on the scrollbar
        return;
    const int i = bounds().contains(p) ? itemAt(p.y) : -1;
    select(i >= 0 && _items[size_t(i)].enabled ? i : -1, false);
}

void Menu::step(int dir) {
    const int n = int(_items.size());
    int       i = _current;
    for (int k = 0; k < n; ++k) {
        i = i < 0 ? (dir > 0 ? 0 : n - 1) : ((i + dir) % n + n) % n;
        if (selectable(_items[size_t(i)])) {
            setCurrent(i);
            return;
        }
    }
}

void Menu::openSubmenu(int index, bool selectFirst) {
    if (index < 0 || index >= int(_items.size()) || !window())
        return;
    const MenuItem &it = _items[size_t(index)];
    if (it.sub.empty() || !it.enabled)
        return;
    if (_child && _childFor == index) {
        if (selectFirst) {
            window()->setFocus(_child);
            if (_child->_current < 0)
                _child->step(1);
        }
        return;
    }
    if (_child)
        _child->close();
    setCurrent(index);
    // Beside the row, with its first item level with the row.
    const RectF r = windowRect();
    const float y = r.y + itemTop(index) - currentStyle().pad.t;
    auto        m = std::make_unique<Menu>(it.sub, nullptr);
    m->setAnchor({r.x + 2, y, r.w - 4, kItemH}, Place::Right);
    m->_parent = this;
    Menu *raw  = m.get();
    _child     = raw;
    _childFor  = index;
    window()->showPopup(std::move(m));
    if (selectFirst)
        raw->step(1);
    else
        window()->setFocus(this); // opened by hovering: the keys stay here
}

void Menu::syncSubmenuLater() {
    if (_hoverTimer)
        app()->cancelTimer(_hoverTimer);
    _hoverTimerFor = _current;
    _hoverTimer    = app()->addTimer(kSubmenuDelayMs, false, [this] {
        _hoverTimer = 0;
        if (_current == _childFor)
            return;
        if (_current >= 0 && !_items[size_t(_current)].sub.empty())
            openSubmenu(_current, false);
        else if (_child && !_child->hovered())
            _child->close();
        if (window())
            window()->requestFrame();
    });
}

void Menu::choose(int index) {
    if (index < 0 || index >= int(_items.size()))
        return;
    const MenuItem &it = _items[size_t(index)];
    if (!selectable(it))
        return;
    if (!it.sub.empty()) {
        openSubmenu(index, true);
        return;
    }
    const int id   = it.id;
    Menu     *root = this;
    while (root->_parent)
        root = root->_parent;
    auto cb = std::move(root->_onSelect);
    root->close(); // closes the submenus too; destruction is deferred, so this is safe
    if (cb)
        cb(id);
}

void Menu::paint(gfx::Painter &p) {
    if (_labels.size() != _items.size())
        measureContent(0, 0);
    const RectF b = bounds();
    p.dropShadow(b, kRadius, kHalo, color(C::Shadow));
    p.fillRoundRect(b, kRadius, menuColor(Bg));
    const float check    = anyChecked() ? kCheckW : 0;
    // Scrolled rows clip at the padding; only those in view are painted.
    const RectF view     = _scroller->frame();
    const bool  scrolled = _scroller->maxOffset() > 0;
    if (scrolled) {
        p.save();
        p.clipRect(view);
    }
    float y = itemTop(0);
    for (size_t i = 0; i < _items.size(); ++i) {
        const MenuItem &it = _items[i];
        const float     h  = rowH(it);
        if (scrolled && (y + h <= view.y || y >= view.y + view.h)) {
            y += h;
            continue;
        }
        if (it.separator) {
            p.fillRect({kPadH / 2, y + std::floor(h / 2), width() - kPadH, 1}, menuColor(Sep));
            y += h;
            continue;
        }
        const text::Layout *l = _labels[i].get();
        if (it.header) { // bottom-aligned, 2 px up
            l->paint(p, snapPx({kPadH + check, y + h - 2 - l->height()}));
            y += h;
            continue;
        }
        if (int(i) == _current && it.enabled)
            p.fillRect({0, y, width(), h}, menuColor(Hover));
        if (it.checked) {
            const float cx = kPadH / 2 + check / 2 - 1, cy = y + std::floor(h / 2);
            const Color a = menuColor(Accent);
            p.drawLine({cx - 4, cy + 1}, {cx - 1, cy + 4}, 1.6f, a);
            p.drawLine({cx - 1, cy + 4}, {cx + 5, cy - 3}, 1.6f, a);
        }
        float x = kPadH + check;
        if (it.icon != Button::kNoIcon) {
            const RectF ir{x, y + std::floor((h - kIcon) / 2), kIcon, kIcon};
            gfx::drawIcon(p, gfx::Icon(it.icon), ir, menuColor(it.checked ? Accent : Icon));
            x += kIcon + kIconGap;
        }
        l->paint(p, snapPx({x, y + std::floor((h - l->height()) / 2)}));
        if (const text::Layout *r = _hints[i].get())
            r->paint(
                p, snapPx({width() - kPadH - r->width(), y + std::floor((h - r->height()) / 2)})
            );
        y += h;
    }
    if (scrolled)
        p.restore();
}

bool Menu::onEvent(Event &e) {
    switch (e.type) {
    case EventType::Scroll:
        _scroller->onEvent(e);
        return true; // nothing under the menu scrolls either
    case EventType::PointerMove: {
        const int i = bounds().contains(e.pos) ? itemAt(e.pos.y) : -1;
        if (i < 0 || !_items[size_t(i)].enabled) {
            select(-1, false); // nothing hovered off the rows
            _hoverTimerFor = -1;
            return true;
        }
        const bool moved = i != _current;
        if (moved)
            setFlag(UserFlag0, true); // armed: a release now chooses
        select(i, false);             // a row half under the edge stays where it is
        if (i != _childFor) {
            if (moved || i != _hoverTimerFor) // once per row, not on every move
                syncSubmenuLater();
        } else if (_hoverTimer) { // back on the open submenu's row: keep it
            app()->cancelTimer(_hoverTimer);
            _hoverTimer    = 0;
            _hoverTimerFor = -1;
        }
        return true;
    }
    case EventType::PointerLeave:
        if (!_child)
            select(-1, false);
        return false;
    case EventType::PointerDown:
        setFlag(UserFlag0, true);
        return true; // choose on release (press-drag-release works)
    case EventType::PointerUp:
        // Not armed = the release of the click that opened the menu (a
        // context menu opens under the pointer): ignore it.
        if (flag(UserFlag0) && bounds().contains(e.pos))
            choose(itemAt(e.pos.y));
        return true;
    case EventType::KeyDown: {
        // An item's shortcut hint ("E", "Del", "Ctrl+C") chooses it.
        const bool primary = (e.mods & (plat::ModCtrl | plat::ModSuper)) != 0;
        for (size_t i = 0; i < _items.size(); ++i) {
            bool            needPrimary = false;
            const MenuItem &it          = _items[i];
            if (!selectable(it) || it.hint.empty())
                continue;
            if (hintKey(it.hint, &needPrimary) == e.key && needPrimary == primary) {
                choose(int(i));
                return true;
            }
        }
        switch (e.key) {
        case plat::Key::Up:
            step(-1);
            return true;
        case plat::Key::Down:
            step(1);
            return true;
        case plat::Key::PageUp:
        case plat::Key::PageDown: {
            const int dir = e.key == plat::Key::PageDown ? 1 : -1;
            if (_current < 0)
                step(1);
            if (_current < 0)
                return true;
            const float target = itemTop(_current) + float(dir) * _scroller->height();
            int         next   = _current;
            for (int i = _current + dir; i >= 0 && i < int(_items.size()); i += dir) {
                if (selectable(_items[size_t(i)])) {
                    next = i;
                    if (float(dir) * (itemTop(i) - target) >= 0)
                        break;
                }
            }
            setCurrent(next);
            return true;
        }
        case plat::Key::Home:
            select(-1, false);
            step(1);
            return true;
        case plat::Key::End:
            select(-1, false);
            step(-1);
            return true;
        case plat::Key::Right:
            openSubmenu(_current, true);
            return true;
        case plat::Key::Left:
            if (_parent)
                close(); // back to the parent menu
            return true;
        case plat::Key::Enter:
        case plat::Key::KpEnter:
        case plat::Key::Space:
            choose(_current);
            return true;
        default:
            break;
        }
        // A letter jumps to the next enabled item starting with it.
        if (const char c = typeAheadChar(e.key, false);
            c && !(e.mods & kModMask & ~plat::ModShift)) {
            const int i = typeAheadMatch(
                _current, int(_items.size()), c, &_items, [](const void *items, int k) {
                    const MenuItem &it =
                        (*static_cast<const std::vector<MenuItem> *>(items))[size_t(k)];
                    return selectable(it) ? std::string_view(it.label) : std::string_view();
                }
            );
            if (i >= 0)
                setCurrent(i);
            return true;
        }
        return Popup::onEvent(e);
    }
    default:
        return Popup::onEvent(e);
    }
}

} // namespace ui
