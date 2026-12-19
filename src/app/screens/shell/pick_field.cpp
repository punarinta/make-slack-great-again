#include "screens/shell/pick_field.h"

#include "screens/shell/shell_text.h"
#include "text/text.h"

#include <algorithm>
#include <cmath>
#include "prim/fn.h"

using namespace ui;

namespace shell {

namespace {
constexpr float kAvatarPx = 20, kAvatarGap = 8;
}

PickerList::PickerList(
    std::vector<std::string>      labels,
    std::vector<Avatars::Picture> avatars,
    std::vector<Avatar::Presence> presence,
    prim::Fn<void(size_t)>        onPick
)
    : _labels(std::move(labels)), _avatars(std::move(avatars)), _presence(std::move(presence)),
      _onPick(std::move(onPick)) {
    setModal(false);
    setCard(false);
    setPaintOutset(0);
}

PickerList::~PickerList() = default;

SizeF PickerList::measureContent(float, float) {
    const float n = float(std::min<size_t>(_labels.size(), 6));
    return {_w, std::min(200.f, rowH() * n + 4)};
}

float PickerList::rowH() const {
    return std::ceil(ui::pxFont(15, text::Weight::Regular, 0).size * 1.4f) + 12;
}

int PickerList::rowAt(float y) const {
    const int i = int((y - 2 + _scroll) / rowH());
    return i >= 0 && i < int(_labels.size()) ? i : -1;
}

void PickerList::paint(gfx::Painter &p) {
    const RectF b = bounds();
    p.fillRoundRect(b, 4, ui::color(C::FormBg));
    p.save();
    p.clipRoundRect(b, 4);
    const float k = windowScale();
    if (_lines.size() != _labels.size() || _linesW != b.w || _linesScale != k) {
        _lines.clear();
        _lines.resize(_labels.size());
        _lineFg.assign(_labels.size(), 0);
        _linesW     = b.w;
        _linesScale = k;
    }
    const bool  hasAvatars = _avatars.size() == _labels.size();
    const float textX      = hasAvatars ? 12 + kAvatarPx + kAvatarGap : 12;
    for (size_t i = 0; i < _labels.size(); ++i) {
        const float y = 2 + rowH() * float(i) - _scroll;
        if (y + rowH() < 0 || y > b.h)
            continue;
        const bool cur = int(i) == _current;
        if (cur)
            p.fillRect({1, y, b.w - 2, rowH()}, ui::color(C::AccentSubtle));
        else if (int(i) == _hover)
            p.fillRect({1, y, b.w - 2, rowH()}, ui::color(C::FormHighlight));
        if (hasAvatars) {
            const RectF r{8, y + std::floor((rowH() - kAvatarPx) / 2), kAvatarPx, kAvatarPx};
            if (_avatars[i] && !_avatars[i]->empty()) {
                p.save();
                p.clipRoundRect(r, kAvatarPx * 0.22f);
                p.drawBitmap(_avatars[i]->view(), r, gfx::Sampling::Smooth);
                p.restore();
            } else {
                p.fillRoundRect(r, kAvatarPx * 0.22f, ui::color(C::FormDividerStrong));
            }
            // Matches Avatar::paintOver's presence-dot look.
            if (i < _presence.size() && _presence[i] != Avatar::Presence::None) {
                const ui::PointF c{r.x + r.w - 3, r.y + r.h - 3};
                p.fillCircle(
                    c,
                    5,
                    ui::color(
                        cur                ? C::AccentSubtle
                        : int(i) == _hover ? C::FormHighlight
                                           : C::FormBg
                    )
                );
                switch (_presence[i]) {
                case Avatar::Presence::Active:
                    p.fillCircle(c, 3, ui::color(C::Online));
                    break;
                case Avatar::Presence::Phantom:
                    p.fillCircle(c, 3, ui::color(C::PresencePhantom));
                    break;
                case Avatar::Presence::Dnd:
                    p.fillCircle(c, 3, ui::color(C::FormDivider));
                    p.drawLine({c.x - 2, c.y}, {c.x + 2, c.y}, 1.5f, ui::color(C::PresenceAway));
                    break;
                default:
                    p.strokeCircle(c, 3, 1, ui::color(C::TextMuted));
                }
            }
        }
        // Shaped once per row (again for another width, scale or colour),
        // not on every paint (each hover move repaints).
        const gfx::Color fg = ui::color(cur ? C::ReplyLink : C::FormText);
        if (!_lines[i] || _lineFg[i] != fg) {
            _lines[i] = oneLineLayout(
                _labels[i], ui::pxFont(15, text::Weight::Regular, fg), b.w - textX - 12, k
            );
            _lineFg[i] = fg;
        }
        const text::Layout *l = _lines[i].get();
        l->paint(p, snapPx({textX, y + std::floor((rowH() - l->height()) / 2)}));
    }
    p.restore();
    p.strokeRoundRect(b, 4, 1, ui::color(C::FormDividerStrong));
}

uint8_t PickerList::cursorAt(PointF p) const {
    return rowAt(p.y) >= 0 ? uint8_t(plat::Cursor::Hand) : View::cursorAt(p);
}

void PickerList::step(int d) {
    if (_labels.empty())
        return;
    _current        = std::clamp(_current + d, 0, int(_labels.size()) - 1);
    // Keep it in sight.
    const float top = rowH() * float(_current), bottom = top + rowH() + 4;
    if (top < _scroll)
        _scroll = top;
    else if (bottom > _scroll + height())
        _scroll = bottom - height();
    update();
}

bool PickerList::handleKey(const Event &e, const prim::Fn<void()> &close) {
    if (e.key == plat::Key::Down || e.key == plat::Key::Up) {
        step(e.key == plat::Key::Down ? 1 : -1);
        return true;
    }
    if (e.key == plat::Key::Escape && close) {
        close();
        return true;
    }
    return false;
}

bool PickerList::onEvent(Event &e) {
    switch (e.type) {
    case EventType::PointerMove: {
        const int i = rowAt(e.pos.y);
        if (i != _hover) {
            _hover = i;
            update();
        }
        return true;
    }
    case EventType::PointerDown:
        if (const int i = rowAt(e.pos.y); i >= 0 && _onPick) {
            auto fn = _onPick; // the owner closes this list
            fn(size_t(i));
        }
        return true;
    case EventType::Scroll: {
        const float max = std::max(0.f, rowH() * float(_labels.size()) + 4 - height());
        _scroll         = std::clamp(_scroll - e.dy * (e.precise ? 1.f : 30.f), 0.f, max);
        update();
        return true;
    }
    default:
        return false;
    }
}

} // namespace shell
