# Does the WebSocket send deadline hold?

A 40 ms WebSocket send took **376 ms before the fix and 40 ms after it** in a Linux host test. Both versions returned the same error. Checking the return code alone would miss the difference.

![Median elapsed time on a full Linux socket pair. Before the fix 376 ms, with the fix alone 40 ms, at the PR head 40 ms.](results/timing.svg)

This small regression harness exercises three revisions of [Nordic’s Zephyr backport #4912](https://github.com/nrfconnect/sdk-zephyr/pull/4912). It compiles the original C send functions, isolates the first commit, and compares it with the full pull request. The test and host adapter live here. The fix belongs to the upstream project.

## Run it

Use Linux with Python 3.9+ and GCC. No board, Zephyr SDK, Python packages or GitHub token are required.

```sh
python3 review.py
```

The first run downloads three pinned copies of `websocket.c` from GitHub, checks each SHA-256 digest and caches the files. The offline bundle includes that cache. The test itself only uses a local socket pair.

```sh
python3 review.py --offline            # reuse the verified source files
python3 review.py --json               # machine-readable results
python3 -m unittest discover -s tests  # check the Python runner
```

Exit code **0** means the control reproduced the four expected failures and both patched versions passed all seven checks. **1** means a result changed. **2** means the comparison could not run. Use `--verbose` to see the control assertions.

## What changed?

The test fills one end of a Linux `AF_UNIX` stream socket pair. Its peer stays open without reading. The socket has a 350 ms send timeout. The test then asks `websocket_send_msg()` to send a three-byte binary payload with a 40 ms deadline.

| Source revision | Elapsed, median (range) | Blocking sends | Poll budget | Checks passed |
| --- | ---: | ---: | ---: | ---: |
| [Base · ef3e5451](https://github.com/nrfconnect/sdk-zephyr/blob/ef3e545166b482d3d9892af5481e90dadb0b06b9/subsys/net/lib/websocket/websocket.c) | 376 ms (359–383) | 1 | 0 ms | 3/7 |
| [Fix alone · 17fc8cd5](https://github.com/nrfconnect/sdk-zephyr/commit/17fc8cd55b4b69f1dc3026565cd0d153a31a0c2a) | 40 ms (40–41) | 0 | 40 ms | 7/7 |
| [PR head · 750915ff](https://github.com/nrfconnect/sdk-zephyr/blob/750915ffaa2344777e27ad8f75607cd1d95ce220/subsys/net/lib/websocket/websocket.c) | 40 ms (40–40) | 0 | 40 ms | 7/7 |

On the base revision, the first blocking send used up the entire application deadline before polling began. With the fix, the send used `MSG_DONTWAIT` and passed the remaining budget to `poll()`. The later commits preserved that behavior. All three versions returned `-ETIMEDOUT`.

[Raw measurements](results/linux.csv) cover five runs per revision on x86-64 Linux with GCC 14.2 and Python 3.12. Scheduling affects wall time, so the check asserts the send flags, poll budget and result. A scripted clock separately verifies that a 15 ms wake-up leaves 25 ms of the original 40 ms.

## What the harness exercises

[review.py](review.py) selects a contiguous, unedited block containing `sendmsg_all`, `websocket_prepare_and_send` and `websocket_send_msg` from each pinned source. The compiler includes that block in [the C tests](tests/send_timeout.c) with `CONFIG_NET_TEST` undefined, so sends use the production path. [The adapter](tests/host.h) supplies a small descriptor table, a clock and the Zephyr types the functions need.

| Check | Expected behavior |
| --- | --- |
| Short writes | Preserve the frame header and payload across write boundaries. |
| Repeated waits | Spend the original deadline once, even after a wake-up. |
| Zero-timeout retry | Allow another attempt when no bytes were accepted. |
| Partial frame | Reject a subsequent frame after a partial send times out. |
| Buffer pressure | Back off and recover from a temporary buffer shortage. |
| Timed-out frame | Reject another send after a positive deadline expires. |
| Full socket | Use nonblocking writes and wait within the caller’s budget. |

The first six checks use scripted I/O. The seventh uses Linux `sendmsg()` and `poll()`. The adapter models one millisecond per tick and exercises unmasked frames. This experiment does not measure Zephyr TCP behavior, TLS, real-time scheduling or Nordic hardware. The [original Zephyr loopback test](https://github.com/zephyrproject-rtos/zephyr/blob/821505693bd330cb8cc3cec9855e7138feb4c791/tests/net/socket/websocket/src/loopback.c#L421) remains the reference for an end-to-end check.

## Provenance

The three source files come from [nrfconnect/sdk-zephyr](https://github.com/nrfconnect/sdk-zephyr) under its [Apache 2.0 license](https://github.com/nrfconnect/sdk-zephyr/blob/750915ffaa2344777e27ad8f75607cd1d95ce220/LICENSE). The test runner, adapter, documentation and measurements were prepared with assistance from OpenAI Codex. This is an independent experiment.
