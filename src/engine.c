// Quiver download engine. Techniques and their sources: docs/RESEARCH.md.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <shlobj.h>
#include "engine.h"

#ifndef WINHTTP_OPTION_TLS_FALSE_START
#define WINHTTP_OPTION_TLS_FALSE_START 154
#endif

#define MAX_SEGS    4096
#define BUF_SIZE    (1 << 20)   // per-connection write-coalescing buffer
#define READ_CHUNK  (256 << 10)
#define MIN_SPLIT   (1 << 20)   // steady-state piece floor (~1 MB optimum, Kaspar et al. 2010)
#define TAIL_MIN    (64 << 10)  // end-game piece floor
#define DRAIN_MAX   (256 << 10) // read and discard up to this much to keep a socket alive
#define ALIGN       (64 << 10)
#define MAX_FAILS   6
#define QV_DEFAULT_UA L"Quiver/0.1 (Windows NT 10.0; Win64; x64)"
#define QV_BROWSER_UA L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"

// R_LOST: another connection took the segment over; the request must not be touched again.
enum { R_EOF, R_SEGEND, R_RETRY, R_THROTTLE, R_CANCEL, R_FATAL, R_LOST };

typedef struct {
    int64_t start, pos, wpos, end;  // [start,end); pos = bytes taken, wpos = bytes on disk
    int owner;                      // worker id, -1 = free
    int live;                       // 0 = slot unused / merged away
} seg_t;

typedef struct worker {
    struct qv_job *job;
    int id, alive;
    HANDLE thread, wev[2];          // events for the two overlapped write buffers
    CRITICAL_SECTION hcs;
    HINTERNET hreq;
    volatile LONG cancel;           // 1 = reconnect (slow connection), 2 = retire (fewer connections)
    volatile LONG64 bytes;
    int seg;
    double conn_start, last_data, last_restart;
    double gap;  // typical pause between bursts of data on this connection (slow links arrive in bursts)
    double speed;                   // smoothed, written by the monitor
    int64_t prev_bytes;
    int receiving;
    int kick;                       // worker whose request to cancel once the job lock is released
    HINTERNET kick_req;             // ...but only this exact request (it may have moved on)
} worker_t;

typedef struct {
    DWORD status;
    int64_t cr_start, cr_end, cr_total, clen;
    wchar_t etag[256], lastmod[128];
} resp_t;

struct qv_job {
    SRWLOCK lock;
    CRITICAL_SECTION spawn_cs;
    wchar_t *url, *ua, *referer, *cookie, *headers, *out_dir, *out_name;
    const wchar_t *ua_now;  // UA actually sent; may switch once during the probe
    int64_t speed_limit;
    volatile LONG64 limit_bytes;
    double limit_t0;

    wchar_t host[256], path[8192];
    INTERNET_PORT port;
    int secure;
    HINTERNET hsession, hconnect, hconnect_old;

    HANDLE file;
    wchar_t final_path[1024], part_path[1100], state_path[1120];
    int64_t total;
    int ranges, resumed, sparse;
    wchar_t etag[256], lastmod[128];

    seg_t segs[MAX_SEGS];
    int nseg;
    worker_t w[QV_MAX_CONNS];
    int target, max_conns, tuning;
    int split_mode;  // 0 = proportional (ours), 1 = halve largest (IDM), 2 = static (aria2); QV_SPLIT env, for benchmarks
    int no_takeover, no_hedge, sync_write;  // ablation switches (QV_EXPERIMENT), for benchmarks only
    // Online connection-count search (Falcon, SC21): maximise U(n) = speed / 1.02^n.
    int tune_phase, tune_dir, tune_step, tune_n_prev, best_n;
    double tune_t0, tune_u_prev, best_u;
    int64_t tune_b0;

    volatile LONG stopping;
    int fatal, restarts, steals, takeovers, dirty;
    volatile LONG idle;       // connections parked as hedges for the end-game
    double kf_x, kf_p, kf_r;  // Kalman filter state for the speed estimate
    qv_state state;
    wchar_t error[256];
    double t0, t_end, ttfb, speed;
    HANDLE monitor, done_event, wake;  // wake: a worker exited, re-check now
};

// ---------------------------------------------------------------- helpers

static FILE *g_log;  // QV_LOG=path enables a debug trace
static CRITICAL_SECTION g_log_cs;
static double now_s(void);
static void qlog(const char *fmt, ...) {
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    EnterCriticalSection(&g_log_cs);
    fprintf(g_log, "%9.3f ", now_s());
    vfprintf(g_log, fmt, ap);
    fputc(10, g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_log_cs);
    va_end(ap);
}

static double now_s(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

static wchar_t *wdup(const wchar_t *s) { return s && *s ? _wcsdup(s) : NULL; }

static void set_error(qv_job *j, const wchar_t *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    AcquireSRWLockExclusive(&j->lock);
    if (!j->error[0]) _vsnwprintf(j->error, 255, fmt, ap);
    ReleaseSRWLockExclusive(&j->lock);
    va_end(ap);
}

static int utf8_to_w(const char *s, int n, wchar_t *out, int cap) {
    int r = MultiByteToWideChar(CP_UTF8, 0, s, n, out, cap - 1);
    out[r > 0 ? r : 0] = 0;
    return r;
}

static void w_to_utf8(const wchar_t *s, char *out, int cap) {
    int r = WideCharToMultiByte(CP_UTF8, 0, s, -1, out, cap, NULL, NULL);
    if (r <= 0) out[0] = 0;
}

static int hexv(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Percent-decode a wide string holding UTF-8 escapes into a wide string.
static void pct_decode(const wchar_t *in, wchar_t *out, int cap) {
    char tmp[2048];
    int n = 0;
    for (; *in && n < (int)sizeof tmp - 4; in++) {
        if (*in == '%' && hexv(in[1]) >= 0 && hexv(in[2]) >= 0) {
            tmp[n++] = (char)(hexv(in[1]) * 16 + hexv(in[2]));
            in += 2;
        } else if (*in < 0x80) {
            tmp[n++] = (char)*in;
        } else {
            char u[8];
            wchar_t one[2] = {*in, 0};
            w_to_utf8(one, u, sizeof u);
            for (char *p = u; *p && n < (int)sizeof tmp - 4; p++) tmp[n++] = *p;
        }
    }
    utf8_to_w(tmp, n, out, cap);
}

static void sanitize_name(wchar_t *s) {
    for (wchar_t *p = s; *p; p++)
        if (*p < 32 || wcschr(L"<>:\"/\\|?*", *p)) *p = L'_';
    size_t n = wcslen(s);
    while (n && (s[n - 1] == L'.' || s[n - 1] == L' ')) s[--n] = 0;
    if (!*s) wcscpy(s, L"download");
}

static int file_exists(const wchar_t *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }

// ---------------------------------------------------------------- state file (resume)

static void save_state(qv_job *j) {
    if (!j->ranges || j->total <= 0 || !j->state_path[0]) return;
    char *out = malloc(64 * 1024 + (size_t)j->nseg * 64), u[9000];
    int n = 0;
    AcquireSRWLockShared(&j->lock);
    w_to_utf8(j->url, u, sizeof u);
    n += sprintf(out + n, "QV1\nurl %s\ntotal %lld\n", u, (long long)j->total);
    w_to_utf8(j->etag, u, sizeof u);
    n += sprintf(out + n, "etag %s\n", u);
    w_to_utf8(j->lastmod, u, sizeof u);
    n += sprintf(out + n, "lastmod %s\n", u);
    for (int i = 0; i < j->nseg; i++) {
        seg_t *s = &j->segs[i];
        if (s->live && s->wpos < s->end)
            n += sprintf(out + n, "seg %lld %lld\n", (long long)s->wpos, (long long)s->end);
    }
    j->dirty = 0;
    ReleaseSRWLockShared(&j->lock);
    wchar_t tmp[1200];
    swprintf(tmp, 1200, L"%ls.tmp", j->state_path);
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD wr;
        BOOL ok = WriteFile(h, out, n, &wr, NULL);
        CloseHandle(h);
        if (ok) MoveFileExW(tmp, j->state_path, MOVEFILE_REPLACE_EXISTING);
    }
    free(out);
}

// Loads segments if the state file matches the server's current file. Caller holds the lock.
static int load_state(qv_job *j) {
    HANDLE h = CreateFileW(j->state_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    GetFileSizeEx(h, &sz);
    if (sz.QuadPart > 8 << 20) { CloseHandle(h); return 0; }
    char *buf = malloc((size_t)sz.QuadPart + 1);
    DWORD rd = 0;
    ReadFile(h, buf, (DWORD)sz.QuadPart, &rd, NULL);
    CloseHandle(h);
    buf[rd] = 0;
    int ok = strncmp(buf, "QV1\n", 4) == 0, nseg = 0;
    long long total = -1;
    wchar_t etag[256] = L"", lastmod[128] = L"";
    for (char *line = strtok(buf, "\n"); line && ok; line = strtok(NULL, "\n")) {
        long long a, b;
        if (sscanf(line, "total %lld", &total) == 1) continue;
        if (!strncmp(line, "etag ", 5)) utf8_to_w(line + 5, -1, etag, 256);
        else if (!strncmp(line, "lastmod ", 8)) utf8_to_w(line + 8, -1, lastmod, 128);
        else if (sscanf(line, "seg %lld %lld", &a, &b) == 2) {
            if (nseg >= MAX_SEGS || a < 0 || b <= a || b > total) ok = 0;
            else j->segs[nseg++] = (seg_t){a, a, a, b, -1, 1};
        }
    }
    free(buf);
    // Same file? Size must match; validators must match where both sides have them.
    if (total != j->total) ok = 0;
    if (etag[0] && j->etag[0] && wcscmp(etag, j->etag)) ok = 0;
    if (!etag[0] && lastmod[0] && j->lastmod[0] && wcscmp(lastmod, j->lastmod)) ok = 0;
    if (!ok) return 0;
    j->nseg = nseg;
    return 1;
}

// ---------------------------------------------------------------- HTTP

// Cancels another connection's blocked call, but only if it is still on the same request:
// closing a newer request it is actively reading could hand a recycled handle to someone else.
static void close_req_if(worker_t *w, HINTERNET req) {
    EnterCriticalSection(&w->hcs);
    if (req && w->hreq == req) { WinHttpCloseHandle(w->hreq); w->hreq = NULL; }
    LeaveCriticalSection(&w->hcs);
}

static void close_req(worker_t *w) {
    EnterCriticalSection(&w->hcs);
    if (w->hreq) { WinHttpCloseHandle(w->hreq); w->hreq = NULL; }
    LeaveCriticalSection(&w->hcs);
}

static int64_t hdr_i64(HINTERNET req, DWORD q) {
    wchar_t v[64];
    DWORD len = sizeof v;
    if (!WinHttpQueryHeaders(req, q, WINHTTP_HEADER_NAME_BY_INDEX, v, &len, WINHTTP_NO_HEADER_INDEX)) return -1;
    return _wtoi64(v);
}

static void hdr_str(HINTERNET req, DWORD q, wchar_t *out, DWORD cap) {
    DWORD len = cap * sizeof(wchar_t);
    if (!WinHttpQueryHeaders(req, q, WINHTTP_HEADER_NAME_BY_INDEX, out, &len, WINHTTP_NO_HEADER_INDEX)) out[0] = 0;
}

// Sends GET with Range bytes=from-(to or open). Returns R_EOF on success with *out set.
static int send_req(qv_job *j, worker_t *w, int64_t from, int64_t to, resp_t *r, HINTERNET *out) {
    static const wchar_t *accept[] = {L"*/*", NULL};
    memset(r, 0, sizeof *r);
    r->cr_start = r->cr_end = r->cr_total = r->clen = -1;
    HINTERNET req = WinHttpOpenRequest(j->hconnect, L"GET", j->path, NULL,
                                       j->referer ? j->referer : WINHTTP_NO_REFERER, accept,
                                       j->secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) return R_RETRY;
    DWORD tmo = 30000;
    WinHttpSetOption(req, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &tmo, sizeof tmo);

    size_t cap = 1024 + (j->cookie ? wcslen(j->cookie) : 0) + (j->headers ? wcslen(j->headers) : 0);
    wchar_t *h = malloc(cap * sizeof(wchar_t));
    int n = to >= 0 ? swprintf(h, cap, L"Range: bytes=%lld-%lld\r\n", (long long)from, (long long)to)
                    : swprintf(h, cap, L"Range: bytes=%lld-\r\n", (long long)from);
    n += swprintf(h + n, cap - n, L"Accept-Encoding: identity\r\nUser-Agent: %ls\r\n", j->ua_now);
    if (j->cookie) n += swprintf(h + n, cap - n, L"Cookie: %ls\r\n", j->cookie);
    if (j->headers) n += swprintf(h + n, cap - n, L"%ls", j->headers);

    EnterCriticalSection(&w->hcs);
    if (j->stopping) { LeaveCriticalSection(&w->hcs); WinHttpCloseHandle(req); free(h); return R_CANCEL; }
    w->hreq = req;
    LeaveCriticalSection(&w->hcs);

    w->conn_start = now_s();
    qlog("w%d GET %lld-%lld", w->id, (long long)from, (long long)to);
    BOOL ok = WinHttpSendRequest(req, h, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(req, NULL);
    free(h);
    if (!ok) {
        DWORD e = GetLastError();
        qlog("w%d send/recv failed err=%lu", w->id, e);
        close_req(w);
        if (j->stopping || e == ERROR_WINHTTP_OPERATION_CANCELLED) return R_CANCEL;
        if (w->id == 0 && from == 0) set_error(j, L"connection failed (error %lu)", e);
        return R_RETRY;
    }
    double tt = now_s() - w->conn_start;
    AcquireSRWLockExclusive(&j->lock);
    j->ttfb = j->ttfb > 0 ? 0.7 * j->ttfb + 0.3 * tt : tt;
    ReleaseSRWLockExclusive(&j->lock);

    DWORD st = 0, len = sizeof st;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &st, &len, WINHTTP_NO_HEADER_INDEX);
    r->status = st;
    r->clen = hdr_i64(req, WINHTTP_QUERY_CONTENT_LENGTH);
    wchar_t cr[128];
    hdr_str(req, WINHTTP_QUERY_CONTENT_RANGE, cr, 128);
    long long a, b, t;
    if (swscanf(cr, L"bytes %lld-%lld/%lld", &a, &b, &t) == 3) { r->cr_start = a; r->cr_end = b; r->cr_total = t; }
    else if (swscanf(cr, L"bytes %lld-%lld/*", &a, &b) == 2) { r->cr_start = a; r->cr_end = b; }
    hdr_str(req, WINHTTP_QUERY_ETAG, r->etag, 256);
    hdr_str(req, WINHTTP_QUERY_LAST_MODIFIED, r->lastmod, 128);
    // A weak ETag (W/"...") still identifies the file for our purposes.
    qlog("w%d status %lu range %lld-%lld/%lld ttfb %.3f", w->id, st, (long long)r->cr_start, (long long)r->cr_end,
         (long long)r->cr_total, tt);
    *out = req;
    return R_EOF;
}

// ---------------------------------------------------------------- file

// Marlin (Arifuzzaman & Arslan, ICS'23) showed that tying network reads to disk writes wastes
// throughput: a slow write stalls the socket. Each connection has two 1 MiB halves; while one is
// being written with overlapped I/O, the other keeps filling from the network.
typedef struct {
    char *p;
    size_t fill;
    DWORD len;
    int64_t off;
    int pending;
    OVERLAPPED ov;
} half_t;

static int write_wait(qv_job *j, int s, half_t *h) {
    if (!h->pending) return 1;
    DWORD wr = 0;
    h->pending = 0;
    if (!GetOverlappedResult(j->file, &h->ov, &wr, TRUE) || wr != h->len) {
        set_error(j, L"cannot write file (error %lu)", GetLastError());
        return 0;
    }
    AcquireSRWLockExclusive(&j->lock);
    seg_t *g = &j->segs[s];
    int64_t e = h->off + h->len;
    if (e > g->end) e = g->end;
    // Only contiguous progress counts as saved. After a takeover wpos can pass pos (the old owner's
    // last write lands late) and a later steal can cut end below wpos: readers clamp at end.
    if (g->wpos < e && g->wpos >= h->off) g->wpos = e;
    j->dirty = 1;
    ReleaseSRWLockExclusive(&j->lock);
    return 1;
}

static int write_issue(qv_job *j, worker_t *w, int s, half_t *h, HANDLE ev) {
    if (!h->fill) return 1;
    AcquireSRWLockShared(&j->lock);
    int mine = j->segs[s].owner == w->id;
    ReleaseSRWLockShared(&j->lock);
    if (!mine) { h->fill = 0; return 1; }  // taken over: the new owner re-fetches from the saved position
    memset(&h->ov, 0, sizeof h->ov);
    h->ov.Offset = (DWORD)h->off;
    h->ov.OffsetHigh = (DWORD)(h->off >> 32);
    h->ov.hEvent = ev;
    h->len = (DWORD)h->fill;
    h->fill = 0;
    if (!WriteFile(j->file, h->p, h->len, NULL, &h->ov) && GetLastError() != ERROR_IO_PENDING) {
        set_error(j, L"cannot write file (error %lu)", GetLastError());
        return 0;
    }
    h->pending = 1;
    return 1;
}

static void set_sparse(HANDLE f, BOOL on) {
    FILE_SET_SPARSE_BUFFER b = {on};
    DWORD r;
    DeviceIoControl(f, FSCTL_SET_SPARSE, &b, sizeof b, NULL, 0, &r, NULL);
}

// ---------------------------------------------------------------- scheduling

static int new_seg(qv_job *j) {
    for (int i = 0; i < j->nseg; i++)
        if (!j->segs[i].live) return i;
    return j->nseg < MAX_SEGS ? j->nseg++ : -1;
}

// The connection on segment s got data past its end. If the next segment has not started,
// keep reading into it instead of opening another request (IDM's trick). Caller holds lock.
static void try_absorb(qv_job *j, int s, int64_t resp_end) {
    seg_t *a = &j->segs[s];
    for (int i = 0; i < j->nseg; i++) {
        seg_t *b = &j->segs[i];
        if (!b->live || i == s || b->start != a->end || b->owner >= 0 || b->pos != b->start) continue;
        if (resp_end < 0 || resp_end >= b->end) { a->end = b->end; b->live = 0; }
        else if (resp_end > b->start) { a->end = resp_end; b->start = b->pos = b->wpos = resp_end; }
        return;
    }
}

// Pick work for a free connection. Caller holds the lock.
static int acquire_work(qv_job *j, worker_t *me) {
    int best = -1;
    int64_t bestrem = 0;
    for (int i = 0; i < j->nseg; i++) {
        seg_t *s = &j->segs[i];
        if (s->live && s->owner < 0 && s->end - s->pos > bestrem) { best = i; bestrem = s->end - s->pos; }
    }
    if (best >= 0 || !j->ranges || j->total < 0 || j->split_mode == 2) return best;
    if (j->split_mode == 0 && !j->no_takeover) {
        // Takeover (after "The Tail at Scale", Dean & Barroso 2013, and hedging in Primorac et al.,
        // NSDI'21): a connection that has gone silent is a straggler. Rather than wait for its
        // 5 s receive timeout, a free connection takes the whole rest of its segment now,
        // restarting from the last byte known to be on disk.
        double tt0 = j->ttfb > 0 ? j->ttfb : 0.3, t = now_s();
        double quiet = 4 * tt0 > 1.0 ? 4 * tt0 : 1.0;
        int vic = -1;
        int64_t big = 0;
        for (int i = 0; i < j->nseg; i++) {
            seg_t *g = &j->segs[i];
            if (!g->live || g->owner < 0 || g->owner == me->id || g->pos >= g->end) continue;
            worker_t *o = &j->w[g->owner];
            // Silent means silent for this connection: one that normally pauses 2 s between bursts is
            // not frozen after 1 s. Capped below the 5 s receive timeout, which catches the rest.
            double gq = 3 * o->gap < 4.5 ? 3 * o->gap : 4.5, q = quiet > gq ? quiet : gq;
            if (t - o->last_data > q && t - o->conn_start > q && g->end - g->wpos > big) {
                big = g->end - g->wpos;
                vic = i;
            }
        }
        if (vic >= 0) {
            seg_t *g = &j->segs[vic];
            worker_t *o = &j->w[g->owner];
            qlog("w%d takes over seg %d [%lld %lld) from silent w%d (%.1fs)", me->id, vic, (long long)g->wpos,
                 (long long)g->end, o->id, t - o->last_data);
            InterlockedExchange(&o->cancel, 1);
            me->kick = o->id;  // its blocked read is cancelled after the lock is released
            me->kick_req = o->hreq;
            g->owner = me->id;
            g->pos = g->wpos;
            j->takeovers++;
            return vic;
        }
    }
    if (j->split_mode == 1) {  // IDM: halve the largest remaining segment
        int vic = -1;
        int64_t big = 0;
        for (int i = 0; i < j->nseg; i++) {
            seg_t *s = &j->segs[i];
            if (s->live && s->owner >= 0 && s->owner != me->id && s->end - s->pos > big) { big = s->end - s->pos; vic = i; }
        }
        if (vic < 0 || big < 2 * TAIL_MIN) return -1;
        int ni = new_seg(j);
        if (ni < 0) return -1;
        seg_t *v = &j->segs[vic];
        int64_t mid = v->pos + (v->end - v->pos) / 2;
        j->segs[ni] = (seg_t){mid, mid, mid, v->end, me->id, 1};
        v->end = mid;
        j->steals++;
        return ni;
    }

    // Steal: take from the segment that will finish LAST, and cut it so both finish together.
    double avg = 0, tt = j->ttfb > 0 ? j->ttfb : 0.3;
    int n = 0;
    for (int i = 0; i < QV_MAX_CONNS; i++)
        if (j->w[i].alive && j->w[i].speed > 0) { avg += j->w[i].speed; n++; }
    avg = n ? avg / n : 0;
    double vs = me->speed > 0 ? me->speed : avg;
    int vic = -1;
    double worst = 0;
    for (int i = 0; i < j->nseg; i++) {
        seg_t *s = &j->segs[i];
        int64_t rem = s->end - s->pos;
        if (!s->live || s->owner < 0 || s->owner == me->id || rem <= TAIL_MIN) continue;
        double vo = j->w[s->owner].speed;
        double eta = vo > 0 ? rem / vo : (avg > 0 ? tt + rem / avg : (double)rem);
        if (eta > worst) { worst = eta; vic = i; }
    }
    if (vic < 0) return -1;
    seg_t *v = &j->segs[vic];
    int64_t rem = v->end - v->pos;
    double vo = j->w[v->owner].speed;
    int64_t keep;
    if (vo > 0 && vs > 0) keep = (int64_t)((tt + rem / vs) / (1.0 / vo + 1.0 / vs));
    else keep = rem / 2;
    if (keep < TAIL_MIN) keep = TAIL_MIN;
    int64_t mid = (v->pos + keep + ALIGN - 1) / ALIGN * ALIGN;
    if (mid >= v->end) return -1;
    int64_t piece = v->end - mid;
    if (vo > 0 && vs > 0) {
        if (piece < TAIL_MIN) return -1;
        if (piece / vo < 2 * tt + 0.1) return -1;  // a new request would not pay for itself
    } else if (piece < MIN_SPLIT) return -1;
    int ni = new_seg(j);
    if (ni < 0) return -1;
    v = &j->segs[vic];
    j->segs[ni] = (seg_t){mid, mid, mid, v->end, me->id, 1};
    qlog("w%d steals %lld-%lld from w%d (seg %d)", me->id, (long long)mid, (long long)v->end, v->owner, vic);
    v->end = mid;
    j->steals++;
    return ni;
}

// ---------------------------------------------------------------- transfer

// Streams a response body into segment s. rpos = file offset of the first body byte,
// rend = exclusive end of the response (-1 = unknown / to EOF).
static int stream_body(qv_job *j, worker_t *w, HINTERNET req, int s, int64_t rpos, int64_t rend, char *buf,
                       int64_t *gained) {
    half_t hb[2];
    memset(hb, 0, sizeof hb);
    hb[0].p = buf;
    hb[1].p = buf + BUF_SIZE;
    hb[0].off = rpos;
    int cur = 0, res, ok = 1;
    int64_t foff = rpos;  // file offset of the next byte we keep
    double flushed = now_s();
    int seen = 0;
    for (;;) {
        if (j->stopping || w->cancel) { res = R_CANCEL; break; }
        half_t *h = &hb[cur];
        // Write when a half is full, or after 1 s on a slow connection: bytes only in memory are lost
        // to a takeover or a crash, and at 6 KB/s a 1 MiB half would take minutes to fill.
        if (h->fill + READ_CHUNK > BUF_SIZE || (h->fill > 0 && now_s() - flushed > 1.0)) {
            flushed = now_s();
            if (!write_issue(j, w, s, h, w->wev[cur])) { ok = 0; res = R_FATAL; break; }
            if (j->sync_write && !write_wait(j, s, h)) { ok = 0; res = R_FATAL; break; }  // ablation: no overlap
            cur ^= 1;
            h = &hb[cur];
            if (!write_wait(j, s, h)) { ok = 0; res = R_FATAL; break; }
            h->off = foff;
            h->fill = 0;
        }
        DWORD got = 0;
        if (!WinHttpReadData(req, h->p + h->fill, READ_CHUNK, &got)) {
            qlog("w%d read failed err=%lu at %lld", w->id, GetLastError(), (long long)rpos);
            res = j->stopping ? R_CANCEL : R_RETRY;
            break;
        }
        if (!got) { res = rend >= 0 && rpos < rend ? R_RETRY : R_EOF; break; }
        double tn = now_s();
        if (seen) {  // gaps between reads of one response (the first includes the time to first byte)
            double gp = tn - w->last_data;
            w->gap = gp > w->gap ? gp : 0.97 * w->gap + 0.03 * gp;
        }
        seen = 1;
        w->last_data = tn;

        AcquireSRWLockExclusive(&j->lock);
        seg_t *sg = &j->segs[s];
        int64_t take;
        int finished;
        if (sg->owner != w->id) {  // another connection took this segment over
            ReleaseSRWLockExclusive(&j->lock);
            res = R_LOST;
            break;
        } else {
            if (sg->end - sg->pos <= (int64_t)got && (rend < 0 || rend > sg->end)) try_absorb(j, s, rend);
            int64_t room = sg->end - sg->pos;
            take = room < (int64_t)got ? room : (int64_t)got;
            if (take < 0) take = 0;
            sg->pos += take;
            finished = sg->pos >= sg->end;
        }
        ReleaseSRWLockExclusive(&j->lock);

        InterlockedAdd64(&w->bytes, take);
        *gained += take;
        h->fill += (size_t)take;
        foff += take;
        rpos += got;
        if (j->speed_limit > 0) {
            int64_t all = InterlockedAdd64(&j->limit_bytes, take);
            double ahead = (double)all / (double)j->speed_limit - (now_s() - j->limit_t0);
            if (ahead > 0.002) Sleep((DWORD)(ahead > 0.5 ? 500 : ahead * 1000));
        }
        if (finished) { res = R_SEGEND; break; }
    }
    // Write what is left, then wait for both halves, older first, so saved progress stays contiguous.
    if (ok && !write_issue(j, w, s, &hb[cur], w->wev[cur])) res = R_FATAL;
    if (!write_wait(j, s, &hb[cur ^ 1])) res = R_FATAL;
    if (!write_wait(j, s, &hb[cur])) res = R_FATAL;
    if (res == R_FATAL) return R_FATAL;
    // Drain a small overshoot so the socket goes back to the pool instead of being closed.
    if (res == R_SEGEND && rend >= 0 && rend - rpos > 0 && rend - rpos <= DRAIN_MAX) {
        DWORD got;
        while (WinHttpReadData(req, buf, READ_CHUNK, &got) && got) {}
    }
    return res;
}

static int release_seg(qv_job *j, worker_t *w) {
    AcquireSRWLockExclusive(&j->lock);
    if (w->seg >= 0 && j->segs[w->seg].owner == w->id) j->segs[w->seg].owner = -1;
    w->seg = -1;
    ReleaseSRWLockExclusive(&j->lock);
    return 0;
}

static void spawn_workers(qv_job *j);
static int host_history(const wchar_t *host, int port);
static void host_remember(const wchar_t *host, int port, int n);

// First request: GET bytes=0- (no HEAD round-trip). Learns size, ranges, name; starts others.
static int probe(qv_job *j, worker_t *w, char *buf) {
    resp_t r;
    HINTERNET req = NULL;
    int rc = R_RETRY, ua_switched = 0;
    for (int attempt = 0; attempt < MAX_FAILS && !j->stopping; attempt++) {
        if (attempt > 0) Sleep(300u << attempt);
        rc = send_req(j, w, 0, -1, &r, &req);
        if (rc == R_CANCEL) return 0;
        if ((rc != R_EOF || r.status == 403) && !ua_switched) {
            // Dropped or forbidden on the first try: retry at once with the other kind of User-Agent.
            ua_switched = 1;
            j->ua_now = wcsncmp(j->ua, L"Quiver", 6) ? QV_DEFAULT_UA : QV_BROWSER_UA;
            if (rc == R_EOF) close_req(w);
            rc = R_RETRY;
            attempt--;
            qlog("probe: switching User-Agent to %ls", j->ua_now);
            continue;
        }
        if (rc != R_EOF) continue;
        if (r.status == 206 || r.status == 200 || r.status == 416) break;
        close_req(w);
        if (r.status == 429 || r.status >= 500) { rc = R_RETRY; continue; }
        set_error(j, L"server answered HTTP %lu", r.status);
        return 0;
    }
    if (rc != R_EOF) { set_error(j, L"could not connect"); return 0; }

    // Follow-up connections go straight to the final (redirected) URL.
    wchar_t eff[8192];
    DWORD elen = sizeof eff;
    if (WinHttpQueryOption(req, WINHTTP_OPTION_URL, eff, &elen)) {
        URL_COMPONENTS uc = {sizeof uc};
        wchar_t host[256], path[8192];
        uc.lpszHostName = host; uc.dwHostNameLength = 256;
        uc.lpszUrlPath = path; uc.dwUrlPathLength = 8192;
        wchar_t extra[4096]; uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 4096;
        if (WinHttpCrackUrl(eff, 0, 0, &uc) && (wcscmp(host, j->host) || uc.nPort != j->port)) {
            HINTERNET c = WinHttpConnect(j->hsession, host, uc.nPort, 0);
            if (c) {
                wcscpy(j->host, host);
                j->port = uc.nPort;
                j->hconnect_old = j->hconnect;
                j->hconnect = c;
            }
        }
        if (WinHttpCrackUrl(eff, 0, 0, &uc)) {
            j->secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
            swprintf(j->path, 8192, L"%ls%ls", path, extra);
        }
    }

    // File name: Content-Disposition, else the last path segment of the final URL.
    wchar_t name[512] = L"";
    if (j->out_name) wcsncpy(name, j->out_name, 511);
    else {
        wchar_t cd[1024];
        hdr_str(req, WINHTTP_QUERY_CONTENT_DISPOSITION, cd, 1024);
        wchar_t *p;
        if ((p = wcsstr(cd, L"filename*=")) && (p = wcsstr(p, L"''"))) {
            wchar_t raw[512];
            swscanf(p + 2, L"%511l[^;\r\n]", raw);
            pct_decode(raw, name, 512);
        } else if ((p = wcsstr(cd, L"filename="))) {
            p += 9;
            if (*p == L'"') swscanf(p + 1, L"%511l[^\"]", name);
            else swscanf(p, L"%511l[^;\r\n]", name);
        }
        if (!name[0]) {
            wchar_t seg[2048];
            wcsncpy(seg, j->path, 2047);
            seg[2047] = 0;
            wchar_t *q = wcschr(seg, L'?');
            if (q) *q = 0;
            q = wcsrchr(seg, L'/');
            pct_decode(q ? q + 1 : seg, name, 512);
        }
    }
    sanitize_name(name);

    AcquireSRWLockExclusive(&j->lock);
    wcscpy(j->etag, r.etag);
    wcscpy(j->lastmod, r.lastmod);
    if (r.status == 206) { j->ranges = 1; j->total = r.cr_total; }
    else if (r.status == 416) { j->ranges = 0; j->total = 0; }
    else { j->ranges = 0; j->total = r.clen; }
    if (j->total < 0) j->ranges = 0;  // size unknown: single stream

    // Pick paths: resume if a matching state file exists, else a free name.
    const wchar_t *dir = j->out_dir ? j->out_dir : L".";
    wchar_t base[512], ext[128] = L"";
    wcscpy(base, name);
    wchar_t *dot = wcsrchr(base, L'.');
    if (dot && dot != base) { wcsncpy(ext, dot, 127); *dot = 0; }
    for (int k = 0; k < 1000; k++) {
        if (k) swprintf(j->final_path, 1024, L"%ls\\%ls (%d)%ls", dir, base, k, ext);
        else swprintf(j->final_path, 1024, L"%ls\\%ls", dir, name);
        swprintf(j->part_path, 1100, L"%ls.qvpart", j->final_path);
        swprintf(j->state_path, 1120, L"%ls.qvpart.state", j->final_path);
        if (j->ranges && j->total > 0 && file_exists(j->part_path) && load_state(j)) { j->resumed = 1; break; }
        if (!file_exists(j->final_path) && !file_exists(j->part_path)) break;
    }
    j->file = CreateFileW(j->part_path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
                          j->resumed ? OPEN_EXISTING : CREATE_ALWAYS, FILE_FLAG_OVERLAPPED, NULL);
    if (j->file == INVALID_HANDLE_VALUE) {
        ReleaseSRWLockExclusive(&j->lock);
        set_error(j, L"cannot create %ls (error %lu)", j->part_path, GetLastError());
        close_req(w);
        return 0;
    }
    if (!j->resumed && j->total > 0) {
        // Sparse + full size up front: writes at far offsets do not force NTFS to zero-fill.
        set_sparse(j->file, TRUE);
        j->sparse = 1;
        FILE_END_OF_FILE_INFO eof = {{.QuadPart = j->total}};
        SetFileInformationByHandle(j->file, FileEndOfFileInfo, &eof, sizeof eof);
    }
    if (j->tuning) {  // HARP: start where this host was best last time
        int h = host_history(j->host, j->port);
        if (h > 0) { j->target = h < j->max_conns ? h : j->max_conns; j->tune_step = 1; }
    }
    if (!j->resumed) {
        int n = 1;
        if (j->ranges) {
            int64_t by_size = j->total / MIN_SPLIT;
            n = j->target < by_size ? j->target : (int)(by_size > 0 ? by_size : 1);
        }
        int64_t end = j->total >= 0 ? j->total : INT64_MAX;
        for (int i = 0; i < n; i++) {
            int64_t a = j->total * i / n, b = i == n - 1 ? end : j->total * (i + 1) / n;
            if (!j->ranges) a = 0;
            a = i ? (a / ALIGN) * ALIGN : 0;
            j->segs[i] = (seg_t){a, a, a, b, -1, 1};
            if (i) j->segs[i - 1].end = a;
        }
        j->nseg = n;
        j->segs[0].owner = w->id;
        w->seg = 0;
    }
    j->state = QV_RUNNING;
    ReleaseSRWLockExclusive(&j->lock);

    spawn_workers(j);  // other connections start now, while this one keeps reading
    if (j->resumed || j->total == 0) { close_req(w); return 1; }
    int64_t gained = 0;
    int res = stream_body(j, w, req, 0, 0, j->ranges ? r.cr_end + 1 : j->total, buf, &gained);
    close_req(w);
    if (res == R_EOF && j->total < 0) {  // unknown size: EOF is the end
        AcquireSRWLockExclusive(&j->lock);
        j->total = j->segs[0].end = j->segs[0].pos;
        ReleaseSRWLockExclusive(&j->lock);
    }
    if (res == R_FATAL) { j->fatal = 1; InterlockedExchange(&j->stopping, 1); }
    if (res == R_CANCEL && w->cancel) InterlockedExchange(&w->cancel, 0);
    return 1;
}

static DWORD WINAPI worker_main(void *arg) {
    worker_t *w = arg;
    qv_job *j = w->job;
    char *buf = malloc(2 * BUF_SIZE);  // two halves: one fills from the network while the other is written
    int fails = 0;
    if (w->id == 0 && j->state == QV_CONNECTING && !probe(j, w, buf)) {
        if (!j->stopping) j->fatal = 1;
        goto out;
    }
    while (!j->stopping) {
        int s;
        int64_t from, to;
        AcquireSRWLockExclusive(&j->lock);
        s = w->seg;
        if (s < 0 || !j->segs[s].live || j->segs[s].owner != w->id || j->segs[s].pos >= j->segs[s].end) {
            if (s >= 0 && j->segs[s].owner == w->id) j->segs[s].owner = -1;
            s = acquire_work(j, w);
        }
        if (s >= 0) {
            j->segs[s].owner = w->id;
            if (!j->ranges) j->segs[s].pos = j->segs[s].wpos = 0;  // no ranges: start over
            from = j->segs[s].pos;
            to = j->segs[s].end;
        }
        w->seg = s;
        ReleaseSRWLockExclusive(&j->lock);
        if (w->kick >= 0) { close_req_if(&j->w[w->kick], w->kick_req); w->kick = -1; }
        if (s < 0) {
            // Nothing to take now, but unfinished segments remain: park up to two connections as
            // hedges so a straggler that freezes later is taken over after ~1 s, not its timeout.
            int unfinished = 0;
            AcquireSRWLockShared(&j->lock);
            for (int i = 0; i < j->nseg && !unfinished; i++)
                unfinished = j->segs[i].live && j->segs[i].pos < j->segs[i].end;
            ReleaseSRWLockShared(&j->lock);
            if (!unfinished || !j->ranges || w->cancel == 2 || j->no_hedge) break;
            if (InterlockedIncrement(&j->idle) > 2) { InterlockedDecrement(&j->idle); break; }
            Sleep(100);
            InterlockedDecrement(&j->idle);
            continue;
        }

        resp_t r;
        HINTERNET req;
        int rc = send_req(j, w, from, j->ranges ? to - 1 : -1, &r, &req);
        if (rc == R_EOF) {
            int good = j->ranges ? (r.status == 206 && r.cr_start == from && (r.cr_total < 0 || r.cr_total == j->total))
                                 : (r.status == 200 || r.status == 206);
            if (good && j->etag[0] && r.etag[0] && wcscmp(j->etag, r.etag)) {
                set_error(j, L"the file changed on the server");
                j->fatal = 1;
                InterlockedExchange(&j->stopping, 1);
                close_req(w);
                break;
            }
            if (!good) {
                close_req(w);
                rc = (r.status == 429 || r.status == 503 || r.status == 403) && w->id ? R_THROTTLE : R_RETRY;
            } else {
                int64_t gained = 0;
                int64_t rend = j->ranges ? r.cr_end + 1 : (j->total >= 0 ? j->total : -1);
                rc = stream_body(j, w, req, s, from, rend, buf, &gained);
                close_req(w);
                if (gained) fails = 0;
                if (rc == R_EOF && j->total < 0) {
                    AcquireSRWLockExclusive(&j->lock);
                    j->total = j->segs[s].end = j->segs[s].pos;
                    ReleaseSRWLockExclusive(&j->lock);
                }
            }
        }
        qlog("w%d seg %d result %d fails %d", w->id, s, rc, fails);
        if (rc == R_EOF || rc == R_SEGEND || rc == R_LOST) continue;
        if (rc == R_FATAL) { j->fatal = 1; InterlockedExchange(&j->stopping, 1); break; }
        if (rc == R_CANCEL) {
            if (j->stopping || w->cancel == 2) break;
            InterlockedExchange(&w->cancel, 0);  // slow connection: reconnect, same segment
            continue;
        }
        if (rc == R_THROTTLE) {
            // The server refused one more connection: each refusal lowers the target by one, so a
            // server that allows 4 ends at 4. Remembered for the host (MDM's "(auto)" exception).
            AcquireSRWLockExclusive(&j->lock);
            int alive = 0;
            for (int i = 0; i < QV_MAX_CONNS; i++) alive += j->w[i].alive;
            int cap = alive - 1 > 1 ? alive - 1 : 1;
            if (j->target > cap) j->target = cap;
            j->tuning = 0;
            j->best_n = j->target;
            j->best_u = 1e300;
            ReleaseSRWLockExclusive(&j->lock);
            break;
        }
        if (++fails >= MAX_FAILS) break;
        Sleep(200u << (fails < 5 ? fails : 5));
    }
out:
    qlog("w%d exit", w->id);
    release_seg(j, w);
    free(buf);
    w->receiving = 0;
    InterlockedExchange((volatile LONG *)&w->alive, 0);
    SetEvent(j->wake);
    return 0;
}

// Starts connections up to the target while there is enough work for them.
static void spawn_workers(qv_job *j) {
    EnterCriticalSection(&j->spawn_cs);
    AcquireSRWLockShared(&j->lock);
    int alive = 0;
    int64_t remaining = 0;
    for (int i = 0; i < QV_MAX_CONNS; i++) alive += j->w[i].alive;
    for (int i = 0; i < j->nseg; i++)
        if (j->segs[i].live) remaining += j->segs[i].end - j->segs[i].pos;
    int want = j->ranges && j->total > 0 ? j->target : 1;
    int canuse = (int)(remaining / MIN_SPLIT) + 1;
    if (want > canuse) want = canuse;
    ReleaseSRWLockShared(&j->lock);
    for (int i = 0; i < QV_MAX_CONNS && alive < want && !j->stopping; i++) {
        worker_t *w = &j->w[i];
        if (w->alive) continue;
        if (w->thread) { WaitForSingleObject(w->thread, INFINITE); CloseHandle(w->thread); }
        w->alive = 1;
        w->seg = -1;
        w->speed = 0;
        w->gap = 0;
        w->prev_bytes = w->bytes;
        w->receiving = 0;
        w->conn_start = w->last_data = w->last_restart = now_s();
        w->cancel = 0;
        w->thread = CreateThread(NULL, 256 << 10, worker_main, w, 0, NULL);
        alive++;
    }
    LeaveCriticalSection(&j->spawn_cs);
}

// ---------------------------------------------------------------- monitor

static int cmp_dbl(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void finish(qv_job *j) {
    if (j->file != INVALID_HANDLE_VALUE) {
        if (j->sparse) set_sparse(j->file, FALSE);
        CloseHandle(j->file);
        j->file = INVALID_HANDLE_VALUE;
    }
    if (!MoveFileExW(j->part_path, j->final_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        set_error(j, L"cannot rename the finished file (error %lu)", GetLastError());
        j->state = QV_FAILED;
        return;
    }
    DeleteFileW(j->state_path);
    if (j->best_n > 0) host_remember(j->host, j->port, j->best_n);
    j->state = QV_DONE;
}

// ---- connection-count tuning
// Falcon (Arifuzzaman & Arslan, SC21 / TPDS 2023) treats the number of parallel streams as an
// online black-box optimisation of U(n) = n*t / 1.02^n: more connections must buy more than ~2%
// each, so it settles on the fewest connections that fill the line and shares fairly with other
// transfers. We search with the sign of the last move (keep going while U improves, reverse and
// halve the step when it drops), measuring each setting over 2 s after a 1 s warm-up.
// HARP (Arslan & Kosar, SC16): start from what worked for this host last time.

static void hosts_path(wchar_t *out) {
    if (GetEnvironmentVariableW(L"QV_HOSTS", out, MAX_PATH)) return;  // tests use their own file
    wchar_t base[MAX_PATH];
    if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, NULL, 0, base) != S_OK) { out[0] = 0; return; }
    swprintf(out, MAX_PATH + 32, L"%ls\\Quiver", base);
    CreateDirectoryW(out, NULL);
    wcscat(out, L"\\hosts.txt");
}

static int host_history(const wchar_t *host, int port) {
    wchar_t p[MAX_PATH + 32];
    hosts_path(p);
    FILE *f = p[0] ? _wfopen(p, L"r") : NULL;
    if (!f) return 0;
    char line[512], h8[300];
    w_to_utf8(host, h8, 280);
    sprintf(h8 + strlen(h8), ":%d", port);
    int n = 0, v;
    char name[300];
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "%299s %d", name, &v) == 2 && !strcmp(name, h8)) n = v;
    fclose(f);
    return n;
}

static void host_remember(const wchar_t *host, int port, int n) {
    wchar_t p[MAX_PATH + 32];
    hosts_path(p);
    if (!p[0] || n <= 0) return;
    char h8[300], line[512], name[300], *keep = calloc(1, 256 * 1024);
    size_t used = 0;
    w_to_utf8(host, h8, 280);
    sprintf(h8 + strlen(h8), ":%d", port);
    FILE *f = _wfopen(p, L"r");
    if (f) {
        while (fgets(line, sizeof line, f))
            if (sscanf(line, "%299s", name) == 1 && strcmp(name, h8) && used + strlen(line) < 255 * 1024) {
                strcpy(keep + used, line);
                used += strlen(line);
            }
        fclose(f);
    }
    if ((f = _wfopen(p, L"w"))) {
        fputs(keep, f);
        fprintf(f, "%s %d\n", h8, n);
        fclose(f);
    }
    free(keep);
}

static void retire_one(qv_job *j) {
    int pick = -1;
    for (int i = 1; i < QV_MAX_CONNS; i++)  // keep connection 0; drop the slowest of the rest
        if (j->w[i].alive && !j->w[i].cancel && (pick < 0 || j->w[i].speed < j->w[pick].speed)) pick = i;
    if (pick >= 0) InterlockedExchange(&j->w[pick].cancel, 2);
}

static void tune(qv_job *j, double t, int64_t all, int recv) {
    if (j->tune_phase == 0) {  // warm-up after a change: let new connections leave slow start
        if (t < j->tune_t0 || recv < j->target) return;
        j->tune_phase = 1;
        j->tune_t0 = t;
        j->tune_b0 = all;
        return;
    }
    if (t - j->tune_t0 < 2.0) return;
    double T = (double)(all - j->tune_b0) / (t - j->tune_t0);
    int n = recv;
    double U = T / pow(1.02, n);
    if (U > j->best_u) { j->best_u = U; j->best_n = n; }

    AcquireSRWLockShared(&j->lock);
    int64_t rem = 0;
    for (int i = 0; i < j->nseg; i++)
        if (j->segs[i].live) rem += j->segs[i].end - j->segs[i].pos;
    ReleaseSRWLockShared(&j->lock);
    if (T <= 0 || rem / T < 4) { j->tuning = 0; return; }  // nearly done: stop probing

    if (j->tune_u_prev > 0 && n != j->tune_n_prev) {
        if (U > j->tune_u_prev * 1.01) j->tune_step = j->tune_step < 8 ? j->tune_step * 2 : 8;
        else { j->tune_dir = -j->tune_dir; j->tune_step = j->tune_step > 1 ? j->tune_step / 2 : 1; }
    }
    j->tune_u_prev = U;
    j->tune_n_prev = n;
    int next = n + j->tune_dir * j->tune_step;
    if (next < 1) next = 1;
    if (next > j->max_conns) next = j->max_conns;
    if (next == n) j->tune_dir = -j->tune_dir;  // at a bound: probe the other way next time
    j->target = next;
    for (int k = n; k > next; k--) retire_one(j);
    j->tune_phase = 0;
    j->tune_t0 = t + 1.0;
}

static DWORD WINAPI monitor_main(void *arg) {
    qv_job *j = arg;
    double last = now_s(), last_save = last, prev_total_bytes = 0;
    while (1) {
        WaitForSingleObject(j->wake, 200);
        double t = now_s(), dt = t - last;
        if (dt < 0.18) {  // woken early by an exiting worker: only check whether we are finished
            int any = 0;
            for (int i = 0; i < QV_MAX_CONNS; i++) any |= j->w[i].alive;
            if (!any) break;
            continue;
        }
        last = t;

        // Per-connection and total speed.
        int alive = 0, recv = 0;
        double sum = 0, speeds[QV_MAX_CONNS];
        int64_t all = 0;
        for (int i = 0; i < QV_MAX_CONNS; i++) {
            worker_t *w = &j->w[i];
            int64_t b = w->bytes;
            all += b;
            if (!w->alive) continue;
            alive++;
            double inst = (double)(b - w->prev_bytes) / dt;
            w->prev_bytes = b;
            if (b > 0 && t - w->last_data < 2) w->receiving = 1;
            w->speed = w->speed > 0 ? 0.65 * w->speed + 0.35 * inst : inst;
            if (w->receiving) speeds[recv++] = w->speed, sum += w->speed;
        }
        double z = (all - prev_total_bytes) / dt;
        prev_total_bytes = (double)all;
        // Scalar Kalman filter (after the low-complexity predictor of arXiv 2307.04819): the speed is
        // a slowly drifting state, each 200 ms sample a noisy reading of it. The measurement noise R
        // is learned online, so the ETA is steady on jittery links and still reacts to real changes.
        // Start on the first non-zero sample: a zero first reading would set the noise scale to ~1,
        // after which every real reading looks like an outlier and the estimate stays stuck at 0.
        if (j->kf_p == 0) {
            if (z > 0) { j->kf_x = z; j->kf_p = z * z + 1; j->kf_r = z * z + 1; }
        } else {
            double m = j->kf_x > z ? j->kf_x : z;
            double q = 0.02 * m * m + 1;  // allow ~14% drift per step, relative to the larger reading
            j->kf_p += q;
            double innov = z - j->kf_x;
            j->kf_r = 0.9 * j->kf_r + 0.1 * innov * innov;
            double k = j->kf_p / (j->kf_p + j->kf_r);
            j->kf_x += k * innov;
            j->kf_p *= 1 - k;
            if (j->kf_x < 0) j->kf_x = 0;
        }
        j->speed = j->kf_x;

        if (j->state == QV_RUNNING && !j->stopping) {
            // Restart a connection far slower than the median (it may get a better path).
            if (recv >= 3) {
                qsort(speeds, recv, sizeof(double), cmp_dbl);
                double med = speeds[recv / 2];
                for (int i = 0; i < QV_MAX_CONNS; i++) {
                    worker_t *w = &j->w[i];
                    if (!w->alive || !w->receiving || w->cancel) continue;
                    int seg = w->seg;
                    int64_t rem = seg >= 0 ? j->segs[seg].end - j->segs[seg].pos : 0;
                    if (t - w->conn_start > 4 && t - w->last_restart > 8 && w->speed < 0.3 * med &&
                        rem > 4 * MIN_SPLIT) {
                        w->last_restart = t;
                        j->restarts++;
                        InterlockedExchange(&w->cancel, 1);
                    }
                }
            }
            if (j->tuning) tune(j, t, all, recv);
            spawn_workers(j);
        }
        if (j->dirty && t - last_save >= 1.0) { save_state(j); last_save = t; }
        if (j->state == QV_RUNNING && j->total > 0 && !j->stopping) {
            AcquireSRWLockShared(&j->lock);
            int64_t unsaved = 0;
            for (int i = 0; i < j->nseg; i++)
                if (j->segs[i].live && j->segs[i].wpos < j->segs[i].end) unsaved += j->segs[i].end - j->segs[i].wpos;
            ReleaseSRWLockShared(&j->lock);
            if (unsaved == 0) {  // every byte is on disk: don't wait for stragglers' timeouts
                InterlockedExchange(&j->stopping, 1);
                for (int i = 0; i < QV_MAX_CONNS; i++)
                    if (j->w[i].alive && t - j->w[i].last_data > 0.5) close_req(&j->w[i]);
            }
        }
        if (g_log) {
            static double last_dump;
            if (t - last_dump > 2) {
                last_dump = t;
                qlog("monitor: state %d target %d speed %.0f", j->state, j->target, j->speed);
                for (int i = 0; i < QV_MAX_CONNS; i++) {
                    worker_t *w = &j->w[i];
                    if (!w->alive) continue;
                    int sg = w->seg;
                    qlog("  w%d seg %d [%lld %lld) bytes %lld speed %.0f idle %.1fs cancel %ld", i, sg,
                         sg >= 0 ? (long long)j->segs[sg].pos : -1, sg >= 0 ? (long long)j->segs[sg].end : -1,
                         (long long)w->bytes, w->speed, t - w->last_data, w->cancel);
                }
            }
        }

        if (alive == 0 && j->state != QV_CONNECTING) break;
        if (alive == 0 && j->state == QV_CONNECTING) break;  // probe failed
    }
    j->t_end = now_s();
    int64_t left = 0;
    for (int i = 0; i < j->nseg; i++)
        if (j->segs[i].live && j->segs[i].wpos < j->segs[i].end) left += j->segs[i].end - j->segs[i].wpos;
    if (j->state == QV_RUNNING && !j->fatal && left == 0 && j->total >= 0) finish(j);
    else {
        save_state(j);
        if (j->best_n > 0) host_remember(j->host, j->port, j->best_n);
        if (j->file != INVALID_HANDLE_VALUE) { CloseHandle(j->file); j->file = INVALID_HANDLE_VALUE; }
        if (j->fatal || (!j->stopping)) {
            j->state = QV_FAILED;
            if (!j->error[0]) wcscpy(j->error, L"all connections failed");
        } else j->state = QV_PAUSED;
    }
    SetEvent(j->done_event);
    return 0;
}

// ---------------------------------------------------------------- API

qv_job *qv_start(const qv_opts *o) {
    now_s();
    static int log_init;
    if (!log_init) {
        log_init = 1;
        InitializeCriticalSection(&g_log_cs);
        wchar_t lp[MAX_PATH];
        if (GetEnvironmentVariableW(L"QV_LOG", lp, MAX_PATH)) g_log = _wfopen(lp, L"a");
    }
    qv_job *j = calloc(1, sizeof *j);
    InitializeSRWLock(&j->lock);
    InitializeCriticalSection(&j->spawn_cs);
    j->url = wdup(o->url);
    // Our own UA by default: some servers (e.g. Hetzner's speed-test nginx) drop connections from
    // browser UAs, others want one. The browser extension passes the real browser UA; the first
    // request retries with the other kind if the server slams the door (see probe()).
    j->ua = wdup(o->user_agent ? o->user_agent : QV_DEFAULT_UA);
    j->ua_now = j->ua;
    j->referer = wdup(o->referer);
    j->cookie = wdup(o->cookie);
    j->headers = wdup(o->headers);
    j->out_dir = wdup(o->out_dir);
    j->out_name = wdup(o->out_name);
    j->speed_limit = o->speed_limit;
    j->target = o->conns > 0 ? o->conns : 8;
    if (j->target > QV_MAX_CONNS) j->target = QV_MAX_CONNS;
    j->max_conns = o->max_conns > 0 ? o->max_conns : (j->target > 16 ? j->target : 16);
    if (j->max_conns > QV_MAX_CONNS) j->max_conns = QV_MAX_CONNS;
    if (j->max_conns < j->target) j->max_conns = j->target;
    j->tuning = j->max_conns > j->target;
    j->tune_dir = 1;
    j->tune_step = 4;
    j->total = -1;
    j->file = INVALID_HANDLE_VALUE;
    wchar_t mode[16];
    if (GetEnvironmentVariableW(L"QV_SPLIT", mode, 16))
        j->split_mode = !wcscmp(mode, L"halve") ? 1 : !wcscmp(mode, L"static") ? 2 : 0;
    j->state = QV_CONNECTING;
    j->done_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    j->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    j->t0 = j->limit_t0 = now_s();
    j->tune_t0 = j->t0 + 1.0;
    for (int i = 0; i < QV_MAX_CONNS; i++) {
        j->w[i].job = j;
        j->w[i].id = i;
        j->w[i].seg = -1;
        j->w[i].kick = -1;
        j->w[i].wev[0] = CreateEventW(NULL, TRUE, FALSE, NULL);
        j->w[i].wev[1] = CreateEventW(NULL, TRUE, FALSE, NULL);
        InitializeCriticalSection(&j->w[i].hcs);
    }

    URL_COMPONENTS uc = {sizeof uc};
    wchar_t path[8192], extra[4096];
    uc.lpszHostName = j->host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 8192;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 4096;
    if (!j->url || !WinHttpCrackUrl(j->url, 0, 0, &uc) ||
        (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS)) {
        wcscpy(j->error, L"not a valid http(s) URL");
        j->state = QV_FAILED;
        SetEvent(j->done_event);
        return j;
    }
    j->port = uc.nPort;
    j->secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
    swprintf(j->path, 8192, L"%ls%ls", path, extra);

    j->hsession = WinHttpOpen(j->ua, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    DWORD v = 128;
    WinHttpSetOption(j->hsession, WINHTTP_OPTION_MAX_CONNS_PER_SERVER, &v, sizeof v);
    WinHttpSetOption(j->hsession, WINHTTP_OPTION_MAX_CONNS_PER_1_0_SERVER, &v, sizeof v);
    BOOL on = TRUE;
    wchar_t ex[64] = L"";
    GetEnvironmentVariableW(L"QV_EXPERIMENT", ex, 64);
    j->no_takeover = wcsstr(ex, L"notakeover") != NULL;
    j->no_hedge = wcsstr(ex, L"nohedge") != NULL;
    j->sync_write = wcsstr(ex, L"nomarlin") != NULL;
    if (!wcsstr(ex, L"notfo")) WinHttpSetOption(j->hsession, WINHTTP_OPTION_TCP_FAST_OPEN, &on, sizeof on);
    if (!wcsstr(ex, L"nofs")) WinHttpSetOption(j->hsession, WINHTTP_OPTION_TLS_FALSE_START, &on, sizeof on);
    WinHttpSetOption(j->hsession, WINHTTP_OPTION_IPV6_FAST_FALLBACK, &on, sizeof on);
    WinHttpSetTimeouts(j->hsession, 10000, 10000, 15000, 5000);  // a silent connection is retried after 5 s
    j->hconnect = WinHttpConnect(j->hsession, j->host, j->port, 0);

    j->w[0].alive = 1;
    j->w[0].conn_start = j->w[0].last_data = j->w[0].last_restart = now_s();
    j->w[0].thread = CreateThread(NULL, 256 << 10, worker_main, &j->w[0], 0, NULL);
    j->monitor = CreateThread(NULL, 0, monitor_main, j, 0, NULL);
    return j;
}

void qv_pause(qv_job *j) {
    if (WaitForSingleObject(j->done_event, 0) == WAIT_OBJECT_0) return;
    InterlockedExchange(&j->stopping, 1);
    for (int i = 0; i < QV_MAX_CONNS; i++) close_req(&j->w[i]);  // documented way to cancel a blocking call
}

int qv_wait(qv_job *j, unsigned ms) { return WaitForSingleObject(j->done_event, ms) == WAIT_OBJECT_0; }

void qv_get(qv_job *j, qv_stats *s, qv_seg *segs, int max) {
    memset(s, 0, sizeof *s);
    AcquireSRWLockShared(&j->lock);
    s->state = j->state;
    s->total = j->total;
    int64_t left = 0;
    int n = 0;
    for (int i = 0; i < j->nseg; i++) {
        seg_t *g = &j->segs[i];
        if (!g->live) continue;
        if (g->end != INT64_MAX) left += g->end - g->pos;
        if (segs && n < max) segs[n] = (qv_seg){g->start, g->pos, g->end, g->owner};
        n++;
    }
    s->nseg = n < max ? n : max;
    s->done = j->total >= 0 ? j->total - left : (j->nseg ? j->segs[0].pos : 0);
    s->speed = j->state == QV_RUNNING ? j->speed : 0;
    s->elapsed = (j->t_end > 0 ? j->t_end : now_s()) - j->t0;
    s->ttfb = j->ttfb;
    s->conns_target = j->target;
    for (int i = 0; i < QV_MAX_CONNS; i++) s->conns_active += j->w[i].alive && j->w[i].receiving;
    s->resumable = j->ranges;
    s->resumed = j->resumed;
    s->restarts = j->restarts;
    s->steals = j->steals;
    s->takeovers = j->takeovers;
    wcscpy(s->path, j->final_path);
    wcscpy(s->error, j->error);
    ReleaseSRWLockShared(&j->lock);
}

void qv_free(qv_job *j) {
    qv_pause(j);
    WaitForSingleObject(j->done_event, INFINITE);
    WaitForSingleObject(j->monitor, INFINITE);
    CloseHandle(j->monitor);
    for (int i = 0; i < QV_MAX_CONNS; i++) {
        if (j->w[i].thread) { WaitForSingleObject(j->w[i].thread, INFINITE); CloseHandle(j->w[i].thread); }
        CloseHandle(j->w[i].wev[0]);
        CloseHandle(j->w[i].wev[1]);
        DeleteCriticalSection(&j->w[i].hcs);
    }
    if (j->hconnect) WinHttpCloseHandle(j->hconnect);
    if (j->hconnect_old) WinHttpCloseHandle(j->hconnect_old);
    if (j->hsession) WinHttpCloseHandle(j->hsession);
    CloseHandle(j->done_event);
    CloseHandle(j->wake);
    DeleteCriticalSection(&j->spawn_cs);
    free(j->url); free(j->ua); free(j->referer); free(j->cookie);
    free(j->headers); free(j->out_dir); free(j->out_name);
    free(j);
}
