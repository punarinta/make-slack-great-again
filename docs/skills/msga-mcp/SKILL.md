---
name: msga-mcp
description: Use MSGA's local Slack MCP server when tools like conversations_history, channels_list, or saved_list are exposed. Covers workspace selection, lean read options, CSV output, file attachments, resources, and write gates.
---

# msga MCP

Local MCP server backed by live Slack accounts in the open MSGA desktop app.

## Workspaces

- All tools except `list_workspaces` take an optional `workspace` string (slug, team ID `T...`, or name; omitted on workspace-pinned endpoints). Defaults to the active workspace; unknown selectors error rather than falling back.
- Call `list_workspaces` first if multiple workspaces may be signed in.

## Non-obvious tool options

- **Identifiers:** Channels accept `C...`/`D...`/`G...` IDs or `#name`; DMs/users accept IDs or `@user`; `conversations_search_messages` also accepts full Slack message URLs.
- **Pagination & windows:** On `conversations_history` and `conversations_replies`, `limit` takes a count or time range (`1d`, `7d`, `1w`, `30d`, `1m`, `90d`). Leave `limit` empty when passing `cursor`.
- **Lean reads:**
  - Pass `fields: "compact"` (drops `permalink` and duplicate columns) or an explicit column list (e.g. `fields: "msgID,userUser,text,time"`) on `conversations_history`, `conversations_replies`, and `conversations_search_messages`. `cursor` is kept automatically when `next_cursor` is non-empty.
  - Pass `include_purpose: false` on `channels_list` and `channels_me` to answer from the local directory with zero `conversations.info` Slack API calls.
- **Attachments (`attachment_get_data`):** Defaults to `delivery: "file"`, writing a private `0600` cache file (24h TTL, 5 MB cap) and returning JSON `{file_id, name, mimetype, filetype, size, path}`. Use `delivery: "base64"` only when local disk is unreachable.
- **Directory resources:** Prefer reading `slack://<slug>/channels` and `slack://<slug>/users` (`text/csv`) over paging list tools for full directories.
- **User groups (`usergroups_me`):** `action` is `list`, `join`, or `leave`.

## CSV output

List tools return RFC 4180 CSV in a text block (header on line 1); parse as CSV, not naive comma splitting.

- **Messages (default):** `msgID,userID,userUser,realName,channelID,ThreadTs,text,time,permalink,reactions,botName,fileCount,attachmentIDs,hasMedia,cursor`
- **Messages (`fields: "compact"`):** `msgID,userID,userUser,ThreadTs,text,time,reactions,botName,attachmentIDs,cursor`
- **Channels:** `id,name,topic,purpose,memberCount,cursor`
- **Users:** `UserID,UserName,RealName,DisplayName,Email,Title,DMChannelID`
- **Workspaces:** `key,team_id,slug,name,active`
- **Unreads:** `channel_id,channel_name,channel_type,mention_count,has_unreads,last_read,latest`
- **Saved items:** `ItemID,ChannelID,ChannelName,Ts,DateCreated,DateDue,State` (plus message rows if `include_messages=true`)
- **User groups:** `id,name,handle,description,user_count,is_external` (plus `users` if `include_users=true`)

## Gates

Writes and `attachment_get_data` are off by default (`Settings → System → MCP server`). If a tool is missing from `tools/list`, the matching gate or **Enabled tools** allowlist blocks it — ask the user to enable it rather than retrying.
