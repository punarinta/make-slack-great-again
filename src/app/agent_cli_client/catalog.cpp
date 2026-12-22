#include "app/agent_cli_client/catalog.h"
#include "app/agent_cli_client/cache.h"
#include "app/agent_cli_client/unicode.h"

#include <algorithm>

namespace cli {
using View = std::string_view;

std::optional<Reply> listWorkspaces(
    View                      selector,
    const MessageLink        *link,
    Deadline                  until,
    json::Document           &listed,
    std::vector<json::Value> &rows
) {
    auto answer = askDesktop(R"({"action":"workspaces"})", until);
    if (answer.code)
        return answer;
    listed.parse(std::move(answer.result));
    const auto all = listed.root()["workspaces"];
    if (!all.isArray())
        return error(16, "failed-to-list-workspaces");
    const auto key = casefold(selector);
    for (const auto row : all) {
        const auto id = row["id"].str(), host = row["host"].str();
        if (!validId(id, "TE") || (link && !link->matchesWorkspace(id, host)))
            continue;
        if (key.empty() || casefold(id) == key || casefold(row["name"].str()) == key ||
            host.substr(0, host.find('.')) == key)
            rows.push_back(row);
    }
    if (rows.empty() && link)
        return unverifiedPermalinkWorkspace();
    if (rows.empty() && !key.empty())
        return candidates(13, "workspace-not-found", all);
    if (rows.size() > 1 && !key.empty())
        return candidates(14, "ambiguous-workspace", rows);
    return {};
}

std::optional<Reply> signedIn(View team, Deadline until, json::Document &identity) {
    json::Writer request;
    request.beginObject().key("action").value("status").key("workspace").value(team);
    return liveExchange(team, request.endObject().take(), until, identity);
}

std::optional<Reply>
selectLiveWorkspace(View workspace, Deadline until, std::string &team, const MessageLink *link) {
    json::Document doc;
    if (validId(workspace, "TE")) {
        if (link && !link->team.empty() && link->team != workspace)
            return unverifiedPermalinkWorkspace();
        if (link && link->team.empty()) {
            if (auto failure = signedIn(workspace, until, doc))
                return failure;
            if (doc.root()["workspace_host"].str() != link->host)
                return unverifiedPermalinkWorkspace();
        }
        team = workspace;
        return {};
    }
    std::vector<json::Value> rows;
    if (auto failure = listWorkspaces(workspace, link, until, doc, rows))
        return failure;
    if (rows.empty())
        return error(12, "no-workspaces");
    auto chosen = rows.begin();
    if (rows.size() > 1)
        chosen = std::ranges::find_if(rows, [](auto row) { return row["active"].boolean(); });
    if (chosen == rows.end())
        return candidates(14, "ambiguous-workspace", rows);
    team = (*chosen)["id"].str();
    return {};
}

std::optional<Reply> liveExchange(View team, View request, Deadline until, json::Document &doc) {
    auto answer = askDesktop(request, until);
    if (!doc.parse(std::move(answer.result)))
        return error(16, "invalid-desktop-reply");
    if (answer.code)
        return desktopError(answer.code, doc.root());
    if (doc.root()["workspace"].str() != team || doc.root()["status"].str() != "done")
        return error(16, "unexpected-desktop-result");
    return {};
}

} // namespace cli
