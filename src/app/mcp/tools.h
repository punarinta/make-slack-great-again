// The MCP tool table: one row per tool (name, title, description, JSON schema,
// gate group), the accessors the server reads, and the read handlers.
//
// Dispatch is asynchronous: an API-backed tool starts a Slack call and reports
// its result through `Ctx::done` later, while a directory read calls `done`
// inline. The server owns the reply and hands it to `call`.
#pragma once

#include "app/mcp/workspaces.h"
#include "base/json.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace net {
class Client;
}
namespace plat {
class App;
}
namespace mcp {
class Gates;
}

namespace mcp::tools {

// One tool. `gate` is "" for a read-only tool; otherwise the gate group key
// ("add-message", "reaction", "mark", "attachment", "channel-membership",
// "usergroups-write", "saved-write"). `schema` is the inputSchema object
// without the `workspace` property, which schemaJson adds.
struct Row {
    const char *name;
    const char *title;
    const char *description;
    const char *schema;
    const char *gate;
};

// The whole table, in advertised order; *count gets its length.
const Row *table(size_t *count);
// The row named `name`, or null.
const Row *find(std::string_view name);

// The names of the read-only tools (gate == "").
std::vector<std::string> readToolNames();

// The tools/list result: {"tools":[…]} with each row's name, title,
// description, inputSchema and annotations. Rows whose gate is off are
// dropped, so the advertised surface matches what the server will run.
std::string schemaJson(const Gates &gates);

// The canonical channel id a gated tool targets, for the server's channel
// policy check: the `channel_id` argument resolved through the live directory
// (#name/@user → C…/D…/G…). "" when the tool carries no channel argument or it
// cannot be resolved (the handler then reports the unknown channel).
std::string gatedChannelId(const model::Store *store, const json::Value &args);

// The tools/call result envelopes.
std::string successResult(std::string_view text);
std::string errorResult(std::string_view msg);

// Everything a handler needs. Async callbacks and multi-step chains must check
// `alive()` before touching `workspace.store`, `workspace.auth`, `app` or
// `client`. `done` receives the tools/call `result` object at most once,
// possibly after `call` returned.
struct Ctx {
    plat::App                               *app    = nullptr;
    net::Client                             *client = nullptr;
    Workspace                                workspace; // a copy: find()'s is scratch
    // The gates the server was built with; null = no gating configured (tests,
    // and the pre-settings default), so every tool runs. A handler checks this
    // itself too: the server refuses a disabled tool before
    // dispatch, and the handler refuses it again if called directly.
    const Gates                             *gates = nullptr;
    std::shared_ptr<const std::atomic<bool>> serverAlive;
    std::shared_ptr<const std::atomic<bool>> cancelled;
    std::function<void(std::string)>         done;

    bool alive() const {
        if (!workspace.isAlive())
            return false;
        if (serverAlive && !serverAlive->load(std::memory_order_acquire))
            return false;
        if (cancelled && cancelled->load(std::memory_order_acquire))
            return false;
        return true;
    }
};

// Dispatches `name` with `args`. An unknown name, a missing workspace or bad
// arguments are reported through `ctx.done` as an error result; `call` never
// throws and never returns a JSON-RPC error. The `args` value only needs to
// stay valid for the duration of the call.
void call(Ctx &ctx, std::string_view name, const json::Value &args);

// list_workspaces' CSV body (key,team_id,slug,name,active), quoted per RFC
// 4180 so a name with a comma cannot shift columns.
std::string workspacesCsv(const std::vector<Workspace> &all);

// The resources/list result: {"resources":[…]} with a text/csv channel and
// user directory resource for every slug (slack://<slug>/channels and
// slack://<slug>/users).
std::string resourcesJson(const std::vector<std::string> &slugs);

// resources/read for `kind` ("channels" or "users"): the same CSV as
// channels_list (every channel type) or users_search (every user), reported
// through `done` as (csv, err) — `err` set and `csv` empty on failure. May
// complete after a Slack call, since the channel directory hydrates purpose
// with conversations.info.
void resourceRead(
    Ctx &ctx, std::string_view kind, std::function<void(std::string csv, std::string err)> done
);

} // namespace mcp::tools
