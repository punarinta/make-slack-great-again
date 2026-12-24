"""Exercise the installed CLI process against a disposable cache and local desktop."""

import contextlib
import json
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

# test_skill.py MSGA_SLACK runs the suite; the other suites import its fixtures.
CLI_COMMAND = [str(Path(sys.argv.pop(1)).absolute())] if __name__ == "__main__" else []
TEAM, ROOM, PEER = "TDEMO", "CROOM", "UPEER"
PARENT, REPLY, LAST = "1700000001.000000", "1700000002.000000", "1700000003.000000"
LINK = "https://lumen.slack.com/archives/CROOM/p1700000002000000"


def record_args(args):
    """Request full records for native commands whose default output is rows."""
    if args[0] in ("read", "search", "channels", "users", "unreads", "saved", "groups", "files"):
        return (args[0], "--json", *args[1:])
    return args


def write_cache(root, team=TEAM, host="lumen.slack.com", messages=3):
    directory = root / "workspaces" / ("slack_" + team)
    (directory / "messages").mkdir(parents=True)

    def put(file, **data):
        (directory / file).write_text(json.dumps(dict(v=1, **data)), encoding="utf-8")

    put("workspace.json", id=team, host=host, name="Lumen")

    def person(uid, handle, name):
        return [uid, handle, name, "", "", "", "", "", 0, 2]

    def room(cid, label, kind, peer, flags):
        return [cid, label, "", kind, peer, [], 2, 0, 0, 0, 0, flags]

    put(
        "users.json",
        u=[person(PEER, "river", "River West"), person("UWEST", "west", "Kai West")],
    )
    put(
        "roster.json",
        c=[room(ROOM, "engineering", 0, "", 12), room("DPEER", "", 2, PEER, 0)],
    )
    values = []
    for i in range(1, messages + 1):
        ts = (1_700_000_000 + i) * 1_000_000
        values.append(
            [
                ts,
                1_700_000_001_000_000 if i == 2 else 0,
                0,
                PEER,
                "",
                2 if i == 1 else 0,
                "Bright green" if i == 2 else "green" if i == 3 else "root",
                0,
                [],
                [],
                None,
            ]
        )
    put("messages/" + ROOM + ".json", m=values)
    return directory


def exact(sock, count):
    data = bytearray()
    while len(data) < count:
        block = sock.recv(count - len(data))
        if not block:
            raise EOFError
        data.extend(block)
    return bytes(data)


def announced(peer):
    """The request ID a second launch hands to the running desktop."""
    magic, version, size = struct.unpack("<4sII", exact(peer, 12))
    payload, words = exact(peer, size), []
    while payload:
        length = struct.unpack("<I", payload[:4])[0]
        words.append(payload[4:4 + length].decode())
        payload = payload[4 + length:]
    peer.sendall(b"A")
    match = re.fullmatch("--agent-cli-notify=([0-9a-f]{32})", words[-1])
    assert (magic, version, len(words)) == (b"PLAT", 1, 3) and match, words
    return match[1]


def finish(job, reply):
    (job / "response.part").write_text(json.dumps({"v": 1, **reply}))
    (job / "response.part").rename(job / "response.json")


@contextlib.contextmanager
def desktop(scratch, answer):
    """The running desktop as the command line sees it: a socket and a private directory."""
    if not sys.platform.startswith("linux"):
        raise unittest.SkipTest("the stand-in speaks the Linux instance channel")
    calls = []
    sock = socket.socket(socket.AF_UNIX)
    sock.bind(str(scratch / "plat-msga.sock"))
    sock.listen()

    def serve():
        while True:
            peer, _ = sock.accept()
            with peer:
                try:
                    job = next(scratch.rglob("agent-cli/" + announced(peer)))
                except EOFError:
                    continue  # only asked whether a desktop runs
                except ConnectionError:
                    return
            (job / "request.json").rename(job / "processing.json")
            request = json.loads((job / "processing.json").read_bytes())["args"]
            calls.append(request)
            result = answer(request)
            if result is not None:
                finish(job, result)

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    try:
        yield calls
    finally:
        with socket.socket(socket.AF_UNIX) as last:
            last.connect(str(scratch / "plat-msga.sock"))
            last.sendall(b"stop" + bytes(8))
            thread.join(3)
        sock.close()
        (scratch / "plat-msga.sock").unlink()


def response(**extra):
    return {
        "code": 0,
        "result": dict(
            workspace=TEAM,
            status="done",
            self_id=PEER,
            workspace_host="lumen.slack.com",
            **extra,
        ),
    }


def msg(ts, body, thread="", author=PEER):
    return {"ts": ts, "text": body, "thread_ts": thread, "user_id": author}


class Skill(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        self.root = Path(self.scratch.name)
        self.dir = write_cache(self.root)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("MSGA_")}
        self.env["HOME"] = str(self.root)
        self.env["XDG_RUNTIME_DIR"] = str(self.root)
        self.env["PATH"] = str(self.root)
        self.env.update(
            MSGA_CACHE_DIR=str(self.root),
            MSGA_SSH_HOST="",
            XDG_CONFIG_HOME=str(self.root / "config"),
        )

    def cli(self, *args, code=0, body=None, **environment):
        if "--help" not in args:
            args = record_args(args)
        result = subprocess.run(
            [*CLI_COMMAND, *args],
            input=body,
            check=False,
            capture_output=True,
            encoding="utf-8",
            env={**self.env, **environment},
            timeout=12,
        )
        self.assertEqual(result.returncode, code, result.stdout + result.stderr)
        return json.loads(result.stdout or result.stderr)

    def test_find_room_and_dm(self):
        hit = self.cli("find", "@river", "--allow-stale")["match"]
        self.assertEqual(hit["dm_ids"], ["DPEER"])
        self.assertTrue(
            self.cli("find", "#engineering", "--allow-stale")["match"][
                "externally_shared"
            ]
        )
        hit = self.cli("find", "West", "--allow-stale", code=14)
        self.assertEqual(len(hit["candidates"]), 2)

    def test_cached_message_dates_and_thread_gaps(self):
        result = self.cli(
            "read", LINK, "--allow-stale", "--workspace", "Lumen", "--limit", "1"
        )
        self.assertEqual([r["ts"] for r in result["messages"]], [REPLY])
        self.assertEqual(result["thread_ts"], PARENT)
        self.assertEqual(
            result["thread_replies"], {"expected": 2, "cached": 1, "incomplete": True}
        )
        self.cli("read", LINK.replace("lumen", "other"), "--allow-stale", code=13)
        twice = LINK + "?thread_ts=1700000001.000000&thread_ts=1700000001.000000"
        for link in (LINK.replace("https://", "https://user@"), twice):
            self.cli("read", link, "--allow-stale", code=2)
        self.cli(
            "read",
            LINK.replace("lumen.slack.com", "lumen.slack.com.example.org"),
            "--allow-stale",
            code=2,
        )
        result = self.cli("read", ROOM, "--allow-stale", "--limit", "2")
        self.assertEqual([m["ts"] for m in result["messages"]], [REPLY, LAST])
        self.cli("read", ROOM, "--allow-stale", "--since", "2023-01-01", code=2)

    def test_app_card_without_fallback_is_searchable(self):
        path = self.dir / "messages" / (ROOM + ".json")
        data = json.loads(path.read_text())
        row = data["m"][0]
        row[6] = ""
        row[10] = [
            "bot_message",
            "Fixture",
            "",
            [],
            [],
            [[0, "Rebuild queued", "", "", 0, 0, []]],
        ]
        path.write_text(json.dumps(data))
        one = self.cli("search", "queued", "--allow-stale")
        self.assertEqual([m["text"] for m in one["messages"]], ["Rebuild queued"])

    def test_cached_permalink_exposes_stable_file_ids_from_direct_and_forwarded_shares(
        self,
    ):
        path = self.dir / "messages" / (ROOM + ".json")
        data = json.loads(path.read_text())
        row = data["m"][1]
        row[6] = ""
        file = [
            "FDOC",
            "notes.md",
            "text/markdown",
            "",
            "/private/local",
            "",
            "",
            12,
            0,
            0,
            0,
            "https://private.invalid/download",
            "",
            "",
            "Meeting notes",
        ]
        forwarded = [""] * 19 + [[["FBIN"], file]]
        row[10] = ["file_share", "", "", [file], [forwarded], []]
        path.write_text(json.dumps(data))
        result = self.cli("read", LINK, "--allow-stale")
        message = next(m for m in result["messages"] if m["ts"] == result["target_ts"])
        self.assertEqual(
            message["files"],
            [
                {
                    "id": "FDOC",
                    "name": "notes.md",
                    "title": "Meeting notes",
                    "mimetype": "text/markdown",
                    "size": 12,
                },
                {"id": "FBIN"},
            ],
        )
        self.assertNotIn("private", json.dumps(message["files"]))
        hits = self.cli("search", "Meeting notes", "--allow-stale")
        self.assertEqual([m["ts"] for m in hits["messages"]], [REPLY])

    def test_live_page_handles_all_activity_and_resume_and_keeps_file_handles(self):
        def serve(args):
            if not args["cursor"]:
                row = dict(msg(PARENT, "joined"), subtype="channel_join")
                return response(messages=[row], next_cursor="next")
            return response(messages=[dict(msg(REPLY, ""), files=[{"id": "FDOC"}])])

        with desktop(self.root, serve) as calls:
            args = ["read", ROOM, "--workspace", TEAM, "--live"]
            first = self.cli(*args, "--limit", "1w")
            self.assertEqual((first["messages"], first["next_cursor"]), ([], "next"))
            self.assertEqual(
                float(calls[-1]["latest"]) - float(calls[-1]["oldest"]), 7 * 86400
            )
            more = self.cli(
                *args, "--thread", PARENT, "--cursor", "next"
            )
            self.assertEqual(more["messages"][0]["files"][0]["id"], "FDOC")
            self.assertEqual(calls[-1]["thread"], PARENT)
            including = self.cli(
                *args, "--page", "--include-activity"
            )
            self.assertEqual(including["messages"][0]["subtype"], "channel_join")

    def test_complete_directory_and_workspace_alias_and_search_filters(self):
        def serve(args):
            if args["action"] == "workspaces":
                return response(
                    workspaces=[
                        {
                            "id": TEAM,
                            "name": "A",
                            "host": "lumen.slack.com",
                            "active": True,
                        },
                        {"id": "TSECOND", "name": "B", "host": "elsewhere.slack.com"},
                    ]
                )
            if args["action"] == "directory users":
                if args.get("cursor"):
                    return response(users=[{"id": PEER, "name": "river"}])
                return response(
                    users=[{"id": "UALPHA", "name": "alpha"}], next_cursor="page2"
                )
            return response(messages=[])

        with desktop(self.root, serve) as calls:
            rows = self.cli(
                "directory", "users", "--workspace", "lumen"
            )["users"]
            self.assertEqual([u["id"] for u in rows], ["UALPHA", PEER])
            run = subprocess.run(
                [
                    *CLI_COMMAND,
                    "directory",
                    "users",
                    "--workspace",
                    "lumen",
                    "--format",
                    "csv",
                ],
                env=self.env,
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn(
                "UserID,UserName,RealName,DisplayName,Email,Title,DMChannelID",
                run.stdout,
            )
            self.assertIn("UPEER,river,", run.stdout)
            self.cli(
                "search",
                "--live",
                "--from-user",
                "@river",
                "--threads-only",
            )
            self.assertEqual(
                (
                    calls[-1]["workspace"],
                    calls[-1]["filter_users_from"],
                    calls[-1]["filter_threads_only"],
                ),
                (TEAM, "@river", True),
            )

    def test_structured_send_previews_exact_recipient_and_blocks(self):
        def serve(args):
            if args["action"] == "users search":
                return response(
                    users=[{"id": PEER, "name": "river", "dm_channel_id": "DPEER"}]
                )
            return {"code": 0, "result": {"workspace": TEAM, "status": "dry_run"}}

        blocks = [
            {"type": "section", "text": {"type": "plain_text", "text": "Schedule"}}
        ]
        with desktop(self.root, serve) as calls:
            self.cli(
                "send",
                "--workspace",
                TEAM,
                "--to",
                "@river",
                "--blocks-file",
                "-",
                "--content-type",
                "text/markdown",
                body=json.dumps({"blocks": blocks, "text": "Fallback"}),
            )
            self.assertEqual(
                (
                    calls[-1]["channel"],
                    calls[-1]["expect_user"],
                    calls[-1]["text"],
                    calls[-1]["blocks"],
                ),
                ("DPEER", PEER, "Fallback", blocks),
            )
            self.assertFalse(calls[-1].get("send"))

    def test_search_words_and_limited_results(self):
        hit = self.cli(
            "search", "GREEN bright", "--in", "#engineering", "--allow-stale"
        )["messages"]
        self.assertEqual([m["ts"] for m in hit], [REPLY])
        self.assertEqual(self.cli("search", "tree", "--allow-stale")["count"], 0)

    def test_cross_workspace_resolution_and_old_caches(self):
        write_cache(self.root, "TSECOND", "elsewhere.slack.com")
        self.cli("read", ROOM, "--allow-stale", code=14)
        link = "https://app.slack.com/client/TDEMO/CROOM/p1700000002000000"
        self.assertEqual(self.cli("read", link, "--allow-stale")["workspace"], TEAM)
        self.cli("read", link, "--workspace", "TSECOND", "--allow-stale", code=13)
        (self.dir / "workspace.json").unlink()
        self.assertEqual(
            self.cli("read", ROOM, "--workspace", TEAM, "--allow-stale")["workspace"],
            TEAM,
        )
        self.cli("read", LINK, "--workspace", TEAM, "--allow-stale", code=13)

    @unittest.skipUnless(os.name == "posix", "fixture executable uses a shell")
    def test_open_exact_link_requires_explicit_view_change(self):
        stub = self.root / "desktop"
        marker = self.root / "view"
        stub.write_text('#!/bin/sh\nprintf \'%s\' "$1" > "$MSGA_TEST_VIEW"\n')
        stub.chmod(0o700)
        opts = {"MSGA_EXECUTABLE": str(stub), "MSGA_TEST_VIEW": str(marker)}
        self.cli("open", LINK, code=2, **opts)
        self.cli(
            "open",
            LINK.replace("lumen", "other"),
            "--change-operator-view",
            code=13,
            **opts,
        )
        self.assertFalse(marker.exists())
        self.cli("open", LINK, "--change-operator-view", **opts)
        for _ in range(50):
            if marker.exists():
                break
            time.sleep(0.01)
        self.assertEqual(marker.read_text(), LINK)

    def test_word_and_name_matching_folds_unicode(self):
        path = self.dir / "users.json"
        users = json.loads(path.read_text())
        users["u"][0][2] = "Straße"
        path.write_text(json.dumps(users))
        path = self.dir / "messages" / (ROOM + ".json")
        messages = json.loads(path.read_text())
        messages["m"][1][6] = "Straße 𐐀 ﹩ green⁂blue"
        path.write_text(json.dumps(messages))
        self.assertEqual(self.cli("find", "STRASSE", "--allow-stale")["match"]["id"], PEER)
        result = self.cli("search", "STRASSE 𐐨 blue", "--allow-stale")
        self.assertEqual([m["ts"] for m in result["messages"]], [REPLY])

    def test_messages_print_one_line_each_unless_json_is_requested(self):
        run = lambda *args: subprocess.run(
            [*CLI_COMMAND, *args], capture_output=True, text=True, env=self.env, timeout=8)
        full = self.cli("read", ROOM, "--allow-stale")
        proc = run("read", ROOM, "--allow-stale")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        head, columns, *rows = proc.stdout.splitlines()
        self.assertTrue(head.startswith(f"# workspace={TEAM} source=cache channel={ROOM} name=engineering"), head)
        self.assertEqual(columns, "ts\ttime_utc\tauthor\tnotes\ttext")
        self.assertEqual([row.split("\t")[0] for row in rows], [m["ts"] for m in full["messages"]])
        for row, message in zip(rows, full["messages"]):
            cells = row.split("\t")
            self.assertEqual(len(cells), 5, row)
            self.assertEqual(cells[1], "2023-11-14 22:13")
            self.assertEqual(cells[2], message["user"] or message["username"] or message["user_id"])
            self.assertEqual(cells[4], message["text"].replace("\\", "\\\\").replace("\n", "\\n").replace("\t", "\\t"))
        self.assertLess(len(proc.stdout), len(json.dumps(full)) // 2)
        found = run("search", "GREEN bright", "--in", "#engineering", "--allow-stale")
        self.assertEqual(found.stdout.splitlines()[1], "ts\ttime_utc\tauthor\tchannel\tnotes\ttext")
        self.assertEqual(found.stdout.splitlines()[2].split("\t")[3], ROOM)
        # A cached mention carries the person's name from the cached directory.
        path = self.dir / "messages" / (ROOM + ".json")
        messages = json.loads(path.read_text())
        users = json.loads((self.dir / "users.json").read_text())["u"]
        person = next(u for u in users if u[2])
        messages["m"][1][6] = f"ask <@{person[0]}> or <@UNOBODY>"
        path.write_text(json.dumps(messages))
        named = self.cli("read", ROOM, "--allow-stale")["messages"]
        self.assertEqual([m["mentions"] for m in named if "mentions" in m], [{person[0]: person[2]}])
        self.assertIn(f"\task @{person[2]} or <@UNOBODY>\n", run("read", ROOM, "--allow-stale").stdout)
        proc = run("read", ROOM, "--allow-stale")
        # Errors stay JSON on stderr, and a session wraps the lines as one JSON string.
        missing = run("read", "#nowhere", "--allow-stale")
        self.assertEqual((missing.returncode, json.loads(missing.stderr)["error"]), (13, "not-found"))
        # A miss names what is near, and an unknown workspace names the known ones.
        near = run("find", "#engin", "--allow-stale")
        self.assertEqual(json.loads(near.stderr), {"error": "not-found", "candidates": ["#engineering"]})
        person = run("find", "@riv", "--allow-stale")
        self.assertEqual(json.loads(person.stderr), {"error": "not-found", "candidates": ["@river"]})
        other = json.loads(run("read", ROOM, "--workspace", "nowhere", "--allow-stale").stderr)
        self.assertEqual((other["error"], [w["id"] for w in other["candidates"]]),
                         ("workspace-not-found", [TEAM]))
        # MSGA_SLACK_WORKSPACE stands in for --workspace on reads, and an explicit one wins.
        self.env["MSGA_SLACK_WORKSPACE"] = "nowhere"
        self.assertEqual(json.loads(run("read", ROOM, "--allow-stale").stderr)["error"], "workspace-not-found")
        self.assertEqual(run("read", ROOM, "--workspace", TEAM, "--allow-stale").returncode, 0)
        del self.env["MSGA_SLACK_WORKSPACE"]
        session = subprocess.run(
            [*CLI_COMMAND, "session"], input=json.dumps(["read", ROOM, "--allow-stale"]) + "\n",
            text=True, capture_output=True, timeout=8, env=self.env, check=True)
        self.assertEqual(json.loads(session.stdout), {"code": 0, "result": proc.stdout})
    def test_status_and_live_read_without_cache(self):
        def serve(args):
            if args["action"] == "workspaces":
                return response(
                    workspaces=[
                        {"id": TEAM, "name": "Lumen", "host": "lumen.slack.com"}
                    ]
                )
            return response(
                messages=[msg(PARENT, "root")], has_more=False, next_cursor=""
            )

        with desktop(self.root, serve) as calls:
            opts = {
                "MSGA_CACHE_DIR": str(self.root / "empty"),
            }
            self.assertEqual(self.cli("workspaces", **opts)["workspaces"][0]["id"], TEAM)
            self.assertEqual([call["action"] for call in calls], ["workspaces"])
            self.assertEqual(self.cli("status", "--live", **opts)["workspaces"], [TEAM])
            result = self.cli(
                "read",
                ROOM,
                "--workspace",
                TEAM,
                "--live",
                "--since",
                "2023-11-14",
                **opts,
            )
            self.assertEqual(result["messages"][0]["text"], "root")
            self.assertEqual(calls[-1]["oldest"], "1699920000.000000")

    def test_thread_pagination_keeps_selected_reply(self):
        def serve(args):
            if args["action"] == "status":
                return response()
            second = bool(args["cursor"])
            rows = (
                [msg(LAST, "later", PARENT)]
                if second
                else [msg(PARENT, "root"), msg(REPLY, "focus", PARENT)]
            )
            return response(
                messages=rows, has_more=not second, next_cursor="" if second else "more"
            )

        with desktop(self.root, serve) as calls:
            result = self.cli(
                "read",
                LINK,
                "--workspace",
                TEAM,
                "--live",
                "--limit",
                "1",
            )
            self.assertEqual([row["ts"] for row in result["messages"]], [REPLY, LAST])
            self.assertEqual(
                [x["thread"] for x in calls if x["action"] == "read"],
                [PARENT, PARENT],
            )

    def test_confirm_across_pages_with_sender_and_thread_checks(self):
        pages = [
            [msg(PARENT, "hello", author="UOTHER"), msg(REPLY, "hello", PARENT)],
            [msg(LAST, "*hello* :wave:")],
        ]

        def serve(args):
            index = int(bool(args["cursor"]))
            return response(
                messages=pages[index],
                has_more=index == 0,
                next_cursor="p2" if index == 0 else "",
            )

        with desktop(self.root, serve) as calls:
            args = [
                "confirm",
                "--workspace",
                TEAM,
                "--to",
                ROOM,
                "--after",
                "1700000000",
                "--file",
                "-",
            ]
            self.assertEqual(
                self.cli(*args, body="hello")["matches_ts"],
                [LAST],
            )
            self.assertEqual(len(calls), 2)
            pages[0].append(msg(PARENT, "hello"))
            self.cli(*args, body="hello", code=22)
            self.cli(*args, body="missing", code=21)
            self.assertEqual(
                self.cli(
                    *args, "--thread", PARENT, body="hello"
                )["matches_ts"],
                [REPLY],
            )

    def test_incomplete_pagination_cannot_confirm(self):
        def serve(args):
            return response(
                messages=[msg(PARENT, "one")], has_more=True, next_cursor="same"
            )

        with desktop(self.root, serve) as calls:
            self.cli(
                "confirm",
                "--to",
                ROOM,
                "--after",
                "1700000000",
                "--workspace",
                TEAM,
                "--file",
                "-",
                body="one",
                code=21,
            )
            self.assertEqual(len(calls), 2)

    def test_edit_previews_then_applies_one_request(self):
        def serve(args):
            if args["action"] == "edit" and not args.get("apply"):
                return {"code": 0, "result": {"status": "dry_run", "workspace": TEAM}}
            return response()

        with desktop(self.root, serve) as calls:
            opts = {}
            args = ["edit", "--workspace", TEAM, "--to", ROOM, "--ts", REPLY]
            args += ["--thread", PARENT, "--file", "-"]
            self.cli(*args, body="fixed\n", **opts)
            self.assertEqual(calls[-1]["action"], "edit")
            self.assertEqual(calls[-1]["ts"], REPLY)
            self.assertEqual(calls[-1]["thread"], PARENT)
            self.assertEqual(calls[-1]["text"], "fixed\n")
            self.assertNotIn("apply", calls[-1])
            prior = len(calls)
            self.cli(*args, "--send", body="fixed", code=2, **opts)
            self.cli("edit", "--workspace", TEAM, "--to", ROOM, "--file", "-",
                     body="fixed", code=2, **opts)
            self.cli(*args, body="", code=2, **opts)
            self.assertEqual(len(calls), prior)
            self.cli(*args, "--apply", body="fixed", **opts)
            self.assertTrue(calls[-1]["apply"])

    def test_drafts_and_send_use_one_request_and_preserve_input(self):
        def serve(args):
            if args.get("send"):
                return None  # Simulate a lost reply after delivery.
            if args["action"] in (
                "draft create",
                "draft update",
                "draft delete",
                "send",
            ) and not args.get("apply"):
                return {"code": 0, "result": {"status": "dry_run", "workspace": TEAM}}
            return response()

        with desktop(self.root, serve) as calls:
            opts = {}
            for verb in ("list", "show", "create", "update", "delete"):
                args = ["draft", verb, "--workspace", TEAM]
                if verb != "show":
                    args += ["--to", ROOM]
                if verb in ("show", "update", "delete"):
                    args += ["--id", "Dr12345"]
                if verb in ("update", "delete"):
                    args += ["--expect-updated", "1700000001.000000"]
                body = None
                if verb in ("create", "update"):
                    args += ["--file", "-"]
                    body = "Line one\nLiteral *two*\n"
                self.cli(*args, body=body, **opts)
                self.assertEqual(calls[-1]["action"], "draft " + verb)
                if body:
                    self.assertEqual(calls[-1]["text"], body)
                if verb in ("create", "update", "delete"):
                    self.cli(*args, "--apply", body=body, **opts)
                    self.assertTrue(calls[-1]["apply"])
            common = [
                "send",
                "--workspace",
                TEAM,
                "--to",
                "DPEER",
                "--expect-user",
                PEER,
                "--file",
                "-",
            ]
            self.cli(*common, body="hi", **opts)
            prior = len(calls)
            self.cli(*common, "--send", "--timeout", "1", body="hi", code=31, **opts)
            self.assertEqual(len(calls), prior + 1)
            self.assertEqual(calls[-1]["expect_user"], PEER)
            self.cli(
                "send",
                "--workspace",
                "Lumen",
                "--to",
                ROOM,
                "--file",
                "-",
                body="hi",
                code=2,
                **opts,
            )
            self.assertEqual(len(calls), prior + 1)

    def test_abandoned_requests_are_removed_after_the_maximum_lease(self):
        jobs = self.root / "agent-cli"
        jobs.mkdir(mode=0o700)
        old = jobs / ("a" * 32)
        recent = jobs / ("c" * 32)
        for job in (old, recent):
            job.mkdir(mode=0o700)
        (old / "response.json").touch()
        os.utime(old, (1, 1))
        with desktop(self.root, lambda args: response(workspaces=[])):
            self.cli("status", "--live", code=12)
        self.assertFalse(old.exists())
        self.assertTrue(recent.exists())

    def test_directory_and_action_command_arguments(self):
        def serve(args):
            if args["action"] in (
                "reaction add",
                "channel mark",
                "saved update",
                "groups members",
            ) and not args.get("apply"):
                return {"code": 0, "result": {"workspace": TEAM, "status": "dry_run"}}
            return response(rows=[])

        with desktop(self.root, serve) as calls:
            for action, flags in [
                ("channels list", ["--query", "dev"]),
                ("channels mine", []),
                ("users search", ["river"]),
                ("search", ["--live", "from:river after:2023-11-13"]),
                ("unreads", ["--mentions-only"]),
                ("saved list", []),
                ("groups list", ["--include-users"]),
                ("groups mine", []),
                ("files list", ["--channel", ROOM]),
                ("files info", ["--file-id", "F01"]),
                (
                    "reaction add",
                    ["--channel", ROOM, "--ts", PARENT, "--emoji", "wave"],
                ),
                ("channel mark", ["--channel", ROOM, "--ts", PARENT]),
                (
                    "saved update",
                    ["--item", ROOM, "--ts", PARENT, "--mark", "completed"],
                ),
                ("groups members", ["--group", "S01", "--users", PEER, "UOTHER"]),
            ]:
                self.cli(
                    *action.split(), "--workspace", TEAM, *flags
                )
                self.assertEqual(calls[-1]["action"], action)
                self.assertEqual(calls[-1]["workspace"], TEAM)
                self.assertFalse(calls[-1].get("apply"))
            self.assertEqual(calls[-1]["users"], [PEER, "UOTHER"])
            self.cli(
                "reaction",
                "add",
                "--workspace",
                TEAM,
                "--channel",
                ROOM,
                "--ts",
                PARENT,
                "--emoji",
                "wave",
                "--apply",
            )
            self.assertTrue(calls[-1]["apply"])

    @unittest.skipUnless(os.name == "posix", "POSIX permissions")
    def test_reject_shared_request_directory(self):
        path = self.root / "agent-cli"
        path.mkdir(mode=0o755)
        path.chmod(0o755)
        self.cli("status", "--live", code=12)

    def test_capabilities_respect_workspace_override_and_default_read_grant(self):
        root = (self.root / "Library/Application Support/msga/MSGA"
                if sys.platform == "darwin" else self.root / "config/msga")
        root.mkdir(parents=True)
        rules = root / "agent-cli-permissions.json"
        rules.write_text(
            json.dumps(
                {
                    "v": 1,
                    "workspaces": {
                        "*": {
                            "files download": True,
                            "send": True,
                            "download_limit_mib": 32,
                        },
                        "TSECOND": {
                            "files download": False,
                            "enabled_actions": ["read", "files download"],
                            "download_limit_mib": 1025,
                        },
                    },
                }
            )
        )
        rules.chmod(0o600)
        actions = {
            a["action"]: a
            for a in self.cli("capabilities", "--workspace", TEAM)["actions"]
        }
        self.assertTrue(actions["files download"]["grant"])
        self.assertEqual(actions["files download"]["download_limit_mib"], 32)
        self.assertFalse(actions["send"]["grant"])
        limited = {
            a["action"]: a
            for a in self.cli("capabilities", "--workspace", "TSECOND")["actions"]
        }
        self.assertEqual(set(limited), {"read", "files download"})
        self.assertFalse(limited["files download"]["grant"])
        # Out of range (1 to 1024) falls back to the default, never to the wildcard.
        self.assertEqual(limited["files download"]["download_limit_mib"], 5)


if __name__ == "__main__":
    unittest.main()
