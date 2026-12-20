#include "app/mattermost/status_poll.h"

#include <algorithm>

namespace mattermost {

std::vector<model::UserRef>
statusPollUsers(const model::Store &s, model::ConvRef open, size_t recent) {
    std::vector<model::UserRef> out;
    auto                        add = [&](model::UserRef u) {
        if (u < s.userCount() && !s.user(u).id.empty() &&
            std::find(out.begin(), out.end(), u) == out.end())
            out.push_back(u);
    };
    for (model::ConvRef c = 0; c < s.conversationCount(); ++c) {
        const model::Conversation &x = s.conversation(c);
        if (x.kind == model::ConvKind::Dm && x.member)
            add(x.dmUser);
    }
    if (open < s.conversationCount()) {
        const std::vector<model::Message> &m = s.conversation(open).messages;
        for (size_t i = m.size() - std::min(m.size(), recent); i < m.size(); ++i)
            if (m[i].user != s.me)
                add(m[i].user);
    }
    add(s.me);
    return out;
}

} // namespace mattermost
