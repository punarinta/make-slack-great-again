#include "app/screens/common/user_search.h"

#include "app/model/store.h"
#include "base/str.h"
#include "base/utf8.h"

namespace screens {

std::string userSearchKey(const model::User &u, bool withTitle) {
    // Whichever names the label isn't (Settings → Names) match as well.
    std::string key(u.label());
    for (const std::string *n : {&u.realName, &u.profileName})
        if (!n->empty() && *n != u.label())
            key = str::concat({key, " ", *n});
    key =
        withTitle ? str::concat({key, " ", u.name, " ", u.title}) : str::concat({key, " ", u.name});
    return utf8::foldCase(key);
}

const FoldedUser &PeopleIndex::folded(const model::Store &st, model::UserRef u) {
    if (_store != &st) { // another workspace: its revisions are its own
        _users.clear();
        _store = &st;
    }
    if (_users.size() < st.userCount())
        _users.resize(st.userCount());
    FoldedUser        &f    = _users[u];
    const model::User &user = st.user(u);
    // Both names match whichever one shows (Settings → Names).
    if (const uint64_t rev = st.userRevision(u); f.rev != rev || f.id != user.id) {
        f.rev      = rev; // new or changed
        f.id       = user.id;
        f.folded   = utf8::foldCase(user.label());
        f.labelEnd = uint32_t(f.folded.size());
        f.folded += '\n';
        f.folded += utf8::foldCase(user.name);
        f.nameEnd = uint32_t(f.folded.size());
        f.folded += '\n';
        f.folded += utf8::foldCase(str::concat({user.realName, "\n", user.profileName}));
        ++_folds;
    }
    return f;
}

} // namespace screens
