"""Exercise the msga notification CLI with an isolated Linux desktop endpoint."""

import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile


def read_exact(conn, size):
    buf = bytearray()
    while len(buf) < size:
        part = conn.recv(size - len(buf))
        if not part:
            raise EOFError("incomplete instance message")
        buf.extend(part)
    return buf


def main(executable, instance_key):
    with tempfile.TemporaryDirectory(prefix="msga-notify-") as tmp:
        env = dict(os.environ, HOME=tmp, XDG_RUNTIME_DIR=tmp,
                   XDG_ACTIVATION_TOKEN="must-not-activate", XDG_CACHE_HOME=tmp)
        for name in ("DISPLAY", "WAYLAND_DISPLAY", "PLAT_BACKEND", "FLATPAK_ID"):
            env.pop(name, None)
        prefix = "--agent-cli-notify="
        arg = prefix + "0123456789abcdef" * 2

        def run(*args):
            return subprocess.run([executable, *args], env=env, timeout=8).returncode

        assert run(arg) == 11
        assert not list(Path(tmp).iterdir())
        for invalid in (("--agent-cli-notify",), (prefix,), (arg + "0",),
                        (arg.upper().replace("--AGENT-CLI-NOTIFY=", prefix),),
                        (arg, "extra"), ("extra", arg), ("--open", arg)):
            assert run(*invalid) == 2, invalid

        with socket.socket(socket.AF_UNIX) as server:
            server.bind(str(Path(tmp) / ("plat-" + instance_key + ".sock")))
            server.listen(1)
            server.settimeout(5)
            for ack, status in ((b"A", 0), (b"?", 11)):
                with subprocess.Popen([executable, arg], env=env) as secondary:
                    conn, _ = server.accept()
                    with conn:
                        conn.settimeout(3)
                        magic, version, size = struct.unpack("<4sII", read_exact(conn, 12))
                        assert (magic, version) == (b"PLAT", 1)
                        payload = read_exact(conn, size)
                        expected = b"".join(struct.pack("<I", len(s)) + s
                                            for s in (b"", b"", arg.encode()))
                        assert payload == expected
                        conn.sendall(ack)
                    assert secondary.wait(timeout=5) == status


if __name__ == "__main__":
    main(*sys.argv[1:])
