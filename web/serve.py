"""Serves the web version on this computer: python3 web/serve.py [folder] [port]

The two headers are what lets a page use threads (SharedArrayBuffer), so a
real host must send them too. They only count on https or on localhost.
"""

import functools
import http.server
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


class Handler(http.server.SimpleHTTPRequestHandler):
    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cache-Control", "no-cache")
        super().end_headers()

    def log_message(self, *args):
        pass


folder = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / "build-wasm" / "site")
port = int(sys.argv[2]) if len(sys.argv) > 2 else 8080
try:
    server = http.server.ThreadingHTTPServer(
        ("127.0.0.1", port), functools.partial(Handler, directory=folder)
    )
except OSError as e:
    sys.exit(f"can't listen on port {port} ({e.strerror}); pass another one")
print(f"msga is at http://localhost:{port}/ (Ctrl+C stops it)", flush=True)
try:
    server.serve_forever()
except KeyboardInterrupt:
    pass
