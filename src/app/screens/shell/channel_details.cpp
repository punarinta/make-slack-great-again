#include "screens/shell/channel_details.h"

#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/rich.h"
#endif
#include "base/i18n.h"
#include "base/str.h"
#include "gfx/icons_generated.h"
#include "screens/shell/nav_chrome.h"
#include "screens/shell/shell_text.h"

#include <algorithm>

using namespace ui;
using gfx::Icon;
using i18n::tr;
using model::ConvKind;
using model::ConvRef;
using model::kNoConv;

namespace shell {

namespace {

// The names the people `raw` mentions show with. Most texts mention nobody:
// they are done at the look for an '@'.
std::string mentionNames(const screens::Context &ctx, const std::string &raw) {
    std::string names;
    if (raw.find('@') == raw.npos)
        return names;
    // As mrkdwn: Mattermost's "@mira" is a mention only once she is known.
    const std::string text = ctx.backend().aboutText(raw, false);
    for (size_t i = text.find("<@"); i != text.npos; i = text.find("<@", i + 2)) {
        const std::string_view id =
            std::string_view(text).substr(i + 2, text.find_first_of("|>", i) - i - 2);
        if (const model::UserRef u = ctx.store().findUser(id); u != model::kNoUser)
            names += str::concat({ctx.store().user(u).mentionLabel(), "\n"});
    }
    return names;
}

} // namespace

ChannelDetails::ChannelDetails(screens::Context &ctx) : _ctx(ctx) {
    setBackground(C::Surface);
    setRole(Role::Group);
    // As the thread panel's header.
    auto *header = add<View>();
    header->style().row().height(48).padding(16, 0, 8, 0).spacing(8).items(Align::Center);
    header->style().noShrink();
    const auto close = [this] {
        if (onClose)
            onClose();
    };
    _back = header->add<GlyphButton>(Icon::ChevronLeft, 32, 18, C::FormIcon, tr("Close details"));
    _back->onClick = close;
    _back->setVisible(false);
    header->add<Label>(tr("Details"), Font::BodyBold)->style().flex(1);
    _close          = header->add<GlyphButton>(Icon::X, 32, 18, C::FormIcon, tr("Close details"));
    _close->onClick = close;

    auto *scroll = add<ScrollView>();
    scroll->style().flex(1);
    auto *col = scroll->content();
    col->style().column().padding(16, 4, 16, 16).spacing(16);
    auto *head = col->add<View>();
    head->style().column().spacing(4);
    _name = head->add<View>();
    _name->style().row().spacing(6).items(Align::Center);
    _icon = _name->add<IconView>(Icon::Hash, 16, C::Text);
    _icon->style().noShrink();
    _title                         = _name->add<Label>("", Font::Title);
    _title->style().flex(1).shrink = 1;
    _meta                          = head->add<Label>("", Font::Small, C::TextMuted);

    _view = col->add<View>();
    _view->style().column().spacing(16);
    addShown(_topic);
    addShown(_purpose);
    _edit = _view->add<Button>(tr("Edit"), Button::Kind::Secondary, Button::Form::Small);
    _edit->style().alignSelf(Align::Start);
    _edit->onClick = [this] { edit(); };

    _form = col->add<View>();
    _form->style().column().spacing(16);
    addForm(_topic, 3);
    addForm(_purpose, 3);
    _error = _form->add<Label>("", Font::Small, C::FormError);
    _error->setVisible(false);
    auto *buttons = _form->add<View>();
    buttons->style().row().spacing(8);
    _save          = buttons->add<Button>(tr("Save"), Button::Kind::Primary, Button::Form::Small);
    _save->onClick = [this] { save(); };
    buttons->add<Button>(tr("Cancel"), Button::Kind::Secondary, Button::Form::Small)->onClick =
        [this] { cancel(); };
    _form->setVisible(false);
}

void ChannelDetails::addShown(Part &part) {
    part.shown = _view->add<View>();
    part.shown->style().column().spacing(4);
    part.title = part.shown->add<Label>("", Font::Caption, C::TextMuted);
    part.body  = part.shown->add<View>();
    part.body->style().column().spacing(2);
}

void ChannelDetails::addForm(Part &part, int lines) {
    part.form = _form->add<View>();
    part.form->style().column().spacing(4);
    part.formTitle = part.form->add<Label>("", Font::Caption, C::TextMuted);
    part.field     = part.form->add<TextField>(std::string(), true);
    part.field->edit().setMinLines(lines);
    part.field->edit().setMaxLines(10);
}

void ChannelDetails::fill(Part &part, const std::string &raw) {
    part.raw   = raw;
    part.names = mentionNames(_ctx, raw);
    while (part.body->childCount())
        part.body->remove(part.body->child(0));
    const std::string text = _ctx.backend().aboutText(raw, false);
    if (str::trim(text).empty()) {
        part.body->add<Label>(tr("Not set"), Font::Body, C::TextFaint);
        return;
    }
#ifdef MSGA_HAVE_MESSAGES
    screens::buildBody(_ctx, part.body, text, {}, part.body);
#else
    part.body->add<Label>(text, Font::Body);
#endif
}

void ChannelDetails::show(ConvRef conv) {
    if (conv == _conv)
        return;
    stash();
    _conv = conv;
    setSaving(false);
    showForm(false);
    rebuild();
    if (_conv == kNoConv)
        return;
    if (const auto it = _edits.find(_ctx.store().conversation(conv).id); it != _edits.end()) {
        const Edit e = std::move(it->second);
        _edits.erase(it);
        edit();
        _topic.field->setText(e.topic);
        _purpose.field->setText(e.purpose);
        _topic.was   = e.topicWas;
        _purpose.was = e.purposeWas;
    }
}

// Runs for every change of the conversation, each unread message too: only
// what differs is built again.
void ChannelDetails::refresh() {
    if (_conv == kNoConv || _conv >= _ctx.store().conversationCount())
        return;
    const model::Conversation &c = _ctx.store().conversation(_conv);
    _title->setText(std::string(_ctx.store().displayName(_conv)));
    if (_stale || c.kind != _kind || c.memberCount != _members) {
        _kind    = c.kind;
        _members = c.memberCount;
        _icon->setIcon(convIcon(c));
        std::string meta;
        if (!c.isDirect())
            meta = c.kind == ConvKind::Private ? tr("Private channel") : tr("Public channel");
        if (!c.isDirect() && c.memberCount)
            meta += " \xC2\xB7 " + i18n::trn("%n member", "%n members", int64_t(c.memberCount));
        _meta->setVisible(!meta.empty());
        _meta->setText(std::move(meta));
        const model::Backend::About about = _ctx.backend().about(_conv);
        for (const auto &[part, f] :
             {std::pair{&_topic, about.topic}, {&_purpose, about.purpose}}) {
            part->shown->setVisible(f.label != nullptr);
            part->form->setVisible(f.label != nullptr);
            if (!f.label)
                continue;
            part->title->setText(tr(f.label));
            part->formTitle->setText(tr(f.label));
            part->field->setMaxLength(f.max);
        }
    }
    if (_stale || c.topic != _topic.raw)
        fill(_topic, c.topic);
    if (_stale || c.purpose != _purpose.raw)
        fill(_purpose, c.purpose);
    _stale = false;
}

void ChannelDetails::usersChanged() {
    if (_conv == kNoConv)
        return;
    _title->setText(std::string(_ctx.store().displayName(_conv)));
    for (Part *p : {&_topic, &_purpose})
        if (mentionNames(_ctx, p->raw) != p->names)
            fill(*p, std::string(p->raw));
}

void ChannelDetails::rebuild() {
    _stale = true;
    refresh();
}

void ChannelDetails::showForm(bool on) {
    _view->setVisible(!on);
    _form->setVisible(on);
    _error->setVisible(false);
    _error->setText("");
}

void ChannelDetails::edit() {
    if (_conv == kNoConv || editing())
        return;
    const model::Conversation &c = _ctx.store().conversation(_conv);
    _topic.was                   = _ctx.backend().aboutText(c.topic, true);
    _purpose.was                 = _ctx.backend().aboutText(c.purpose, true);
    _topic.field->setText(_topic.was);
    _purpose.field->setText(_purpose.was);
    showForm(true);
    tabStop()->focus();
}

void ChannelDetails::cancel() {
    if (!editing() || _saving)
        return;
    showForm(false);
    _edit->focus();
}

void ChannelDetails::setSaving(bool on) {
    _saving = on;
    _save->setEnabled(!on);
    _topic.field->edit().setEnabled(!on);
    _purpose.field->edit().setEnabled(!on);
}

void ChannelDetails::save() {
    if (!editing() || _saving)
        return;
    // Only what was changed: the other may have been changed by someone since.
    const auto changed = [](const Part &p) -> std::optional<std::string> {
        if (p.field->text() == p.was)
            return {};
        return std::string(str::trim(p.field->text()));
    };
    auto topic = changed(_topic), purpose = changed(_purpose);
    if (!topic && !purpose)
        return cancel();
    setSaving(true);
    _error->setVisible(false);
    // Kept until the service has it, whatever is shown by then.
    const std::string id = _ctx.store().conversation(_conv).id;
    _edits[id]           = {_topic.field->text(), _purpose.field->text(), _topic.was, _purpose.was};
    _ctx.backend().setAbout(
        _conv,
        std::move(topic),
        std::move(purpose),
        [this, alive = std::weak_ptr<char>(_alive), conv = _conv, id](
            bool ok, const std::string &err
        ) {
            if (alive.expired())
                return;
            const bool here = conv == _conv && _saving;
            if (ok || here)
                _edits.erase(id);
            if (here)
                setSaving(false);
            if (ok) {
                if (here) {
                    showForm(false);
                    refresh();
                }
                return;
            }
            const std::string why = i18n::arg(tr("Couldn't save the details: %1"), err);
            if (here && visible()) {
                _error->setText(why);
                _error->setVisible(true);
            } else if (onError) {
                onError(why);
            }
        }
    );
}

void ChannelDetails::stash() {
    if (_conv == kNoConv || !editing() || _saving) // saving: save() keeps it
        return;
    if (_topic.field->text() == _topic.was && _purpose.field->text() == _purpose.was)
        return;
    _edits[_ctx.store().conversation(_conv).id] = {
        _topic.field->text(), _purpose.field->text(), _topic.was, _purpose.was
    };
}

void ChannelDetails::leave() {
    show(kNoConv);
}

void ChannelDetails::clear() {
    _conv = kNoConv;
    _edits.clear();
    setSaving(false);
    showForm(false);
    _alive = std::make_shared<char>(0); // an answer still to come is the old workspace's
}

void ChannelDetails::setCovering(bool on) {
    _back->setVisible(on);
    _close->setVisible(!on);
}

View *ChannelDetails::tabStop() const {
    if (!editing())
        return _edit;
    return &(_topic.form->visible() ? _topic : _purpose).field->edit();
}

// ── TopicLine ───────────────────────────────────────────────────────────────

TopicLine::TopicLine(screens::Context &ctx) : _ctx(ctx) {
    style().row().padding(16, 7, 16, 1).items(Align::Center).noShrink();
    setLook({C::None, C::None, C::None, C::None, 0});
    setTooltip(tr("Channel details"));
    setRole(Role::Button);
#ifdef MSGA_HAVE_MESSAGES
    _label = add<screens::RichLabel>(ctx, this);
#else
    _label = add<Label>();
#endif
    _label->setMaxLines(1);
    _label->style().flex(1).shrink = 1;
}

bool TopicLine::setTopic(ConvRef conv) {
    static const std::string kNone;
    const bool               has =
        conv < _ctx.store().conversationCount() && _ctx.backend().about(conv).topic.label;
    const std::string &raw = has ? _ctx.store().conversation(conv).topic : kNone;
    if (conv != _conv || raw != _raw) {
        _conv = conv;
        _raw  = raw;
        build();
    }
    return !str::trim(_raw).empty();
}

void TopicLine::usersChanged() {
    if (mentionNames(_ctx, _raw) != _names)
        build();
}

void TopicLine::build() {
    _names           = mentionNames(_ctx, _raw);
    std::string text = _ctx.backend().aboutText(_raw, false);
    std::replace(text.begin(), text.end(), '\n', ' ');
#ifdef MSGA_HAVE_MESSAGES
    std::vector<std::string>         images;
    std::vector<screens::LinkTarget> targets;
    screens::RichOptions             o;
    o.font  = Font::Small;
    o.color = C::TextMuted;
    auto t  = screens::richText(_ctx, str::trim(text), o, &images, &targets);
    static_cast<screens::RichLabel *>(_label)->setContent(
        std::move(t), std::move(targets), std::move(images)
    );
#else
    _label->setText(std::string(str::trim(text)));
#endif
}

std::string TopicLine::shownText() const {
    return std::string(_label->text());
}

} // namespace shell
