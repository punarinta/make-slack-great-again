// "Add emoji": a picture from disk added as one of the workspace's custom
// emoji (Backend::addEmoji), from the emoji picker's bottom bar. The
// picture is chosen first, then a small dialog names it (prefilled from the
// file's name), shows it at message size and uploads it.
#pragma once

#include "app/screens/messages/context_fwd.h"

#include <string>
#include <string_view>

namespace screens {

// Why `name` can't be a new custom emoji, or "" when it can: the names both
// services accept (1–64 of a–z, 0–9, "-" and "_"), and not one this
// workspace or the standard set has already.
std::string emojiNameProblem(const model::Store &st, std::string_view name);
// A file's name as an emoji name: the base name without its extension, lower
// case, spaces made "-", other characters dropped, at most 64 long.
std::string emojiNameFromFile(std::string_view path);

// The file chooser, then the naming dialog over `w`.
void       showAddEmoji(Context &ctx, ui::Window &w);
// The naming dialog alone, for the picture at `path` (tests).
ui::Popup *showAddEmojiDialog(Context &ctx, ui::Window &w, std::string path);

} // namespace screens
