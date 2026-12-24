#include "app/screens/common/mention_rank.h"

#include "app/model/store.h"
#include "base/utf8.h"

#include <algorithm>
#include <limits>
#include <tuple>
#include "prim/fn.h"
#include "prim/sort.h"

namespace screens::mention {

namespace {

// Where a new word of a name starts: after a blank or the marks handles
// join words with ("mira.okafor", "deploy_bot", "Jean-Luc").
bool isSep(char c) {
    return c == ' ' || c == '.' || c == '_' || c == '-' || c == '\t';
}

template <class F>
void forEachLine(std::string_view names, F fn) {
    size_t from = 0;
    while (from <= names.size()) {
        const size_t nl = std::min(names.find('\n', from), names.size());
        if (nl > from && fn(names.substr(from, nl - from)))
            return;
        from = nl + 1;
    }
}

// How one word (or a whole multi-word query run) matches the names.
Tier tierOf(std::string_view names, std::string_view q) {
    Tier best = Tier::None;
    forEachLine(names, [&](std::string_view line) {
        if (line.starts_with(q)) {
            best = Tier::Start;
            return true;
        }
        for (size_t i = 1; i + q.size() <= line.size(); ++i)
            if (isSep(line[i - 1]) && !isSep(line[i]) && line.substr(i).starts_with(q)) {
                best = Tier::Word;
                break;
            }
        return false;
    });
    if (best == Tier::None && utf8::containsPrefolded(names, q))
        best = Tier::Inside;
    return best;
}

std::vector<std::string_view> words(std::string_view q) {
    std::vector<std::string_view> out;
    size_t                        from = 0;
    while (from < q.size()) {
        const size_t sp = std::min(q.find(' ', from), q.size());
        if (sp > from)
            out.push_back(q.substr(from, sp - from));
        from = sp + 1;
    }
    return out;
}

// ── Picks ───────────────────────────────────────────────────────────────────

Usage &picks() {
    static Usage u;
    return u;
}
prim::Fn<void(const Usage &)> &observer() {
    static prim::Fn<void(const Usage &)> fn;
    return fn;
}

// Drops the least picked until `u` fits (ties: whichever sorts last).
void trim(Usage &u) {
    if (u.size() <= kUsageMax)
        return;
    std::vector<std::pair<int, std::string>> by;
    by.reserve(u.size());
    for (const auto &[id, n] : u)
        by.emplace_back(n, id);
    std::nth_element(by.begin(), by.begin() + kUsageMax, by.end(), [](auto &a, auto &b) {
        return a.first > b.first || (a.first == b.first && a.second < b.second);
    });
    for (size_t i = kUsageMax; i < by.size(); ++i)
        u.erase(by[i].second);
}

// ── Scores ──────────────────────────────────────────────────────────────────
// Weights: a DM today outweighs a channel membership; being in the open
// thread outweighs both; a person picked often keeps rising with it.

int recencyScore(int64_t ageSecs) {
    if (ageSecs < 0)
        ageSecs = 0;
    if (ageSecs < 2 * 3600)
        return 60;
    if (ageSecs < 86400)
        return 45;
    if (ageSecs < 7 * 86400)
        return 30;
    if (ageSecs < 30 * 86400)
        return 15;
    if (ageSecs < 90 * 86400)
        return 6;
    return 2; // a DM at all
}

constexpr int    kPerPick   = 8; // up to kMaxPicks of them count
constexpr int    kMaxPicks  = 10;
constexpr int    kInThread  = 50; // wrote the open thread's root or a reply
constexpr int    kSpoke     = 20; // wrote here lately (the loaded history's tail)
constexpr int    kMember    = 15; // a member of the open channel
constexpr int    kVip       = 15;
constexpr int    kActive    = 2;
constexpr int    kBot       = -10;
constexpr int    kMe        = -100; // mentioning yourself is rare
constexpr size_t kSpokeTail = 100;

} // namespace

Tier matchTier(std::string_view names, std::string_view query) {
    if (query.empty())
        return Tier::Start;
    if (query.find(' ') == std::string_view::npos) // one word: the usual, no split
        return tierOf(names, query);
    const std::vector<std::string_view> ws = words(query);
    if (ws.empty())
        return Tier::Start;
    if (ws.size() == 1)
        return tierOf(names, ws[0]);
    // The words as typed, as one run ("mira oka" in "mira okafor").
    std::string run;
    for (std::string_view w : ws)
        run.append(run.empty() ? "" : " ").append(w);
    const Tier whole = tierOf(names, run);
    if (whole == Tier::Start || whole == Tier::Word)
        return whole;
    // Each word starting a word somewhere ("okafor mira", "pavel iv" for a
    // real name kept "Ivanov Pavel").
    const Tier first = tierOf(names, ws[0]);
    bool       all   = first == Tier::Start || first == Tier::Word;
    for (size_t i = 1; all && i < ws.size(); ++i) {
        const Tier t = tierOf(names, ws[i]);
        all          = t == Tier::Start || t == Tier::Word;
    }
    if (all)
        return first;
    return whole == Tier::Inside ? Tier::Inside : Tier::None;
}

bool wholeWord(std::string_view names, std::string_view query) {
    if (query.empty())
        return false;
    bool hit = false;
    forEachLine(names, [&](std::string_view line) {
        for (size_t at = line.find(query); at != std::string_view::npos;
             at        = line.find(query, at + 1)) {
            const size_t end = at + query.size();
            if ((at == 0 || isSep(line[at - 1])) && (end == line.size() || isSep(line[end]))) {
                hit = true;
                return true;
            }
        }
        return false;
    });
    return hit;
}

void restoreUsage(Usage u) {
    for (auto it = u.begin(); it != u.end();)
        it = it->first.empty() || it->second <= 0 ? u.erase(it) : std::next(it);
    trim(u);
    picks() = std::move(u);
}

const Usage &usage() {
    return picks();
}

void notePick(std::string_view userId) {
    if (userId.empty())
        return;
    Usage &u = picks();
    int   &n = u[std::string(userId)];
    if (n < std::numeric_limits<int>::max())
        ++n;
    trim(u);
    if (observer())
        observer()(u);
}

void setUsageObserver(prim::Fn<void(const Usage &)> fn) {
    observer() = std::move(fn);
}

std::vector<int> scores(const model::Store &st, const Where &where) {
    const size_t     n = st.userCount();
    std::vector<int> s(n, 0);
    const auto       add = [&](model::UserRef u, int v) {
        if (u < n)
            s[u] += v;
    };
    // DMs and group DMs: how recently anyone wrote in them. One DM per
    // person counts (the newest, should there be two).
    std::vector<int> dm(n, 0), group(n, 0);
    for (model::ConvRef c = 0; c < st.conversationCount(); ++c) {
        const model::Conversation &cv = st.conversation(c);
        if (!cv.isDirect())
            continue;
        const int r = cv.latest ? recencyScore(where.now - model::tsSecs(cv.latest)) : 2;
        if (cv.kind == model::ConvKind::Dm) {
            if (cv.dmUser < n)
                dm[cv.dmUser] = std::max(dm[cv.dmUser], r);
        } else {
            for (model::UserRef u : cv.members)
                if (u < n)
                    group[u] = std::max(group[u], r / 2);
        }
    }
    for (size_t u = 0; u < n; ++u)
        s[u] += std::max(dm[u], group[u]);

    if (where.conv < st.conversationCount()) {
        const model::Conversation &cv = st.conversation(where.conv);
        // Who wrote here lately.
        std::vector<bool>          spoke(n, false);
        const size_t from = cv.messages.size() > kSpokeTail ? cv.messages.size() - kSpokeTail : 0;
        for (size_t i = from; i < cv.messages.size(); ++i)
            if (const model::UserRef u = cv.messages[i].user; u < n)
                spoke[u] = true;
        for (size_t u = 0; u < n; ++u)
            if (spoke[u])
                s[u] += kSpoke;
        // The open thread: its root's author and everyone who replied.
        if (where.thread) {
            std::vector<bool> in(n, false);
            if (const model::Message *root = st.findMessage(where.conv, where.thread)) {
                if (root->user < n)
                    in[root->user] = true;
                for (model::UserRef u : root->replyUsers)
                    if (u < n)
                        in[u] = true;
            }
            if (const auto *rs = st.replies(where.conv, where.thread))
                for (const model::Message &m : *rs)
                    if (m.user < n)
                        in[m.user] = true;
            for (size_t u = 0; u < n; ++u)
                if (in[u])
                    s[u] += kInThread;
        }
        // Members: the channel's as loaded, a group DM's as the Store has them.
        const std::vector<model::UserRef> *members =
            cv.kind == model::ConvKind::Group ? &cv.members : where.members;
        if (members)
            for (model::UserRef u : *members)
                add(u, kMember);
    }

    const Usage &p = picks();
    for (size_t u = 0; u < n; ++u) {
        const model::User &user = st.user(model::UserRef(u));
        if (!p.empty())
            if (auto it = p.find(std::string_view(user.id)); it != p.end())
                s[u] += kPerPick * std::min(it->second, kMaxPicks);
        if (user.vip)
            s[u] += kVip;
        if (user.active && !user.bot)
            s[u] += kActive;
        if (user.bot)
            s[u] += kBot;
    }
    add(st.me, kMe);
    return s;
}

void rank(std::vector<Candidate> &cands, size_t keep) {
    const auto better = [](const Candidate &a, const Candidate &b) {
        return std::tuple(a.tier, -a.score, a.label, a.user) <
               std::tuple(b.tier, -b.score, b.label, b.user);
    };
    if (cands.size() > keep) {
        std::partial_sort(cands.begin(), cands.begin() + ptrdiff_t(keep), cands.end(), better);
        cands.resize(keep);
    } else {
        prim::sort(cands.begin(), cands.end(), better);
    }
}

} // namespace screens::mention
