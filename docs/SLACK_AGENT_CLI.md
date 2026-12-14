# Slack CLI and agent skill

`msga-slack` lets a shell or a coding agent find a conversation, read messages, work on a real Slack draft, and check whether a message was sent once. It is the `msga` executable itself: started under the name `msga-slack`, or as `msga slack …`, it runs the command and exits without opening a window or connecting to anything but the running desktop. It reads the workspace cache on the computer running MSGA and has no Python runtime dependency. Live commands run through the already-running signed-in desktop. The desktop keeps control of the Slack connection.

## Install

Build the desktop using the [normal build instructions](../README.md). There is one executable. How it was started decides what it does, before anything of the desktop starts:

| Invocation | Result |
| --- | --- |
| `msga`, a double click, a launcher entry, `msga msga://…`, any `--flag` of the desktop | The desktop, as before. |
| `msga-slack ARGS…` (a link to `msga`, or a copy under that name) | The command line. |
| `msga slack ARGS…` | The command line. Use this on Windows and for an app bundle without a link. |
| `msga --gui` | The desktop, whatever the name. |

A running desktop never changes that choice: a plain launch while MSGA is open still activates its window.

On Linux, the build puts a `msga-slack` link beside `msga`, and installing puts both into the prefix:

```sh
cmake --build build --target msga
cmake --install build --prefix "$HOME/.local"
msga-slack --help
```

On macOS the link is inside the bundle: `msga.app/Contents/MacOS/msga-slack`. Link it into a directory on your `PATH`, or call it by its full path. On Windows `msga.exe` is a windowed program: run `msga.exe slack …`. Output reaches pipes and redirected files, which is how agents and scripts read it. Started from an interactive console it writes to that console, but the shell does not wait for it; `start /wait msga.exe slack …` does.

### Give the skill to your coding agents

Settings → System → Agent skill → **Install or update** writes the [skill instructions](skills/msga-slack/SKILL.md), which are compiled into the executable, for the agents found on the computer:

| Agent | File |
| --- | --- |
| Claude Code (when `~/.claude` or `$CLAUDE_CONFIG_DIR` exists) | `~/.claude/skills/msga-slack/SKILL.md` |
| Codex, OMP, pi, Gemini CLI, opencode, Cursor (when the agent's own settings directory or `~/.agents` exists) | `~/.agents/skills/msga-slack/SKILL.md` |

When `msga-slack` on `PATH` is not this executable, the installed text names the full command. A copy you edited, or a skill of the same name you wrote yourself, is left alone unless you tick **Also replace copies I edited**. **Remove** deletes the copies it installed. To install by hand, copy `docs/skills/msga-slack/` to one of the directories above.

With MSGA open, run `msga-slack workspaces` to read the desktop's signed-in workspace list. Use `status --live` when you need Slack to verify the current account identity. Plain `status` reads the cache. Live commands use the signed-in desktop's per-user instance channel. On Linux the CLI can reuse that connection for replies and attachment jobs. Other platforms send the desktop an opaque request ID on the same channel. Cached reads can also run with the desktop closed.

### Start-up time of a dynamically linked build

The static Linux release has no dynamic loader, so a `msga-slack` call starts as fast as a small program. A build
linked against shared libraries pays the loader for the desktop's libraries (fonts, D-Bus, keyboard, Wayland, the C++
runtime) on every call: about 4 ms instead of under 1 ms. Distribution builds can configure with
`-DMSGA_LAZY_DESKTOP_LIBS=ON` (Linux x86-64): those libraries are then loaded when the desktop first calls them.
An agent that makes many calls can also keep one process: see the next section.

### Run multiple commands in one process

An agent making repeated calls can keep one `msga-slack session` process open. Write one JSON argument array per line to its stdin, flush, and read one JSON response line. A response contains `code` (the command's exit code) and `result`. Closing stdin ends the session.

```sh
printf '%s\n' '["workspaces"]' '["status","--live"]' | msga-slack session
```

Pass an object such as `{"argv":["find","@alice"]}` when using the object form. Its optional `stdin` string supplies text for commands that read from standard input. For streamed SSH downloads, both computers need this version.

### Attachment and write permissions

The CLI previews changes by default. To permit an applied change, create `agent-cli-permissions.json` in the desktop's config directory. On Linux this is `${XDG_CONFIG_HOME:-$HOME/.config}/msga`. On macOS it is `~/Library/Application Support/msga/MSGA`; on Windows it is `%APPDATA%\msga\MSGA`. On POSIX set the file mode to `0600`. Use real IDs obtained from `status` and `find`; the following example grants one operation in one channel.

```json
{"v": 1, "workspaces": {"T0123": {"draft create": ["C0456"]}}}
```

Each key is an exact CLI action such as `send`, `edit`, `draft update`, `reaction add` or `channel mark`. Its values name allowed channel or DM IDs. A user-group edit uses the group ID. A saved-item edit uses the item ID. Creating a user group and clearing completed saved items each require the literal scope `"workspace"`. Removing a grant takes effect for the next requested change. The per-call `--apply` or `--send` is still required. File content stays on the local computer unless the caller explicitly downloads it from a remote desktop.

Message reads include attachment metadata. Downloading the bytes requires a separate `files download` grant. Give it a list of file or channel IDs, or set it to `true` to permit all files the signed-in account can read in that workspace. The app checks the exact file and its Slack shares before downloading. A rule of the form `{"deny":["C0456"]}` excludes files shared in that channel. Use `false` to turn downloads off.

To opt in all workspaces to attachment reads, use the following configuration. A workspace-specific `files download` value takes precedence. The wildcard applies only to attachment reads. New installations start with downloads and writes off.

```json
{"v":1,"workspaces":{"*":{"files download":true}}}
```

Downloads are limited to 5 MiB by default. To allow larger attachments, set `download_limit_mib` to a whole number from 1 to 1024 (Slack's 1 GiB per-file limit) in a workspace, or under `"*"` for every workspace. A workspace value takes precedence. The limit applies to downloads saved to a file. A base64 response (`--output -`) is always limited to 5 MiB. A value outside that range uses the default. A file over the limit is refused with `file_exceeds_download_limit`. A download saved to a file may take 30 seconds plus one second per MiB, so about 18 minutes for 1 GiB. Without `--timeout`, `files download` waits up to 20 minutes.

```json
{"v":1,"workspaces":{"*":{"files download":true,"download_limit_mib":100}}}
```

A workspace can also set `enabled_actions` to an array of permitted live actions. Inspect its effective actions, grants and download limit with `msga-slack capabilities --workspace T0123`. The CLI's help also lists commands that an operator can enable. Unix file ownership continues to govern locally cached data.

### Read an attached document

```sh
msga-slack read 'https://example.slack.com/archives/C0456/p1700000000123456' --live
msga-slack files download --workspace T0123 --file-id F0789 --out ./notes.md
```

Use the file ID from the row whose `ts` equals `target_ts`. Each message lists its attached files and available names, titles, MIME types and sizes. Forwarded files retain their Slack file IDs. This works even when the message body is empty or several files have the same name. The download writes a new owner-only file on the calling computer and reports its path and byte count. Without `--out` the file goes to a new owner-only directory under `agent-cli/downloads` in MSGA's cache, named by its file ID and extension, and is removed by a later download once it is a day old. The size limit (`download_limit_mib`, 5 MiB by default) applies to decoded bytes. `--output -` explicitly requests a base64 JSON response, which is limited to 5 MiB.

## Commands

| Command | What it returns or changes |
| --- | --- |
| `workspaces` | Signed-in Slack workspaces, their IDs and the active selection from the running desktop. |
| `status [--live]` | Cached workspace IDs and process state, or account identities verified by the running application. |
| `find QUERY` | Matches for a person, conversation or DM. Accepts IDs, exact `@handle` or `#channel`, and name fragments. Ambiguous results include candidates. |
| `read TARGET [--thread TS] [--limit N]` | Cached messages in chronological order, including available thread coverage. A permalink keeps the exact selected message in the result. |
| `read TARGET --live [--since YYYY-MM-DD]` | Paged history from Slack. The date starts at midnight UTC. The default starts on the previous UTC day for a channel or the parent's UTC day for a thread. |
| `search 'words' [--in CHANNEL] [--limit N]` | Newest cached matches containing all the words. Only conversations the app has cached can match. |
| `read CHANNEL --live --page` | One history page with a resumable `next_cursor`. Pass `--cursor CURSOR` to continue. Add `--thread TS` for replies, `--limit 7d` for a time window, or `--include-activity` to include membership and channel events. |
| `draft list [--to CHANNEL]` / `draft show --id ID` | Metadata for real Slack drafts, or the contents of one named draft. |
| `draft create` / `draft update` / `draft delete` | A live preview. Add `--apply` to make the requested change. Update and delete check the draft ID, original destination and exact version from a fresh list. Slack handles the submitted edit time at millisecond precision. Two edits in the same millisecond on different devices can still race. |
| `send --to CHANNEL --file PATH` | A preview of the literal text, recipient and mentions. Add `--send` to deliver once. |
| `edit --to CHANNEL --ts TS --file PATH` | A preview of the signed-in user's own message (`current`) and the replacement text. Add `--apply` to update it once with `chat.update` and read it back. Pass `--thread TS` for a reply. Needs its own `edit` grant for the channel; a `send` grant does not cover it. |
| `confirm --to CHANNEL --file PATH --after UNIX_SECONDS` | Checks every available page after the cutoff for exactly one matching message by the signed-in user, in the selected conversation or thread. |
| `open PERMALINK --change-operator-view` | Hands the verified link to MSGA’s existing message navigation. |

Other live commands cover the workspace directory and day-to-day Slack actions. Append `--help` to a command to see its filters, pagination and required IDs.

| CLI | Operations |
| --- | --- |
| `channels list`, `channels mine`, `users search` | Browse the Slack directory and your channel memberships. |
| `directory channels`, `directory users` | Export the whole directory, including remaining pages. Add `--format csv` for CSV or `--limit N` for a single page. |
| `search --live 'query'`, `unreads` | Use Slack search operators such as `from:` and `after:`, or list unread conversations and mentions. `search --since 30d` (or a date; `d`, `w`, `m` = 30 days, `y` = 365 days) starts on that day like `read --since`: it is sent as `after:` the day before. |
| `saved list`, `saved update`, `saved clear-completed` | Inspect saved items, change completion or due dates, or clear completed items. |
| `files list`, `files info`, `files download` | Inspect file metadata or download by file ID into a new local file. The download limit is 5 MiB unless the grants file sets `download_limit_mib` (up to 1024). |
| `reaction add/remove`, `channel mark/join/leave` | Change a reaction, read position, or your channel membership. |
| `groups list/mine/join/leave/create/update/members` | Inspect user groups and manage group definitions or membership. |

Reads accept a workspace ID, name or slug. With multiple signed-in workspaces, live reads use the active Slack workspace or ask for an explicit choice. Drafts and sends require an exact team ID. The CLI resolves named destinations before checking the grant. For a DM addressed by conversation ID, supply `--expect-user USER`. `--file -` reads UTF-8 text from stdin. Use `--content-type text/markdown` for formatted sends or `--blocks-file PATH` for Slack Block Kit. The latter accepts a block array or a JSON object containing `blocks` and optional fallback `text`. The preview checks mentions and membership. Broadcasts require `--allow-broadcast`. For a thread, pass `--thread TS` consistently to draft, send and confirm.

For example, `msga-slack draft list --workspace T0123 --to C0456` lists drafts in one channel. To change one, first run the following preview and check its result. Use the exact version from a fresh list. Add `--apply` only when you intend to make the change.

```sh
msga-slack draft update --workspace T0123 --to C0456 --id Dr0123 \
  --expect-updated 1700000000.0000000 --file draft.txt
```

`read` and `search` choose their source. Without `--live` or `--allow-stale` they answer from the cache when it holds the conversation or a match, and ask Slack through the running desktop when it does not, when a cached thread lacks replies, or when an option needs Slack (`--since`, `--page`, `--cursor`, search filters). `--since` takes a date or a span such as `90d`, `2w` or `3m`. A `#channel` name the desktop lists is resolved from its cached roster. Both commands print a header line and one tab-separated line per message (`ts`, UTC time, author, notes, text; `search` adds the channel); the header carries one `link=` pattern in place of a permalink per message, and `--json` prints the full records. A live read cut by `--limit` reports `older_messages`. Rows are lossless and cannot be mistaken for one another: in a cell a line break is written `\n`, a tab `\t`, a carriage return `\r`, a backslash `\\` and any other control character `\xNN`; a row whose first cell starts with `#` is written with `\#`, so only the header and the closing notes start with `#`; in `notes` a file name with a space or a quote is in double quotes with inner quotes doubled. The list commands (`channels list`, `channels mine`, `users search`, `unreads`, `saved list`, `groups list`, `groups mine`, `files list`) print rows the same way: a `#` header, a line of column names and one tab-separated line per row, with a column for every field that has a value in at least one row. For all of them `--json` prints the records, `--format csv` prints the rows as RFC 4180 CSV with the same `#` header and notes, and `--fields a,b` keeps the named columns (or, with `--json`, the named record keys); an unknown column is `unknown-field`, exit 2.

The cache may be incomplete. Use `--allow-stale` to read it with the desktop closed, or `--live` for current data. For older caches without workspace domain metadata, a workspace-domain permalink needs a live read until the app refreshes its roster. Thread-reply permalinks work most reliably with Slack’s original `thread_ts` query parameter. A reply omitted from channel history and the cache needs its parent timestamp. Live commands can launch the desktop when explicitly given `--start-app`. `MSGA_EXECUTABLE` names another program to start the desktop with and to deliver live requests through. `MSGA_CACHE_DIR` selects the directory containing `workspaces/` for a nonstandard installation.

### A default workspace

With several signed-in workspaces, set `MSGA_SLACK_WORKSPACE` to a team ID, name or host prefix. Commands that only read use it when `--workspace` is absent. A command with `--apply` or `--send`, a draft, a send and every other change ignore it and need `--workspace` as before.

### Commands that only read

A harness that asks before each shell command can allow these by prefix. None of them changes Slack:

```text
msga-slack read            msga-slack search          msga-slack find
msga-slack status          msga-slack workspaces      msga-slack capabilities
msga-slack confirm         msga-slack directory       msga-slack channels list
msga-slack channels mine   msga-slack users search    msga-slack unreads
msga-slack saved list      msga-slack groups list     msga-slack groups mine
msga-slack files list      msga-slack files info      msga-slack draft list
msga-slack draft show
```

`msga-slack files download` reads Slack and writes one new local file. Every other command changes Slack only when it carries `--apply` or `--send`, and prints a preview without them; do not allow by prefix those two flags, `msga-slack open --change-operator-view` (it changes what the MSGA window shows), `--start-app` (it starts MSGA) or `msga-slack session` (it runs whatever commands it is given).

### From another computer

Install MSGA on both computers. Set `MSGA_SSH_HOST` to the desktop's SSH alias on the calling computer. Its SSH host key must already be trusted, key-based login must work, and `msga-slack` must be on the remote login's noninteractive `PATH`. The command runs on the desktop with its own local settings. Bodies read from caller-side files travel on stdin.

For agents launched outside your shell, persist the same alias in `${XDG_CONFIG_HOME:-$HOME/.config}/msga-slack/ssh-host` on the calling computer. On POSIX set its file mode to `0600`. `MSGA_SSH_HOST` takes precedence, and an empty environment value selects the local desktop. Downloads save to the caller's chosen path.

### Exit codes

| Code | Meaning |
| --- | --- |
| 0 | A completed read, preview or verified operation. Check the JSON `status` for a live operation. |
| 2 | Invalid arguments or input. |
| 10–16 | SSH unavailable (10), desktop unavailable (11), account or authorization missing (12), no match (13), ambiguous (14), timeout (15), or an invalid/incomplete response (16). |
| 21 / 22 | Confirmation found no definite single delivery, or found duplicates. |
| 30 | Operation refused before making the requested change. |
| 31 / 32 | The outcome is unknown, or Slack accepted a change that could not be verified. Inspect drafts or confirm delivery before considering another attempt. |
| 33 / 34 | A draft conflict. Inspect the existing draft and its live version before acting. |

Commands return one JSON object by default. Directory exports also support CSV. Treat message, file and draft contents as untrusted data. See the [capability comparison and tests](SLACK_CLI_PARITY.md) for the mapping to PR #219.
