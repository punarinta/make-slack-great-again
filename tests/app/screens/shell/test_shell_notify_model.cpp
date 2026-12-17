#include "app/model/store.h"
#include "screens/shell/shell_notify_model.h"
#include "support/test.h"

using namespace model;
using namespace shell;

namespace {

ConvRef addChannel(Store &s, bool member = true) {
    Conversation c;
    c.id           = "C1";
    c.kind         = ConvKind::Channel;
    c.member       = member;
    c.huddleActive = true;
    return s.addConversation(std::move(c));
}

ConvRef addDm(Store &s, UserRef peer) {
    Conversation c;
    c.id           = "D1";
    c.kind         = ConvKind::Dm;
    c.dmUser       = peer;
    c.member       = true;
    c.huddleActive = true;
    return s.addConversation(std::move(c));
}

} // namespace

TEST("shell_notify_model: shouldNotifyHuddleStart -- Settings, workspace and backend gates") {
    Store       s;
    ConvRef     c  = addChannel(s);
    const auto &cv = s.conversation(c);

    CHECK(!shouldNotifyHuddleStart(cv, NotifyLevel::All, false, true, false, true, kNoUser));
    CHECK(!shouldNotifyHuddleStart(cv, NotifyLevel::All, true, false, false, true, kNoUser));
    CHECK(!shouldNotifyHuddleStart(cv, NotifyLevel::All, true, true, true, true, kNoUser));
    CHECK(!shouldNotifyHuddleStart(cv, NotifyLevel::All, true, true, false, false, kNoUser));
    CHECK(shouldNotifyHuddleStart(cv, NotifyLevel::All, true, true, false, true, kNoUser));
}

TEST("shell_notify_model: shouldNotifyHuddleStart -- not a member, muted, or Nothing") {
    Store   s;
    ConvRef left = addChannel(s, false);
    CHECK(!shouldNotifyHuddleStart(
        s.conversation(left), NotifyLevel::All, true, true, false, true, kNoUser
    ));

    ConvRef nothing = addChannel(s);
    CHECK(!shouldNotifyHuddleStart(
        s.conversation(nothing), NotifyLevel::Nothing, true, true, false, true, kNoUser
    ));
}

TEST("shell_notify_model: shouldNotifyHuddleStart -- never for a huddle I'm already in") {
    Store   s;
    ConvRef c = addChannel(s);
    User    meUser;
    meUser.id                            = "U1";
    UserRef me                           = s.addUser(meUser);
    s.conversation(c).huddleParticipants = {me};
    CHECK(
        !shouldNotifyHuddleStart(s.conversation(c), NotifyLevel::All, true, true, false, true, me)
    );
    // Someone else's huddle, I'm not in it: still notifies.
    User otherUser;
    otherUser.id  = "U2";
    UserRef other = s.addUser(otherUser);
    CHECK(
        shouldNotifyHuddleStart(s.conversation(c), NotifyLevel::All, true, true, false, true, other)
    );
}

TEST("shell_notify_model: shouldNotifyHuddleStart -- a channel only on \"All new posts\"") {
    Store   s;
    ConvRef chan = addChannel(s);
    CHECK(!shouldNotifyHuddleStart(
        s.conversation(chan), NotifyLevel::Mentions, true, true, false, true, kNoUser
    ));
    CHECK(shouldNotifyHuddleStart(
        s.conversation(chan), NotifyLevel::All, true, true, false, true, kNoUser
    ));

    // A DM notifies regardless of level, once past the filters above.
    UserRef peer = s.addUser({});
    ConvRef dm   = addDm(s, peer);
    CHECK(shouldNotifyHuddleStart(
        s.conversation(dm), NotifyLevel::Mentions, true, true, false, true, kNoUser
    ));
}

TEST("shell_notify_model: shouldSuppressRepeatAlert -- first alert, no entry yet") {
    CHECK(!shouldSuppressRepeatAlert(false, 0, 0, 1000, 0, false));
}

TEST("shell_notify_model: shouldSuppressRepeatAlert -- repeat suppressed while unread and fresh") {
    CHECK(shouldSuppressRepeatAlert(true, 100, 1000, 1000, 0, false));
}

TEST("shell_notify_model: shouldSuppressRepeatAlert -- repeat allowed once the spot is read") {
    // conversationLastRead >= the alerted message's ts.
    CHECK(!shouldSuppressRepeatAlert(true, 100, 1000, 1000, 100, false));
    CHECK(!shouldSuppressRepeatAlert(true, 100, 1000, 1000, 150, false));
}

TEST("shell_notify_model: shouldSuppressRepeatAlert -- repeat allowed once stale") {
    CHECK(!shouldSuppressRepeatAlert(true, 100, 1000, 1000 + kNotifyOnceExpirySecs, 0, false));
    // Not stale yet, one second short: still suppressed.
    CHECK(shouldSuppressRepeatAlert(true, 100, 1000, 1000 + kNotifyOnceExpirySecs - 1, 0, false));
    // Read and stale at once: still not suppressed (read alone is enough).
    CHECK(!shouldSuppressRepeatAlert(true, 100, 1000, 1000 + kNotifyOnceExpirySecs, 100, false));
}

TEST("shell_notify_model: shouldSuppressRepeatAlert -- a thread ignores conversation lastRead") {
    // A thread's hold only lifts via withdrawRead's own ThreadRead check
    // (isAlertCoveredByRead), never via the conversation's lastRead: "read"
    // is never true for a thread here, so only staleness can let it through.
    CHECK(shouldSuppressRepeatAlert(true, 100, 1000, 1000, 1000, true));
    CHECK(!shouldSuppressRepeatAlert(true, 100, 1000, 1000 + kNotifyOnceExpirySecs, 1000, true));
}

TEST("shell_notify_model: shouldSuppressRepeatAlert -- clock stepping back stays suppressed") {
    // entryAt in the future of nowSecs (wall clock moved backward): the
    // staleness subtraction goes negative, never >= the expiry, so this
    // behaves like "fresh", not an immediate expiry.
    CHECK(shouldSuppressRepeatAlert(true, 100, 2000, 1000, 0, false));
}

TEST("shell_notify_model: isAlertCoveredByRead -- covered once upTo reaches the alerted ts") {
    CHECK(!isAlertCoveredByRead(100, 99));
    CHECK(isAlertCoveredByRead(100, 100));
    CHECK(isAlertCoveredByRead(100, 150));
}
