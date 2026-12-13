// "Add emoji": a picture from disk added as one of the workspace's custom
// emoji (Backend::addEmoji), from the emoji picker's bottom bar. The
// picture is chosen first, then a small dialog names it (prefilled from the
// file's name), shows it at message size and uploads it.
#pragma once

#include "app/screens/messages/context_fwd.h"

#include <string>
#include <string_view>
#include "prim/fn.h"

namespace screens {

// Why the file at `path` can't be an emoji ("" when it can): a kind msga
// shows (PNG, JPEG, GIF; WebP where it decodes them), its bytes what its
// name says.
std::string emojiFileProblem(std::string_view path);

// Why `name` can't be a new custom emoji, or "" when it can: the names both
// services accept (1–64 of a–z, 0–9, "-" and "_"), and not one this
// workspace or the standard set has already.
std::string emojiNameProblem(const model::Store &st, std::string_view name);
// A file's name as an emoji name: the base name without its extension, lower
// case, spaces made "-", other characters dropped, at most 64 long.
std::string emojiNameFromFile(std::string_view path);
// A refusal from addEmoji in words: Slack's error codes and Mattermost's
// error ids by what they mean (too big, name taken, no permission…), else
// the raw error.
std::string emojiUploadError(std::string_view err);

// Where the emoji picker came from, to bring it back once the emoji is
// added: its anchor and what a pick does (react to the message, insert into
// the composer). No onPick: it isn't brought back.
struct PickerReturn {
    ui::RectF                                    anchor;
    prim::Fn<void(const std::string &shortcode)> onPick;
};

// The file chooser, then the naming dialog over `w`; once added, the picker
// opens again as `back` says with the new emoji selected, to be picked.
void showAddEmoji(Context &ctx, ui::Window &w, PickerReturn back = {});
// The naming dialog alone, for the picture at `path` (tests).
ui::Popup *
showAddEmojiDialog(Context &ctx, ui::Window &w, std::string path, PickerReturn back = {});

} // namespace screens
