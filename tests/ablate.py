"""Ablation: does each research technique actually help? Each one is switched off on its own,
in the scenario it is meant for, and compared with the full engine. 3 runs each, median shown.

usage: python tests/ablate.py SCRATCH_DIR [--runs N]
Uses the same data folder and test server as bench.py. Every download is SHA-256 checked.
Switches: QV_SPLIT=halve|static, QV_EXPERIMENT=notakeover,nohedge,nomarlin, -n N -N N (tuner off).
"""
import hashlib, json, os, random, statistics, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CLI = os.path.join(ROOT, "build", "quiver-cli.exe")
SCRATCH = sys.argv[1]
RUNS = int(sys.argv[sys.argv.index("--runs") + 1]) if "--runs" in sys.argv else 3
DATA, OUT = os.path.join(SCRATCH, "data"), os.path.join(SCRATCH, "out_ablate")
HOSTS = os.path.join(SCRATCH, "hosts_ablate.txt")
PORT = 8768


def sha(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def ensure(name, size):
    p = os.path.join(DATA, name)
    if not os.path.exists(p) or os.path.getsize(p) != size:
        os.makedirs(DATA, exist_ok=True)
        random.seed(size)
        with open(p, "wb") as f:
            f.write(random.randbytes(size))
    return sha(p)


H = {"mid.bin": ensure("mid.bin", 40 * 1000 * 1000 + 777), "big.bin": ensure("big.bin", 104869945)}


class Server:
    def __init__(self, **kw):
        args = [sys.executable, os.path.join(ROOT, "tests", "server.py"), "--dir", DATA, "--port", str(PORT)]
        for k, v in kw.items():
            args += ["--" + k.replace("_", "-"), str(v)]
        self.p = subprocess.Popen(args, stderr=subprocess.DEVNULL)
        time.sleep(0.8)

    def stop(self):
        self.p.kill()
        self.p.wait()


def clean():
    os.makedirs(OUT, exist_ok=True)
    for f in os.listdir(OUT):
        os.remove(os.path.join(OUT, f))


def forget():
    if os.path.exists(HOSTS):
        os.remove(HOSTS)


def run(name, args, split="prop", exp="", keep_history=False):
    if not keep_history:
        forget()
    clean()
    env = dict(os.environ, QV_SPLIT=split, QV_EXPERIMENT=exp, QV_HOSTS=HOSTS)
    t0 = time.perf_counter()
    p = subprocess.run([CLI, f"http://127.0.0.1:{PORT}/f/{name}", "-d", OUT, "-q", "--json", *args],
                       capture_output=True, text=True, env=env, timeout=600)
    dt = time.perf_counter() - t0
    info = json.loads(p.stdout.strip().splitlines()[-1]) if p.stdout.strip() else {}
    ok = os.path.exists(os.path.join(OUT, name)) and sha(os.path.join(OUT, name)) == H[name]
    return dt, ok, info


results = []


def compare(title, server_kw, variants, name="mid.bin"):
    """variants: list of (label, kwargs for run). The first one is the full engine."""
    print(f"\n## {title}", flush=True)
    srv = Server(**server_kw)
    try:
        rows = []
        for label, kw in variants:
            times, oks, infos = [], [], []
            for _ in range(RUNS):
                dt, ok, info = run(name, **kw)
                times.append(dt); oks.append(ok); infos.append(info)
            med = statistics.median(times)
            rows.append((label, med, all(oks), infos[-1]))
            print(f"  {label:<34} median {med:6.2f}s  runs {' '.join(f'{t:.2f}' for t in times)}  "
                  f"hash {'OK' if all(oks) else 'BAD'}  conns={infos[-1].get('conns')} "
                  f"takeovers={infos[-1].get('takeovers')}", flush=True)
        base = rows[0][1]
        for label, med, ok, info in rows[1:]:
            print(f"  -> without it: {med / base:.2f}x the time ({(med - base) / med * 100:+.0f}% saved by the technique)")
        results.append(dict(scenario=title, rows=[dict(variant=l, median_s=round(m, 2), ok=o) for l, m, o, _ in rows]))
    finally:
        srv.stop()


fixed8, auto = ["-n", "8", "-N", "8"], ["-n", "8", "-N", "32"]

compare("Takeover + hedging (Tail at Scale / NSDI'21): every 4th connection freezes 30 s",
        dict(rate=4e6, stall_every=4, latency=0.03),
        [("full engine", dict(args=fixed8)),
         ("no takeover", dict(args=fixed8, exp="notakeover")),
         ("takeover, no idle hedgers", dict(args=fixed8, exp="nohedge"))])

compare("Falcon online tuning: 500 KB/s per connection",
        dict(rate=5e5, latency=0.03),
        [("Falcon auto 8..32", dict(args=auto)),
         ("fixed 8 (IDM default)", dict(args=fixed8))])

compare("Falcon online tuning: 30 MB/s line, 5 MB/s per connection",
        dict(rate=5e6, total_rate=30e6, latency=0.03),
        [("Falcon auto 8..32", dict(args=auto)),
         ("fixed 8", dict(args=fixed8)),
         ("fixed 32", dict(args=["-n", "32", "-N", "32"]))])

compare("Speed-proportional split vs IDM halving: every 3rd connection 10x slower",
        dict(rate=4e6, slow_every=3, latency=0.03),
        [("proportional (ours)", dict(args=fixed8)),
         ("halve largest (IDM)", dict(args=fixed8, split="halve")),
         ("static parts (aria2 default)", dict(args=fixed8, split="static"))])

compare("Marlin overlapped writes: unthrottled localhost, 105 MB",
        dict(),
        [("overlapped writes", dict(args=fixed8)),
         ("write then read (no overlap)", dict(args=fixed8, exp="nomarlin"))], name="big.bin")

# HARP: the 2nd download from a server that allows 4 connections starts from what the 1st learned.
print("\n## HARP host history: server allows 4 connections (503 beyond), 2 MB/s each", flush=True)
srv = Server(rate=2e6, max_conns=4, latency=0.03)
try:
    cold, warm = [], []
    for _ in range(RUNS):
        dt1, ok1, i1 = run("mid.bin", auto)                      # fresh history
        dt2, ok2, i2 = run("mid.bin", auto, keep_history=True)   # remembers the host
        cold.append(dt1); warm.append(dt2)
        assert ok1 and ok2, "hash mismatch"
    c, w = statistics.median(cold), statistics.median(warm)
    print(f"  first visit (learns)   median {c:6.2f}s  runs {' '.join(f'{t:.2f}' for t in cold)}")
    print(f"  next visit (remembers) median {w:6.2f}s  runs {' '.join(f'{t:.2f}' for t in warm)}")
    results.append(dict(scenario="HARP", rows=[dict(variant="first visit", median_s=round(c, 2), ok=True),
                                               dict(variant="next visit", median_s=round(w, 2), ok=True)]))
finally:
    srv.stop()

with open(os.path.join(SCRATCH, "ablate.json"), "w") as f:
    json.dump(results, f, indent=1)
bad = [r for s in results for r in s["rows"] if not r["ok"]]
print(f"\n{len(bad)} hash failures")
sys.exit(1 if bad else 0)
