#include "app/model/store.h"
#include "screens/shell/teammate_page_model.h"
#include "support/test.h"

using namespace model;
using namespace shell;

namespace {

ConvRef addDm(Store &s, UserRef peer, bool member = true) {
    Conversation c;
    c.id     = "D1";
    c.kind   = ConvKind::Dm;
    c.dmUser = peer;
    c.member = member;
    return s.addConversation(std::move(c));
}

} // namespace

TEST("teammate_page_model: isTeammateConversation -- a matching DM is included") {
    Store   s;
    UserRef peer = s.addUser({});
    ConvRef c    = addDm(s, peer);
    CHECK(isTeammateConversation(s, c, "mate-1", "mate-1"));
}

TEST("teammate_page_model: isTeammateConversation -- not a member") {
    Store   s;
    UserRef peer = s.addUser({});
    ConvRef c    = addDm(s, peer, false);
    CHECK(!isTeammateConversation(s, c, "mate-1", "mate-1"));
}

TEST("teammate_page_model: isTeammateConversation -- not a DM") {
    Store        s;
    Conversation c;
    c.id       = "C1";
    c.kind     = ConvKind::Channel;
    c.member   = true;
    ConvRef cr = s.addConversation(std::move(c));
    CHECK(!isTeammateConversation(s, cr, "mate-1", "mate-1"));
}

TEST("teammate_page_model: isTeammateConversation -- dmUser out of range") {
    Store s;
    s.addUser({}); // userCount() == 1
    Conversation c;
    c.id       = "D1";
    c.kind     = ConvKind::Dm;
    c.dmUser   = 5; // out of range
    c.member   = true;
    ConvRef cr = s.addConversation(std::move(c));
    CHECK(!isTeammateConversation(s, cr, "mate-1", "mate-1"));
}

TEST("teammate_page_model: isTeammateConversation -- agent-session role for a different teammate") {
    Store   s;
    UserRef peer = s.addUser({});
    ConvRef c    = addDm(s, peer);
    CHECK(!isTeammateConversation(s, c, "mate-1", "mate-2"));
}
