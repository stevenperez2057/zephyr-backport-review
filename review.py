#!/usr/bin/env python3
"""Build and compare the Zephyr WebSocket send path at three pinned revisions."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parent
SOURCE = "subsys/net/lib/websocket/websocket.c"
REVISIONS = {
    "base": (
        "ef3e545166b482d3d9892af5481e90dadb0b06b9",
        "1386a9bf51ef1601a9e4cc3c00c7b8dc41c0e0b5f9e3a7eb94b6d954e5a9f2d8",
    ),
    "fix": (
        "17fc8cd55b4b69f1dc3026565cd0d153a31a0c2a",
        "de0efdac9e62f845f86319f02f1a7aa1ea72fa59e7222a262de8789110cacb7d",
    ),
    "head": (
        "750915ffaa2344777e27ad8f75607cd1d95ce220",
        "50d114e945a42b6f793b33b417f299b39c17d1b6684ef829151400b626136515",
    ),
}
CASES = {
    "short_writes": "Frame survives short writes",
    "remaining_budget": "Poll uses remaining time",
    "zero_wait_retry": "Empty try can be retried",
    "partial_frame": "Partial frame stops later sends",
    "temporary_buffer_shortage": "Temporary buffer shortage recovers",
    "timed_out_frame": "Timed out send stops later sends",
    "full_local_socket": "Full socket uses nonblocking send",
}
# This is a red/green comparison. Unexpected passes matter on the control too.
BASE_FAILURES = {"partial_frame", "temporary_buffer_shortage", "timed_out_frame",
                 "full_local_socket"}


def read_source(cache, name, offline=False):
    sha, expected = REVISIONS[name]
    file = cache / f"{sha}.c"
    if file.exists():
        data = file.read_bytes()
    elif offline:
        raise ValueError(f"Source missing: {file}. Run once without --offline.")
    else:
        url = f"https://raw.githubusercontent.com/nrfconnect/sdk-zephyr/{sha}/{SOURCE}"
        with urlopen(url, timeout=20) as response:
            data = response.read(256 * 1024)
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError(f"Unexpected contents for {sha}. Refusing to compile.")
    if not file.exists():
        cache.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=cache, delete=False) as temp:
            temp.write(data)
        Path(temp.name).replace(file)
    return data


def send_path(data):
    """Select one contiguous block, including the original preprocessor guards."""
    marker = b"static int sendmsg_all("
    stop = b"static uint32_t websocket_opcode2flag("
    if data.count(marker) != 1 or data.count(stop) != 1:
        raise ValueError("Unrecognized source boundaries")
    start = data.rfind(b"#if !defined(CONFIG_NET_TEST)\n", 0, data.index(marker))
    end = data.index(stop)
    block = data[start:end]
    if start < 0 or block.count(b"int websocket_send_msg(") != 1 or (
        block.count(b"static int websocket_prepare_and_send(") != 1
    ):
        raise ValueError("Incomplete send path")
    return block


def parse_run(process):
    cases = {}
    socket = None
    for line in process.stdout.splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[0] == "CASE":
            _, case, state = fields
            if case in cases or state not in ("PASS", "FAIL"):
                raise ValueError(f"Bad test result: {line}")
            cases[case] = state
        elif len(fields) == 5 and fields[0] == "SOCKET" and socket is None:
            socket = dict(zip(("elapsed_ms", "blocking_calls", "poll_ms", "result"),
                              map(int, fields[1:])))
        else:
            raise ValueError(f"Unexpected output: {line}")
    if cases.keys() != CASES.keys() or socket is None:
        raise ValueError(f"Incomplete run. {process.stderr.strip()}")
    failed = {case for case, state in cases.items() if state == "FAIL"}
    if process.returncode != int(bool(failed)):
        raise ValueError(f"Unexpected process exit {process.returncode}")
    return cases, socket, failed


def run_one(name, args):
    source = read_source(args.cache, name, args.offline)
    with tempfile.TemporaryDirectory(prefix="zephyr-ws-") as tmp:
        build = Path(tmp)
        (build / "send_path.inc").write_bytes(send_path(source))
        exe = build / "check"
        subprocess.run(
            [args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
             "-Wno-sign-compare", "-I", build, ROOT / "tests/send_timeout.c",
             "-o", exe], check=True, timeout=30,
        )
        process = subprocess.run([exe], text=True, capture_output=True, timeout=5)
    cases, socket, failed = parse_run(process)
    expected = BASE_FAILURES if name == "base" else set()
    if failed != expected or args.verbose:
        print(f"{name}: {process.stderr.strip() or 'no failed assertions'}", file=sys.stderr)
    return {
        "revision": REVISIONS[name][0],
        "cases": cases,
        "socket": socket,
        "expected_failures": sorted(expected),
        "matches_expectation": failed == expected,
    }


def display(runs, ok):
    print("Nordic sdk-zephyr #4912 / WebSocket send timeout\n")
    print(f"{'Check':38}" + "".join(f"{name:>10}" for name in runs))
    for case, title in CASES.items():
        print(f"{title:38}" + "".join(f"{r['cases'][case]:>10}" for r in runs.values()))
    print("\nFull Linux socket pair, 40 ms requested, 350 ms socket timeout")
    for name, run in runs.items():
        io = run["socket"]
        print(f"{name:5} {run['revision'][:10]}  {io['elapsed_ms']:4} ms elapsed, "
              f"{io['blocking_calls']} blocking call(s), poll {io['poll_ms']} ms")
    if ok:
        print("\nPASS: reproduced four baseline failures. Fix and PR head pass all checks.")
    else:
        print("\nFAIL: unexpected change in behavior. See stderr for assertions.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", type=Path, default=ROOT / ".cache",
                        help="directory for the three verified WebSocket source files")
    parser.add_argument("--offline", action="store_true", help="only use the local cache")
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"), help="C compiler")
    parser.add_argument("--json", action="store_true", help="write JSON instead of a table")
    parser.add_argument("-v", "--verbose", action="store_true", help="show control failures")
    args = parser.parse_args()
    try:
        runs = {name: run_one(name, args) for name in REVISIONS}
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        print(f"Cannot run comparison: {exc}", file=sys.stderr)
        return 2
    ok = all(run["matches_expectation"] for run in runs.values())
    if args.json:
        print(json.dumps({"ok": ok, "runs": runs}, indent=2))
    else:
        display(runs, ok)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
