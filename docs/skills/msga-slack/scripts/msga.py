#!/usr/bin/env python3
"""Read, draft and send Slack messages with MSGA. Commands print one JSON result."""

import argparse
import csv
import heapq
import json
import os
import re
import secrets
import shlex
import shutil
import stat
import subprocess
import sys
import time
from datetime import date, datetime, timedelta, timezone
from datetime import time as midnight
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

TEAM = re.compile(r"[TE][A-Z0-9]+")
ROOM = re.compile(r"[CDG][A-Z0-9]+")
USER = re.compile(r"[UW][A-Z0-9]+")
TS = re.compile(r"[0-9]{9,11}\.[0-9]{6}")
KINDS = ("channel", "private", "dm", "group")
MAX_BODY = 4 * 12000 + 1024


class Failure(Exception):
    def __init__(self, code, reason, **details):
        self.code = code
        self.result = {"error": reason, **details}


def emit(data, stream=sys.stdout):
    print(json.dumps(data, ensure_ascii=False, separators=(",", ":")), file=stream)


def positive(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return number


def timestamp(value):
    if not TS.fullmatch(value):
        raise argparse.ArgumentTypeError("expected a Slack timestamp such as 1700000000.123456")
    return value


def usec(value):
    seconds, decimal = value.split(".")
    return int(seconds) * 1_000_000 + int(decimal)


def stamp(value):
    return f"{value // 1_000_000}.{value % 1_000_000:06d}"


def cache_directory():
    if os.environ.get("MSGA_CACHE_DIR"):
        return Path(os.environ["MSGA_CACHE_DIR"])
    if sys.platform == "darwin":
        return Path.home() / "Library/Caches/msga/MSGA"
    if os.name == "nt":
        return Path(os.environ["LOCALAPPDATA"]) / "msga/MSGA/cache"
    return Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "msga/MSGA"


def running():
    if sys.platform.startswith("linux"):
        for process in Path("/proc").glob("[0-9]*/exe"):
            try:
                if process.parent.stat().st_uid == os.getuid() and re.fullmatch(
                    r"msga(?:-customized-[0-9a-f]+|-[0-9.\-]+)?", process.readlink().name
                ):
                    return True
            except OSError:
                continue
        return False
    if os.name == "nt":
        rows = subprocess.check_output(
            ["tasklist", "/FI", "IMAGENAME eq msga.exe", "/FO", "CSV", "/NH"]
        )
        return any(
            row and row[0].lower() == "msga.exe"
            for row in csv.reader(rows.decode(errors="replace").splitlines())
        )
    return (
        subprocess.run(
            ["pgrep", "-u", str(os.getuid()), "-ix", "msga"],
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        ).returncode
        == 0
    )


def snapshot(path, key, *, optional=False):
    try:
        data = json.loads(path.read_bytes())
    except FileNotFoundError:
        if optional:
            return {}
        raise Failure(13, "not-cached", file=path.name) from None
    if not isinstance(data, dict) or data.get("v") != 1 or not isinstance(data.get(key), list):
        raise Failure(16, "unsupported-cache-format", file=path.name)
    return data


def cached_workspaces():
    root = cache_directory() / "workspaces"
    return {
        path.name[6:]: path
        for path in sorted(root.glob("slack_*"))
        if path.is_dir() and TEAM.fullmatch(path.name[6:])
    }


def workspace_identity(team, directory):
    info = {"id": team, "host": "", "name": ""}
    try:
        record = json.loads((directory / "workspace.json").read_bytes())
    except FileNotFoundError:
        return info  # Older installations still support exact workspace IDs.
    if (
        record.get("v") != 1
        or record.get("id") != team
        or not re.fullmatch(r"[a-z0-9-]+\.slack\.com", record.get("host", ""))
    ):
        raise Failure(16, "invalid-cached-workspace")
    return {**info, "host": record["host"], "name": record.get("name", "")}


def choose_workspace(selector, entries):
    rows = list(entries)
    if selector:
        key = selector.casefold()
        exact = [row for row in rows if row["id"].casefold() == key]
        rows = exact or [row for row in rows if row.get("name", "").casefold() == key]
    if not rows:
        raise Failure(
            13 if selector else 12, "workspace-not-found" if selector else "no-workspaces"
        )
    if len(rows) > 1:
        raise Failure(14, "ambiguous-workspace", candidates=rows)
    return rows[0]


def card_text(extra):
    """Visible text of cached blocks and attachments (app/cache/workspace_cache.cpp)."""
    parts = []

    def blocks(rows):
        for block in rows:
            if len(block) > 1 and block[1]:
                parts.append(block[1])
            if len(block) > 6:
                parts.extend(" | ".join(r) for r in block[6] if r)

    if len(extra) > 5:
        blocks(extra[5])
        for attachment in extra[4]:
            parts.extend(
                attachment[i] for i in (1, 2, 3, 5, 8) if i < len(attachment) and attachment[i]
            )
            if len(attachment) > 12:
                parts.extend(" ".join(str(v) for v in field[:2] if v) for field in attachment[12])
            if len(attachment) > 18:
                blocks(attachment[18])
    return "\n".join(dict.fromkeys(part for part in parts if part))


class Cache:
    def __init__(self, workspace, directory):
        self.workspace, self.directory = workspace, directory
        self.people = {}
        self.rooms = {}
        for row in snapshot(directory / "users.json", "u", optional=True).get("u", []):
            if len(row) < 10 or not USER.fullmatch(row[0]):
                continue
            self.people[row[0]] = {
                "kind": "user",
                "id": row[0],
                "handle": row[1],
                "name": row[2],
                "bot": bool(row[9] & 4),
                "deactivated": bool(row[9] & 32),
                "external": bool(row[9] & 64),
                "dm_ids": [],
            }
        for row in snapshot(directory / "roster.json", "c")["c"]:
            if len(row) < 12 or not ROOM.fullmatch(row[0]) or row[3] not in range(len(KINDS)):
                continue
            info = {
                "kind": KINDS[row[3]],
                "id": row[0],
                "name": row[1],
                "externally_shared": bool(row[11] & 8),
            }
            if info["kind"] == "dm":
                peer = self.people.get(row[4])
                info.update(peer_id=row[4] or None, evidence="workspace roster dmUser")
                if peer:
                    info.update(
                        name=peer["name"] or peer["handle"],
                        handle=peer["handle"],
                        deactivated=peer["deactivated"],
                    )
                    peer["dm_ids"].append(row[0])
            else:
                info["member"] = bool(row[11] & 4)
            self.rooms[row[0]] = info

    def resolve(self, query):
        key = query.strip().casefold()
        if not key:
            raise Failure(2, "empty-query")
        if ROOM.fullmatch(query) or USER.fullmatch(query):
            item = self.rooms.get(query) or self.people.get(query)
            found = [item] if item else []
        elif key.startswith("@"):
            found = [p for p in self.people.values() if p["handle"].casefold() == key[1:]]
        elif key.startswith("#"):
            found = [
                c
                for c in self.rooms.values()
                if c["kind"] in ("channel", "private") and c["name"].casefold() == key[1:]
            ]
        else:
            # A DM's label is its peer. Returning both for every person would make exact names ambiguous.
            found = [
                p
                for p in (*self.people.values(), *self.rooms.values())
                if p["kind"] != "dm"
                and (key in p["name"].casefold() or key in p.get("handle", "").casefold())
            ]
        if not found:
            raise Failure(13, "not-found")
        if len(found) != 1:
            raise Failure(14, "ambiguous", candidates=found)
        return found[0]

    def room(self, query):
        item = self.resolve(query)
        if item["kind"] != "user":
            if item["kind"] == "dm" and not item["peer_id"]:
                raise Failure(13, "unverified-dm-peer")
            return item
        ids = item["dm_ids"]
        if not ids:
            raise Failure(13, "no-cached-dm")
        if len(ids) > 1:
            raise Failure(14, "ambiguous-dm", candidates=ids)
        return self.rooms[ids[0]]

    def messages(self, channel):
        for row in snapshot(
            self.directory / "messages" / (channel + ".json"), "m", optional=True
        ).get("m", []):
            if len(row) < 8 or type(row[0]) is not int or row[0] <= 0:
                continue
            ts, root, _, author, _, replies, text, flags = row[:8]
            if not text and len(row) > 10 and isinstance(row[10], list):
                text = card_text(row[10])
            user = self.people.get(author, {})
            yield {
                "channel_id": channel,
                "ts": stamp(ts),
                "thread_ts": stamp(root) if root else "",
                "user_id": author,
                "user": user.get("name") or user.get("handle", ""),
                "reply_count": replies,
                "text": text,
                "text_missing": not text,
                "edited": bool(flags & 1),
            }

    def read(self, room, root, target, limit):
        rows = list(self.messages(room["id"]))
        focused = next((m for m in rows if m["ts"] == target), None)
        if target and not focused:
            raise Failure(13, "message-not-cached", hint="Use read --live.")
        if target and root and root not in (focused["ts"], focused["thread_ts"]):
            raise Failure(13, "target-not-in-requested-thread")
        if target and not root:
            root = focused["thread_ts"] or target
        if root:
            rows = [m for m in rows if root in (m["ts"], m["thread_ts"])]
        if not rows:
            raise Failure(13, "no-cached-messages", hint="Use read --live.")
        result = {
            "messages": newest(rows, limit),
            "thread_ts": root or None,
            "target_ts": target or None,
        }
        if focused and focused not in result["messages"]:
            result["messages"] = sorted([focused, *result["messages"]], key=lambda m: usec(m["ts"]))
        if root:
            parent = next((m for m in rows if m["ts"] == root), None)
            replies = sum(m["ts"] != root for m in rows)
            expected = parent["reply_count"] if parent else None
            result["thread_replies"] = {
                "cached": replies,
                "expected": expected,
                "incomplete": expected is None or replies < expected,
            }
        return result

    def search(self, query, target, limit):
        words = set(re.findall(r"\w+", query.casefold()))
        if not words:
            raise Failure(2, "empty-search")
        ids = [self.room(target)["id"]] if target else self.rooms
        matches = (
            m
            for channel in ids
            for m in self.messages(channel)
            if words.issubset(re.findall(r"\w+", m["text"].casefold()))
        )
        return newest(matches, limit)


def newest(messages, limit):
    return heapq.nlargest(limit, messages, key=lambda m: (usec(m["ts"]), m["channel_id"]))[::-1]


def parse_link(link):
    try:
        url = urlsplit(link)
        if (
            url.scheme != "https"
            or url.port not in (None, 443)
            or url.username
            or url.password
            or url.fragment
        ):
            raise ValueError
        host = url.hostname or ""
        archive = re.fullmatch(r"/archives/([CDG][A-Z0-9]+)/p([0-9]{15,17})/?", url.path)
        client = re.fullmatch(
            r"/client/([TE][A-Z0-9]+)/([CDG][A-Z0-9]+)/p([0-9]{15,17})/?", url.path
        )
        if client and host == "app.slack.com":
            team, channel, digits = client.groups()
        elif archive and re.fullmatch(r"[a-z0-9-]+\.slack\.com", host):
            channel, digits = archive.groups()
            team = ""
        else:
            raise ValueError
        roots = parse_qs(url.query, keep_blank_values=True).get("thread_ts", [])
        if roots and (len(roots) != 1 or not TS.fullmatch(roots[0])):
            raise ValueError
        return team, host, channel, digits[:-6] + "." + digits[-6:], roots[0] if roots else ""
    except ValueError:
        raise Failure(2, "invalid-slack-permalink") from None


def normalized(text):
    import html
    import unicodedata

    text = re.sub(
        r"<(https?://[^|>\s]+)(?:\|([^>]*))?>",
        lambda m: m[1] if not m[2] or m[2] == m[1] else m[2] + " " + m[1],
        text,
    )
    text = re.sub(
        r"\[([^\]]+)\]\((https?://[^)\s]+)\)",
        lambda m: m[2] if m[1] == m[2] else m[1] + " " + m[2],
        text,
    )
    text = re.sub(r"(?m)^(\s*)[•◦▪](?=\s)", r"\1-", html.unescape(text))
    text = re.sub(r":[a-z+\-][a-z0-9_+\-]*:", "", text)
    text = "".join(
        c for c in text if unicodedata.category(c) not in ("So", "Sk", "Cf") and c != "\ufe0f"
    )
    return " ".join(re.sub(r"[*_~`\\]", "", text).split())


MUTATIONS = {
    "send",
    "draft create",
    "draft update",
    "draft delete",
    "reaction add",
    "reaction remove",
    "channel mark",
    "channel join",
    "channel leave",
    "saved update",
    "saved clear-completed",
    "groups join",
    "groups leave",
    "groups create",
    "groups update",
    "groups members",
}


class Desktop:
    def __init__(self, timeout, start_app=False):
        self.deadline = time.monotonic() + min(timeout, 3600)
        self.executable = desktop_executable()
        self.root = cache_directory() / "agent-cli"
        self.root.mkdir(mode=0o700, parents=True, exist_ok=True)
        own_directory(self.root)
        expire_abandoned_requests(self.root)
        if start_app and not self.notify(secrets.token_hex(16)):
            launch_app()
            # Probe with a read-only request until the first account is ready. An applied
            # operation is always sent only once, including during a cold desktop launch.
            while time.monotonic() < self.deadline:
                try:
                    if self.workspaces():
                        break
                except Failure as failure:
                    if failure.code not in (11, 12):
                        raise
                time.sleep(0.15)
            else:
                raise Failure(15, "desktop-start-timeout")

    def notify(self, request_id):
        try:
            process = subprocess.run(
                [self.executable, "--agent-cli-notify=" + request_id],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                check=False,
                timeout=max(0.1, min(8, self.deadline - time.monotonic())),
            )
            return process.returncode == 0
        except (OSError, subprocess.TimeoutExpired):
            return False

    def exchange(self, args):
        change = bool(args.get("apply") or args.get("send"))
        if time.monotonic() >= self.deadline:
            raise Failure(15, "deadline-expired-before-request")
        rid = secrets.token_hex(16)
        folder = self.root / rid
        folder.mkdir(mode=0o700)
        request = folder / "request.json"
        reply = folder / "response.json"
        try:
            expires = int(time.time() + self.deadline - time.monotonic() + 0.99)
            packet = json.dumps(
                {"v": 1, "expires": expires, "args": args},
                ensure_ascii=False,
                separators=(",", ":"),
            ).encode()
            if len(packet) > 96 * 1024:
                raise Failure(2, "request-too-large")
            (folder / "response.part").touch(mode=0o600, exist_ok=False)
            with os.fdopen(
                os.open(request, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), "wb"
            ) as f:
                f.write(packet)
            notified = self.notify(rid)
            while notified and time.monotonic() < self.deadline:
                try:
                    with reply.open("rb") as source:
                        wire = source.read(10 * 1024 * 1024 + 1)
                except FileNotFoundError:
                    time.sleep(0.025)
                    continue
                if len(wire) > 10 * 1024 * 1024:
                    break
                payload = json.loads(wire)
                if (
                    payload.get("v") != 1
                    or type(payload.get("code")) is not int
                    or not isinstance(payload.get("result"), dict)
                ):
                    break
                return payload["code"], payload["result"]
            # Rename competes with the desktop's claim of the same file. If cancellation won,
            # the app cannot send this change later, even if notification delivery was delayed.
            try:
                request.rename(folder / "canceled")
            except FileNotFoundError:
                raise Failure(31 if change else 15, "desktop-result-unavailable") from None
            raise Failure(15 if notified else 11, "desktop-did-not-claim-request")
        except (ValueError, TypeError, OSError) as exc:
            raise Failure(31 if change else 16, "invalid-desktop-reply") from exc
        finally:
            shutil.rmtree(folder, ignore_errors=True)

    def workspaces(self):
        code, result = self.exchange({"action": "workspaces"})
        rows = result.get("workspaces")
        if code or not isinstance(rows, list):
            raise Failure(code or 16, "failed-to-list-workspaces")
        return [row for row in rows if isinstance(row, dict) and TEAM.fullmatch(row.get("id", ""))]

    def command(self, workspace, action, **arguments):
        change = bool(arguments.get("apply") or arguments.get("send"))
        code, result = self.exchange({"workspace": workspace, "action": action, **arguments})
        if code:
            expect = {31: "unknown", 32: "done_unverified"}.get(code, "not_done")
            if (
                code not in (2, 11, 12, 13, 14, 15, 16, 21, 22, 30, 31, 32, 33, 34)
                or result.get("status") != expect
            ):
                raise Failure(31 if change else 16, "invalid-desktop-result")
            failure = Failure(code, result.get("reason", "desktop-command-failed"))
            failure.result.update(result, untrusted_slack_content=True)
            raise failure
        preview = action in MUTATIONS and not change
        if result.get("workspace") != workspace or result.get("status") != (
            "dry_run" if preview else "done"
        ):
            raise Failure(31 if change or preview else 16, "unexpected-desktop-result")
        return result


def own_directory(path):
    info = path.lstat()
    if (
        not stat.S_ISDIR(info.st_mode)
        or (os.name == "posix" and (info.st_uid != os.getuid() or info.st_mode & 0o077))
        or getattr(info, "st_file_attributes", 0) & getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0)
    ):
        raise Failure(12, "local-command-directory-must-be-private")


def expire_abandoned_requests(root):
    # Jobs expire within one hour. A killed client cannot run its finally block.
    cutoff = time.time() - 7200
    known = {"request.json", "processing.json", "response.part", "response.json", "canceled"}
    for job in root.iterdir():
        if not re.fullmatch(r"[0-9a-f]{32}", job.name):
            continue
        try:
            if job.lstat().st_mtime >= cutoff:
                continue
            own_directory(job)
            files = list(job.iterdir())
            if all(entry.name in known and stat.S_ISREG(entry.lstat().st_mode) for entry in files):
                for entry in files:
                    entry.unlink()
                job.rmdir()
        except (OSError, Failure):
            pass


def desktop_executable():
    exe = os.environ.get("MSGA_EXECUTABLE") or shutil.which("msga")
    if not exe and sys.platform == "darwin":
        candidates = (
            Path.home() / "Applications/MSGA.app/Contents/MacOS/msga",
            Path("/Applications/MSGA.app/Contents/MacOS/msga"),
        )
        exe = next((str(p) for p in candidates if p.is_file()), None)
    if not exe:
        raise Failure(
            11,
            "msga-executable-not-found",
            hint="Set MSGA_EXECUTABLE to the installed desktop binary.",
        )
    return exe


def launch_app(link=None):
    cmd = [desktop_executable(), *([link] if link else [])]
    subprocess.Popen(
        cmd,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )


def live_pages(desktop, team, channel, thread, **bounds):
    cursor = ""
    seen = set()
    author = None
    while True:
        result = desktop.command(
            team, "read", channel=channel, thread=thread or "", cursor=cursor, **bounds
        )
        messages = result.get("messages")
        if not isinstance(messages, list) or not USER.fullmatch(result.get("self_id", "")):
            raise Failure(16, "invalid-history-page")
        if author and author != result["self_id"]:
            raise Failure(16, "workspace-identity-changed")
        author = result["self_id"]
        for msg in messages:
            if not isinstance(msg, dict) or not TS.fullmatch(msg.get("ts", "")):
                raise Failure(16, "invalid-message-timestamp")
            msg["channel_id"] = channel
            msg["text_missing"] = not msg.get("text")
        yield author, messages
        cursor = result.get("next_cursor", "")
        if not cursor:
            if result.get("has_more"):
                raise Failure(16, "incomplete-history-page")
            return
        if cursor in seen:
            raise Failure(16, "repeated-history-cursor")
        seen.add(cursor)


def read_live(desktop, team, room, root, target, since, limit):
    channel = room["id"]
    anchor = root or target
    if not since:
        since = (
            datetime.fromtimestamp(usec(anchor) // 1_000_000, timezone.utc).date()
            if anchor
            else datetime.now(timezone.utc).date() - timedelta(days=1)
        )
    oldest_seconds = max(0, int(datetime.combine(since, midnight.min, timezone.utc).timestamp()))
    oldest = stamp(oldest_seconds * 1_000_000)
    collected = {}
    focused = None
    if target and not root:
        # Channel history can identify broadcast replies that have no thread_ts in the URL.
        for _, page in live_pages(desktop, team, channel, "", target_ts=target, limit=1):
            hit = next((m for m in page if m["ts"] == target), None)
            if hit:
                root = hit.get("thread_ts") or target
                break
        root = root or target
    bounds = {"limit": 100 if root else min(limit, 100)}
    if oldest:
        bounds["oldest"] = oldest
    for _, page in live_pages(desktop, team, channel, root, **bounds):
        for msg in page:
            if oldest and usec(msg["ts"]) < usec(oldest):
                continue
            if root and msg["ts"] != root and msg.get("thread_ts") != root:
                continue
            collected[msg["ts"]] = msg
            if msg["ts"] == target:
                focused = msg
        if len(collected) > limit:
            collected = {m["ts"]: m for m in newest(collected.values(), limit)}
        # conversations.history is newest first, conversations.replies is oldest first.
        if not root and len(collected) >= limit:
            break
    if not collected or (target and not focused):
        raise Failure(13, "no-matching-live-message")
    messages = newest(collected.values(), limit)
    if focused and focused not in messages:
        messages = sorted([focused, *messages], key=lambda m: usec(m["ts"]))
    return {
        "messages": messages,
        "thread_ts": root or None,
        "target_ts": target or None,
        "since_utc": since.isoformat(),
    }


def confirm(desktop, team, room, args, text):
    want = normalized(text)
    if not want:
        raise Failure(2, "empty-comparison")
    matched = set()
    cutoff = args.after * 1_000_000
    info = {"workspace": team, "conversation": room, "thread_ts": args.thread, "after": args.after}
    try:
        for me, page in live_pages(
            desktop, team, room["id"], args.thread, oldest=stamp(cutoff), limit=100
        ):
            for msg in page:
                ts, root = msg["ts"], msg.get("thread_ts", "")
                if (
                    msg.get("user_id") != me
                    or usec(ts) < cutoff
                    or (not args.thread and root and root != ts)
                    or (args.thread and (root != args.thread or ts == args.thread))
                ):
                    continue
                if normalized(msg.get("text", "")) == want:
                    matched.add(ts)
                    if len(matched) > 1:
                        raise Failure(
                            22,
                            "duplicate",
                            live_matches=len(matched),
                            matches_ts=sorted(matched),
                            **info,
                        )
    except Failure as exc:
        if exc.code in (15, 16):
            raise Failure(
                21, "confirmation-incomplete", matches_ts=sorted(matched), **info
            ) from None
        raise
    if not matched:
        raise Failure(21, "not-confirmed", live_matches=0, **info)
    return dict(
        confirmed="exactly once",
        live_matches=1,
        matches_ts=sorted(matched),
        comparison="signed-in author, thread and normalized Slack text",
        **info,
    )


CATALOG = {
    "channels": {"list": "list visible conversations", "mine": "list joined conversations"},
    "users": {"search": "find people in the signed-in workspace"},
    "saved": {
        "list": "list saved items",
        "update": "update a saved item",
        "clear-completed": "clear completed items",
    },
    "groups": {
        "list": "list user groups",
        "mine": "list your groups",
        "join": "join a group",
        "leave": "leave a group",
        "create": "create a user group",
        "update": "update a user group",
        "members": "replace group membership",
    },
    "reaction": {"add": "add an emoji reaction", "remove": "remove an emoji reaction"},
    "channel": {
        "join": "join a channel",
        "leave": "leave a channel",
        "mark": "mark messages as read",
    },
    "files": {
        "list": "list Slack files",
        "info": "show file metadata",
        "download": "save a file locally by ID",
    },
}


def catalog_options(parser, action):
    if action in (
        "channels list",
        "channels mine",
        "users search",
        "unreads",
        "saved list",
        "groups list",
        "groups mine",
        "files list",
    ):
        parser.add_argument("--limit", type=positive, default=20)
        parser.add_argument("--cursor")
    if action in ("users search",):
        parser.add_argument("query")
    if action in ("channels list", "channels mine"):
        parser.add_argument("--query")
        parser.add_argument("--type", help="Slack conversation type")
    if action in ("unreads", "saved list"):
        parser.add_argument("--include-messages", action="store_true")
    if action == "unreads":
        parser.add_argument("--mentions-only", action="store_true")
        parser.add_argument("--include-muted", action="store_true")
    if action == "saved list":
        parser.add_argument("--filter", dest="type", choices=("saved", "completed"))
    if action in ("groups list", "groups mine"):
        parser.add_argument("--query")
        parser.add_argument("--include-users", action="store_true")
        parser.add_argument("--include-disabled", action="store_true")
    if action in MUTATIONS:
        parser.add_argument("--apply", action="store_true", help="apply the previewed change")
    if action.startswith(("reaction ", "channel ")):
        parser.add_argument("--channel", required=True)
    if action.startswith("reaction "):
        parser.add_argument("--ts", type=timestamp, required=True)
        parser.add_argument("--emoji", required=True)
    if action == "channel mark":
        parser.add_argument("--ts", type=timestamp)
    if action == "saved update":
        parser.add_argument("--item", required=True)
        parser.add_argument("--ts", type=timestamp, required=True)
        parser.add_argument("--mark")
        parser.add_argument("--date-due", type=int)
    if action in ("groups join", "groups leave", "groups update", "groups members"):
        parser.add_argument("--group", required=True)
    if action in ("groups create", "groups update"):
        parser.add_argument("--name", required=action == "groups create")
        parser.add_argument("--handle")
        parser.add_argument("--description")
        parser.add_argument("--channels", nargs="+")
    if action == "groups members":
        parser.add_argument("--users", nargs="+", required=True)
    if action == "files list":
        parser.add_argument("--channel")
        parser.add_argument("--type", help="Slack file type filter")
    if action in ("files info", "files download"):
        parser.add_argument("--file-id", dest="file_id", required=True)
    if action == "files download":
        parser.add_argument("--output", required=True, help="new local output filename")


def catalog_request(a):
    action = a.cmd + " " + a.verb if a.cmd in CATALOG else a.cmd
    if action in MUTATIONS and (not a.workspace or not TEAM.fullmatch(a.workspace)):
        raise Failure(2, "exact-team-id-required")
    desktop = Desktop(a.timeout, a.start_app)
    if a.workspace and TEAM.fullmatch(a.workspace):
        team = a.workspace
    else:
        team = choose_workspace(a.workspace, desktop.workspaces())["id"]
    client_keys = {
        "workspace",
        "cmd",
        "verb",
        "timeout",
        "start_app",
        "live",
        "allow_stale",
        "output",
        "conversation",
    }
    data = {
        ("file" if k == "file_id" else k): v
        for k, v in vars(a).items()
        if k not in client_keys and v is not None and v is not False
    }
    if a.cmd == "search" and a.conversation:
        channel = a.conversation.removeprefix("#")
        if not re.fullmatch(r"[\w.-]+", channel):
            raise Failure(2, "use-one-channel-name-with-in")
        data["query"] += " in:" + channel
    result = desktop.command(team, action, **data)
    if action == "files download" and a.output != "-":
        save_download(result, a.output)
    return dict(result, untrusted_slack_content=True), 0


def save_download(result, output):
    import base64

    try:
        binary = base64.b64decode(result.pop("data_base64"), validate=True)
    except (KeyError, ValueError, TypeError):
        raise Failure(16, "invalid-file-contents") from None
    if len(binary) > 5 * 1024 * 1024:
        raise Failure(16, "file-too-large")
    path = Path(output)
    try:
        # Exclusive creation protects existing files. File contents remain local.
        with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as stream:
            try:
                stream.write(binary)
                stream.flush()
            except OSError:
                path.unlink(missing_ok=True)
                raise
    except FileExistsError:
        raise Failure(2, "output-already-exists") from None
    result.update(path=str(path), bytes=len(binary))


def arguments(argv):
    parser = argparse.ArgumentParser(prog="msga-slack", description=__doc__, allow_abbrev=False)
    sub = parser.add_subparsers(dest="cmd", required=True)

    def add(name, desc, parent=sub, *, exact=False, stale=False):
        p = parent.add_parser(name, help=desc, allow_abbrev=False)
        p.add_argument(
            "--workspace",
            required=exact,
            help="workspace ID" if exact else "workspace ID or exact name",
        )
        if stale:
            p.add_argument(
                "--allow-stale",
                action="store_true",
                help="use the local cache while MSGA is closed",
            )
        return p

    def live_options(p):
        p.add_argument("--timeout", type=positive, default=120)
        p.add_argument(
            "--start-app", action="store_true", help="open MSGA if a live request needs it"
        )

    p = add("status", "list workspaces and check the desktop")
    p.add_argument("--live", action="store_true")
    live_options(p)
    p = add("find", "find one person, channel or DM in the cache", stale=True)
    p.add_argument("query")
    p = add("read", "read a channel, thread or Slack permalink", stale=True)
    p.add_argument("target")
    p.add_argument("--live", action="store_true")
    p.add_argument("--since", type=date.fromisoformat, help="first UTC date for a live read")
    p.add_argument("--limit", type=positive, default=20)
    p.add_argument("--thread", type=timestamp)
    live_options(p)
    p = add("search", "search words across cached messages", stale=True)
    p.add_argument("query")
    p.add_argument("--in", dest="conversation")
    p.add_argument("--live", action="store_true", help="search Slack, including uncached messages")
    p.add_argument("--cursor")
    live_options(p)
    p.add_argument("--limit", type=positive, default=20)
    p = add("open", "open a verified message permalink in MSGA")
    p.add_argument("link")
    p.add_argument("--change-operator-view", action="store_true")
    p.add_argument("--live", action="store_true", help="verify the domain through the desktop")
    live_options(p)
    p = add("confirm", "check that exactly one matching message was posted", stale=True)
    p.add_argument("--to", required=True)
    p.add_argument("--after", type=positive, required=True)
    p.add_argument("--file", required=True)
    p.add_argument("--thread", type=timestamp)
    live_options(p)

    def write_args(p, verb):
        live_options(p)
        if verb != "show":
            p.add_argument("--to", required=verb != "list")
        if verb in ("show", "update", "delete"):
            p.add_argument("--id", required=True)
        if verb in ("update", "delete"):
            p.add_argument("--expect-updated", required=True)
        if verb not in ("list", "show"):
            p.add_argument("--thread", type=timestamp)
            p.add_argument("--send" if verb == "send" else "--apply", action="store_true")
        if verb in ("create", "update", "delete", "send"):
            p.add_argument("--expect-user")
        if verb in ("create", "update", "send"):
            p.add_argument("--allow-broadcast", action="store_true")
            p.add_argument("--file", required=True)

    write_args(add("send", "preview a Slack message or explicitly post it", exact=True), "send")
    draft = sub.add_parser("draft", help="manage real Slack drafts").add_subparsers(
        dest="verb", required=True
    )
    for verb in ("list", "show", "create", "update", "delete"):
        write_args(add(verb, verb + " Slack drafts", draft, exact=True), verb)
    for group, verbs in CATALOG.items():
        group_parser = sub.add_parser(group)
        if not argv or argv[0] != group:
            continue
        choices = group_parser.add_subparsers(dest="verb", required=True)
        for verb, desc in verbs.items():
            action = group + " " + verb
            p = add(verb, desc, choices, exact=action in MUTATIONS)
            live_options(p)
            catalog_options(p, action)
    p = add("unreads", "list unread channels and DMs")
    live_options(p)
    catalog_options(p, "unreads")
    return parser.parse_args(argv)


def read_body(filename):
    if not filename:
        return None
    try:
        if filename == "-":
            raw = sys.stdin.buffer.read(MAX_BODY + 1)
        else:
            with open(filename, "rb") as source:
                raw = source.read(MAX_BODY + 1)
        if not raw or len(raw) > MAX_BODY or b"\0" in raw:
            raise Failure(2, "empty-or-oversized-message")
        text = raw.decode("utf-8").replace("\r\n", "\n")
        if not text.strip() or re.search(r"[\x00-\x08\x0b-\x1f\x7f-\x9f]", text):
            raise Failure(2, "empty-message-or-control-character")
        return text
    except (OSError, UnicodeError):
        raise Failure(2, "message-file-must-be-readable-utf8") from None


def checked_target(link, selector, entries, desktop):
    linked_team, host, channel, target, root = parse_link(link)
    if selector:
        choices = [choose_workspace(selector, entries)]
    else:
        choices = entries
    matches = [w for w in choices if (w["id"] == linked_team if linked_team else w["host"] == host)]
    if not matches and not linked_team and desktop and len(choices) == 1 and not choices[0]["host"]:
        row = choices[0]
        identity = desktop.command(row["id"], "status")
        if identity.get("workspace_host") == host:
            matches = [dict(row, host=host)]
    if not matches:
        raise Failure(
            13,
            "permalink-workspace-not-verified",
            hint="Check the selected workspace or use read --live.",
        )
    return choose_workspace(None, matches), channel, target, root


def dispatch(a, body):
    cmd = a.cmd
    if cmd in CATALOG or cmd == "unreads" or (cmd == "search" and a.live):
        return catalog_request(a)
    if cmd == "search" and a.cursor:
        raise Failure(2, "cursor-requires-live-search")
    if cmd in ("draft", "send"):
        if not TEAM.fullmatch(a.workspace) or not a.workspace.startswith("T"):
            raise Failure(2, "exact-team-id-required")
        operation = cmd if cmd == "send" else cmd + " " + a.verb
        data = {}
        for key, field, pattern in (("to", "channel", ROOM), ("expect_user", "expect_user", USER)):
            value = getattr(a, key, None)
            if value:
                if not pattern.fullmatch(value):
                    raise Failure(2, "invalid-" + key)
                data[field] = value
        for key in ("thread", "id", "expect_updated", "apply", "send", "allow_broadcast"):
            if getattr(a, key, None):
                data[key] = getattr(a, key)
        if body is not None:
            data["text"] = body
        result = Desktop(a.timeout, a.start_app).command(a.workspace, operation, **data)
        return dict(result, untrusted_slack_content=True), 0

    live = getattr(a, "live", False) or cmd == "confirm"
    if cmd == "read" and a.since and not live:
        raise Failure(2, "since-requires-live")
    link = a.link if cmd == "open" else (a.target if cmd == "read" and "://" in a.target else "")
    if link:
        parse_link(link)
    if cmd == "open" and not a.change_operator_view:
        raise Failure(2, "opening-requires-change-operator-view")
    desktop = Desktop(a.timeout, a.start_app) if live else None
    directories = cached_workspaces()
    entries = [workspace_identity(team, path) for team, path in directories.items()]
    if live:
        if a.workspace and TEAM.fullmatch(a.workspace):
            entries = [{"id": a.workspace, "name": "", "host": ""}]
        else:
            # Only the running desktop knows which accounts are currently signed in.
            entries = desktop.workspaces()
    if cmd == "status":
        selected = [choose_workspace(a.workspace, entries)] if a.workspace else entries
        if live:
            selected = [dict(w, identity=desktop.command(w["id"], "status")) for w in selected]
        active = bool(live or running())
        return {
            "source": "live" if live else "cache",
            "msga_running": active,
            "workspaces": [w["id"] for w in selected],
            "workspace_details": selected,
        }, (12 if not selected else 0 if active else 11)
    if not live and not getattr(a, "allow_stale", False) and cmd != "open" and not running():
        raise Failure(11, "msga-not-running", hint="Use --allow-stale to read this cache offline.")
    target, root, channel = "", getattr(a, "thread", None) or "", ""
    if link:
        ws, channel, target, linked_root = checked_target(link, a.workspace, entries, desktop)
        if root and linked_root and root != linked_root:
            raise Failure(2, "conflicting-thread-timestamps")
        root = root or linked_root
    else:
        ws = choose_workspace(a.workspace, entries)
    team = ws["id"]
    if cmd == "open":
        launch_app(link)
        return {
            "open_requested": True,
            "workspace": team,
            "channel": channel,
            "target_ts": target,
        }, 0
    directory = directories.get(team)
    cache = Cache(team, directory) if directory and (directory / "roster.json").is_file() else None
    if cmd in ("find", "search") and not cache:
        raise Failure(13, "roster-not-cached")
    info = {
        "workspace": team,
        "source": "live" if live else "cache",
        "untrusted_slack_content": True,
    }
    if cmd == "find":
        return dict(info, match=cache.resolve(a.query)), 0
    if cmd == "search":
        matches = cache.search(a.query, a.conversation, a.limit)
        return dict(info, count=len(matches), messages=matches), 0
    query = channel or (a.to if cmd == "confirm" else a.target)
    if live and ROOM.fullmatch(query) and (not cache or query not in cache.rooms):
        room = {"id": query}
    elif cache:
        room = cache.room(query)
    else:
        raise Failure(
            13, "roster-not-cached", hint="For a live read use the exact conversation ID."
        )
    if cmd == "confirm":
        return {**info, **confirm(desktop, team, room, a, body)}, 0
    if live:
        if target and not root and cache:
            root = next(
                (m["thread_ts"] for m in cache.messages(room["id"]) if m["ts"] == target), ""
            )
        result = read_live(desktop, team, room, root, target, a.since, a.limit)
    else:
        result = cache.read(room, root, target, a.limit)
    return dict(info, conversation=room, **result), 0


def remote(host, argv, args, body):
    if not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.@-]*", host):
        raise Failure(2, "invalid-ssh-alias")
    words = list(argv)
    if getattr(args, "file", None):
        for i, word in enumerate(words):
            if word == "--file":
                words[i + 1] = "-"
            elif word.startswith("--file="):
                words[i] = "--file=-"
    download = args.cmd == "files" and getattr(args, "verb", None) == "download"
    if download:
        for i, word in enumerate(words):
            if word == "--output":
                words[i + 1] = "-"
            elif word.startswith("--output="):
                words[i] = "--output=-"
    command = shlex.join(["env", "-u", "MSGA_SSH_HOST", "msga-slack", *words])
    uncertain = getattr(args, "apply", False) or getattr(args, "send", False)
    try:
        proc = subprocess.run(
            [
                "ssh",
                "-T",
                "-oBatchMode=yes",
                "-oStrictHostKeyChecking=yes",
                "-oConnectTimeout=8",
                "--",
                host,
                command,
            ],
            check=False,
            input=(body or "").encode(),
            capture_output=True,
            timeout=getattr(args, "timeout", 120) + 15,
        )
    except (OSError, subprocess.TimeoutExpired):
        raise Failure(31 if uncertain else 10, "remote-helper-unavailable") from None
    code = proc.returncode
    if code not in (0, 2, 10, 11, 12, 13, 14, 15, 16, 21, 22, 30, 31, 32, 33, 34):
        raise Failure(31 if uncertain else 10, "ssh-outcome-unknown")
    try:
        result = json.loads(proc.stdout or proc.stderr)
        if not isinstance(result, dict):
            raise TypeError
    except (ValueError, TypeError, UnicodeError):
        raise Failure(31 if uncertain else 10, "invalid-remote-result") from None
    if not code and download and args.output != "-":
        save_download(result, args.output)
    return result, code


def main(argv):
    args = arguments(argv)
    try:
        body = read_body(getattr(args, "file", None))
        host = os.environ.get("MSGA_SSH_HOST")
        result, code = remote(host, argv, args, body) if host else dispatch(args, body)
        emit(result)
        return code
    except Failure as error:
        emit(error.result, sys.stderr)
        return error.code
    except (OSError, ValueError, TypeError, KeyError, IndexError, subprocess.SubprocessError):
        emit({"error": "unreadable-local-data"}, sys.stderr)
        return 16


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
