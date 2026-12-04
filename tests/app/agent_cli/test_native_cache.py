"""Compare cache commands to the compatibility client with its runtime absent."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from test_skill import CLI, LINK, PEER, REPLY, ROOM, TEAM, write_cache


BINARY = Path(sys.argv.pop(1)).absolute()  # msga-slack is a link to msga


class NativeCacheTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.cache = self.root / "cache"
        self.workspace = write_cache(self.cache)
        self.native = self.root / BINARY.name
        shutil.copy2(BINARY, self.native)
        self.env = {
            "HOME": str(self.root),
            "XDG_CACHE_HOME": str(self.root / "xdg-cache"),
            "XDG_CONFIG_HOME": str(self.root / "config"),
            "XDG_RUNTIME_DIR": str(self.root),
            "MSGA_CACHE_DIR": str(self.cache),
            "MSGA_SSH_HOST": "",
            "PATH": str(self.root),
            "LC_ALL": "C.UTF-8",
        }

    def invoke(self, argv, args, **kw):
        # The native client prints one line per message; the reference always prints records.
        if argv == [self.native] and args[0] in ("read", "search", "channels", "users", "unreads", "saved", "groups", "files"):
            args = (args[0], "--json", *args[1:])
        result = subprocess.run(
            [*argv, *args], capture_output=True, text=True, encoding="utf-8",
            env=self.env, timeout=8, **kw,
        )
        return result.returncode, json.loads(result.stdout or result.stderr)

    def compare(self, *args):
        native = self.invoke([self.native], args)
        reference = self.invoke([sys.executable, CLI], args)
        self.assertEqual(native, reference)
        return native[1]

    def test_cached_lookup_by_name_exact_id_and_dm(self):
        for args in [
            ("find", "West"),
            ("find", "@river"),
            ("find", "#engineering"),
            ("find", PEER),
            ("read", "@river"),
            ("read", LINK, "--limit", "1"),
            ("read", ROOM, "--limit=2"),
            ("search", "GREEN bright", "--in", "#engineering"),
        ]:
            with self.subTest(args=args):
                self.compare(*args, "--allow-stale")

    def test_link_rejects_unverified_workspace_and_userinfo(self):
        write_cache(self.cache, "TSECOND", "elsewhere.slack.com")
        for link in [LINK, LINK.replace("lumen", "other"),
                     "https://app.slack.com/client/TDEMO/CROOM/p1700000002000000",
                     LINK.replace("https://", "https://user@"),
                     LINK + "?thread_ts=1700000001.000000&thread_ts=1700000001.000000"]:
            with self.subTest(link=link):
                self.compare("read", link, "--allow-stale")
        self.compare("read", ROOM, "--allow-stale")
        (self.workspace / "workspace.json").unlink()
        self.compare("read", ROOM, "--workspace", TEAM, "--allow-stale")
        self.compare("read", LINK, "--workspace", TEAM, "--allow-stale")

    def test_native_word_and_name_matching_preserves_unicode(self):
        path = self.workspace / "users.json"
        users = json.loads(path.read_text())
        users["u"][0][2] = "Straße"
        path.write_text(json.dumps(users))
        path = self.workspace / "messages" / (ROOM + ".json")
        messages = json.loads(path.read_text())
        messages["m"][1][6] = "Straße 𐐀 ﹩ green⁂blue"
        path.write_text(json.dumps(messages))
        self.compare("find", "STRASSE", "--allow-stale")
        result = self.compare("search", "STRASSE 𐐨 blue", "--allow-stale")
        self.assertEqual([m["ts"] for m in result["messages"]], [REPLY])

    def test_messages_print_one_line_each_unless_json_is_requested(self):
        run = lambda *args: subprocess.run(
            [self.native, *args], capture_output=True, text=True, env=self.env, timeout=8)
        full = self.invoke([self.native], ("read", ROOM, "--allow-stale"))[1]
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
        path = self.workspace / "messages" / (ROOM + ".json")
        messages = json.loads(path.read_text())
        users = json.loads((self.workspace / "users.json").read_text())["u"]
        person = next(u for u in users if u[2])
        messages["m"][1][6] = f"ask <@{person[0]}> or <@UNOBODY>"
        path.write_text(json.dumps(messages))
        named = self.invoke([self.native], ("read", ROOM, "--allow-stale"))[1]["messages"]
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
            [self.native, "session"], input=json.dumps(["read", ROOM, "--allow-stale"]) + "\n",
            text=True, capture_output=True, timeout=8, env=self.env, check=True)
        self.assertEqual(json.loads(session.stdout), {"code": 0, "result": proc.stdout})

    def test_native_session_can_read_the_cache_through_ssh(self):
        ssh = self.root / "ssh"
        ssh.write_text("#!/bin/sh\nexec " + str(self.native) + " --agent-session-v1\n")
        ssh.chmod(0o755)
        requests = [["find", "@river", "--allow-stale"], ["read", "--json", LINK, "--allow-stale"]]
        expected = [self.invoke([self.native], args)[1] for args in requests]
        self.env["MSGA_SSH_HOST"] = "fixture"
        p = subprocess.run(
            [self.native, "session"], input="".join(json.dumps(a) + "\n" for a in requests),
            text=True, capture_output=True, timeout=8, env=self.env, check=True,
        )
        self.assertEqual(
            [json.loads(line) for line in p.stdout.splitlines()],
            [{"code": 0, "result": result} for result in expected],
        )


if __name__ == "__main__":
    unittest.main()
