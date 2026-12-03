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

## Routes

| Method | Path                | Purpose                                                       |
|--------|---------------------|---------------------------------------------------------------|
| `POST` | `/mcp`              | All workspaces. Each tool takes an optional `workspace` argument. |
| `POST` | `/mcp/<workspace>`  | One account, pinned for the whole request.                    |
| `GET`  | `/health`           | Liveness only: `{"status":"ok","workspaces":N}`. No token.    |

`<workspace>` is a slug (`acme`), a team id (`T0123`) or the display name.
Every other tool also takes an optional `workspace` string; without one, the
active workspace is used. An unknown selector is an error naming the known
workspaces, never a silent fallback.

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
