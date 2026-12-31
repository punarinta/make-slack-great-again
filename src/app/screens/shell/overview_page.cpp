#include "screens/shell/overview_page.h"

#include "screens/shell/shell_text.h"
#include "base/i18n.h"
#include "prim/fn.h"
#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/message_list.h"
#endif

using namespace ui;
using i18n::tr;

namespace shell {

namespace {

// The card geometry: the message list's avatar, the chat rows'
// rhythm (spacing.sm around a row, spacing.xs under the name line).
constexpr float kAvatar = 36, kAvatarRadius = 4, kAvatarGap = 10;
constexpr float kRowPadV = 4, kHdrGap = 2;

} // namespace

// ── TextLink ────────────────────────────────────────────────────────────────

TextLink::TextLink(std::string text, Font f, C c, bool underline)
    : _text(std::move(text)), _font(f), _color(c), _underline(underline) {
    setLook({C::None, C::None, C::None, C::None, 0});
    setRole(Role::Button);
    setCursor(plat::Cursor::Hand);
    style().row().alignSelf(Align::Start);
    _label = add<Label>();
    _label->setMaxLines(1);
    refreshLook();
}

bool TextLink::onEvent(Event &e) {
    if (e.type == EventType::PointerEnter || e.type == EventType::PointerLeave)
        refreshLook();
    return Clickable::onEvent(e);
}

void TextLink::refreshLook() {
    text::Style st = font(_font);
    // The link button turns accent.hover when hovered.
    st.color       = themed(_underline && hovered() ? C::AccentHover : _color);
    st.underline   = _underline || hovered();
    setStyledText(_label, _text, st);
}

// ── The page ────────────────────────────────────────────────────────────────

OverviewPage::OverviewPage(screens::Context &ctx, Avatars &avatars, std::string title)
    : _ctx(ctx), _avatars(avatars) {
    style().column().flex(1);
    // The thread panel's header: 48 px, the title bold; a hairline under it.
    auto *header = add<View>();
    header->style().row().height(48).padding(16, 0, 8, 0).items(Align::Center).noShrink();
    header->add<Label>(std::move(title), Font::Title)->style().flex(1);
    _rule   = add<Separator>(false, C::FormDivider);
    _scroll = add<ScrollView>();
    _scroll->setClickFocus(true); // a click or the wheel, and its keys scroll it
    _scroll->style().flex(1);
    View *content = _scroll->content();
    content->style().padding(24).spacing(24);
    _status = content->add<Label>("", Font::Body, C::TextMuted);
    _status->setAlign(text::LayoutOptions::Align::Center);
    _status->style().padding(24);
    _status->setVisible(false);
    _list = content->add<View>();
    _list->style().spacing(24);
    _observer = ctx.store.observe(model::Store::kAnyConv, [this](const model::Change &ch) {
        onChange(ch);
    });
}

OverviewPage::~OverviewPage() {
    _ctx.store.unobserve(_observer);
}

void OverviewPage::paint(gfx::Painter &p) {
    p.fillRect(bounds(), color(C::FormSunken));
    View::paint(p);
}

void OverviewPage::rebuildSoon() {
    if (_rebuildQueued)
        return;
    _rebuildQueued           = true;
    std::weak_ptr<int> alive = _alive;
    _ctx.app.platform().post([this, alive] {
        if (alive.expired())
            return;
        _rebuildQueued = false;
        if (visible())
            rebuild();
    });
}

Button *OverviewPage::addMore(View *parent, std::string label) {
    _moreLabel = std::move(label);
    _moreBtn   = parent->add<Button>(_moreLabel, Button::Kind::Secondary, Button::Form::Small);
    _moreBtn->setFocusable(false);
    _moreBtn->style().alignSelf(Align::Start);
    _moreBtn->setVisible(false);
    _moreBtn->onClick = [this] {
        if (canLoadNext())
            loadNext();
    };
    _scroll->onScroll = [this] {
        _unscrolled = 0;
        loadNextSoon();
    };
    _scroll->onExtent = [this] { loadNextSoon(); };
    return _moreBtn;
}

void OverviewPage::loadNextSoon() {
    // How close to the end the next page is asked for, and how many come
    // without a scroll (a filter may leave next to nothing of each).
    constexpr float kNear          = 600;
    constexpr int   kMaxUnscrolled = 5;
    const auto      due            = [this] {
        return visible() && !_nextFailed && _unscrolled < kMaxUnscrolled && canLoadNext() &&
               _scroll->scrollOffset() + _scroll->height() >= _scroll->contentExtent() - kNear;
    };
    if (_nextQueued || !due())
        return;
    _nextQueued              = true;
    std::weak_ptr<int> alive = _alive;
    _ctx.app.platform().post([this, alive, due] {
        if (alive.expired())
            return;
        _nextQueued = false;
        if (due()) {
            ++_unscrolled;
            loadNext();
        }
    });
}

void OverviewPage::pageAsked(bool first) {
    _nextFailed = false;
    if (first)
        _unscrolled = 0;
    _moreBtn->setEnabled(false);
    _moreBtn->setLabel(tr("Loading\xE2\x80\xA6"));
}

void OverviewPage::pageCame(bool ok) {
    _nextFailed = !ok;
    _moreBtn->setEnabled(true);
    _moreBtn->setLabel(_moreLabel);
}

void OverviewPage::setStatus(std::string text) {
    _statusText = std::move(text);
    _status->setText(_statusText);
    _status->setVisible(!_statusText.empty());
}

void OverviewPage::messageMenu(model::ConvRef conv, model::Ts ts, model::Ts thread, PointF at) {
#ifdef MSGA_HAVE_MESSAGES
    const uint32_t ask = ++_menuAsk;
    if (const model::Message *m = _ctx.store().findMessage(conv, ts)) {
        std::vector<model::Message> copy;
        copy.push_back(m->clone());
        if (!_menu) {
            _menu = add<screens::MessageList>(_ctx);
            _menu->setVisible(false);
        }
        auto *list = static_cast<screens::MessageList *>(_menu);
        list->showFixed(conv, std::move(copy));
        list->openMenu(ts, at);
        return;
    }
    auto loaded = [=, this, alive = std::weak_ptr(_alive), ws = _ctx.store().workspaceId](
                      bool ok, model::Message m
                  ) {
        if (alive.expired() || ask != _menuAsk || _ctx.store().workspaceId != ws ||
            window()->topPopup([](const Popup &p) { return p.modal(); }))
            return; // too late: something else is on screen, or was asked for
        const model::Ts root = m.isReply() ? m.threadTs : thread; // the page may not know it
        if (ok && m.ts && !m.isReply()) // on its own, as a jump to an old message keeps it
            _ctx.store().setThreadRoot(conv, std::move(m));
        if (ok && (root != thread || _ctx.store().findMessage(conv, ts)))
            messageMenu(conv, ts, root, at);
        else if (_ctx.backend.onError)
            _ctx.backend.onError(tr("Couldn't find the message."));
    };
    if (thread && thread != ts)
        _ctx.backend().loadThread(conv, thread, [loaded](bool ok, const std::string &) {
            loaded(ok, {});
        });
    else
        _ctx.backend().loadMessage(conv, ts, loaded);
#endif
}

// Hidden (another page, conversation or workspace): lets go of the message.
void OverviewPage::visibilityChanged(bool on) {
#ifdef MSGA_HAVE_MESSAGES
    if (on)
        return;
    ++_menuAsk;
    if (_menu)
        static_cast<screens::MessageList *>(_menu)->clear();
#endif
}

// ── Card parts ──────────────────────────────────────────────────────────────

View *
cardHeader(View *parent, const model::Store &st, model::ConvRef conv, prim::Fn<void()> onOpen) {
    auto *row = parent->add<View>();
    row->style().row().spacing(4).items(Align::Center);
    row->add<IconView>(convIcon(st.conversation(conv)), 15, C::Text);
    row->add<TextLink>(st.displayName(conv), Font::BodyBold, C::Text, false)->onClick =
        std::move(onOpen);
    return row;
}

View *cardBody(View *card) {
    auto *body = card->add<View>();
    body->setBackground(C::Surface, 8);
    body->setBorder(C::Border);
    body->style().padding(24, 16, 24, 16).spacing(4);
    return body;
}

View *fillMessageRow(
    View              *row,
    Avatars           &avatars,
    const std::string &who,
    const std::string &picture,
    const std::string &time
) {
    row->style().row().spacing(kAvatarGap).padding(0, kRowPadV, 0, kRowPadV).items(Align::Start);
    auto *av = row->add<Avatar>();
    av->style().size(kAvatar, kAvatar).noShrink();
    av->setRadius(kAvatarRadius);
    av->setPlaceholder(C::PresenceAway);
    av->setInitial(who);
    if (!picture.empty())
        av->setBitmap(avatars.get(picture, int(kAvatar * 2)));
    auto *col = row->add<View>();
    col->style().flex(1).spacing(kHdrGap);
    col->style().shrink = 1;
    if (time.empty()) { // the name alone
        col->add<Label>(who, Font::BodySemibold)->setMaxLines(1);
        return col;
    }
    auto *hdr = col->add<View>();
    hdr->style().row().spacing(8).items(Align::Center);
    auto *n = hdr->add<Label>(who, Font::BodySemibold);
    n->setMaxLines(1);
    n->style().shrink = 1;
    hdr->add<Label>(time, Font::Small, C::TextMuted)->style().noShrink();
    return col;
}

} // namespace shell
