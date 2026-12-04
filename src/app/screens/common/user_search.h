// What a people search matches: a person's label (the display name, else
// the handle), their other name (full or display: whichever doesn't
// show) and handle, optionally the job title, folded once so each
// keystroke only compares (utf8::containsPrefolded).
#pragma once

#include "app/model/types.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace model {
class Store;
}

namespace screens {

// "label[ other name] handle[ title]", folded.
std::string userSearchKey(const model::User &u, bool withTitle = false);

// A user's names folded for the people pickers (the composer's @, the
// forward and workflow pickers): "label\nname\nreal name\nprofile name" in
// one buffer, so one utf8::containsPrefolded looks at all four (a query is
// a word: a match never spans two of them).
struct FoldedUser {
    uint64_t    rev = ~uint64_t(0); // the userRevision it was folded at; none yet
    std::string id, folded;
    uint32_t    labelEnd = 0, nameEnd = 0;

    std::string_view label() const { return std::string_view(folded).substr(0, labelEnd); }
    std::string_view name() const {
        return std::string_view(folded).substr(labelEnd + 1, nameEnd - labelEnd - 1);
    }
};

// One FoldedUser per user of the open Store, shared by every picker
// (screens::Context::people): an entry refolds only when its user changed
// (Store::userRevision; the id guards a slot reused by another user), and
// all of them for another Store.
class PeopleIndex {
public:
    const FoldedUser &folded(const model::Store &st, model::UserRef u);
    size_t            folds() const { return _folds; } // tests: entries folded so far

private:
    std::vector<FoldedUser> _users;
    const model::Store     *_store = nullptr;
    size_t                  _folds = 0;
};

} // namespace screens
