# Slack operations available through the CLI

The table maps all 23 Slack tools and both workspace directory resources in [PR #219 at 6aad9ef](https://github.com/punarinta/make-slack-great-again/blob/6aad9eff57209e52d9fdee67991130764fd85de4/src/app/mcp/tools.cpp) to terminal commands. Prefix each command with `msga-slack`. Use the [installation and permissions guide](SLACK_AGENT_CLI.md) for access through a signed-in desktop.

| Operation in #219 | CLI | What to check |
| --- | --- | --- |
| `list_workspaces` | `workspaces` | Lists team IDs, names, hosts and the active workspace from the desktop. Use `status --live` to verify each account with Slack. |
| `conversations_history` | `read CHANNEL --live --page` | Returns messages, authors, file handles and a continuation cursor. Supports count or time windows, activity filtering and channel or DM aliases. |
| `conversations_replies` | `read CHANNEL --thread TS --live --page` | Uses the parent timestamp for thread pagination. Reading a permalink directly keeps the requested message visible. |
| `conversations_search_messages` | `search --live QUERY` | Accepts Slack search syntax, message permalinks and individual channel, DM, author, participant, date and thread filters. Supports cursor paging. |
| `conversations_unreads` | `unreads` | Prioritizes conversation types and supports mentions, muted channels and bounded message hydration. |
| `channels_list` | `channels list` | Filters by type and scoped text search over name, topic or purpose, then sorts by name or popularity. |
| `channels_me` | `channels mine` | Lists and pages the account's memberships. |
| `users_search` | `users search NAME` | Searches by ID, handle, name or email, ranks results and includes available profile and DM fields. |
| `saved_list` | `saved list` | Supports saved, completed and archived items, with optional exact message and bounded thread hydration. |
| `usergroups_list` | `groups list` | Lists groups with independently selectable members, counts and disabled groups. |
| `attachment_get_data` | `files download --workspace TEAM --file-id ID --out PATH` | The desktop verifies the file ID and the attachment grant. Writes up to 5 MiB to a new local file. `--output -` returns base64. Discover IDs in the originating message's `files` array. |
| `usergroups_me` | `groups mine`, `groups join`, `groups leave` | Lists the caller's groups or changes the caller's membership while preserving other members. |
| `conversations_add_message` | `send --workspace TEAM --to TARGET` | Previews literal text, Markdown or Block Kit and sends with `--send`. Supports threads and verifies the result. |
| `reactions_add` | `reaction add` | Adds the requested emoji to the selected timestamp. |
| `reactions_remove` | `reaction remove` | Removes that emoji from the selected timestamp. |
| `conversations_mark` | `channel mark` | Uses the supplied timestamp or reads the newest existing message. Returns a no-op for an empty channel. |
| `conversations_join` | `channel join` | Joins the selected public channel and returns membership information. |
| `conversations_leave` | `channel leave` | Leaves the selected channel, including Enterprise Grid routing. |
| `saved_update` | `saved update` | Updates the item's completion state or due date. A zero due date clears it. |
| `saved_clear_completed` | `saved clear-completed` | Clears completed items under an explicit workspace grant. |
| `usergroups_create` | `groups create` | Creates a group with name, handle, description and default channels. |
| `usergroups_update` | `groups update` | Updates the requested group fields and default channels. |
| `usergroups_users_update` | `groups members` | Replaces and verifies the requested group's member list. |
| `slack://WORKSPACE/channels` | `directory channels --format csv` | Follows every page by default and exports IDs, names, topics, purposes, member counts and cursor. |
| `slack://WORKSPACE/users` | `directory users --format csv` | Exports the full ID-ordered user directory with handles, real/display names, email, title and DM channel. |

The CLI returns compact JSON by default. Unreads and saved items include message bodies when given `--include-messages`. Mutations require an exact workspace and an explicit apply or send flag. The desktop supports per-action enablement and per-target grants. Attachment reads also support one grant per workspace or all workspaces. Local CLI discovery uses `--help` and `capabilities --workspace TEAM`.

## Verification

The [CLI process tests](../tests/app/agent_cli/test_skill.py) exercise the installed entry point, SSH transfer, workspace selection, permissions, cache records, CSV, paging and formatted sends. The [catalog tests](../tests/app/core/test_slack_cli_catalog.cpp) and [parity tests](../tests/app/core/test_slack_cli_parity.cpp) check Slack request parameters and returned data against synthetic responses. The [command tests](../tests/app/core/test_agent_cli.cpp), [permission tests](../tests/app/core/test_agent_cli_request.cpp) and [live backend tests](../tests/app/core/test_agent_cli_live.cpp) cover applied changes, attachment discovery, file-grant denial before download, and read-back. These tests use disposable workspaces.

An independent test gave OMP 18.2.8 and DeepSeek V4.1 Flash a permalink and asked for a phrase from its attachment. The synthetic channel had five same-named files. The agent could use the installed skill, the CLI and files it downloaded. The answer and the fixture's storage were outside its tool environment.

| Same task and model | Tool calls | Elapsed | Result |
| --- | ---: | ---: | --- |
| CLI at `09fb479` | 37 | 137 s | Could read the message but could not identify its document. |
| CLI exposing per-message file IDs | 4 | 11.5 s | Read the skill, read the permalink, downloaded its file ID, and returned the correct phrase from the saved file. |

This is one paired usability test. The inference provider did not report a billable price.
