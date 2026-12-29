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

void ChannelDetails::fill(Part &part, const model::Backend::AboutField &f, const std::string &raw) {
    part.shown->setVisible(f.label != nullptr);
    part.form->setVisible(f.label != nullptr);
    if (!f.label)
        return;
    part.title->setText(tr(f.label));
    part.formTitle->setText(tr(f.label));
    part.field->setMaxLength(f.max);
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
    if (conv != _conv) {
        stash();
        _conv = conv;
        _built.clear();
        setSaving(false);
        showForm(false);
        refresh();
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
    _ctx.backend().refreshAbout(conv);
}

void ChannelDetails::refresh() {
    if (_conv == kNoConv || _conv >= _ctx.store().conversationCount())
        return;
    const model::Conversation &c  = _ctx.store().conversation(_conv);
    // Every unread message is a change too: built again only for one that shows.
    const std::string          of = str::concat(
        {str::number(int(c.kind)),
         "\n",
         str::number(c.memberCount),
         "\n",
         convTitle(_ctx.store(), _conv),
         "\x1f",
         c.topic,
         "\x1f",
         c.purpose}
    );
    if (of == _built)
        return;
    _built = of;
    _icon->setIcon(convIcon(c));
    std::string_view title = _ctx.store().displayName(_conv);
    _title->setText(std::string(title));
    std::string meta;
    if (!c.isDirect())
        meta = c.kind == ConvKind::Private ? tr("Private channel") : tr("Public channel");
    if (!c.isDirect() && c.memberCount)
        meta += " \xC2\xB7 " + i18n::trn("%n member", "%n members", int64_t(c.memberCount));
    _meta->setText(meta);
    _meta->setVisible(!meta.empty());
    const model::Backend::About about = _ctx.backend().about(_conv);
    fill(_topic, about.topic, c.topic);
    fill(_purpose, about.purpose, c.purpose);
}

void ChannelDetails::rebuild() {
    _built.clear();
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
    _built.clear();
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
    const model::Conversation *c =
        conv < _ctx.store().conversationCount() ? &_ctx.store().conversation(conv) : nullptr;
    std::string text;
    if (c && _ctx.backend().about(conv).topic.label)
        text = _ctx.backend().aboutText(c->topic, false);
    std::replace(text.begin(), text.end(), '\n', ' ');
    text = str::trim(text);
    if (text != _built) {
        _built = text;
#ifdef MSGA_HAVE_MESSAGES
        std::vector<std::string>         images;
        std::vector<screens::LinkTarget> targets;
        screens::RichOptions             o;
        o.font  = Font::Small;
        o.color = C::TextMuted;
        auto t  = screens::richText(_ctx, text, o, &images, &targets);
        static_cast<screens::RichLabel *>(_label)->setContent(
            std::move(t), std::move(targets), std::move(images)
        );
#else
        _label->setText(text);
#endif
    }
    return !text.empty();
}

std::string TopicLine::shownText() const {
    return std::string(_label->text());
}

} // namespace shell
