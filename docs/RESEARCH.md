# Research notes: what makes a download manager fast

Working name: **Quiver** (many arrows, one target). Rename freely.

## What the competition does

| | IDM | Mister Download Manager (MDM) | Surge | aria2 |
|---|---|---|---|---|
| Language / UI | C++ / Win32 | Rust / egui (D3D12) | Go / TUI | C++ / none |
| Default connections | user-set | 8 (1-32, 128 unlocked) | 16 per host | `-s 5`, `-x 1` |
| Segmentation | dynamic: a free connection halves the **largest** remaining segment | equal parts at start, then halve the largest; skip the split if the owner finishes within ~4 first-byte times | `size / workers`, min chunk 2 MB | static pieces, `-k 20M` min split |
| Slow connections | not documented | dropped and reopened if far slower; reopened after ~2 s silence | restarted if < 0.3 x mean after 5 s grace; 3 s stall timeout | `--lowest-speed-limit` (off by default) |
| End-game | halving | free connection takes over the tail of a quiet one | idle workers steal from slow ones | none |
| Connection reuse | yes ("no additional connect and login") | HTTP/1.1 keep-alive | n/a | yes |
| Writing | separate segment files, **joined at the end** (slow on big files) | writes in place into a sparse `.part` | in place | preallocates by default |
| Learns host limits | no | yes, lowers count per host, shown as "(auto)" | adaptive budget, off by default | server stats file |

MDM's own loopback benchmark claims 1 GB in 1 s vs IDM 6.42 at 5.5 s, and that on a
server limited to 2 connections IDM opened 480. Surge claims 35.4 MB/s vs aria2 25.6 MB/s
on a 360 Mbps line (1 GB, 5 runs).

## What the papers say

* **Kaspar et al., "Enhancing Video-on-Demand Playout over Multiple Heterogeneous Access
  Networks", IEEE CCNC 2010 (Simula).** Each range request costs about one RTT
  (`T_tot = T_TCP + n*T_HTTP + ...`, where a new connection adds a 3-way handshake plus slow
  start). Aggregation efficiency peaks at **~1 MB segments (90%)**. Below ~100 KB the request
  overhead dominates; at multi-MB fixed segments the **last-segment problem** appears (one slow
  link finishes last while the others idle). Their fixes: keep links permanently busy, size
  segments **in proportion to each link's throughput**, and split the last segment
  divide-and-conquer style.
* **Rodriguez & Biersack, "Dynamic Parallel Access to Replicated Content in the Internet",
  IEEE/ACM ToN 2002.** Small blocks fetched dynamically from parallel sources adapt to
  changing conditions; the block size is the knob. (PDF was rate-limited when fetched; summary
  from the abstract listing.)

## Where the others leave speed on the table (our plan)

1. **No probe round-trip.** IDM and most managers do a HEAD/probe, then start connections. We
   send the first `GET Range: bytes=0-` and start writing its body immediately; the headers of
   that same response give size, range support, ETag and filename. The other connections are
   opened the moment those headers arrive.
2. **Speed-proportional splitting, not halving.** When a connection is free, pick the segment
   with the **longest time-to-finish** (remaining / owner speed), not the largest one, and cut it
   so both finish together:
   `victim keeps x = (ttfb + R/v_new) / (1/v_owner + 1/v_new)`. Halving a slow connection's
   segment still leaves it with half the work; this leaves it with its fair share.
3. **Split only when it pays.** Steal only if the time saved is more than ~2 first-byte times
   (MDM's rule, made adaptive by measuring TTFB per host). Floor: 1 MiB pieces in steady state
   (Kaspar's optimum), 64 KiB in the end-game.
4. **Keep connections alive at segment boundaries.** Ranges are bounded
   (`bytes=a-b`), so a finished connection asks for its next piece on the same socket (1 RTT,
   no handshake). When a steal shortens a running request, the overshoot is **drained** if
   small (< 256 KiB) to keep the socket, otherwise the socket is closed.
5. **Absorb untouched neighbours.** If a connection reaches its end and the next segment has
   not received a byte yet, it simply keeps reading into it (IDM's trick). For small files
   this means one connection does everything and no time is wasted on handshakes.
6. **Find the right number of connections automatically**, up and down (Falcon + HARP, below),
   and back off on 429/503 (learned per host). This avoids both "too few" and IDM's
   480-connection storm.
7. **Restart slow and stalled connections.** Grace 4 s, restart below 0.3 x median speed;
   restart a connection silent for 3 s while others receive (Surge/MDM thresholds).
8. **Windows-specific write path.** Writing at a far offset into a normal NTFS file makes
   Windows zero-fill everything up to that offset first (valid data length), which stalls
   big downloads. We mark the `.part` file **sparse** (`FSCTL_SET_SPARSE`), set its size up
   front, write with overlapped positional I/O from 1 MiB coalescing buffers, and clear the
   sparse flag at the end. No join step (IDM's join copies the whole file again).
9. **Faster connection setup.** WinHTTP with TCP Fast Open, TLS False Start, IPv6 fast
   fallback (happy eyeballs), no decompression (ranges need identity encoding), and the
   redirected URL reused for every extra connection so redirects are followed only once.
10. **Lightweight native UI.** Win32 + Direct2D/DirectWrite with Mica and dark mode: a single
    small exe, instant start, low RAM, versus egui/D3D12 (MDM) or Flutter (Gopeed).

## Newer research (2021-2025) and what we took from it

| Paper | Finding | In Quiver |
|---|---|---|
| **Falcon**: Arifuzzaman & Arslan, "Online Optimization of File Transfers in High-Speed Networks", SC21; journal version IEEE TPDS 34(8), 2023 | Treat the number of parallel streams as online black-box optimisation of `U(n) = n*t / 1.02^n - n*L*B` (C=0.02, B=10). Gradient descent / Bayesian search converge in ~20-30 s; 85-220% faster than Globus, 20-55% faster than HARP; fair between competing transfers | `tune()`: sign-gradient search on `U = speed / 1.02^n` every ~3 s, moving the count **up and down** (connections are retired, not just added). Loss term dropped: WinHTTP does not expose packet loss |
| **HARP**: Arslan & Kosar, SC16 | Historical knowledge gives a good starting point | Best `n` per host:port saved in `%LOCALAPPDATA%\Quiver\hosts.txt`; next download starts there |
| **Marlin**: Arifuzzaman & Arslan, "Use Only What You Need: Judicious Parallelism for File Transfers", ICS'23 | Decoupling read, network and write stages beats tying them together (>2x on small datasets) | Each connection owns two 1 MiB halves; one is written with overlapped I/O while the other fills from the socket |
| **Jamil et al.**, "A Reinforcement Learning Approach to Optimize Available Network Bandwidth Utilization", arXiv 2211.11949 (ICC'23); **SPARTA** arXiv 2503.13662 (2025); **AutoMDT** arXiv 2508.05546 (2025) | Deep RL finds the stream count ~40% faster than online optimisers, up to 15% more throughput; rewards should penalise extra streams | Same objective as Falcon's penalty. RL itself is future work: it needs training data from many networks |
| **Dean & Barroso**, "The Tail at Scale", CACM 2013; **Primorac, Argyraki, Bugnion**, "When to Hedge in Interactive Services", NSDI'21; **Bashir et al.**, arXiv 1905.13352 | Hedged / duplicate requests cut tail latency when issued after a straggler threshold | **Takeover**: a connection silent for max(1 s, 4 x TTFB) loses the rest of its segment to a free connection, restarting from the last byte on disk; its blocked request is cancelled. Two idle connections stay parked as hedges until the last byte |
| **Kalman-filter throughput prediction**, arXiv 2307.04819 (2023) | A scalar Kalman filter predicts throughput with tiny cost | Speed/ETA come from a scalar Kalman filter with measurement noise learned online |
| **Zhang et al., "QUIC is not Quick Enough over Fast Internet"**, WWW'24 (arXiv 2310.09423) | HTTP/3 over QUIC loses up to 45% throughput vs TCP+TLS+HTTP/2 above ~600 Mbps: receiver CPU-bound | Bulk data stays on HTTP/1.1 over TCP: parallel TCP connections, no HTTP/3 |
| Netflix multi-CDN (Adhikari et al. 2012), **mHTTP** (arXiv 1310.2748), **MP-H2** (MobiCom'19), Pieska et al., Future Internet 16(7) 2024 | Several edge servers, or several network interfaces, add bandwidth beyond a single path (mHTTP: up to 50% faster large downloads) | Roadmap: needs our own socket layer (WinHTTP cannot pin a resolved IP or a source interface) |

## Measured results

Local test server (`tests/server.py`), 40 MB file, every file verified by SHA-256, `python tests/bench.py`.
"static" = aria2's default (equal parts), "halve" = IDM's documented method, both run inside the same
engine so only the algorithm differs.

| Scenario | Baseline | Quiver |
|---|---|---|
| Server caps each connection at 2 MB/s | curl 20.09 s | 2.70 s (7.4x) |
| Server caps each connection at 500 KB/s | fixed 8 connections 10.19 s | tuner (-> 12) 8.39 s |
| Every 3rd connection 10x slower | static 12.48 s, halve 2.65 s | 2.27-2.61 s |
| Every 4th connection freezes for 30 s | halve 8.54 s | takeover 3.25 s (25/25 stress runs correct, ~2 s each) |
| 30 MB/s line, 5 MB/s per connection | 32 connections 1.75 s | tuner settles at 8: 1.51 s |
| Server allows 4 connections | | learns 4, stores it for the host |
| Hard kill after 4 s | | resumes, correct hash |
| 3 KB file, 50 ms latency | curl 0.12 s | 0.09 s |

Real internet (this machine, Dec 2026): Hetzner's speed server answers more than ~2 connections
per IP with 429; Quiver got 23.1 MB in 60 s vs curl's 19.2 MB (+20%), the server's limit.

## Did each paper make a difference? (ablation)

`python tests/ablate.py SCRATCH --runs 7`: each technique switched off on its own, in the scenario it
targets, everything else unchanged. Median of 7 runs, all files SHA-256 correct.

| Technique (source) | Scenario | With | Without | Verdict |
|---|---|---|---|---|
| Takeover (Tail at Scale; NSDI'21 hedging) | every 4th connection freezes 30 s | 1.95 s | 8.59 s | **4.4x faster**: the biggest win |
| Idle hedgers (NSDI'21) | same | 1.95 s, 7/7 runs fast | median 1.91 s, but 2/7 runs hit 8.6 s | no gain in the median; removes the bad tail |
| Falcon online tuning (SC21 / TPDS'23) | 500 KB/s per connection | 8.33 s (tunes to 12) | fixed 8: 10.28 s | **19% faster** |
| Falcon online tuning | 30 MB/s line, 5 MB/s per connection | 1.57 s (stays at 8) | fixed 8: 1.56 s, fixed 32: 1.78 s | ties the right fixed count, 12% faster than too many; no single fixed count wins both rows |
| HARP host history (SC16) | server allows 4 connections | next visit 5.24 s | first visit 5.55 s | 6% faster in one batch, 0% in the next: negligible here |
| Speed-proportional split (ours) | every 3rd connection 10x slower | 2.73 s | IDM halving 2.66 s | **no measurable gain** over IDM's method; both are 4.6x faster than static parts (12.6 s) |
| Marlin overlapped writes (ICS'23) | unthrottled localhost, 105 MB, NVMe | 0.34 s | 0.30 s | **inconclusive**: +21%, -15%, +12% across three batches, i.e. noise on a fast SSD; it can only matter when the disk is slower than the network |
| Kalman speed filter (arXiv 2307.04819) | display only | | | steadier speed / ETA; does not change download time |

What this means: the measurable speed gains come from **takeover** (frozen connections) and
**Falcon** (connection count), both in conditions that happen on real servers: per-connection
throttling and connections that stall. Splitting cleverer than IDM and overlapping disk writes
did not help in these tests.

Two bugs found by building the UI and watching live numbers, both fixed:

* The Kalman filter stuck at 0 B/s when its first 200 ms sample was 0 (common on a slow line): the
  noise scale was set from that first sample. It now starts on the first non-zero sample and its
  drift scales with the larger of estimate and reading.
* On a slow, bursty server (60 KB/s per connection, data in 64 KB bursts) takeover misfired 412
  times in one download and progress went backwards: the gap between bursts looked like a freeze,
  and the victim's unwritten buffer (up to 1 MiB) was thrown away. Now each connection's normal gap
  between bursts is tracked (a connection counts as frozen after ~3x that gap, up to 4.5 s), and
  buffers are written to disk at least once a second. Same download afterwards: 0 takeovers, about
  2x the speed (425-672 KB/s vs 205 KB/s). After both fixes the full benchmark is still 19/19
  correct and takeover keeps its win on freezing connections (5 runs: 1.98 s vs 8.57 s).

## Lessons from the real network

* Some servers drop connections from browser User-Agents (Hetzner's speed-test nginx closes them
  with no response; WinHTTP reports `ERROR_WINHTTP_INVALID_SERVER_RESPONSE`). Others need one.
  Quiver sends its own UA, switches kind once if the first request is dropped or gets 403, and the
  browser extension will pass the real browser UA and cookies.
* Never cancel another thread's WinHTTP request unless it is the exact request you meant to stop:
  a closed handle value can be recycled by the next request, and a stray read on it steals bytes
  from someone else's stream.

## Sources

* MDM: https://github.com/anefzaoui/misterdownloadmanager (README, docs/ARCHITECTURE.md,
  docs/connections-and-speed.md)
* Surge: https://github.com/SurgeDM/Surge (README, docs/OPTIMIZATIONS.md, docs/SETTINGS.md)
* IDM: https://www.internetdownloadmanager.com/support/segmentation.html,
  https://www.internetdownloadmanager.com/features2.html
* aria2 manual: https://aria2.github.io/manual/en/html/aria2c.html
* Kaspar et al. 2010: https://cms.simula.no/sites/default/files/publications/Simula.ND.379.pdf
* Rodriguez & Biersack 2002: https://www.eurecom.fr/publication/838
