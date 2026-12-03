# Tell agent about...

After installing the build dependencies, enable the action in a separate build directory.

```sh
cmake -S . -B build-inquiry -DCMAKE_BUILD_TYPE=MinSizeRel -DMSGA_AGENT_INQUIRY=ON
cmake --build build-inquiry --target msga
```

Open **Settings → AI assistance → Agentic Inquiry Handler** and enter a Bash command. msga passes the exact edited prompt to its standard input. The command runs under your account when you press **Send** or **Ctrl+Enter** (**Cmd+Enter** on macOS). Bash must be on the app’s PATH. A command has 30 seconds to accept the inquiry and exit. Exit status zero closes the editor. On failure, the editor keeps your text for retry or copy.

Select text and choose **Tell agent about...**, **Why?** or **Sure**. To quote an entire message, right-click it and press **A**. The editor includes the author, time and a link when the conversation has a permalink. Selecting across messages includes each author and time. If a selection touches a collapsed app card, its complete body goes in the quote. **Why?** and **Sure** add editable questions. **Copy** works even with the handler setting empty.

To try a local handler, this command appends each inquiry to a file in your home directory.

```sh
umask 077; { cat; printf '\n\n'; } >> "$HOME/msga-inquiries.txt"
```

## Example for Claude Code in tmux on Linux

The example delivers up to 20,000 characters to an existing single-pane tmux session. It requires Python 3.9 or later, tmux and procps. Start Claude Code inside that session, leave its input empty and check it from the shell.

```sh
python3 scripts/examples/msga-tmux-inquiry.py my-agent --check
```

Enter the following command in the handler setting, substituting the script’s absolute location and your session name.

```sh
python3 /path/to/msga-tmux-inquiry.py my-agent
```

Add `--instruction 'Bring the relevant running task to the foreground.'` if you want to give your agent a standing instruction. The example checks the foreground process and waits for Claude Code to display the paste before submitting it. An occupied or unrecognized composer leaves the inquiry open in msga. [Example handler source](../scripts/examples/msga-tmux-inquiry.py)
