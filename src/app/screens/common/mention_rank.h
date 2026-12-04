// How the composer's @ list orders people: by how a name matches what was
// typed (start of a name, a later word, inside a word), then by how much
// the viewer works with each person, as the Store shows it on any backend
// (DMs and group DMs and how recent they are, the open thread and channel,
// VIPs) plus the people picked from this list before.
#pragma once

#include "app/model/types.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#include "prim/fn.h"

namespace model {
class Store;
}

namespace screens::mention {

// ── How a name matches ──────────────────────────────────────────────────────
// Better first: a name (label, handle, real or profile name) starts with the
// query, a later word of one does ("@ferr" for Tomás Ferreira, "@okafor"
// for "Mira Okafor"), or the query is somewhere inside one.
enum class Tier : uint8_t { Start, Word, Inside, None };

// `names` is a person's names folded, one per line (FoldedUser::folded);
// `query` is folded and may hold words split by single spaces ("@mira oka",
// or "@okafor mira" for a real name kept "Last First"). Every word must
// start a word of the names; the first one decides the tier. A query that
// is one run of text matched inside a name is Inside.
Tier matchTier(std::string_view names, std::string_view query);
// The query is a whole name, or a whole word of one ("@mira" for Mira Okafor).
bool wholeWord(std::string_view names, std::string_view query);

// ── Picks remembered ────────────────────────────────────────────────────────
// How often each person (by user id) was picked from the @ list. The shell
// hands back what it saved and is told after every pick.
using Usage = std::map<std::string, int, std::less<>>;
void                    restoreUsage(Usage usage);
const Usage            &usage();
void                    notePick(std::string_view userId);
void                    setUsageObserver(prim::Fn<void(const Usage &)> fn);
// Kept to the most picked when it grows past this many people.
inline constexpr size_t kUsageMax = 400;

// ── What the open conversation says ─────────────────────────────────────────
struct Where {
    model::ConvRef                     conv    = model::kNoConv;
    model::Ts                          thread  = 0; // the open thread's root, 0 = none
    // The channel's members when known (Backend::loadMembers); a group DM's
    // come from the Store.
    const std::vector<model::UserRef> *members = nullptr;
    int64_t                            now     = 0; // epoch seconds
};

// A score per user of the Store (index = UserRef): higher ranks first among
// names that match alike.
std::vector<int> scores(const model::Store &st, const Where &where);

// ── The order ───────────────────────────────────────────────────────────────
struct Candidate {
    model::UserRef   user  = model::kNoUser;
    Tier             tier  = Tier::None;
    int              score = 0;
    std::string_view label; // folded; the last tie-break
};
// Sorts so the best `keep` come first, in order (the rest are cut).
void rank(std::vector<Candidate> &cands, size_t keep);

} // namespace screens::mention
