"""Measure a fresh msga-slack process reading five messages from a 100-message fixture (Linux)."""

import json
import os
import platform
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from test_skill import CLI, ROOM, TEAM, write_cache


def main():
    with tempfile.TemporaryDirectory() as scratch:
        root = Path(scratch)
        write_cache(root, messages=100)
        env = {k: v for k, v in os.environ.items() if not k.startswith("MSGA_")}
        env["MSGA_CACHE_DIR"] = scratch
        cmd = [
            sys.executable,
            str(CLI),
            "read",
            ROOM,
            "--workspace",
            TEAM,
            "--allow-stale",
            "--limit",
            "5",
        ]
        timings = []
        peaks = []
        rss = root / "peak"
        for _ in range(31):
            start = time.perf_counter_ns()
            run = subprocess.run(
                ["/usr/bin/time", "-f", "%M", "-o", str(rss), *cmd],
                env=env,
                capture_output=True,
                check=True,
            )
            timings.append((time.perf_counter_ns() - start) / 1e6)
            peaks.append(int(rss.read_text()))
            assert len(json.loads(run.stdout)["messages"]) == 5
        print(
            json.dumps(
                {
                    "machine": platform.machine(),
                    "python": platform.python_version(),
                    "samples": 30,
                    "median_wall_ms": round(statistics.median(timings[1:]), 2),
                    "median_peak_rss_kib": statistics.median(peaks[1:]),
                    "result_bytes": len(run.stdout),
                },
                indent=2,
            )
        )


if __name__ == "__main__":
    main()
