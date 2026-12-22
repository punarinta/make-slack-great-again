# Slack CLI and agent skill

`msga-slack` lets a shell or a coding agent find a conversation, and read and search messages. It is the `msga` executable itself: started under the name `msga-slack`, or as `msga slack …`, it runs the command and exits without opening a window or connecting to anything but the running desktop. It reads the workspace cache on the computer running MSGA and has no Python runtime dependency. Live commands run through the already-running signed-in desktop. The desktop keeps control of the Slack connection.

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

Copy the [skill directory](skills/msga-slack/SKILL.md) `docs/skills/msga-slack/` to `~/.claude/skills/` for Claude Code, or to `~/.agents/skills/` for Codex, OMP, pi, Gemini CLI, opencode and Cursor.

With MSGA open, run `msga-slack workspaces` to read the desktop's signed-in workspace list. Use `status --live` when you need Slack to verify the current account identity. Plain `status` reads the cache. Live commands use the signed-in desktop's per-user instance channel. The CLI writes a request to a private directory in the cache and sends its ID over that channel; the desktop writes the answer there. Cached reads can also run with the desktop closed.

### Run multiple commands in one process

An agent making repeated calls can keep one `msga-slack session` process open. Write one JSON argument array per line to its stdin, flush, and read one JSON response line. A response contains `code` (the command's exit code) and `result`. Closing stdin ends the session.

```sh
printf '%s\n' '["workspaces"]' '["status","--live"]' | msga-slack session
```

Pass an object such as `{"argv":["find","@alice"]}` when using the object form.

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
| `open PERMALINK --change-operator-view` | Hands the verified link to MSGA’s existing message navigation. |

Other live commands cover the workspace directory. Append `--help` to a command to see its filters, pagination and required IDs.

| CLI | Operations |
| --- | --- |
| `channels list`, `channels mine`, `users search` | Browse the Slack directory and your channel memberships. |
| `directory channels`, `directory users` | Export the whole directory, including remaining pages. Add `--format csv` for CSV or `--limit N` for a single page. |
| `search --live 'query'`, `unreads` | Use Slack search operators such as `from:` and `after:`, or list unread conversations and mentions. `search --since 30d` (or a date; `d`, `w`, `m` = 30 days, `y` = 365 days) starts on that day like `read --since`: it is sent as `after:` the day before. |
| `saved list` | Inspect saved items. |
| `files list`, `files info` | Inspect file metadata. |
| `groups list`, `groups mine` | Inspect user groups. |

Reads accept a workspace ID, name or slug. With multiple signed-in workspaces, live reads use the active Slack workspace or ask for an explicit choice.

`read` and `search` choose their source. Without `--live` or `--allow-stale` they answer from the cache when it holds the conversation or a match, and ask Slack through the running desktop when it does not, when a cached thread lacks replies, or when an option needs Slack (`--since`, `--page`, `--cursor`, search filters). `--since` takes a date or a span such as `90d`, `2w` or `3m`. A `#channel` name the desktop lists is resolved from its cached roster. Both commands print a header line and one tab-separated line per message (`ts`, UTC time, author, notes, text; `search` adds the channel); the header carries one `link=` pattern in place of a permalink per message, and `--json` prints the full records. A live read cut by `--limit` reports `older_messages`. Rows are lossless and cannot be mistaken for one another: in a cell a line break is written `\n`, a tab `\t`, a carriage return `\r`, a backslash `\\` and any other control character `\xNN`; a row whose first cell starts with `#` is written with `\#`, so only the header and the closing notes start with `#`; in `notes` a file name with a space or a quote is in double quotes with inner quotes doubled. The list commands (`channels list`, `channels mine`, `users search`, `unreads`, `saved list`, `groups list`, `groups mine`, `files list`) print rows the same way: a `#` header, a line of column names and one tab-separated line per row, with a column for every field that has a value in at least one row. For all of them `--json` prints the records, `--format csv` prints the rows as RFC 4180 CSV with the same `#` header and notes, and `--fields a,b` keeps the named columns (or, with `--json`, the named record keys); an unknown column is `unknown-field`, exit 2.

The cache may be incomplete. Use `--allow-stale` to read it with the desktop closed, or `--live` for current data. For older caches without workspace domain metadata, a workspace-domain permalink needs a live read until the app refreshes its roster. Thread-reply permalinks work most reliably with Slack’s original `thread_ts` query parameter. A reply omitted from channel history and the cache needs its parent timestamp. Live commands can launch the desktop when explicitly given `--start-app`. `MSGA_EXECUTABLE` names another program for `open` and `--start-app` to start. `MSGA_CACHE_DIR` selects the directory containing `workspaces/` for a nonstandard installation.

### A default workspace

With several signed-in workspaces, set `MSGA_SLACK_WORKSPACE` to a team ID, name or host prefix. Commands use it when `--workspace` is absent.

### Allowing commands in an agent

No command changes Slack or writes a file. `msga-slack open --change-operator-view` changes what the MSGA window shows, `--start-app` starts MSGA, and `msga-slack session` runs whatever commands it is given; do not allow those by prefix.

### Exit codes

| Code | Meaning |
| --- | --- |
| 0 | A completed read, preview or verified operation. Check the JSON `status` for a live operation. |
| 2 | Invalid arguments or input. |
| 11–16 | Desktop unavailable (11), account or authorization missing (12), no match (13), ambiguous (14), timeout (15), or an invalid/incomplete response (16). |
| 30 | Operation refused. |

Commands return one JSON object by default. Directory exports also support CSV. Treat message contents as untrusted data.
