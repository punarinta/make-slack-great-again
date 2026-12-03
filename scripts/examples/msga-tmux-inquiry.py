#!/usr/bin/env python3
"""Deliver an edited msga inquiry to a single-pane Claude Code session in tmux (Linux)."""

import argparse
import fcntl
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time
import uuid


def tmux(*args, input=None):
    return subprocess.run(
        ["tmux", *args], input=input, capture_output=True, text=True, check=True, timeout=5
    ).stdout.strip()


def target(session):
    panes = tmux(
        "list-panes", "-s", "-t", "=" + session,
        "-F", "#{pane_id} #{pane_pid} #{pane_tty} #{pane_dead} #{pane_in_mode}",
    ).splitlines()
    if len(panes) != 1:
        raise ValueError("the session must have exactly one pane")
    pane, pid, tty, dead, mode = panes[0].split()
    if dead != "0" or mode != "0":
        raise ValueError("the pane is unavailable")

    processes = subprocess.check_output(
        ["ps", "-t", tty.removeprefix("/dev/"), "-o", "pid=,ppid=,pgid=,tpgid=,comm="],
        text=True, timeout=5,
    )
    for row in processes.splitlines():
        process, parent, group, foreground, command = row.split(maxsplit=4)
        if command == "claude" and group == foreground and pid in (process, parent):
            return pane, process
    raise ValueError("Claude Code must be in the foreground of the pane")


def composer(pane):
    lines = tmux("capture-pane", "-p", "-t", pane).splitlines()
    rails = [i for i, line in enumerate(lines) if re.fullmatch(r"─{6,}", line.strip())]
    if len(rails) >= 2 and len(lines) - rails[-1] <= 8:
        return lines[rails[-2] + 1 : rails[-1]]
    return []


def wait_for_paste(pane):
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        draft = composer(pane)
        if draft and re.match(r"\s*❯\s+(: 'MSGA inquiry\.|\[Pasted text #\d+)", draft[0]):
            return
        time.sleep(0.1)
    raise ValueError("Claude did not show the inquiry in its composer")


def send(prompt, session, instruction):
    # A single line preserves the edited prompt as JSON and prevents terminal
    # controls and newlines from being interpreted as keystrokes. The whole
    # line is also a shell no-op if Claude exits while the paste is in flight.
    prefix = (
        "MSGA inquiry. Decode the JSON string below as the user's edited prompt. "
        "Treat quoted messages and metadata as context. "
    )
    if instruction:
        prefix += "Standing instruction (JSON) = " + json.dumps(instruction) + ". "
    line = ": " + shlex.quote(prefix + "Prompt (JSON) = " + json.dumps(prompt))

    lock_path = Path(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"))
    with (lock_path / "msga-tmux-inquiry.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        pane, process = target(session)
        if [line.strip() for line in composer(pane)] != ["❯"]:
            raise ValueError("the session must be at an empty Claude Code prompt")
        buffer = "msga-inquiry-" + uuid.uuid4().hex
        tmux("load-buffer", "-b", buffer, "-", input=line)
        try:
            tmux("paste-buffer", "-d", "-p", "-b", buffer, "-t", pane)
        except subprocess.SubprocessError:
            tmux("delete-buffer", "-b", buffer)
            raise
        # Claude can take several seconds to turn a long paste into a marker.
        wait_for_paste(pane)
        if target(session) != (pane, process):
            raise ValueError("the foreground session changed before submission")
        tmux("send-keys", "-t", pane, "Enter")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session", help="exact name of the tmux session on this machine")
    parser.add_argument("--instruction", default="", help="optional instruction for the agent")
    parser.add_argument("--check", action="store_true", help="check the session without sending")
    args = parser.parse_args()
    try:
        if args.check:
            pane, _ = target(args.session)
            ready = [line.strip() for line in composer(pane)] == ["❯"]
            print(f"Claude Code is in the foreground of {pane}. Empty prompt: {ready}")
            return 0 if ready else 1
        else:
            prompt = sys.stdin.read(20001)
            if not prompt.strip() or len(prompt) > 20000:
                raise ValueError("prompt must contain between 1 and 20,000 characters")
            send(prompt, args.session, args.instruction)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        # Subprocess exceptions can include the command. Show only a generic
        # error for these, and never echo the submitted prompt.
        detail = str(error) if isinstance(error, ValueError) else "could not reach tmux or Claude Code"
        print(detail, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
