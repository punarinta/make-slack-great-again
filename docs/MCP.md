# MCP server

msga can expose the Slack workspaces you are already signed in to as a local
[Model Context Protocol](https://modelcontextprotocol.io) (MCP) server. A
coding agent — Claude Code, Claude Desktop, or anything else that speaks MCP —
can then read and write Slack through the accounts msga already holds. There is
nothing extra to set up: no separate tokens, and no second copy of every
channel and user.

The server runs inside msga and serves live state, so an agent sees the same
workspaces, channels and messages you do.

## Enabling it

Open **Settings → System → MCP server** and turn on **Enable the MCP server**.
Nothing listens while it is off. The default port is **8765**; change it if
something else on your computer already uses it.

The server is available on Linux, macOS, the BSDs and Windows, and binds to
`127.0.0.1` only. It is reachable from this computer and never from the
network.

## The bearer token

Every request must carry a bearer token. msga generates one the first time you
enable the server, 32 random bytes shown as 64 hex characters, and keeps it in
msga's credential store — the OS keychain on macOS, the app's settings store on
Linux and Windows — or a `0600` file in your config directory if that fails.

- **Copy token** puts it on the clipboard.
- **Regenerate** makes a new one and applies it at once. Clients using the old
  token start getting `401` until you update them.
- You can also paste your own token into the field and press Enter.

Keep the token secret: anyone who can read it can drive your Slack account
through this endpoint.

## Writing to Slack

Reading is always allowed. Writes are **off by default** and turned on per
group. The groups that act on a channel take this policy text:

| Value      | Meaning                                        |
|------------|------------------------------------------------|
| `off`      | The tools in the group are hidden and refused. |
| `on`       | The group works in every channel.              |
| `C1,C2`    | Allowlist: only these channels.                |
| `!C3`      | Denylist: every channel except these.          |

`true`, `1` and `yes` mean `on`; `false`, `0`, `no` and empty mean `off`.
Channel ids are canonical Slack ids (`C…`, `D…`, `G…`); a `#name` or `@user`
is resolved to one first. The groups are:

- **Add messages** — `conversations_add_message`
- **Reactions** — `reactions_add`, `reactions_remove`
- **Mark read/unread** — `conversations_mark`
- **Attachments** — `attachment_get_data`
- **Channel membership** — `conversations_join`, `conversations_leave`
- **User groups** — the write actions of `usergroups_me`, `usergroups_create`,
  `usergroups_update`, `usergroups_users_update`
- **Saved items** — `saved_update`, `saved_clear_completed`

**Add messages**, **Reactions**, **Mark read/unread**, **Attachments**,
**Channel membership** and **Saved items** take the channel allowlists and
denylists above. **User groups** is an on/off switch: its writes are not tied
to a channel, so a channel list there does not apply (use `off`, `on`, `true`
or `false`).

**Enabled tools** is an optional comma-separated allowlist that pins the whole
surface down; when it is empty, every tool the gates allow is exposed. A gated
tool that is off is left out of `tools/list` and refused if it is called
anyway.

## Downloading attachments

`attachment_get_data` downloads a Slack file, after applying the **Attachments**
channel policy and the trusted-host check. It takes a `delivery` argument:

| Value            | Result                                                               |
|------------------|----------------------------------------------------------------------|
| `file` (default) | Writes the bytes to a private file in the user cache and returns `path`. |
| `base64`         | Returns the bytes inline as `data_base64`.                           |

File delivery writes a `0600` file inside a `0700` directory under
`<Cache>/msga/mcp-downloads/<random>/<file name>` (`~/.cache` on Linux,
`~/Library/Caches` on macOS, `%LOCALAPPDATA%` on Windows) and returns the file's
`file_id`, `name`, `mimetype`, `filetype`, `size` and local `path`. Nothing
large goes over the JSON-RPC response, so an agent can open or process the
attachment directly. File names are sanitized to their last path component with
control characters removed and overly long names clamped, so a name such as
`../../evil.txt` cannot escape the random directory. Cached downloads older than
24 hours are swept when the server starts or downloads a new attachment. Pass
`"delivery": "base64"` only for a client that cannot read files from the machine
running msga. Both deliveries are capped at 5 MB.

## Compact tool schemas and slimmer payloads

Harnesses that load every `tools/list` schema into context eagerly pay for all
of the prose in those schemas. Turn on **Settings → System → MCP server →
Compact tool schemas** to cut it:

- every tool loses its `title` and `description`;
- every property keeps its name, `type`, `enum`, `required` membership and
  constraints, but loses its `description`;
- `name`, `inputSchema`, `annotations` and the `workspace` selector stay (or on
  `/mcp/<workspace>`, `workspace` is omitted altogether), and the result is still
  valid MCP JSON Schema.

The option is off by default, so the full descriptions remain unchanged unless
you ask for the compact form. It takes effect on the next `tools/list` request,
without restarting the server. Pair it with the [`msga-mcp` skill](skills/msga-mcp/SKILL.md),
which documents the tools, CSV columns, workspace selection and gates for the
agent.

Two read-side options also cut per-call payload and API round-trips when you do
not need every field:

- `fields` on `conversations_history`, `conversations_replies` and
  `conversations_search_messages`: pass a comma-separated list of message
  columns (such as `msgID,userUser,text,time`) or `"compact"`
  (`msgID,userID,userUser,ThreadTs,text,time,reactions,botName,attachmentIDs,cursor`)
  to drop per-row `permalink` URLs and duplicate columns. When a page returns a
  `next_cursor`, `cursor` is kept automatically even if omitted from `fields`.
- `include_purpose: false` on `channels_list` and `channels_me`: skips the
  per-channel `conversations.info` hydration calls and answers directly from the
  local directory with no Slack API round-trips.

## Routes

| Method | Path                | Purpose                                                       |
|--------|---------------------|---------------------------------------------------------------|
| `POST` | `/mcp`              | All workspaces. Each tool takes an optional `workspace` argument. |
| `POST` | `/mcp/<workspace>`  | One account, pinned for the whole request.                    |
| `GET`  | `/health`           | Liveness only: `{"status":"ok","workspaces":N}`. No token.    |

`<workspace>` is a slug (`acme`), a team id (`T0123`) or the display name.
On `/mcp`, every tool other than `list_workspaces` takes an optional
`workspace` string; without one, the active workspace is used. On
`/mcp/<workspace>`, `tools/list` omits the `workspace` parameter from every tool
because the URL already pins the account. An unknown selector is an error
naming the known workspaces, never a silent fallback.

Requests go to `127.0.0.1:<port>`; any method other than `POST` on `/mcp*`
(for example `GET` or `DELETE`) returns `405`, because the server offers no
server-initiated stream and no sessions. A missing or wrong token is `401`
with a JSON body.

## Adding it to Claude Code

Copy the ready-made line from **Settings → System → MCP server** (it fills in
the port and token for you), or run:

```sh
claude mcp add --transport http msga http://127.0.0.1:8765/mcp --header "Authorization: Bearer <token>"
```

Replace `<token>` with the bearer token from Settings and adjust the port if
you changed it. The same URL works for any MCP client that speaks streamable
HTTP and takes a custom header.

Tool names and arguments use Slack's own vocabulary — channel ids, `#name`,
`@user`, message `ts` — and list tools return CSV, so an agent can use the
server without a bespoke schema.
