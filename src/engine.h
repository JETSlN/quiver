// Quiver download engine: segmented HTTP(S) downloads over WinHTTP.
// See docs/RESEARCH.md for the reasoning behind each technique.
#pragma once
#include <stdint.h>
#include <wchar.h>

#define QV_MAX_CONNS 64

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { QV_CONNECTING, QV_RUNNING, QV_PAUSED, QV_DONE, QV_FAILED } qv_state;

typedef struct {
    const wchar_t *url;
    const wchar_t *out_dir;   // folder to save into (default: current folder)
    const wchar_t *out_name;  // file name; NULL = from the server / URL
    int conns;                // connections to start with (default 8)
    int max_conns;            // ceiling for automatic growth (default 16; == conns turns growth off)
    const wchar_t *user_agent, *referer, *cookie;
    const wchar_t *headers;   // extra request headers, "Name: value\r\n..."
    int64_t speed_limit;      // bytes per second, 0 = unlimited
} qv_opts;

typedef struct { int64_t start, pos, end; int conn; } qv_seg;

typedef struct {
    qv_state state;
    int64_t total;            // -1 while unknown
    int64_t done;
    double speed;             // bytes/s, smoothed
    double elapsed;           // seconds since start
    double ttfb;              // smoothed time to first byte, seconds
    int conns_active, conns_target;
    int resumable, resumed;
    int restarts, steals, takeovers;  // counters, for diagnostics
    wchar_t path[1024];       // final file path (empty until known)
    wchar_t error[256];
    int nseg;
} qv_stats;

typedef struct qv_job qv_job;

qv_job *qv_start(const qv_opts *o);                  // never NULL; check qv_get().state
void qv_pause(qv_job *j);                            // stop and keep state for resume
int  qv_wait(qv_job *j, unsigned ms);                // 1 when finished (done/failed/paused)
void qv_get(qv_job *j, qv_stats *s, qv_seg *segs, int max_segs);
void qv_free(qv_job *j);                             // pauses first if still running

#ifdef __cplusplus
}
#endif
