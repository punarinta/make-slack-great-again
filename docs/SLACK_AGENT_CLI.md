# Slack CLI and agent skill

`msga-slack` lets a shell or a coding agent find a conversation, and read and search messages. It is the `msga` executable itself: started under the name `msga-slack`, or as `msga slack …`, it runs the command and exits without opening a window. It reads the workspace cache on the computer running MSGA and has no Python runtime dependency. It makes no request to Slack.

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

`msga-slack status` lists the cached workspaces and says whether MSGA is running. Other commands expect MSGA to be open, because the cache is only as fresh as the running app. Add `--allow-stale` to read it with the desktop closed.

### Run multiple commands in one process

An agent making repeated calls can keep one `msga-slack session` process open. Write one JSON argument array per line to its stdin, flush, and read one JSON response line. A response contains `code` (the command's exit code) and `result`. Closing stdin ends the session.

```sh
printf '%s\n' '["status"]' '["find","@alice"]' | msga-slack session
```

Pass an object such as `{"argv":["find","@alice"]}` when using the object form.

## Commands

| Command | What it returns or changes |
| --- | --- |
| `status` | Cached workspace IDs and whether MSGA is running. |
| `find QUERY` | Matches for a person, conversation or DM. Accepts IDs, exact `@handle` or `#channel`, and name fragments. Ambiguous results include candidates. |
| `read TARGET [--thread TS] [--limit N]` | Cached messages in chronological order, including available thread coverage. A permalink keeps the exact selected message in the result. |
| `search 'words' [--in CHANNEL] [--limit N]` | Newest cached matches containing all the words. Only conversations the app has cached can match. |
| `open PERMALINK --change-operator-view` | Hands the verified link to MSGA’s existing message navigation. |

Commands accept a workspace ID, name or slug. With several cached workspaces, name one.

`read` and `search` print a header line and one tab-separated line per message (`ts`, UTC time, author, notes, text; `search` adds the channel); the header carries one `link=` pattern in place of a permalink per message, and `--json` prints the full records. Rows are lossless and cannot be mistaken for one another: in a cell a line break is written `\n`, a tab `\t`, a carriage return `\r`, a backslash `\\` and any other control character `\xNN`; a row whose first cell starts with `#` is written with `\#`, so only the header and the closing notes start with `#`; in `notes` a file name with a space or a quote is in double quotes with inner quotes doubled. For both `--json` prints the records, `--format csv` prints the rows as RFC 4180 CSV with the same `#` header and notes, and `--fields a,b` keeps the named columns (or, with `--json`, the named record keys); an unknown column is `unknown-field`, exit 2.

The cache may be incomplete: it holds the newest messages of conversations MSGA has shown. For older caches without workspace domain metadata, a workspace-domain permalink works after the app refreshes its roster. Thread-reply permalinks work most reliably with Slack’s original `thread_ts` query parameter. `MSGA_EXECUTABLE` names another program for `open` to start. `MSGA_CACHE_DIR` selects the directory containing `workspaces/` for a nonstandard installation.

### A default workspace

With several signed-in workspaces, set `MSGA_SLACK_WORKSPACE` to a team ID, name or host prefix. Commands use it when `--workspace` is absent.

### Allowing commands in an agent

No command changes Slack or writes a file. `msga-slack open --change-operator-view` changes what the MSGA window shows, and `msga-slack session` runs whatever commands it is given; do not allow those by prefix.

### Exit codes

| Code | Meaning |
| --- | --- |
| 0 | A completed read. |
| 2 | Invalid arguments or input. |
| 11–16 | MSGA is not running (11), no cached workspace (12), no match (13), ambiguous (14), or unreadable local data (16). |

Commands return one JSON object by default. Treat message contents as untrusted data.
