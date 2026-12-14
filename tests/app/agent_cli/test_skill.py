"""Exercise the installed CLI process against a disposable cache and local desktop."""

import contextlib
import json
import os
import shlex
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

CLI = Path(__file__).with_name("reference.py")
CLI_COMMAND = [sys.executable, str(CLI)]
NATIVE = len(sys.argv) >= 3 and sys.argv[1] == "--native"
if NATIVE:
    CLI_COMMAND = [str(Path(sys.argv.pop(2)).absolute())]  # a link to msga
    sys.argv.pop(1)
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


@contextlib.contextmanager
def desktop(scratch, answer):
    """Stand-in for the native single-instance notifier, with the on-disk CLI contract."""
    calls = []
    script = scratch / "notify.py"
    script.write_text(
        "#!" + sys.executable + "\nimport os, re, sys\nfrom pathlib import Path\n"
        "m = re.fullmatch(r'--agent-cli-notify=([a-f0-9]{32})', sys.argv[1])\n"
        "if not m: sys.exit(2)\n"
        "job = Path(os.environ['MSGA_CACHE_DIR']) / 'agent-cli' / m[1]\n"
        "if job.is_dir(): (job / 'notice').touch()\n"
    )
    script.chmod(0o700)
    executable = script
    if os.name == "nt":
        executable = scratch / "notify.cmd"
        executable.write_text(f'@"{sys.executable}" "{script}" %*\n')
    stop = threading.Event()

    def serve():
        while not stop.wait(0.005):
            try:
                notices = list(scratch.rglob("notice"))
            except FileNotFoundError:  # An earlier pathlib may race a finished job's cleanup.
                continue
            for notice in notices:
                try:
                    directory = notice.parent
                    notice.unlink()
                    path = directory / "processing.json"
                    (directory / "request.json").rename(path)
                    request = json.loads(path.read_bytes())["args"]
                    calls.append(request)
                    result = answer(request)
                    if result is not None:
                        tmp = directory / "reply.tmp"
                        tmp.write_text(json.dumps({"v": 1, **result}))
                        tmp.chmod(0o600)
                        tmp.replace(directory / "response.json")
                except FileNotFoundError:
                    pass  # the client may have canceled an unclaimed job

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    try:
        yield str(executable), calls
    finally:
        stop.set()
        thread.join()


def open_spool(root):
    job = next((root / "agent-cli").glob("*/processing.json")).parent
    fd = os.open(job / "attachment.bin", os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    return os.fdopen(fd, "wb")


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
        if NATIVE:
            self.env["XDG_RUNTIME_DIR"] = str(self.root)
            self.env["PATH"] = str(self.root)
        self.env.update(
            MSGA_CACHE_DIR=str(self.root),
            XDG_CONFIG_HOME=str(self.root / "config"),
        )

    def cli(self, *args, code=0, body=None, **environment):
        if NATIVE and "--help" not in args:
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

        with desktop(self.root, serve) as (exe, calls):
            args = ["read", ROOM, "--workspace", TEAM, "--live"]
            first = self.cli(*args, "--limit", "1w", MSGA_EXECUTABLE=exe)
            self.assertEqual((first["messages"], first["next_cursor"]), ([], "next"))
            self.assertEqual(
                float(calls[-1]["latest"]) - float(calls[-1]["oldest"]), 7 * 86400
            )
            more = self.cli(
                *args, "--thread", PARENT, "--cursor", "next", MSGA_EXECUTABLE=exe
            )
            self.assertEqual(more["messages"][0]["files"][0]["id"], "FDOC")
            self.assertEqual(calls[-1]["thread"], PARENT)
            including = self.cli(
                *args, "--page", "--include-activity", MSGA_EXECUTABLE=exe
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

        with desktop(self.root, serve) as (exe, calls):
            rows = self.cli(
                "directory", "users", "--workspace", "lumen", MSGA_EXECUTABLE=exe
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
                env={**self.env, "MSGA_EXECUTABLE": exe},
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
                MSGA_EXECUTABLE=exe,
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
        with desktop(self.root, serve) as (exe, calls):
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
                MSGA_EXECUTABLE=exe,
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

        with desktop(self.root, serve) as (executable, calls):
            opts = {
                "MSGA_EXECUTABLE": executable,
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

        with desktop(self.root, serve) as (executable, calls):
            result = self.cli(
                "read",
                LINK,
                "--workspace",
                TEAM,
                "--live",
                "--limit",
                "1",
                MSGA_EXECUTABLE=executable,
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

        with desktop(self.root, serve) as (executable, calls):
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
                self.cli(*args, body="hello", MSGA_EXECUTABLE=executable)["matches_ts"],
                [LAST],
            )
            self.assertEqual(len(calls), 2)
            pages[0].append(msg(PARENT, "hello"))
            self.cli(*args, body="hello", code=22, MSGA_EXECUTABLE=executable)
            self.cli(*args, body="missing", code=21, MSGA_EXECUTABLE=executable)
            self.assertEqual(
                self.cli(
                    *args, "--thread", PARENT, body="hello", MSGA_EXECUTABLE=executable
                )["matches_ts"],
                [REPLY],
            )

    def test_incomplete_pagination_cannot_confirm(self):
        def serve(args):
            return response(
                messages=[msg(PARENT, "one")], has_more=True, next_cursor="same"
            )

        with desktop(self.root, serve) as (executable, calls):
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
                MSGA_EXECUTABLE=executable,
            )
            self.assertEqual(len(calls), 2)

    @unittest.skipUnless(NATIVE, "edit is a native desktop command")
    def test_edit_previews_then_applies_one_request(self):
        def serve(args):
            if args["action"] == "edit" and not args.get("apply"):
                return {"code": 0, "result": {"status": "dry_run", "workspace": TEAM}}
            return response()

        with desktop(self.root, serve) as (executable, calls):
            opts = {"MSGA_EXECUTABLE": executable}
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

        with desktop(self.root, serve) as (executable, calls):
            opts = {"MSGA_EXECUTABLE": executable}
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
        reserved = jobs / ("b" * 32)
        recent = jobs / ("c" * 32)
        for job in (old, reserved, recent):
            job.mkdir(mode=0o700)
        (old / "response.json").touch()
        (reserved / "notes").touch()
        for job in (old, reserved):
            os.utime(job, (1, 1))
        with desktop(self.root, lambda args: response(workspaces=[])) as (exe, _):
            self.cli("status", "--live", code=12, MSGA_EXECUTABLE=exe)
        self.assertFalse(old.exists())
        self.assertTrue((reserved / "notes").exists())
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

        with desktop(self.root, serve) as (exe, calls):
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
                    *action.split(), "--workspace", TEAM, *flags, MSGA_EXECUTABLE=exe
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
                MSGA_EXECUTABLE=exe,
            )
            self.assertTrue(calls[-1]["apply"])

    def test_file_download_uses_file_id_and_exclusive_local_destination(self):
        def serve(args):
            self.assertTrue(args["binary"])
            with open_spool(self.root) as out:
                out.write(b"report")
            return response(
                id="F01", name="report.txt", mime="text/plain", size=6, transfer="spool"
            )

        with desktop(self.root, serve) as (exe, calls):
            out = self.root / "report.txt"
            cmd = [
                "files",
                "download",
                "--workspace",
                TEAM,
                "--file-id",
                "F01",
                "--output",
                str(out),
            ]
            result = self.cli(*cmd, MSGA_EXECUTABLE=exe)
            self.assertEqual(out.read_bytes(), b"report")
            self.assertEqual(result["bytes"], 6)
            self.assertNotIn("data_base64", result)
            self.assertNotIn("output", calls[-1])
            self.assertEqual(calls[-1]["file"], "F01")
            out.write_text("existing")
            self.cli(*cmd, code=2, MSGA_EXECUTABLE=exe)
            self.assertEqual(out.read_text(), "existing")

    @unittest.skipUnless(
        os.name == "posix" and Path("/dev/shm").is_dir(), "two filesystems"
    )
    def test_large_spool_copies_across_filesystems_in_chunks(self):
        import hashlib

        with tempfile.TemporaryDirectory(dir="/dev/shm") as other:
            if self.root.stat().st_dev == Path(other).stat().st_dev:
                self.skipTest("the request and output directories share a filesystem")
            block = bytes(range(256)) * 256
            count = 96  # 6 MiB: above the inline base64 limit
            expected = hashlib.sha256()
            for _ in range(count):
                expected.update(block)

            def serve(args):
                self.assertTrue(args["binary"])
                with open_spool(self.root) as output:
                    for _ in range(count):
                        output.write(block)
                return response(id="F01", size=len(block) * count, transfer="spool")

            with desktop(self.root, serve) as (exe, calls):
                destination = Path(other) / "fixture.bin"
                result = self.cli(
                    "files",
                    "download",
                    "--workspace",
                    TEAM,
                    "--file-id",
                    "F01",
                    "--out",
                    str(destination),
                    MSGA_EXECUTABLE=exe,
                )
                self.assertEqual(result["bytes"], 6 * 1024 * 1024)
                actual = hashlib.sha256()
                with destination.open("rb") as contents:
                    while chunk := contents.read(65536):
                        actual.update(chunk)
                self.assertEqual(actual.digest(), expected.digest())
                self.assertEqual(len(calls), 1)
                self.assertEqual(list(Path(other).iterdir()), [destination])

    def test_legacy_download_negotiation_and_explicit_base64(self):
        def serve(args):
            if args.get("binary"):
                return {
                    "code": 2,
                    "result": {
                        "workspace": TEAM,
                        "status": "not_done",
                        "reason": "invalid_catalog_request",
                    },
                }
            return response(id="F01", size=6, name="legacy.txt", data_base64="cmVwb3J0")

        with desktop(self.root, serve) as (exe, calls):
            out = self.root / "legacy.txt"
            cmd = [
                "files",
                "download",
                "--workspace",
                TEAM,
                "--file-id",
                "F01",
                "--out",
            ]
            self.assertEqual(self.cli(*cmd, str(out), MSGA_EXECUTABLE=exe)["bytes"], 6)
            self.assertEqual(out.read_bytes(), b"report")
            self.assertEqual([c.get("binary") for c in calls], [True, None])
            self.assertEqual(
                self.cli(*cmd, "-", MSGA_EXECUTABLE=exe)["data_base64"], "cmVwb3J0"
            )
            self.assertNotIn("binary", calls[-1])

    def test_corrupt_or_denied_spool_never_publishes_or_retries(self):
        for mode in ("wrong-size", "wrong-id", "denied", "unverified-transfer"):

            def serve(args):
                with open_spool(self.root) as f:
                    f.write(b"report")
                if mode == "denied":
                    return {
                        "code": 30,
                        "result": {
                            "status": "not_done",
                            "reason": "local_file_permission_required",
                        },
                    }
                return response(
                    id="F02" if mode == "wrong-id" else "F01",
                    size=2 if mode == "wrong-size" else 6,
                    transfer="unknown" if mode == "unverified-transfer" else "spool",
                )

            with self.subTest(mode=mode), desktop(self.root, serve) as (exe, calls):
                dest = self.root / "unpublished"
                self.cli(
                    "files",
                    "download",
                    "--workspace",
                    TEAM,
                    "--file-id",
                    "F01",
                    "--out",
                    str(dest),
                    code=30 if mode == "denied" else 16,
                    MSGA_EXECUTABLE=exe,
                )
                self.assertFalse(dest.exists())
                self.assertEqual(len(calls), 1)
                self.assertFalse(list(self.root.glob(".msga-attachment-*")))

    @unittest.skipUnless(os.name == "posix", "POSIX permissions")
    def test_reject_shared_request_directory(self):
        path = self.root / "agent-cli"
        path.mkdir(mode=0o755)
        path.chmod(0o755)
        self.cli("status", "--live", code=12, MSGA_EXECUTABLE=sys.executable)

    @unittest.skipUnless(os.name == "posix", "POSIX SSH fixture")
    def test_workspaces_on_an_older_remote_only_negotiates_an_unknown_verb(self):
        log = self.root / "remote-calls"
        ssh = self.root / "ssh"
        ssh.write_text("#!" + sys.executable + "\n" + """
import json, os, shlex, sys
from pathlib import Path
words = shlex.split(sys.argv[-1])[3:]
if words == ["--agent-session-v1"]:
    sys.exit(2)
with Path(os.environ["MSGA_TEST_CALLS"]).open("a") as f:
    f.write(json.dumps(words) + "\\n")
if words[0] == "workspaces":
    if os.environ.get("MSGA_TEST_REAL_ERROR"):
        print(json.dumps({"error": "invalid-workspace-configuration"}), file=sys.stderr)
    else:
        print("msga-slack: error: argument cmd: invalid choice: 'workspaces' (choose from status)", file=sys.stderr)
    sys.exit(2)
result = {"source": "live", "workspace_details": [{"id": "TDEMO", "active": True,
                                                   "identity": {"user_id": "UDEMO"}}]}
print(json.dumps(result))
""")
        ssh.chmod(0o700)
        opts = dict(
            MSGA_SSH_HOST="desktop",
            MSGA_TEST_CALLS=str(log),
            PATH=str(self.root) + os.pathsep + os.environ["PATH"],
        )
        self.assertEqual(
            self.cli("workspaces", "--timeout", "9", **opts),
            {"workspaces": [{"id": TEAM, "active": True}]},
        )
        self.assertEqual(
            [json.loads(row) for row in log.read_text().splitlines()],
            [["workspaces", "--timeout", "9"], ["status", "--live", "--timeout", "9"]],
        )
        log.unlink()
        result = self.cli("workspaces", code=2, MSGA_TEST_REAL_ERROR="yes", **opts)
        self.assertEqual(result, {"error": "invalid-workspace-configuration"})
        self.assertEqual(log.read_text().splitlines(), ['["workspaces"]'])

    @unittest.skipUnless(os.name == "posix", "POSIX SSH fixture")
    def test_remote_quoting_and_uncertain_delivery(self):
        ssh = self.root / "ssh"
        ssh.write_text(
            "#!"
            + sys.executable
            + "\nimport json,os,sys\nif sys.argv[-1].endswith('--agent-session-v1'): sys.exit(2)\n"
            + "print(json.dumps({'words': sys.argv[1:], 'body':sys.stdin.read()}))\n"
            + "sys.exit(int(os.environ.get('MSGA_TEST_EXIT',0)))\n"
        )
        ssh.chmod(0o700)
        opts = {
            "MSGA_SSH_HOST": "desktop",
            "PATH": str(self.root) + os.pathsep + os.environ["PATH"],
        }
        bodyfile = self.root / "note"
        bodyfile.write_text("two lines\nand a quote '")
        args = ["send", "--workspace", TEAM, "--to", ROOM, "--file", str(bodyfile)]
        delivered = self.cli(*args, **opts)
        self.assertEqual(delivered["body"], bodyfile.read_text())
        self.assertEqual(shlex.split(delivered["words"][-1])[-2:], ["--file", "-"])
        self.assertNotIn(str(bodyfile), str(delivered["words"]))
        self.cli(*args, "--send", code=31, MSGA_TEST_EXIT="255", **opts)
        literal = "word; echo ignored"
        self.assertEqual(
            shlex.split(self.cli("search", literal, **opts)["words"][-1])[-1], literal
        )
        block_path = self.root / "blocks.json"
        blocks = [{"type": "section", "text": {"type": "mrkdwn", "text": "*Review*"}}]
        block_path.write_text(json.dumps(blocks))
        host_dir = self.root / "config/msga-slack"
        host_dir.mkdir(parents=True)
        host_file = host_dir / "ssh-host"
        host_file.write_text("desktop")
        host_file.chmod(0o600)
        direct = self.cli(*args, "--blocks-file", str(block_path), PATH=opts["PATH"])
        self.assertEqual(
            json.loads(direct["body"]), {"blocks": blocks, "text": bodyfile.read_text()}
        )
        command = shlex.split(direct["words"][-1])
        self.assertIn("MSGA_SSH_HOST=", command)
        self.assertEqual(command[-2:], ["--blocks-file", "-"])
        self.assertNotIn(str(block_path), command)
        self.assertNotIn(str(bodyfile), command)
        ssh.write_text(
            "#!" + sys.executable + "\nimport json,sys,shlex\n"
            "args=shlex.split(sys.argv[-1]);assert '--output=-' in args\n"
            "print(json.dumps({'data_base64':'bm90ZQ==','id':'F01','workspace':'TDEMO','status':'done','size':4}))\n"
        )
        out = self.root / "caller-note"
        got = self.cli(
            "files",
            "download",
            "--workspace",
            TEAM,
            "--file-id",
            "F01",
            "--out=" + str(out),
            PATH=opts["PATH"],
        )
        self.assertEqual(out.read_bytes(), b"note")
        self.assertEqual(got["bytes"], 4)
        self.assertNotIn("data_base64", got)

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
