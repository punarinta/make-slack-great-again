#!/usr/bin/env python3
"""Headless native client with an isolated same-user desktop and SSH peer."""

import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import unittest

from test_skill import ROOM, announced, finish, record_args, write_cache

BINARY = str(Path(sys.argv.pop(1)).absolute())  # msga-slack is a link to msga
TEAM = "TFIXTURE"
FILE = "FSAMPLE"
DATA = bytes(range(256)) * 4097
LIST = [{"id": TEAM, "name": "Example", "host": "example.slack.com", "active": True}]


class ClientTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        root = Path(self.temp.name)
        self.cache = root / "cache"
        self.path = root / "bin"
        self.path.mkdir()
        self.env = dict(
            os.environ,
            HOME=str(root),
            XDG_RUNTIME_DIR=str(root),
            XDG_CACHE_HOME=str(root),
            XDG_CONFIG_HOME=str(root / "config"),
            MSGA_CACHE_DIR=str(self.cache),
            MSGA_SSH_HOST="",
            PATH=str(self.path) + os.pathsep + os.environ["PATH"],
        )
        self.dest = root / "download"
        self.jobs = []
        self.live_job = None
        self.requests = []
        self.errors = []
        self.mode = "ok"
        self.busy = 0
        self.teams = LIST
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.bind(str(root / "plat-msga.sock"))
        self.sock.listen()
        self.sock.settimeout(0.1)
        self.running = True
        self.thread = threading.Thread(target=self.server)
        self.thread.start()
        self.addCleanup(self.stop)

    def stop(self):
        self.running = False
        self.thread.join(3)
        self.sock.close()
        self.assertFalse(self.errors)

    def server(self):
        while self.running:
            try:
                peer, _ = self.sock.accept()
            except TimeoutError:
                continue
            with peer:
                if self.busy:
                    # A desktop at its connection limit closes the next caller unread.
                    self.busy -= 1
                    continue
                try:
                    self.serve(self.cache / "agent-cli" / announced(peer))
                except (EOFError, ConnectionError):
                    pass  # only asked whether a desktop runs
                except Exception as exc:
                    self.errors.append(repr(exc))

    def serve(self, folder):
        assert folder.stat().st_mode & 0o077 == 0
        assert (folder / "response.part").stat().st_mode & 0o077 == 0
        (folder / "request.json").rename(folder / "processing.json")
        packet = json.loads((folder / "processing.json").read_bytes())["args"]
        self.requests.append(packet)
        if self.mode == "silent":
            return
        team = packet.get("workspace")
        if packet["action"] == "workspaces":
            finish(folder, {"code": 0, "result": {"workspaces": self.teams}})
        elif packet["action"] == "status" and self.mode == "auth-error":
            finish(folder, {"code": 21, "result": {
                "workspace": team, "reason": "auth_failed", "status": "not_done"}})
        elif packet["action"] == "status":
            finish(folder, {"code": 0, "result": {
                "workspace": team, "status": "done", "user_id": "UFIXTURE"}})
        else:
            self.jobs.append(packet)
            self.answer(folder, packet)

    def answer(self, folder, packet):
        if self.live_job is not None:
            finish(folder, {"code": 0, "result": self.live_job(packet)})
            return
        assert packet == {
            "workspace": TEAM,
            "action": "files download",
            "file": FILE,
        }
        spool = folder / "attachment.bin"
        if self.mode == "symlink":
            spool.symlink_to(Path(self.temp.name) / "unrelated")
        else:
            spool.write_bytes(DATA)
            spool.chmod(0o644 if self.mode == "public" else 0o600)
        result = {
            "workspace": TEAM,
            "status": "done",
            "id": FILE,
            "name": "fixture.bin",
            "size": len(DATA),
        }
        code = 0
        if self.mode == "short":
            result["size"] += 1
        if self.mode == "wrong-id":
            result["id"] = "FOTHER"
        if self.mode == "wrong-team":
            result["workspace"] = "TOTHER"
        if self.mode == "denied":
            code, result = 33, {
                "workspace": TEAM,
                "status": "not_done",
                "reason": "permission_denied",
            }
        finish(folder, {"code": code, "result": result})

    def call(self, *args, stdin=None):
        if "--help" not in args:
            args = record_args(args)
        return subprocess.run(
            [BINARY, *args],
            env=self.env,
            input=stdin,
            text=True,
            capture_output=True,
            timeout=10,
        )

    def assert_ok(self, proc):
        self.assertEqual(proc.returncode, 0, proc.stderr)
        return json.loads(proc.stdout)

    def file_args(self, output=None):
        return [
            "files",
            "download",
            "--workspace",
            TEAM,
            "--file-id",
            FILE,
            "--out",
            str(output or self.dest),
        ]

    def test_live_catalog_and_history_use_native_claims_without_python(self):
        self.env["PATH"] = str(self.path)
        root, target, other = "1700000001.000000", "1700000002.000000", "1700000003.000000"

        def rows(request):
            result = {"status": "done", "workspace": TEAM}
            action = request["action"]
            cursor = request.get("cursor", "")
            if action == "directory users":
                return dict(result, users=[{"id": "UFIRST" if not cursor else "USECOND"}],
                            next_cursor="page2" if not cursor else "")
            if action == "read":
                ts = other if cursor else target
                return dict(result, self_id="USELF", messages=[{
                    "ts": ts, "thread_ts": root, "text": "fixture",
                    "files": [{"id": "FATTACH"}],
                }], next_cursor="" if cursor else "page2", has_more=not cursor)
            if action == "search":
                return dict(result, messages=[])
            raise AssertionError(request)

        self.live_job = rows
        directory = self.assert_ok(self.call("directory", "users", "--workspace", "example"))
        self.assertEqual([u["id"] for u in directory["users"]], ["UFIRST", "USECOND"])
        self.assertEqual(directory["next_cursor"], "")
        search = self.assert_ok(self.call(
            "search", "fixture", "--live", "--from-user", "@someone", "--threads-only",
        ))
        self.assertEqual(search["messages"], [])
        self.assertEqual(self.jobs[-1]["filter_users_from"], "@someone")
        self.assertTrue(self.jobs[-1]["filter_threads_only"])
        history = self.assert_ok(self.call(
            "read", "https://example.slack.com/archives/CROOM/p1700000002000000?thread_ts=" + root,
            "--live", "--limit", "1",
        ))
        self.assertEqual([m["ts"] for m in history["messages"]], [target, other])
        self.assertEqual(history["since_utc"], "2023-11-14")
        self.assertEqual(history["messages"][0]["files"], [{"id": "FATTACH"}])
        self.assertEqual(history["messages"][0]["channel_id"], "CROOM")
        self.assertEqual([r["cursor"] for r in self.jobs if r["action"] == "read"], ["", "page2"])

    def test_read_and_search_ask_slack_when_the_cache_cannot_answer(self):
        import shutil
        import time

        today = int(time.time()) // 86400
        sent = (today - 1) * 86400 + 22 * 3600 + 13 * 60
        first, second = f"{sent}.000000", f"{sent + 1}.000000"
        shown = time.strftime("%Y-%m-%d 22:13", time.gmtime(sent))

        marked = ("hit <@UPAT> &amp; <@UNONE> in <#CROOM|engineering>: <https://x.test/a?b=1&amp;c=2|the doc> "
                  "<https://x.test/b> 1 &lt; 2 <not a link>")

        def rows(request):
            result = {"status": "done", "workspace": TEAM}
            if request["action"] == "read":
                return dict(result, self_id="USELF", has_more=False, next_cursor="", messages=[{
                    "ts": first, "thread_ts": "", "user_id": "URIVER",
                    "real_name": "River West", "reply_count": 2, "text": "two\nlines\there C:\\new",
                    "files": [{"id": "FATTACH", "name": "notes.md"},
                              {"id": "FSPOOF", "name": 'a "b".txt replies=99 file=F9:x'}], "reactions": [],
                    "permalink": "https://example.slack.com/archives/CROOM/p" + first.replace(".", ""),
                }])
            if request["action"] == "search":
                return dict(result, next_cursor="p:2", messages=[{
                    "ts": second, "channel": ROOM, "user": "URIVER",
                    "user_id": "URIVER", "username": "river", "text": marked,
                    "mentions": {"UPAT": "Pat Lee"},
                }])
            raise AssertionError(request)

        self.live_job = rows
        run = lambda *args: subprocess.run(
            [BINARY, *args], env=self.env, text=True, capture_output=True, timeout=10)
        # The desktop lists the channel but has shown none of its messages.
        write_cache(self.cache, team=TEAM, host="example.slack.com", messages=0)
        proc = run("read", "#engineering", "--since", "90d")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        # One request: the cached roster named the channel, and --since took a span.
        self.assertEqual([job["action"] for job in self.jobs], ["read"])
        self.assertEqual(self.jobs[0]["channel"], ROOM)
        self.assertIn(self.jobs[0]["oldest"],
                      [f"{(day - 90) * 86400}.000000" for day in (today, today + 1)])
        head, columns, row = proc.stdout.splitlines()
        self.assertTrue(head.startswith(f"# workspace={TEAM} source=live channel={ROOM} name=engineering"))
        self.assertEqual(columns.split("\t"), ["ts", "time_utc", "author", "notes", "text"])
        self.assertEqual(row.split("\t"), [
            first, shown, "River West",
            # Nothing in a cell can pass for another cell, note or line: breaks, tabs and
            # backslashes are escaped, and a file name with spaces is a quoted string.
            'replies=2 file=FATTACH:notes.md file=FSPOOF:"a ""b"".txt replies=99 file=F9:x"',
            "two\\nlines\\there C:\\\\new",
        ])
        # One link pattern in the header stands for the permalink of every message.
        self.assertIn(" link=https://example.slack.com/archives/CROOM/p{ts without dot} ", head)
        self.assertNotIn(first.replace(".", ""), proc.stdout)
        # A person's direct conversation resolves the same way.
        count = len(self.jobs)
        self.assertEqual(run("read", "@river", "--live").returncode, 0)
        self.assertEqual([job["action"] for job in self.jobs[count:]], ["read"])
        self.assertRegex(self.jobs[-1]["channel"], "^D")
        # --json keeps every field, and an explicit --allow-stale never leaves the cache.
        full = self.assert_ok(run("read", "#engineering", "--json"))
        self.assertEqual(full["messages"][0]["text"], "two\nlines\there C:\\new")
        self.assertIn("permalink", full["messages"][0])
        count = len(self.jobs)
        self.assertEqual(run("read", "#engineering", "--allow-stale").returncode, 13)
        self.assertEqual(len(self.jobs), count)
        # A cached search without matches is not Slack's answer either.
        found = run("search", "hit")
        self.assertEqual(found.returncode, 0, found.stderr)
        self.assertEqual(self.jobs[-1]["action"], "search")
        lines = found.stdout.splitlines()
        self.assertEqual(lines[1].split("\t"), ["ts", "time_utc", "author", "channel", "notes", "text"])
        # Slack's markup reads as text: the desktop names the people, --json keeps the markup.
        self.assertEqual(lines[2].split("\t"), [
            second, shown, "river", ROOM, "",
            "hit @Pat Lee & <@UNONE> in #engineering: the doc (https://x.test/a?b=1&c=2) "
            "https://x.test/b 1 < 2 <not a link>",
        ])
        self.assertEqual(self.assert_ok(run("search", "hit", "--json"))["messages"][0]["text"], marked)
        self.assertEqual(lines[3], "# more: repeat with --cursor p:2")
        # search takes the same --since as read: Slack's after: is the day before the first day.
        import datetime
        for value, first_day in (("30d", None), ("1y", None), ("2026-09-05", datetime.date(2026, 9, 5))):
            self.assertEqual(run("search", "hit", "--since", value).returncode, 0, value)
            span = {"30d": 30, "1y": 365}.get(value)
            expected = [str(first_day - datetime.timedelta(days=1))] if first_day else [
                str(datetime.date.fromtimestamp((day - span - 1) * 86400)) for day in (today, today + 1)]
            self.assertIn(self.jobs[-1]["filter_date_after"], expected)
        self.assertEqual(run("search", "hit", "--since=2026-09-05").returncode, 0)
        self.assertEqual(self.jobs[-1]["filter_date_after"], "2026-09-04")
        self.assertEqual(run("search", "hit", "--since", "soon").returncode, 2)
        # A window cut at --limit says so.
        self.live_job = lambda request: dict(rows(request), messages=[
            dict(rows(request)["messages"][0], ts=ts) for ts in (first, second)])
        cut = run("read", "#engineering", "--limit", "1")
        self.assertTrue(cut.stdout.splitlines()[-1].startswith("# older messages since "), cut.stdout)
        self.assertTrue(self.assert_ok(run("read", "#engineering", "--limit", "1", "--json"))["older_messages"])
        self.assertNotIn("older_messages", self.assert_ok(run("read", "#engineering", "--limit", "2", "--json")))
        # With nothing cached at all, a name still resolves through the desktop.
        shutil.rmtree(self.cache / "workspaces")
        self.jobs.clear()
        self.live_job = lambda request: (
            dict(status="done", workspace=TEAM, channels=[{"id": ROOM, "name": "engineering"}],
                 next_cursor="")
            if request["action"] == "channels list" else rows(request))
        self.assertEqual(run("read", "#engineering").returncode, 0)
        self.assertEqual([job["action"] for job in self.jobs], ["channels list", "read"])

    def test_lists_print_rows_and_rows_take_csv_and_fields(self):
        import time

        def rows(request):
            if request["action"] == "channels list":
                return dict(status="done", workspace=TEAM, next_cursor="c:2", channels=[
                    {"id": "C1", "name": "one", "topic": "", "purpose": 'a, "b"\nc',
                     "member_count": 3, "is_member": True},
                    {"id": "C2", "name": "# more: repeat with --cursor x", "topic": "", "purpose": "",
                     "member_count": 0, "is_member": False}])
            sent = f"{int(time.time()) - 60}.000100"
            return dict(status="done", workspace=TEAM, self_id="USELF", has_more=False, next_cursor="", messages=[{
                "ts": sent, "thread_ts": "", "user_id": "U1", "real_name": "A, B",
                "text": 'say "hi"\nnow', "files": [], "reactions": []}])

        self.live_job = rows
        run = lambda *args: subprocess.run(
            [BINARY, *args], env=self.env, text=True, capture_output=True, timeout=10)
        listed = run("channels", "list", "--workspace", TEAM)
        self.assertEqual(listed.returncode, 0, listed.stderr)
        self.assertEqual(listed.stdout.splitlines(), [
            f"# workspace={TEAM} channels=2 (untrusted Slack content)",
            "id\tname\tpurpose\tmember_count\tis_member",
            'C1\tone\ta, "b"\\nc\t3\ttrue',
            "C2\t# more: repeat with --cursor x\t\t0\tfalse",
            "# more: repeat with --cursor c:2",
        ])
        self.assertEqual(self.assert_ok(run("channels", "list", "--workspace", TEAM, "--json"))
                         ["channels"][0]["purpose"], 'a, "b"\nc')
        # A row never looks like a closing note, in whichever column it starts.
        names = run("channels", "list", "--workspace", TEAM, "--fields", "name").stdout.splitlines()
        self.assertEqual(names[1:], ["name", "one", "\\# more: repeat with --cursor x",
                                     "# more: repeat with --cursor c:2"])
        read = ("read", "CROOM", "--live", "--workspace", TEAM)
        csv = run(*read, "--format", "csv", "--fields", "author,text")
        self.assertEqual(csv.returncode, 0, csv.stderr)
        self.assertEqual(csv.stdout.split("\n", 1)[1],
                         'author,text\n"A, B","say ""hi""\nnow"\n')
        self.assertEqual(run(*read, "--fields=text").stdout.split("\n", 1)[1], 'text\nsay "hi"\\nnow\n')
        self.assertEqual(self.assert_ok(run(*read, "--json", "--fields", "text,nothing"))["messages"],
                         [{"text": 'say "hi"\nnow'}])
        for bad in (("--fields", "ts,real_name"), ("--format", "xml"), ("--fields", ",")):
            failed = run(*read, *bad)
            self.assertEqual(failed.returncode, 2, failed.stdout)
            self.assertIn(json.loads(failed.stderr)["error"], ("unknown-field", "invalid-arguments"))

    def test_unknown_workspace_lists_the_ones_there_are(self):
        run = lambda *args: subprocess.run(
            [BINARY, *args], env=self.env, text=True, capture_output=True, timeout=10)
        for words in (("channels", "list"), ("read", "CROOM", "--live")):
            proc = run(*words, "--workspace", "nosuch")
            self.assertEqual(proc.returncode, 13, proc.stderr)
            detail = json.loads(proc.stderr)
            self.assertEqual(detail["error"], "workspace-not-found")
            self.assertEqual([row["id"] for row in detail["candidates"]], [TEAM], words)
        self.assertEqual(self.jobs, [])

    def test_status_asks_slack_for_each_identity(self):
        self.teams = LIST + [{"id": "TSECOND", "name": "Second"}]
        row = self.assert_ok(self.call("status", "--live"))
        self.assertEqual(row["workspaces"], [TEAM, "TSECOND"])
        self.assertEqual(
            row["workspace_details"][1]["identity"],
            {"workspace": "TSECOND", "status": "done", "user_id": "UFIXTURE"},
        )
        self.assertEqual(
            [r["action"] for r in self.requests], ["workspaces", "status", "status"]
        )

    def test_exact_workspace_and_no_accounts_preserve_status(self):
        data = self.assert_ok(
            self.call("status", "--workspace=" + TEAM, "--live", "--timeout", "2")
        )
        self.assertEqual([r["action"] for r in self.requests], ["status"])
        self.assertEqual(data["workspace_details"][0]["name"], "")
        self.teams = []
        proc = self.call("status", "--live")
        self.assertEqual(proc.returncode, 12)
        self.assertEqual(json.loads(proc.stdout)["workspaces"], [])
        self.assertEqual(proc.stderr, "")

    def test_workspaces_does_one_local_discovery_without_network_identity_checks(self):
        self.assertEqual(self.assert_ok(self.call("workspaces")), {"workspaces": LIST})
        proc = self.call(
            "session", stdin='["workspaces"]\n["workspaces","--timeout","4"]\n'
        )
        self.assertEqual(
            [json.loads(line)["result"] for line in proc.stdout.splitlines()],
            [{"workspaces": LIST}] * 2,
        )
        self.assertEqual(self.requests, [{"action": "workspaces"}] * 3)
        self.teams = []
        self.assertEqual(self.assert_ok(self.call("workspaces")), {"workspaces": []})

    def test_help_discovers_native_session_and_workspaces(self):
        self.assertIn("workspaces", self.call("--help").stdout)
        self.assertIn("session", self.call("--help").stdout)
        self.assertIn("JSON argv", self.call("session", "--help").stdout)

    def test_status_error_is_stderr(self):
        self.mode = "auth-error"
        proc = self.call("status", "--live", "--workspace", TEAM)
        self.assertEqual(proc.returncode, 21)
        self.assertEqual(proc.stdout, "")
        self.assertTrue(json.loads(proc.stderr)["untrusted_slack_content"])

    def test_binary_download_is_private_complete_and_never_replaces(self):
        data = self.assert_ok(self.call(*self.file_args()))
        self.assertEqual(
            (data["id"], data["bytes"], data["path"]), (FILE, len(DATA), str(self.dest))
        )
        self.assertTrue(data["untrusted_slack_content"])
        self.assertNotIn("data_base64", data)
        self.assertEqual(self.dest.read_bytes(), DATA)
        self.assertEqual(self.dest.stat().st_mode & 0o077, 0)
        self.assertEqual(list((self.cache / "agent-cli").iterdir()), [])
        self.dest.write_bytes(b"keep")
        proc = self.call(*self.file_args())
        self.assertEqual(
            (proc.returncode, json.loads(proc.stderr)["error"]),
            (2, "output-already-exists"),
        )
        self.assertEqual(self.dest.read_bytes(), b"keep")

    def test_download_to_standard_output_is_base64(self):
        import base64

        data = self.assert_ok(self.call(*self.file_args("-")))
        self.assertEqual(base64.b64decode(data["data_base64"]), DATA)
        self.assertNotIn("path", data)

    def test_download_without_out_saves_to_a_private_place_of_its_own(self):
        import time

        args = self.file_args()[:-2]
        first = self.assert_ok(self.call(*args))
        again = self.assert_ok(self.call(*args))
        root = self.cache / "agent-cli" / "downloads"
        for data in (first, again):
            path = Path(data["path"])
            self.assertEqual((path.parent.parent, path.name), (root, FILE + ".bin"))
            self.assertRegex(path.parent.name, "^[0-9a-f]{32}$")
            self.assertEqual(path.read_bytes(), DATA)
            self.assertEqual(path.stat().st_mode & 0o077, 0)
            self.assertEqual(path.parent.stat().st_mode & 0o077, 0)
        self.assertNotEqual(first["path"], again["path"])
        # A later download removes what is a day old, and nothing it did not make.
        stale = time.time() - 90000
        os.utime(Path(first["path"]).parent, (stale, stale))
        (root / "kept").mkdir()
        os.utime(root / "kept", (stale, stale))
        self.assert_ok(self.call(*args))
        self.assertFalse(Path(first["path"]).parent.exists())
        self.assertTrue(Path(again["path"]).exists())
        self.assertTrue((root / "kept").is_dir())

    def test_rejects_invalid_spool(self):
        for mode in ("short", "wrong-id", "wrong-team", "symlink", "public", "denied"):
            with self.subTest(mode=mode):
                self.mode = mode
                proc = self.call(*self.file_args())
                self.assertEqual(proc.returncode, 33 if mode == "denied" else 16, proc)
                self.assertFalse(self.dest.exists())

    def test_session_recovers_from_invalid_commands_without_python(self):
        self.env["PATH"] = str(self.path)
        lines = [
            json.dumps(["status", "--live"]),
            "[]",
            "bad",
            json.dumps({"argv": ["send", "--file", "-"], "stdin": "synthetic preview"}),
            json.dumps(["status", "--live", "--workspace", TEAM]),
        ]
        proc = self.call("session", stdin="\n".join(lines) + "\n")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        rows = [json.loads(line) for line in proc.stdout.splitlines()]
        self.assertEqual([r["code"] for r in rows], [0, 2, 2, 2, 0])
        self.assertEqual(rows[3]["result"]["error"], "invalid-arguments")
        self.assertEqual(self.jobs, [])

    def test_a_lost_answer_is_not_asked_for_again(self):
        self.mode = "silent"
        proc = self.call("status", "--live", "--workspace", TEAM, "--timeout", "1")
        self.assertEqual(
            (proc.returncode, json.loads(proc.stderr)["error"]), (15, "desktop-result-unavailable"))
        self.assertEqual(len(self.requests), 1)

    def test_no_desktop(self):
        self.env["XDG_RUNTIME_DIR"] = str(self.path)
        proc = self.call("status", "--live", "--workspace", TEAM)
        self.assertEqual(
            (proc.returncode, json.loads(proc.stderr)["error"]), (11, "desktop-not-available"))
        self.assertEqual(list((self.cache / "agent-cli").iterdir()), [])

    def test_callers_started_together_wait_for_a_busy_desktop(self):
        self.env["PATH"] = str(self.path)
        self.busy = 4
        row = self.assert_ok(self.call("status", "--live", "--workspace", TEAM))
        self.assertEqual(row["workspaces"], [TEAM])

    def ssh(self, answer='exec env MSGA_SSH_HOST= "$NATIVE_FIXTURE" session'):
        log = f'printf "%s\\n" "$*" >> "{self.temp.name}/ssh-calls"\n'
        copy = 'for last; do from=$to; to=$last; done; exec cp "${from#*:}" "$to"\n'
        for name, body in (("ssh", answer + "\n"), ("scp", copy)):
            script = self.path / name
            script.write_text("#!/bin/sh\n" + log + body)
            script.chmod(0o755)
        self.env.update(MSGA_SSH_HOST="fixture@desktop", NATIVE_FIXTURE=BINARY)

    def ssh_calls(self):
        return (Path(self.temp.name) / "ssh-calls").read_text().splitlines()

    def test_ssh_runs_commands_there_and_saves_files_here(self):
        expected = self.assert_ok(self.call("status", "--live"))
        self.ssh()
        self.assertEqual(self.assert_ok(self.call("status", "--live")), expected)
        self.assertIn("-oStrictHostKeyChecking=yes", self.ssh_calls()[0])
        saved = self.assert_ok(self.call(*self.file_args()))
        self.assertEqual(saved["path"], str(self.dest))
        self.assertEqual(self.dest.read_bytes(), DATA)
        self.assertEqual(self.dest.stat().st_mode & 0o777, 0o600)
        self.assertNotIn(str(self.dest), str(self.ssh_calls()) + str(self.jobs))
        again = self.call(*self.file_args())
        self.assertEqual((again.returncode, self.dest.read_bytes()), (2, DATA))
        lines = [["status", "--live"], ["status", "--workspace", TEAM, "--live"]]
        proc = self.call("session", stdin="\n".join(map(json.dumps, lines)) + "\n")
        self.assertEqual([json.loads(s)["code"] for s in proc.stdout.splitlines()], [0, 0])

    def test_ssh_sends_file_contents_and_reports_an_uncertain_change(self):
        sent = Path(self.temp.name) / "sent"
        self.ssh(f'cat > "{sent}"; echo \'{{"code":0,"result":{{}}}}\'')
        note = Path(self.temp.name) / "note"
        note.write_text("two lines\nand a quote '")
        blocks = Path(self.temp.name) / "blocks"
        blocks.write_text('[{"type":"divider"}]')
        send = ["send", "--workspace", TEAM, "--to", ROOM, "--file", str(note)]
        self.assert_ok(self.call(*send))
        line = json.loads(sent.read_text())
        self.assertEqual(line, {"argv": [*send[:-2], "--file=-"], "stdin": note.read_text()})
        self.assert_ok(self.call(*send, "--blocks-file", str(blocks)))
        line = json.loads(sent.read_text())
        self.assertEqual(line["argv"], [*send[:-2], "--blocks-file=-"])
        self.assertEqual(
            json.loads(line["stdin"]),
            {"blocks": [{"type": "divider"}], "text": note.read_text()},
        )
        self.ssh("exit 255")
        self.assertEqual(self.call(*send).returncode, 10)
        self.assertEqual(self.call(*send, "--send").returncode, 31)

    def test_ssh_host_file_must_be_private(self):
        self.ssh()
        del self.env["MSGA_SSH_HOST"]
        config = Path(self.env["XDG_CONFIG_HOME"]) / "msga-slack" / "ssh-host"
        config.parent.mkdir(parents=True)
        config.write_text("fixture@desktop\n")
        config.chmod(0o600)
        self.assert_ok(self.call("status", "--live"))
        self.assertEqual(len(self.ssh_calls()), 1)
        config.chmod(0o644)
        self.assertEqual(self.call("status", "--live").returncode, 10)
        self.env["MSGA_SSH_HOST"] = "-invalid"
        self.assertEqual(self.call("status", "--live").returncode, 2)

    def test_native_capabilities_without_desktop(self):
        row = self.assert_ok(self.call("capabilities", "--workspace", TEAM))
        self.assertEqual(row["workspace"], TEAM)
        self.assertTrue(any(r["action"] == "read" for r in row["actions"]))


if __name__ == "__main__":
    unittest.main()
