// Mattermost text ↔ the Store's mrkdwn.
//
// Mattermost posts are Markdown with "@username" mentions, "@here",
// "@channel", "@all" and "~channel-name" links. The Store keeps Slack's
// mrkdwn, so a post comes in through Claude Code's Markdown renderer
// (escaping, headings, tables, links) and its mentions become <@id>,
// <!here>/<!channel>/<!everyone> and <#id|name> tokens; the composer's
// mrkdwn goes out the other way.
#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace mattermost {

struct Names {
    // A username → user id ("" = unknown: the text stays as typed).
    std::function<std::string(std::string_view username)> userId;
    // A channel's URL name → "id|shown name" ("" = unknown).
    std::function<std::string(std::string_view slug)>     channel;
    // The way back: a user id → username, a conversation id → URL name.
    std::function<std::string(std::string_view id)>       username;
    std::function<std::string(std::string_view id)>       channelSlug;
};

std::string toMrkdwn(std::string_view markdown, const Names &names);
std::string toMarkdown(std::string_view mrkdwn, const Names &names);

// An emoji name both ways: Mattermost writes a skin tone as a suffix
// ("+1_light_skin_tone"), msga's emoji table as Slack does ("+1::skin-tone-2").
std::string emojiToMsga(std::string_view mattermostName);
std::string emojiToMattermost(std::string_view msgaName);

} // namespace mattermost
