// What a channel says about itself (Backend::about: Slack's topic and
// description, Mattermost's header and purpose):
//  - ChannelDetails, a panel in the thread's place beside the messages: the
//    channel's name, kind and members, the two texts with their links, and
//    Edit, which turns them and the name into fields. The service may refuse a change
//    (msga doesn't know who may make one): the panel says why, the text kept.
//  - TopicLine, the topic on one line under the conversation's title.
#pragma once

#include "screens/common/context.h"
#include "ui/ui.h"

#include "prim/fn.h"
#include <array>
#include <memory>
#include <string>
#include <unordered_map>

namespace shell {

class GlyphButton;

class ChannelDetails final : public ui::View {
public:
    explicit ChannelDetails(screens::Context &ctx);

    // Shows `conv`; an edit left there before goes on. Another one's edit
    // under way is kept for it.
    void           show(model::ConvRef conv);
    void           refresh();      // re-read the Store
    void           usersChanged(); // names in the texts may have come
    void           rebuild();      // the text size or the like changed
    void           leave();        // closing: an edit under way is kept
    void           clear();        // the workspace is going away: so are its edits
    model::ConvRef conv() const { return _conv; }
    // Over the messages: a back arrow in the header leads back to them.
    void           setCovering(bool on);
    // Where Tab lands coming from another pane.
    ui::View      *tabStop() const;

    prim::Fn<void()>                           onClose;
    prim::Fn<void(const std::string &message)> onError; // a refusal once it has moved on

    bool               editing() const { return _form->visible(); }
    void               edit();
    void               cancel();
    void               save();
    ui::TextField     &nameField() const { return *_name.field; }
    ui::TextField     &topicField() const { return *_topic.field; }
    ui::TextField     &purposeField() const { return *_purpose.field; }
    const std::string &errorText() const { return _error->text(); }

private:
    // One of the texts, as shown and as edited (the name only edited here:
    // it is the panel's title).
    struct Part {
        ui::View      *shown = nullptr, *body = nullptr, *form = nullptr;
        ui::Label     *title = nullptr, *formTitle = nullptr;
        ui::TextField *field = nullptr;
        std::string    raw;   // what `body` shows, as the Store has it
        std::string    names; // of the people it mentions
        std::string    was;   // the field's text when the edit began
    };
    struct Kept {
        std::string text, was;
    };
    using Edit = std::array<Kept, 3>; // as _parts
    void        addShown(Part &part);
    void        addForm(Part &part, int lines);
    void        fill(Part &part, const std::string &raw);
    void        showForm(bool on);
    void        setSaving(bool on);
    void        stash();
    Edit        kept() const;
    std::string now(const Part &part) const; // the Store's, as edited
    void        settle(Part &part) const;

    screens::Context                     &_ctx;
    ui::View                             *_view = nullptr, *_form = nullptr;
    ui::IconView                         *_icon  = nullptr;
    ui::Label                            *_title = nullptr, *_meta = nullptr, *_error = nullptr;
    GlyphButton                          *_back = nullptr, *_close = nullptr;
    ui::Button                           *_edit = nullptr, *_save = nullptr;
    Part                                  _name, _topic, _purpose;
    Part *const                           _parts[3] = {&_name, &_topic, &_purpose};
    model::ConvKind                       _kind     = model::ConvKind::Channel; // as shown…
    uint32_t                              _members  = 0;
    bool                                  _stale    = true; // …unless nothing is yet
    std::unordered_map<std::string, Edit> _edits;           // by conversation id
    model::ConvRef                        _conv   = model::kNoConv;
    bool                                  _saving = false;
    std::shared_ptr<char>                 _alive  = std::make_shared<char>(0);
};

class TopicLine final : public ui::Clickable {
public:
    explicit TopicLine(screens::Context &ctx);
    // Shows `conv`'s topic; false: it has none (or no such thing).
    bool        setTopic(model::ConvRef conv);
    void        rebuild() { _conv = model::kNoConv; } // the next setTopic builds it again
    void        usersChanged();                       // a name in it may have come
    std::string shownText() const;

private:
    screens::Context &_ctx;
    void              build();
    ui::Label        *_label = nullptr;
    model::ConvRef    _conv  = model::kNoConv;
    std::string       _raw, _names; // what it shows, as ChannelDetails::Part's
};

} // namespace shell
