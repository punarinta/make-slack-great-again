#include "screens/shell/slack_deep_link.h"

#include "app/mrkdwn/mrkdwn.h"
#include "app/slack/session.h"
#include "base/str.h"
#include "net/net.h"

#include <algorithm>

namespace shell {
namespace {

using Kind                              = SlackDeepLink::Kind;
constexpr std::string_view kSlackScheme = "slack://";

bool idWithPrefix(std::string_view id, std::string_view prefixes) {
    return id.size() >= 2 && id.size() <= 64 &&
           prefixes.find(id.front()) != std::string_view::npos &&
           std::all_of(id.begin() + 1, id.end(), [](char c) {
               return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
           });
}

bool validTeam(const std::string &team) {
    return team.empty() || idWithPrefix(team, "TE");
}

bool conversationId(std::string_view id) {
    return idWithPrefix(id, "CDG");
}

bool channelName(std::string_view name) {
    return !name.empty() && name.size() <= 80 && std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

model::Ts linkTimestamp(std::string_view ts) {
    const size_t dot = ts.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot > 11 ||
        !std::all_of(ts.begin(), ts.begin() + dot, [](char c) { return c >= '0' && c <= '9'; }))
        return 0;
    return model::parseTs(ts);
}

SlackDeepLink parseNative(std::string_view url) {
    url.remove_prefix(kSlackScheme.size());
    url                 = url.substr(0, url.find('#'));
    const size_t q      = url.find('?');
    auto         action = str::asciiLower(url.substr(0, q));
    if (action.ends_with('/'))
        action.pop_back();
    const auto    query = q == std::string_view::npos ? std::string_view{} : url.substr(q + 1);
    SlackDeepLink out;
    out.team = net::queryValue(query, "team");
    out.id   = net::queryValue(query, "id");
    if (!validTeam(out.team))
        return {};
    if (action == "channel") {
        if (!conversationId(out.id))
            return {};
        // Slack's browser handoff supplies the message position on the channel URL.
        const std::string message = net::queryValue(query, "message");
        const std::string thread  = net::queryValue(query, "thread_ts");
        out.message               = linkTimestamp(message);
        out.thread                = linkTimestamp(thread);
        if ((!message.empty() && !out.message) || (!thread.empty() && !out.thread))
            return {};
        if (!out.message)
            out.message = out.thread;
        out.kind = Kind::Conversation;
    } else if (action == "user") {
        if (!idWithPrefix(out.id, "UW"))
            return {};
        out.kind = Kind::User;
    } else if (action == "app") {
        if (!idWithPrefix(out.id, "A"))
            return {};
        out.tab = net::queryValue(query, "tab");
        if (!out.tab.empty() && out.tab != "home" && out.tab != "about" && out.tab != "messages")
            return {};
        out.kind = Kind::App;
    } else if (action == "file" || action == "share-file") {
        if (!idWithPrefix(out.id, "F"))
            return {};
        out.kind = action == "file" ? Kind::File : Kind::ShareFile;
    } else {
        // Slack treats unrecognized paths like slack://open.
        out.kind = Kind::Workspace;
        out.id.clear();
    }
    return out;
}

SlackDeepLink parseRedirect(std::string_view query) {
    SlackDeepLink out;
    out.team = net::queryValue(query, "team");
    if (!validTeam(out.team))
        return {};
    out.id = net::queryValue(query, "channel");
    if (!out.id.empty()) {
        out.channelName = !conversationId(out.id);
        if (out.channelName && !channelName(out.id))
            return {};
        out.kind = Kind::Conversation;
    } else {
        out.id = net::queryValue(query, "app");
        if (!idWithPrefix(out.id, "A"))
            return {};
        out.kind = Kind::App;
    }
    return out;
}

} // namespace

bool isSlackUrl(std::string_view url) {
    return str::iequals(url.substr(0, kSlackScheme.size()), kSlackScheme);
}

std::string slackSigninWorkspace(std::string_view url) {
    // Slack may include query or fragment data in a handoff. Only the workspace
    // host identifies an authorization target; never forward the supplied URL.
    constexpr std::string_view scheme = "https://", suffix = ".slack.com";
    if (!str::iequals(url.substr(0, scheme.size()), scheme))
        return {};
    url.remove_prefix(scheme.size());
    const size_t slash = url.find_first_of("/?#");
    if (slash == std::string_view::npos)
        return {};
    const auto path = url.substr(slash);
    if (path.substr(0, path.find_first_of("?#")) != "/ssb/redirect")
        return {};
    auto host = url.substr(0, slash);
    if (host.ends_with(":443"))
        host.remove_suffix(4);
    const std::string name = str::asciiLower(host);
    if (!name.ends_with(suffix) || name.size() <= suffix.size() ||
        name.size() > 63 + suffix.size() || name[name.size() - suffix.size() - 1] == '-')
        return {};
    // Apply the same workspace-label and reserved-host rules as sign-in.
    const auto teams = slack::teamsFromHosts({name});
    return teams.size() == 1 && teams[0].workspaceUrl == "https://" + name ? name : std::string{};
}

SlackDeepLink parseSlackDeepLink(std::string_view url) {
    if (isSlackUrl(url))
        return parseNative(url);

    net::Url web;
    if (!web.parse(url) || (web.scheme != "http" && web.scheme != "https") ||
        web.port != web.defaultPort())
        return {};
    if (const auto ref = mrkdwn::parseMessageLink(url); ref.valid() && conversationId(ref.conv)) {
        SlackDeepLink out;
        out.kind = Kind::Conversation;
        if (ref.host != "slack.com" && ref.host != "app.slack.com")
            out.host = ref.host;
        out.id      = ref.conv;
        out.message = linkTimestamp(ref.ts);
        out.thread  = linkTimestamp(ref.threadTs);
        if (!out.message || (!ref.threadTs.empty() && !out.thread))
            return {};
        return out;
    }

    const std::string_view target = web.target;
    const size_t           q      = target.find('?');
    auto                   path   = target.substr(0, q);
    if (path.ends_with('/'))
        path.remove_suffix(1);
    const auto query = q == std::string_view::npos ? std::string_view{} : target.substr(q + 1);
    // The permalink copied from a file card names its uploader and file on the workspace host.
    if (web.host.ends_with(".slack.com") && path.starts_with("/files/")) {
        const auto parts = str::split(path.substr(7), '/');
        if (parts.size() < 2 || !idWithPrefix(parts[1], "F"))
            return {};
        SlackDeepLink out;
        if (web.host == "app.slack.com" && idWithPrefix(parts[0], "TE"))
            out.team = parts[0];
        else if (web.host != "app.slack.com" && idWithPrefix(parts[0], "UW"))
            out.host = web.host;
        else
            return {};
        out.kind = SlackDeepLink::Kind::File;
        out.id   = parts[1];
        return out;
    }
    if (web.host == "slack.com" && path == "/app_redirect")
        return parseRedirect(query);
    if (web.host == "app.slack.com" && path.starts_with("/client/")) {
        const auto parts = str::split(path.substr(8), '/');
        if (parts.empty() || parts.size() > 3 || !idWithPrefix(parts[0], "TE"))
            return {};
        SlackDeepLink out;
        out.team = parts[0];
        if (parts.size() == 1) {
            out.kind = Kind::Workspace;
        } else if (conversationId(parts[1])) {
            out.kind                 = Kind::Conversation;
            out.id                   = parts[1];
            const std::string thread = net::queryValue(query, "thread_ts");
            out.thread               = linkTimestamp(thread);
            if (!thread.empty() && !out.thread)
                return {};
            out.message = out.thread;
            if (parts.size() == 3) {
                const auto ref = mrkdwn::parseMessageLink(
                    str::concat({"https://slack.com/archives/", parts[1], "/", parts[2]})
                );
                out.message = linkTimestamp(ref.ts);
                if (!out.message)
                    return {};
            }
        }
        return out;
    }
    if ((web.host == "slack.com" || web.host.ends_with(".slack.com")) &&
        path.starts_with("/archives/") && conversationId(path.substr(10))) {
        SlackDeepLink out;
        out.kind = Kind::Conversation;
        out.id   = path.substr(10);
        if (web.host != "slack.com" && web.host != "app.slack.com")
            out.host = web.host;
        return out;
    }
    return {};
}

} // namespace shell
