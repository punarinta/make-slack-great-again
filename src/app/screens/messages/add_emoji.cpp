#include "app/screens/messages/add_emoji.h"

#include "app/mrkdwn/emoji.h"
#include "app/screens/common/file_dialogs.h"
#include "app/screens/messages/emoji_picker.h"
#include "app/screens/messages/image_cache.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/mime.h"
#include "base/str.h"

#include <algorithm>
#include <memory>
#include <utility>

namespace screens {

using i18n::tr;
using ui::C;

namespace {

constexpr size_t  kMaxName      = 64;
// Far past what either service keeps (they shrink what they take): a larger
// file isn't read whole into memory to be refused after a long upload.
constexpr int64_t kMaxFileBytes = 16 << 20;

bool nameChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

class AddEmojiDialog final : public ui::Dialog {
public:
    AddEmojiDialog(Context &ctx, std::string path, PickerReturn back)
        : ui::Dialog(tr("Add emoji"), 380, Scroll::Disabled), _ctx(ctx), _path(std::move(path)),
          _back(std::move(back)) {
        ui::View *c = content();
        c->style().spacing(8);
        // The picture at the size reactions show it, and larger: a file
        // that can't be one says why instead.
        _fileProblem = emojiFileProblem(_path);
        auto *row    = c->add<ui::View>();
        row->setVisible(_fileProblem.empty());
        row->style().row().spacing(16).items(ui::Align::Center);
        for (float size : {48.f, 22.f}) {
            auto *img = row->add<CachedImage>(ctx.images, _path);
            img->setAnimated(true);
            img->setPlaceholder(C::None);
            img->style().size(size, size).noShrink();
        }
        auto *hint = row->add<ui::Label>(
            tr("How it will look in messages and reactions."), ui::Font::Small, C::FormTextMuted
        );
        hint->style().flex(1);
        // ":name:", as Slack shows it: the colons hug the name (they are
        // text, ignored when the name is read; see name()).
        _name = c->add<ui::TextField>(tr(":name:"), ui::TextField::Size::Normal);
        _name->setText(":" + emojiNameFromFile(_path) + ":");
        _name->edit().onChange = [this] {
            keepColons();
            check();
        };
        _status = c->add<ui::Label>("", ui::Font::Small, C::FormTextMuted);
        _status->setVisible(false);
        _upload = makeButton(tr("Upload"), ui::Button::Kind::Primary);
        addButtonRow(_upload, makeButton(tr("Cancel"), ui::Button::Kind::Secondary));
        _upload->onClick = [this] { upload(); };
        check();
    }

    ui::TextField *nameField() const { return _name; }
    // The field's text without the colons around it (or spaces).
    // The field stays ":name:": a colon deleted comes back, one typed is
    // dropped, and text typed outside them moves in, the caret kept where
    // it was in the name. Only rewritten when its shape broke (typing inside
    // the colons keeps the undo history).
    void           keepColons() {
        ui::TextEdit      &edit = _name->edit();
        const std::string &t    = edit.text();
        std::string        inner;
        uint32_t           caret = 0;
        for (size_t i = 0; i < t.size(); ++i) {
            if (t[i] == ':')
                continue;
            if (i < edit.caret())
                ++caret;
            inner += t[i];
        }
        const std::string want = ":" + inner + ":";
        if (t == want)
            return;
        edit.setText(want);
        edit.setSelection(1 + caret, 1 + caret);
    }
    std::string name() const {
        std::string_view t = str::trim(_name->text());
        while (!t.empty() && t.front() == ':')
            t.remove_prefix(1);
        while (!t.empty() && t.back() == ':')
            t.remove_suffix(1);
        return std::string(t);
    }

private:
    void status(std::string text, bool error) {
        _status->setText(std::move(text));
        _status->setColor(error ? C::FormError : C::FormTextMuted);
        _status->setVisible(!_status->text().empty());
        invalidateLayout();
    }
    // The name as it stands: Upload only while it can be one.
    void check() {
        if (!_fileProblem.empty()) {
            _upload->setEnabled(false);
            status(_fileProblem, true);
            return;
        }
        const std::string problem = emojiNameProblem(_ctx.store(), name());
        _upload->setEnabled(problem.empty() && !_busy);
        status(name().empty() ? std::string() : problem, true);
    }
    void upload() {
        const std::string name = this->name();
        if (_busy || !_fileProblem.empty() || !emojiNameProblem(_ctx.store(), name).empty())
            return;
        _busy = true;
        _upload->setEnabled(false);
        status(tr("Uploading\xE2\x80\xA6"), false);
        std::weak_ptr<char> alive = _alive;
        _ctx.backend().addEmoji(name, _path, [this, alive, name](bool ok, const std::string &err) {
            if (alive.expired())
                return;
            _busy = false;
            if (ok) {
                // The picker back where it was, the new emoji selected.
                ui::Window       *w     = window();
                Context          &ctx   = _ctx;
                const std::string added = name; // as uploaded
                PickerReturn      back  = std::move(_back);
                close();
                if (w && back.onPick)
                    EmojiPicker::show(*w, back.anchor, ctx, std::move(back.onPick))->search(added);
                return;
            }
            status(emojiUploadError(err), true);
            _upload->setEnabled(true);
        });
    }

    Context              &_ctx;
    std::string           _path;
    std::string           _fileProblem; // why the file can't be an emoji
    PickerReturn          _back;
    ui::TextField        *_name   = nullptr;
    ui::Label            *_status = nullptr;
    ui::Button           *_upload = nullptr;
    bool                  _busy   = false;
    std::shared_ptr<char> _alive  = std::make_shared<char>();
};

} // namespace

std::string emojiNameProblem(const model::Store &st, std::string_view name) {
    if (name.empty())
        return tr("Give it a name.");
    if (name.size() > kMaxName)
        return tr("That name is too long (64 characters at most).");
    for (char ch : name)
        if (!nameChar(ch))
            return tr("Use lowercase letters, numbers, \"-\" and \"_\" only.");
    if (st.customEmoji().count(std::string(name)) || !emoji::toUnicode(name).empty())
        return tr("That name is already taken.");
    return {};
}

std::string emojiFileProblem(std::string_view path) {
    // The kinds msga shows (WebP only where it decodes them), by the name
    // and by the bytes alike: a renamed file would upload, then show as
    // nothing.
#ifdef MSGA_GFX_WEBP
    static constexpr std::string_view kTypes[] = {
        "image/png", "image/jpeg", "image/gif", "image/webp"
    };
    const char *kinds = N_("Choose a PNG, JPEG, GIF or WebP picture.");
#else
    static constexpr std::string_view kTypes[] = {"image/png", "image/jpeg", "image/gif"};
    const char                       *kinds    = N_("Choose a PNG, JPEG or GIF picture.");
#endif
    const std::string_view named = mime::fromName(file::baseName(path));
    if (std::find(std::begin(kTypes), std::end(kTypes), named) == std::end(kTypes))
        return tr(kinds);
    if (file::size(path) > kMaxFileBytes)
        return tr("That picture is too big for an emoji. Try a smaller one.");
    std::string head;
    if (!file::readRange(path, 0, 16, &head))
        return tr("That file can't be read.");
    if (mime::sniff(head) != named)
        return tr("That file isn't the picture its name says it is.");
    return {};
}

std::string emojiNameFromFile(std::string_view path) {
    std::string_view base = file::baseName(path);
    if (const size_t dot = base.rfind('.'); dot != std::string_view::npos && dot > 0)
        base = base.substr(0, dot);
    std::string out;
    for (char ch : base) {
        if (ch >= 'A' && ch <= 'Z')
            ch = char(ch - 'A' + 'a');
        else if (ch == ' ')
            ch = '-';
        if (nameChar(ch) && out.size() < kMaxName)
            out += ch;
    }
    return out;
}

std::string emojiUploadError(std::string_view err) {
    // Slack's codes ("error_name_taken") and Mattermost's ids
    // ("api.emoji.create.too_large.app_error") by what they mean.
    const auto has = [err](std::string_view part) {
        return err.find(part) != std::string_view::npos;
    };
    if (err == "file_unreadable")
        return tr("That file can't be read.");
    if (has("too_large") || has("too_big"))
        return tr("That picture is too big for an emoji. Try a smaller one.");
    if (has("name_taken") || has("duplicate") || has("exists"))
        return tr("That name is already taken.");
#ifdef MSGA_MULTIBACKEND
    if (has("emoji.disabled")) // Mattermost's EnableCustomEmoji off
        return tr("Custom emoji are turned off on this server.");
#endif
    if (has("permission") || has("not_allowed") || has("restricted"))
        return tr("You don't have permission to add emoji in this workspace.");
    if (has("image"))
        return tr("That picture can't be used as an emoji. Try a PNG, JPEG or GIF.");
    if (has("name"))
        return tr("Use lowercase letters, numbers, \"-\" and \"_\" only.");
    return i18n::arg(tr("Could not add the emoji: %1"), std::string(err));
}

ui::Popup *showAddEmojiDialog(Context &ctx, ui::Window &w, std::string path, PickerReturn back) {
    auto *raw = static_cast<AddEmojiDialog *>(
        w.showPopup(std::make_unique<AddEmojiDialog>(ctx, std::move(path), std::move(back)))
    );
    // The name between its colons selected, to type over.
    ui::TextEdit &edit = raw->nameField()->edit();
    edit.focus();
    const uint32_t n = uint32_t(raw->name().size());
    edit.setSelection(1, 1 + n);
    return raw;
}

void showAddEmoji(Context &ctx, ui::Window &w, PickerReturn back) {
    plat::FileDialogDesc d;
    d.mode  = plat::FileDialogDesc::Mode::Open;
    d.title = tr("Choose a picture for the emoji");
#ifdef MSGA_GFX_WEBP
    d.filters = {{tr("Images"), {"*.png", "*.jpg", "*.jpeg", "*.gif", "*.webp"}}};
#else
    d.filters = {{tr("Images"), {"*.png", "*.jpg", "*.jpeg", "*.gif"}}};
#endif
    ui::Window *win = &w;
    fileDialog(ctx, std::move(d), [&ctx, win, back](std::vector<std::string> paths) {
        if (!paths.empty())
            showAddEmojiDialog(ctx, *win, std::move(paths[0]), back);
    });
}

} // namespace screens
