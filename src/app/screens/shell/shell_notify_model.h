// Pure functions of model::Store, no ui:: dependency — so Shell's
// notification rules are testable without a live Shell widget.
#pragma once

#include "model/store.h"

#include <cstdint>

namespace shell {

// A huddle's start notifies once: Settings and the workspace allow it, the
// backend supports huddles, the conversation isn't muted or "Nothing", I'm
// not already a participant, and a channel only on "All new posts" (a DM
// always, once past those). Dedup (once per huddle, not per Meta) and
// whether the open conversation's own banner already says it are the
// caller's -- this is just whether a notification would ever be due.
bool shouldNotifyHuddleStart(
    const model::Conversation &c,
    model::NotifyLevel         level,
    bool                       notificationsEnabled,
    bool                       notifyHuddlesEnabled,
    bool                       workspaceMuted,
    bool                       huddlesCapability,
    model::UserRef             me
);

// Settings::notifyOnceUntilRead: a read that never reaches us (another
// client, a lost event) silences a conversation for at most this long.
constexpr int64_t kNotifyOnceExpirySecs = 3600;

// A hold on repeat alerts for a spot lifts once the alerted message's ts is
// itself covered by a read up to upTo (a conversation's lastRead, or a
// thread's own ThreadRead cursor).
bool isAlertCoveredByRead(model::Ts entryTs, model::Ts upTo);

// Caller must filter out a same-message re-entry first (e.g. a deferred
// re-notify) -- that's continuing the claim, not a repeat.
bool shouldSuppressRepeatAlert(
    bool      hasEntry,
    model::Ts entryTs,
    int64_t   entryAt,
    int64_t   nowSecs,
    model::Ts conversationLastRead,
    bool      isThread
);

} // namespace shell
