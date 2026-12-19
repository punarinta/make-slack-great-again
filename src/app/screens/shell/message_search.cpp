#include "screens/shell/message_search.h"

#include "app/screens/common/message_text.h"
#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"
#include "base/utf8.h"
#include "gfx/icons_generated.h"
#include "screens/shell/nav_chrome.h"

#include <algorithm>
#include <cmath>

using namespace ui;
using gfx::Icon;
using i18n::tr;
using model::ConvRef;
using model::Ts;

namespace shell {

namespace {

constexpr double kFadeMs       = 350; // the dimming's and the card's fades
constexpr float  kOverlayAlpha = 70;  // surface.overlay
constexpr size_t kPreviewChars = 120;
constexpr int    kDebounceMs   = 450; // live search, once typing pauses

// The search icon: the 16 px glyph in a 20 px box, a hover tooltip.
class SearchIcon final : public View {
public:
    SearchIcon() { style().size(20, 20).noShrink(); }
    std::string tooltip() const override { return tr("Search messages"); }
    void        paint(gfx::Painter &p) override {
        gfx::drawIcon(p, Icon::Search, {snapPx(2), snapPx(2), 16, 16}, color(C::FormIcon));
    }
};

// The search header: surface.raised under a divider.def bottom rule.
class SearchHeader final : public View {
public:
    void paint(gfx::Painter &p) override {
        p.fillRect(bounds(), color(C::FormBg));
        p.fillRect({0, height() - 1, width(), 1}, color(C::FormDivider));
    }
};

// A result row: 8/12 padding, a divider.subtle
// rule under it, surface.highlight on hover, surface.highlightStrong when
// selected from the keyboard.
class ResultRow final : public Clickable {
public:
    ResultRow() {
        setLook({C::None, C::FormHighlight, C::FormHighlight, C::FormHighlightStrong, 0});
        style().padding(12, 8);
    }
    void paint(gfx::Painter &p) override {
        Clickable::paint(p);
        p.fillRect({0, height() - 1, width(), 1}, color(C::FormHighlight));
    }
};

class StatusRow final : public View {
public:
    explicit StatusRow(std::string text) {
        style().padding(12, 8);
        add<Label>(std::move(text), Font::Body, C::FormTextFaint)->setMaxLines(1);
    }
    void paint(gfx::Painter &p) override {
        p.fillRect({0, height() - 1, width(), 1}, color(C::FormHighlight));
    }
};

} // namespace

// The panel: header and results fade in as a unit,
// over the dimming that MessageSearch paints.
class MessageSearch::Card final : public View {
public:
    float opacity = 0;
    void  paint(gfx::Painter &p) override { p.setOpacity(opacity); } // the children too
};

std::string searchConvLabel(const model::Store &store, ConvRef conv) {
    const std::string name = conv < store.conversationCount() ? store.displayName(conv) : "";
    if (name.empty())
        return tr("Unknown channel");
    return store.conversation(conv).isDirect() ? name : str::concat({"#", name});
}

std::string searchPreview(const model::Store &store, std::string_view text) {
    // The rendered text with mentions resolved (the
    // parser's label is kept for anyone unknown).
    std::string out = screens::plainText(store, text);
    // The first 120 characters, newlines as spaces.
    out.resize(utf8::prefixBytes(out, kPreviewChars));
    std::replace(out.begin(), out.end(), '\n', ' ');
    return out;
}

MessageSearch::MessageSearch(screens::Context &ctx) : _ctx(ctx) {
    setVisible(false);
    _card        = add<Card>();
    // Header row: search icon + input + close button (sp.lg, sp.md margins).
    auto *header = _card->add<SearchHeader>();
    header->style().row().padding(12, 8, 8, 8).spacing(8).items(Align::Center).noShrink();
    header->add<SearchIcon>();
    _field = header->add<TextEdit>();
    _field->style().flex(1).padding(0, 4);
    _field->setMaxLines(1);
    _field->setFont(Font::Field);
    _field->setPlaceholder(tr("Search messages\xE2\x80\xA6"));
    _field->onKey     = [this](const Event &e) { return e.type == EventType::KeyDown && key(e); };
    _field->onChange  = [this] { onFieldChanged(); };
    auto *closeBtn    = header->add<GlyphButton>(Icon::X, 24, 14, C::FormIcon, tr("Close search"));
    closeBtn->onClick = [this] { close(); };
    // Scope row: "Only in this chat" and the conversation's name, shown only
    // while one is open (setScopeConv); unticked searches the workspace.
    _scopeRow         = _card->add<View>();
    _scopeRow->setBackground(C::FormBg);
    _scopeRow->style().row().padding(12, 2, 8, 8).spacing(8).items(Align::Center);
    _scopeBox = _scopeRow->add<CheckBox>(tr("Only in this chat"));
    _scopeBox->setFocusable(false);
    _scopeBox->onChange = [this](bool on) { setOnlyHere(on); };
    _scopeName          = _scopeRow->add<Label>("", Font::Body, C::FormTextFaint);
    _scopeName->setMaxLines(1);
    _scopeRow->setVisible(false);
    _list = _card->add<ScrollView>();
    _list->setBackground(C::FormBg);
    _list->setVisible(false); // shown only once a search is run
    // The dimmed area below the results card.
    add<View>()->style().flex(1);
    // A late-resolved user can now be named in a result's preview (and in
    // the scope row's conversation name).
    _observer = _ctx.store.observe(model::Store::kAnyConv, [this](const model::Change &ch) {
        if (ch.kind != model::ChangeKind::Users || _ctx.store().namedRevision() == _namedRev)
            return;
        refreshScope();
        if (!_results.empty() && visible())
            renameSoon();
    });
}

MessageSearch::~MessageSearch() {
    cancelDebounce();
    _ctx.store.unobserve(_observer);
}

void MessageSearch::toggle() {
    if (visible())
        hideNow();
    else
        show();
}

void MessageSearch::show() {
    refreshScope(); // the name may have resolved while hidden
    setVisible(true);
    animateTo(true);
    _field->focus();
    _field->selectAll();
    onFieldChanged(); // text a hide cut off mid-debounce is searched now
}

void MessageSearch::hideNow() {
    if (!visible())
        return;
    _start   = -1;
    _closing = false;
    _alpha = _opacity = _card->opacity = 0;
    finishHide();
}

void MessageSearch::close() {
    if (shown())
        animateTo(false);
}

void MessageSearch::finishHide() {
    cancelDebounce(); // a hidden search does not go looking on its own
    const bool hadFocus = window() && isAncestorOf(window()->focusView());
    setVisible(false);
    if (hadFocus && onHidden)
        onHidden();
}

void MessageSearch::animateTo(bool open) {
    _closing     = !open;
    _alphaFrom   = _alpha;
    _opacityFrom = _opacity;
    _start       = -1;
    startTicking();
}

bool MessageSearch::tick(double nowMs) {
    if (!visible())
        return false;
    if (_start < 0)
        _start = nowMs;
    const double t       = std::min(1.0, (nowMs - _start) / kFadeMs);
    const float  e       = _closing ? float(t * t * t)                        // InCubic
                                    : float(1 - (1 - t) * (1 - t) * (1 - t)); // OutCubic
    const float  alphaTo = _closing ? 0 : kOverlayAlpha, opacityTo = _closing ? 0 : 1;
    _alpha         = _alphaFrom + (alphaTo - _alphaFrom) * e;
    _opacity       = _opacityFrom + (opacityTo - _opacityFrom) * e;
    _card->opacity = _opacity;
    update();
    if (t < 1)
        return true;
    if (_closing) {
        _closing = false;
        finishHide();
    }
    return false;
}

void MessageSearch::reset() {
    hideNow();
    cancelDebounce();
    _field->clear(); // fires onChange: clears the results too (idempotent here)
    clearResults();
    _list->setVisible(false);
    ++_generation; // a search still running belongs to the old workspace
    _scopeConv = model::kNoConv;
    _onlyHere  = false;
    refreshScope();
}

void MessageSearch::paint(gfx::Painter &p) {
    p.fillRect(bounds(), gfx::Color(uint32_t(std::lround(_alpha)) << 24));
}

bool MessageSearch::onEvent(Event &e) {
    // The overlay covers the message area: nothing under it is reachable.
    return e.type == EventType::PointerDown || e.type == EventType::Scroll;
}

bool MessageSearch::key(const Event &e) {
    switch (e.key) {
    case plat::Key::Escape:
        close();
        return true;
    case plat::Key::Up:
        navigateBy(-1);
        return true;
    case plat::Key::Down:
        navigateBy(1);
        return true;
    case plat::Key::PageUp:
    case plat::Key::PageDown: {
        if (!_list->visible() || !_list->canScroll())
            return false;
        Event page = e;
        return _list->onEvent(page);
    }
    case plat::Key::Enter:
    case plat::Key::KpEnter: {
        const std::string q(str::trim(_field->text()));
        // The pick opens only while it still belongs to the field's text;
        // edited text searches now instead of opening a stale result.
        if (_sel >= 0 && q == _query)
            activate(_sel);
        else
            runSearch(q);
        return true;
    }
    default:
        return false;
    }
}

void MessageSearch::clearResults() {
    _results.clear();
    _rows.clear();
    _heads.clear();
    _previews.clear();
    _list->content()->clearChildren();
    _statusText.clear();
    _sel = -1;
    _query.clear();
    ++_generation; // a reply still in flight belongs to the cleared results
}

void MessageSearch::cancelDebounce() {
    if (!_debounce)
        return;
    _ctx.app.platform().cancelTimer(_debounce);
    _debounce = 0;
}

void MessageSearch::scheduleSearch(std::string query) {
    cancelDebounce();
    std::weak_ptr<int> alive = _alive;
    _debounce =
        _ctx.app.platform().addTimer(kDebounceMs, false, [this, alive, query = std::move(query)] {
            if (alive.expired())
                return;
            _debounce = 0;
            // A newer edit owns the search (its own debounce is pending).
            if (std::string(str::trim(_field->text())) != query)
                return;
            runSearch(query);
        });
}

void MessageSearch::onFieldChanged() {
    const std::string q(str::trim(_field->text()));
    if (q == _query)
        return; // the results and the pick still belong to this text
    cancelDebounce();
    clearResults();
    if (q.empty()) {
        _list->setVisible(false);
        return;
    }
    _list->setVisible(true);
    addStatus(tr("Searching\xE2\x80\xA6"));
    scheduleSearch(q);
}

void MessageSearch::runSearch(const std::string &query) {
    cancelDebounce();
    const std::string q(str::trim(query));
    if (q.empty()) {
        clearResults();
        _list->setVisible(false);
        return;
    }
    _query = q;
    _results.clear();
    _sel = -1;
    _list->setVisible(true);
    _rows.clear();
    _heads.clear();
    _previews.clear();
    _list->content()->clearChildren();
    addStatus(tr("Searching\xE2\x80\xA6"));
    const uint32_t     gen   = ++_generation;
    std::weak_ptr<int> alive = _alive;
    _ctx.backend().search(
        q,
        [this, alive, gen](std::vector<model::Backend::SearchHit> hits) {
            if (alive.expired() || gen != _generation)
                return;
            _results = std::move(hits);
            populate();
        },
        _onlyHere ? _scopeConv : model::kNoConv
    );
}

void MessageSearch::setScopeConv(ConvRef conv) {
    if (conv == _scopeConv)
        return; // the same chat: the toggle, the results and the pick stay
    _scopeConv = conv;
    _onlyHere  = conv != model::kNoConv; // scoped while a conversation is open
    refreshScope();
    // The results shown were searched in another scope: drop them, so the
    // reopen (show) searches the field's text again.
    clearResults();
}

void MessageSearch::refreshScope() {
    _scopeBox->setChecked(_onlyHere);
    _scopeName->setText(
        _scopeConv != model::kNoConv ? searchConvLabel(_ctx.store, _scopeConv) : ""
    );
    const bool row = _scopeConv != model::kNoConv;
    if (_scopeRow->visible() == row)
        return; // the store's Users changes land here often: no relayout
    _scopeRow->setVisible(row);
    _card->invalidateLayout();
}

void MessageSearch::setOnlyHere(bool on) {
    if (_onlyHere == on)
        return;
    _onlyHere = on;
    _scopeBox->setChecked(on);
    // The results shown belong to the other scope: search again at once,
    // and keep typing in the field.
    const std::string q(str::trim(_field->text()));
    if (!q.empty())
        runSearch(q);
    _field->focus();
}

void MessageSearch::addStatus(std::string text) {
    _statusText = text;
    _list->content()->add<StatusRow>(std::move(text));
    _card->invalidateLayout(); // the list is a layout boundary: the card follows it
}

std::string MessageSearch::headText(const model::Backend::SearchHit &r) const {
    return str::concat(
        {searchConvLabel(_ctx.store, r.conv), "  ", base::formatDateTime(model::tsSecs(r.ts))}
    );
}

void MessageSearch::populate() {
    _namedRev = _ctx.store().namedRevision();
    _rows.clear();
    _heads.clear();
    _previews.clear();
    _list->content()->clearChildren();
    _sel = -1;
    _statusText.clear();
    if (_results.empty()) {
        addStatus(tr("No results found."));
        return;
    }
    const model::Store &store = _ctx.store;
    for (size_t i = 0; i < _results.size(); ++i) {
        const model::Backend::SearchHit &r   = _results[i];
        auto                            *row = _list->content()->add<ResultRow>();
        _heads.push_back(row->add<Label>(headText(r), Font::Body, C::FormText));
        _heads.back()->setMaxLines(1);
        _previews.push_back(row->add<Label>(searchPreview(store, r.text), Font::Body, C::FormText));
        _previews.back()->setMaxLines(1);
        row->setTooltip(mrkdwn::parse(r.text).text);
        row->onClick = [this, i] { activate(int(i)); };
        _rows.push_back(row);
    }
    _card->invalidateLayout();
}

void MessageSearch::renameSoon() {
    if (_renameQueued)
        return;
    _renameQueued            = true;
    std::weak_ptr<int> alive = _alive;
    _ctx.app.platform().post([this, alive] {
        if (alive.expired())
            return;
        _renameQueued = false;
        rename();
    });
}

void MessageSearch::rename() {
    const model::Store &store = _ctx.store;
    _namedRev                 = store.namedRevision();
    for (size_t i = 0; i < _rows.size() && i < _results.size(); ++i) {
        _heads[i]->setText(headText(_results[i]));
        _previews[i]->setText(searchPreview(store, _results[i].text));
    }
}

void MessageSearch::navigateBy(int delta) {
    if (_rows.empty())
        return;
    const int n = int(_rows.size());
    _sel        = _sel < 0 ? (delta > 0 ? 0 : n - 1) : std::clamp(_sel + delta, 0, n - 1);
    for (int i = 0; i < n; ++i)
        _rows[size_t(i)]->setChecked(i == _sel);
    _list->ensureVisible(_rows[size_t(_sel)]);
}

void MessageSearch::activate(int index) {
    cancelDebounce();
    if (index < 0 || size_t(index) >= _results.size() || size_t(index) >= _rows.size())
        return;
    const model::Backend::SearchHit hit = _results[size_t(index)];
    if (onResult)
        onResult(hit.conv, hit.ts, hit.thread);
    close();
}

} // namespace shell
