// Pure functions for the AI editor's preset-default round trip, no ui::
// dependency -- so saveAiEditor's write side and modelOf's read side stay
// each other's inverse without eyeballing it.
#pragma once

#include <string>

namespace settings {

// What to store for a typed field against its preset default: "" when it
// equals the default (so a later change to the preset's default is picked
// up on read), the typed value otherwise.
std::string normalizeAgainstDefault(const std::string &typed, const std::string &defaultValue);

// The inverse: what a stored field (possibly "") reads back as, given the
// field's current default.
std::string expandAgainstDefault(const std::string &stored, const std::string &defaultValue);

} // namespace settings
