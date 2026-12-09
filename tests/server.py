"""Test HTTP server that behaves like the awkward servers download managers meet.

  /f/NAME        file with Range support
  /r/NAME        302 redirect to /f/NAME
  /norange/NAME  ignores Range, always 200 with the whole file
  /chunked/NAME  no Content-Length, chunked encoding, no ranges

Options shape every response: per-connection speed cap, added latency before headers,
a cap on simultaneous connections (503 beyond it), and random connection drops.
"""
import argparse, asyncio, os, random, re, sys, time

ap = argparse.ArgumentParser()
ap.add_argument("--dir", required=True)
ap.add_argument("--port", type=int, default=8765)
ap.add_argument("--rate", type=float, default=0, help="per-connection bytes/s cap (0 = none)")
ap.add_argument("--slow-every", type=int, default=0, help="every Nth connection runs at rate/10")
ap.add_argument("--latency", type=float, default=0, help="seconds before response headers")
ap.add_argument("--max-conns", type=int, default=0, help="503 beyond this many active responses")
ap.add_argument("--drop", type=float, default=0, help="probability per 1 MB sent of dropping the connection")
ap.add_argument("--stall-every", type=int, default=0, help="every Nth connection freezes for 30 s after 1 MB")
ap.add_argument("--total-rate", type=float, default=0, help="shared cap for all connections (the 'line')")
args = ap.parse_args()

active = 0
conn_counter = 0
stats = {"requests": 0, "peak": 0, "dropped": 0, "rejected": 0}


class Bucket:  # shared token bucket = the user's line speed
    def __init__(self, rate):
        self.rate, self.t, self.tokens = rate, time.monotonic(), 0.0

    async def take(self, n):
        if not self.rate:
            return
        while True:
            now = time.monotonic()
            self.tokens = min(self.rate * 0.05, self.tokens + (now - self.t) * self.rate)
            self.t = now
            if self.tokens >= n:
                self.tokens -= n
                return
            await asyncio.sleep((n - self.tokens) / self.rate)


line = Bucket(args.total_rate)


async def send_body(w, f, start, length, rate, chunked=False, stall=False):
    chunk = 64 * 1024
    sent, t0, since_drop = 0, time.monotonic(), 0
    f.seek(start)
    while sent < length:
        n = min(chunk, length - sent)
        data = f.read(n)
        await line.take(len(data))
        if chunked:
            w.write(b"%x\r\n" % len(data) + data + b"\r\n")
        else:
            w.write(data)
        await w.drain()
        sent += n
        since_drop += n
        if stall and sent >= 1 << 20:
            stall = False
            stats["stalled"] = stats.get("stalled", 0) + 1
            await asyncio.sleep(30)
        if args.drop and since_drop >= 1 << 20:
            since_drop = 0
            if random.random() < args.drop:
                stats["dropped"] += 1
                raise ConnectionResetError
        if rate:
            ahead = sent / rate - (time.monotonic() - t0)
            if ahead > 0:
                await asyncio.sleep(ahead)
    if chunked:
        w.write(b"0\r\n\r\n")
        await w.drain()


async def handle(r, w):
    global active, conn_counter
    conn_counter += 1
    rate = args.rate
    stall = bool(args.stall_every) and conn_counter % args.stall_every == 0
    if args.slow_every and conn_counter % args.slow_every == 0:
        rate = (rate or 10e6) / 10
    try:
        while True:  # keep-alive loop
            head = await r.readuntil(b"\r\n\r\n")
            lines = head.decode("latin1").split("\r\n")
            method, path, _ = lines[0].split(" ", 2)
            hdrs = {l.split(":", 1)[0].lower(): l.split(":", 1)[1].strip() for l in lines[1:] if ":" in l}
            stats["requests"] += 1
            if args.latency:
                await asyncio.sleep(args.latency)
            m = re.match(r"^/(f|r|norange|chunked)/([^?]+)", path)
            fp = m and os.path.join(args.dir, os.path.basename(m.group(2)))
            if not m or not os.path.isfile(fp):
                w.write(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
                await w.drain()
                continue
            kind, size = m.group(1), os.path.getsize(fp)
            if kind == "r":
                w.write(f"HTTP/1.1 302 Found\r\nLocation: /f/{m.group(2)}\r\nContent-Length: 0\r\n\r\n".encode())
                await w.drain()
                continue
            if args.max_conns and active >= args.max_conns:
                stats["rejected"] += 1
                w.write(b"HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                await w.drain()
                break
            active += 1
            stats["peak"] = max(stats["peak"], active)
            try:
                etag = f'"{size:x}-{int(os.path.getmtime(fp))}"'
                rng = hdrs.get("range") if kind == "f" else None
                mm = rng and re.match(r"bytes=(\d+)-(\d*)$", rng)
                with open(fp, "rb") as f:
                    if kind == "chunked":
                        w.write(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n")
                        await send_body(w, f, 0, size, rate, chunked=True)
                    elif mm:
                        a = int(mm.group(1))
                        b = min(int(mm.group(2)) if mm.group(2) else size - 1, size - 1)
                        if a >= size:
                            w.write(f"HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */{size}\r\n"
                                    "Content-Length: 0\r\n\r\n".encode())
                        else:
                            w.write(f"HTTP/1.1 206 Partial Content\r\nContent-Length: {b - a + 1}\r\n"
                                    f"Content-Range: bytes {a}-{b}/{size}\r\nAccept-Ranges: bytes\r\n"
                                    f"ETag: {etag}\r\n\r\n".encode())
                            await send_body(w, f, a, b - a + 1, rate, stall=stall)
                            stall = False
                    else:
                        w.write(f"HTTP/1.1 200 OK\r\nContent-Length: {size}\r\nETag: {etag}\r\n\r\n".encode())
                        await send_body(w, f, 0, size, rate)
            finally:
                active -= 1
    except (asyncio.IncompleteReadError, ConnectionError, OSError):
        pass
    finally:
        w.close()


async def main():
    srv = await asyncio.start_server(handle, "127.0.0.1", args.port, limit=1 << 16)
    print(f"serving {args.dir} on :{args.port}", file=sys.stderr, flush=True)

    async def report():
        while True:
            await asyncio.sleep(1)
            with open(os.path.join(args.dir, "_stats.txt"), "w") as f:
                f.write(repr(stats))
    asyncio.create_task(report())
    async with srv:
        await srv.serve_forever()


asyncio.run(main())
