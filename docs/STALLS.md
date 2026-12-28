# A download can stall even when seven connections are working

Imagine downloading a 40 MB file over eight connections. Each starts with
about 5 MB to fetch. One connection stops sending data after 1 MB. The others
finish, the speed graph goes flat and you're still waiting for 4 MB.

Quiver has two ways to help a slow connection. A worker that finishes early
can split another worker's remaining range. Or, if a connection has gone
silent, the idle worker can take over the whole unfinished range.

## Why splitting sometimes leaves a gap

Suppose the stalled worker owns bytes 0 through 4,999,999. The first million
bytes are on disk. Giving the second half of the remaining work to a free
connection gets bytes 3,000,000 through 4,999,999 moving again. The gap
from 1,000,000 through 2,999,999 still belongs to the stalled worker.
More splits shrink the gap. A takeover can close it in one request.

## When to take over

A quiet socket can also be a healthy connection that sends data in bursts.
The [C engine](../src/engine.c) uses three timing signals. An idle worker
checks the longest of these intervals before taking over.

- One second
- Four times the time to first byte
- Three times the connection's observed gap between reads, capped at 4.5 seconds for this signal

The connection must be older than that threshold and must have gone that
long without data. If several segments qualify, Quiver picks the one with
the most unwritten bytes remaining. It changes ownership under a lock and
cancels the old request after releasing the lock.

There are two progress counters worth distinguishing. A worker can receive
data before an asynchronous write finishes. Starting at the received offset
could skip bytes if that write fails. Quiver starts the replacement request
at the end of the contiguous data confirmed written to disk. This can
repeat some work, but it avoids assuming a pending write succeeded.

## One local experiment

The [loopback server](../tests/server.py) limited each connection to 4 MB/s,
added 30 ms of latency and stalled every fourth connection for 30 seconds
after the first MiB. Both runs used eight connections and the same 40,000,777-byte file.

| Strategy in Quiver | Wall time | SHA-256 matched |
| --- | ---: | --- |
| Halve the largest remaining segment | 8.62 s | Yes |
| Proportional splitting with takeover | 2.14 s | Yes |

These are two runs on one PC. Both strategies ran inside Quiver. The
comparison changes the splitting rule and takeover behavior together, so
it cannot isolate the effect of takeover alone. Server behavior and network
conditions will change the result.

## Try it on Windows

Follow the [build instructions](../README.md#build) and use a dedicated scratch
folder. The scripts clear files in its output subfolders.

```bash
bash build.sh cli
python tests/bench.py build/scratch --quick
python tests/ablate.py build/scratch --runs 3
```

Look for the stalling-connections scenario and the takeover count in the
first command's benchmark output. The ablation script switches off individual
techniques so you can examine their effects separately.

If your results differ, [share the scenario and your Windows version](https://github.com/Woodenbowl000/quiver/issues).
Please leave out private download URLs, cookies and local account names.
