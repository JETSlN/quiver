// Quiver desktop app: Win32 + Direct2D/DirectWrite over the C engine.
// Everything is drawn by hand (including the link box), so the whole window can sit on the
// Windows 11 Mica backdrop; GDI controls cannot, they lose their alpha on an extended frame.
// Theme follows Windows (dark/light) and updates live.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <ctime>
#include <string>
#include <vector>
#include "engine.h"

using std::vector;
using std::wstring;

template <class T> static void release(T *&p) {
    if (p) { p->Release(); p = nullptr; }
}

// ------------------------------------------------------------------ constants

static const wchar_t *kClass = L"QuiverWindow";
enum { MAX_ACTIVE = 4, WM_TRAY = WM_APP + 1, ID_TICK = 1, ID_SNAP = 2, TRAY_ID = 1, ST_QUEUED = 10 };
static const float PAD = 20, ROW_H = 72, ROW_GAP = 6, DETAIL_H = 236;

// ------------------------------------------------------------------ theme

struct Theme {
    bool dark;
    D2D1_COLOR_F bg, card, cardHover, cardSel, stroke, text, text2, text3, accent, accentHover, onAccent, ok, warn,
        err, track, input, inputHover, inputFocus;
    unsigned seg[8], cat[7];
};
static Theme T;

static D2D1_COLOR_F C(unsigned rgb, float a = 1) { return D2D1::ColorF(rgb, a); }
static D2D1_COLOR_F alpha(D2D1_COLOR_F c, float a) { c.a *= a; return c; }

static bool system_dark() {
    DWORD v = 1, n = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v == 0;
}

static void load_theme() {
    bool d = system_dark();
    wchar_t force[16];
    if (GetEnvironmentVariableW(L"QV_THEME", force, 16)) d = !wcscmp(force, L"dark");  // screenshots and tests
    T.dark = d;
    if (d) {
        T.bg = C(0x202020); T.card = C(0xFFFFFF, .052f); T.cardHover = C(0xFFFFFF, .085f); T.cardSel = C(0xFFFFFF, .115f);
        T.stroke = C(0xFFFFFF, .075f); T.text = C(0xFFFFFF); T.text2 = C(0xFFFFFF, .78f); T.text3 = C(0xFFFFFF, .52f);
        T.accent = C(0x60CDFF); T.accentHover = C(0x7AD6FF); T.onAccent = C(0x000000, .9f);
        T.ok = C(0x6CCB5F); T.warn = C(0xFCE100); T.err = C(0xFF99A4); T.track = C(0xFFFFFF, .12f);
        T.input = C(0xFFFFFF, .06f); T.inputHover = C(0xFFFFFF, .085f); T.inputFocus = C(0x1C1C1C, .85f);
        unsigned s[8] = {0x60CDFF, 0x6CCB5F, 0xFFB86C, 0xC792EA, 0xFF8FA3, 0x4FD1C5, 0xF2D16B, 0x8AB4F8};
        unsigned c[7] = {0xC5A3FF, 0xFF99A4, 0xFFB27A, 0x60CDFF, 0x6CCB5F, 0x5EE0E8, 0xB4B4B4};
        std::copy(s, s + 8, T.seg); std::copy(c, c + 7, T.cat);
    } else {
        T.bg = C(0xF3F3F3); T.card = C(0xFFFFFF, .70f); T.cardHover = C(0xFFFFFF, .92f); T.cardSel = C(0xFFFFFF, 1);
        T.stroke = C(0x000000, .07f); T.text = C(0x000000, .9f); T.text2 = C(0x000000, .62f); T.text3 = C(0x000000, .45f);
        T.accent = C(0x005FB8); T.accentHover = C(0x1A6FC0); T.onAccent = C(0xFFFFFF);
        T.ok = C(0x0F7B0F); T.warn = C(0x9D5D00); T.err = C(0xC42B1C); T.track = C(0x000000, .10f);
        T.input = C(0xFFFFFF, .70f); T.inputHover = C(0xFFFFFF, .85f); T.inputFocus = C(0xFFFFFF, 1);
        unsigned s[8] = {0x0078D4, 0x107C10, 0xCA5010, 0x8764B8, 0xC239B3, 0x038387, 0x986F0B, 0x4F6BED};
        unsigned c[7] = {0x8764B8, 0xC42B1C, 0xCA5010, 0x005FB8, 0x0F7B0F, 0x038387, 0x5F5F5F};
        std::copy(s, s + 8, T.seg); std::copy(c, c + 7, T.cat);
    }
}

// ------------------------------------------------------------------ graphics state

static HWND g_hwnd;
static HINSTANCE g_inst;
static HICON g_icon, g_icon_sm;
static ID2D1Factory *g_d2d;
static ID2D1RenderTarget *g_rt;       // what paint() draws into: the window, or a bitmap for snapshots
static ID2D1HwndRenderTarget *g_hrt;  // the window's target
static wstring g_headless;            // QV_HEADLESS=folder: no window on screen, snapshots to folder\latest.png
static ID2D1SolidColorBrush *g_br;
static ID2D1StrokeStyle *g_dash;
static IDWriteFactory *g_dw;
static IDWriteTextFormat *F_body, *F_bodyB, *F_cap, *F_capB, *F_sub, *F_icon, *F_iconS, *F_iconL, *F_badge,
    *F_input;
static float g_dpi = 96;
static bool g_mica;
static ITaskbarList3 *g_taskbar;
static UINT g_msg_taskbar;

static D2D1_RECT_F R(float l, float t, float r, float b) { return D2D1::RectF(l, t, r, b); }
static bool in(D2D1_RECT_F r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

static bool has_family(const wchar_t *n) {
    IDWriteFontCollection *c = nullptr;
    g_dw->GetSystemFontCollection(&c, FALSE);
    UINT32 i;
    BOOL ex = FALSE;
    if (c) { c->FindFamilyName(n, &i, &ex); c->Release(); }
    return ex;
}

static IDWriteTextFormat *mkfmt(const wchar_t *fam, float size, DWRITE_FONT_WEIGHT w) {
    IDWriteTextFormat *f = nullptr;
    g_dw->CreateTextFormat(fam, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f);
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    IDWriteInlineObject *e = nullptr;
    g_dw->CreateEllipsisTrimmingSign(f, &e);  // kept for the life of the app
    DWRITE_TRIMMING tr = {DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    f->SetTrimming(&tr, e);
    return f;
}

static void make_fonts() {
    const wchar_t *txt = has_family(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
    const wchar_t *disp = has_family(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI";
    const wchar_t *ico = has_family(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
    F_body = mkfmt(txt, 14, DWRITE_FONT_WEIGHT_NORMAL);
    F_bodyB = mkfmt(txt, 14, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    F_cap = mkfmt(txt, 12, DWRITE_FONT_WEIGHT_NORMAL);
    F_capB = mkfmt(txt, 12, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    F_sub = mkfmt(disp, 18, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    F_icon = mkfmt(ico, 16, DWRITE_FONT_WEIGHT_NORMAL);
    F_iconS = mkfmt(ico, 12, DWRITE_FONT_WEIGHT_NORMAL);
    F_iconL = mkfmt(ico, 44, DWRITE_FONT_WEIGHT_NORMAL);
    F_badge = mkfmt(txt, 11, DWRITE_FONT_WEIGHT_BOLD);
    F_input = mkfmt(txt, 14, DWRITE_FONT_WEIGHT_NORMAL);
}

enum { AL, AC, AR };
static void text(const wstring &s, IDWriteTextFormat *f, D2D1_RECT_F r, D2D1_COLOR_F c, int al = AL) {
    f->SetTextAlignment(al == AL ? DWRITE_TEXT_ALIGNMENT_LEADING
                        : al == AC ? DWRITE_TEXT_ALIGNMENT_CENTER
                                   : DWRITE_TEXT_ALIGNMENT_TRAILING);
    g_br->SetColor(c);
    g_rt->DrawText(s.c_str(), (UINT32)s.size(), f, r, g_br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

static float measure(const wstring &s, IDWriteTextFormat *f) {
    IDWriteTextLayout *l = nullptr;
    f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    if (FAILED(g_dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, 10000, 100, &l))) return 0;
    DWRITE_TEXT_METRICS m;
    l->GetMetrics(&m);
    l->Release();
    return m.widthIncludingTrailingWhitespace;
}

static void fill(D2D1_RECT_F r, D2D1_COLOR_F c, float rad = 0) {
    g_br->SetColor(c);
    if (rad > 0) g_rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), g_br);
    else g_rt->FillRectangle(r, g_br);
}

static void outline(D2D1_RECT_F r, D2D1_COLOR_F c, float rad, float w = 1) {
    g_br->SetColor(c);
    r.left += w / 2; r.top += w / 2; r.right -= w / 2; r.bottom -= w / 2;
    g_rt->DrawRoundedRectangle(D2D1::RoundedRect(r, rad, rad), g_br, w);
}

// Glyphs from Segoe Fluent Icons / MDL2 Assets.
#define IC_DOWNLOAD L""
#define IC_PAUSE L""
#define IC_PLAY L""
#define IC_FOLDER L""
#define IC_OPENFOLDER L""
#define IC_DELETE L""
#define IC_LINK L""
#define IC_CHECK L""
#define IC_ERROR L""
#define IC_RETRY L""
#define IC_OPEN L""
#define IC_CHEVRON L""
#define IC_CLOCK L""

// ------------------------------------------------------------------ formatting

static wstring hbytes(double v) {
    const wchar_t *u[] = {L"B", L"KB", L"MB", L"GB", L"TB"};
    int i = 0;
    while (v >= 1000 && i < 4) v /= 1000, i++;
    wchar_t b[32];
    swprintf(b, 32, i == 0 ? L"%.0f %ls" : v < 10 ? L"%.2f %ls" : v < 100 ? L"%.1f %ls" : L"%.0f %ls", v, u[i]);
    return b;
}
static wstring hspeed(double v) { return hbytes(v) + L"/s"; }
static wstring htime(double s) {
    wchar_t b[48];
    long t = (long)(s + 0.5);
    if (t < 60) swprintf(b, 48, L"%ld s", t);
    else if (t < 3600) swprintf(b, 48, L"%ld min %02ld s", t / 60, t % 60);
    else swprintf(b, 48, L"%ld h %02ld min", t / 3600, (t / 60) % 60);
    return b;
}
static wstring fmt(const wchar_t *f, ...) {
    wchar_t b[1024];
    va_list ap;
    va_start(ap, f);
    vswprintf(b, 1024, f, ap);
    va_end(ap);
    return b;
}
static const wchar_t *DOT = L"  ·  ";

static wstring lower(wstring s) {
    for (auto &c : s) c = (wchar_t)towlower(c);
    return s;
}

static wstring base_name(const wstring &p) {
    size_t k = p.find_last_of(L"\\/");
    return k == wstring::npos ? p : p.substr(k + 1);
}

// File name a URL points at, %-decoded, for display until the server tells us the real one.
static wstring url_name(const wstring &u) {
    wstring s = u.substr(0, u.find_first_of(L"?#"));
    while (!s.empty() && s.back() == L'/') s.pop_back();
    size_t k = s.rfind(L'/');
    wstring b = k == wstring::npos ? s : s.substr(k + 1);
    if (b.empty() || (k != wstring::npos && k > 0 && s[k - 1] == L'/')) return u;  // bare host
    std::string bytes;
    for (size_t i = 0; i < b.size(); i++) {
        if (b[i] > 127) return b;
        if (b[i] == L'%' && i + 2 < b.size() && iswxdigit(b[i + 1]) && iswxdigit(b[i + 2])) {
            bytes += (char)wcstol(b.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else bytes += (char)b[i];
    }
    wchar_t w[1024];
    int n = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), (int)bytes.size(), w, 1023);
    return n > 0 ? wstring(w, n) : b;
}

static wstring ext_of(const wstring &name) {
    size_t k = name.rfind(L'.');
    if (k == wstring::npos || k == 0 || name.size() - k > 6) return L"";
    return lower(name.substr(k + 1));
}

// Category colour index into T.cat: archive, video, audio, document, program, image, other.
static int category(const wstring &ext) {
    static const wchar_t *cats[6] = {
        L" zip rar 7z tar gz tgz xz bz2 zst iso img cab ",
        L" mp4 mkv avi mov webm m4v wmv flv ts ",
        L" mp3 flac wav m4a ogg aac opus wma ",
        L" pdf doc docx xls xlsx ppt pptx txt epub csv odt rtf ",
        L" exe msi msix appx dmg apk deb rpm appimage pkg ",
        L" png jpg jpeg gif webp svg bmp tif tiff heic ",
    };
    if (ext.empty()) return 6;
    wstring k = L" " + ext + L" ";
    for (int i = 0; i < 6; i++)
        if (wcsstr(cats[i], k.c_str())) return i;
    return 6;
}

static bool downloadable_ext(const wstring &ext) {
    return category(ext) < 6 || ext == L"bin" || ext == L"torrent";
}

// ------------------------------------------------------------------ model

struct Item {
    int id = 0;
    wstring url, dir, name, path, error, referer, cookie, ua;
    qv_job *job = nullptr;
    int st = QV_PAUSED;  // qv_state, or ST_QUEUED
    int64_t total = -1, done = 0;
    double speed = 0, elapsed = 0, base_elapsed = 0, ttfb = 0;
    int cact = 0, ctgt = 0, resumable = 0, resumed = 0, restarts = 0, steals = 0, takeovers = 0;
    vector<qv_seg> segs;
    vector<float> hs, hc;  // speed and connection history, one sample per second
    double next_sample = 0;
    long long finished = 0;  // unix time
    bool resume_next = false;
};

static vector<Item *> g_items;  // newest first
static int g_next_id = 1, g_sel = -1, g_filter = 0;
static wstring g_dir;
static volatile LONG g_pending_frees;

static Item *find_item(int id) {
    for (Item *it : g_items)
        if (it->id == id) return it;
    return nullptr;
}
static wstring disp_name(const Item *it) { return it->name.empty() ? url_name(it->url) : it->name; }
static bool active(const Item *it) { return it->job != nullptr; }

static wstring app_dir() {
    wchar_t env[MAX_PATH];
    if (GetEnvironmentVariableW(L"QV_HOME", env, MAX_PATH)) {  // tests keep their own list
        CreateDirectoryW(env, nullptr);
        return env;
    }
    wchar_t *p = nullptr;
    wstring s = L".";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) s = wstring(p) + L"\\Quiver";
    CoTaskMemFree(p);
    CreateDirectoryW(s.c_str(), nullptr);
    return s;
}

static wstring downloads_dir() {
    wchar_t *p = nullptr;
    wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p))) s = p;
    CoTaskMemFree(p);
    return s;
}

static std::string utf8(const wstring &w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static wstring wide(const std::string &s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static wstring clean_field(wstring s) {
    for (auto &c : s)
        if (c == L'\t' || c == L'\n' || c == L'\r') c = L' ';
    return s;
}

static bool write_file_atomic(const wstring &path, const std::string &data) {
    wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    BOOL ok = WriteFile(h, data.data(), (DWORD)data.size(), &w, nullptr);
    CloseHandle(h);
    return ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

static std::string read_file(const wstring &path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz;
    GetFileSizeEx(h, &sz);
    std::string s((size_t)sz.QuadPart, 0);
    DWORD r = 0;
    if (sz.QuadPart) ReadFile(h, &s[0], (DWORD)sz.QuadPart, &r, nullptr);
    CloseHandle(h);
    s.resize(r);
    return s;
}

static vector<wstring> split(const wstring &s, wchar_t sep) {
    vector<wstring> v;
    size_t a = 0;
    for (;;) {
        size_t b = s.find(sep, a);
        v.push_back(s.substr(a, b == wstring::npos ? wstring::npos : b - a));
        if (b == wstring::npos) return v;
        a = b + 1;
    }
}

// The list: one line per download, tab-separated. Cookies are never written to disk.
static void save_list() {
    std::string out = "QVLIST1\n";
    for (Item *it : g_items) {
        char st = it->st == QV_DONE ? 'D' : it->st == QV_FAILED ? 'F' : (it->job || it->st == ST_QUEUED || it->resume_next) ? 'R' : 'P';
        out += utf8(fmt(L"%c\t%lld\t%lld\t%.2f\t%lld\t", st, (long long)it->total, (long long)it->done, it->elapsed,
                        it->finished) +
                    clean_field(it->url) + L"\t" + clean_field(it->dir) + L"\t" + clean_field(it->name) + L"\t" +
                    clean_field(it->path) + L"\t" + clean_field(it->error) + L"\t" + clean_field(it->referer)) +
               "\n";
    }
    write_file_atomic(app_dir() + L"\\downloads.tsv", out);
}

static void load_list() {
    wstring s = wide(read_file(app_dir() + L"\\downloads.tsv"));
    auto lines = split(s, L'\n');
    if (lines.empty() || lines[0] != L"QVLIST1") return;
    for (size_t i = 1; i < lines.size(); i++) {
        auto f = split(lines[i], L'\t');
        if (f.size() < 11) continue;
        Item *it = new Item;
        it->id = g_next_id++;
        wchar_t c = f[0].empty() ? L'P' : f[0][0];
        it->st = c == L'D' ? QV_DONE : c == L'F' ? QV_FAILED : QV_PAUSED;
        it->resume_next = c == L'R';
        it->total = _wtoi64(f[1].c_str());
        it->done = _wtoi64(f[2].c_str());
        it->elapsed = it->base_elapsed = _wtof(f[3].c_str());
        it->finished = _wtoi64(f[4].c_str());
        it->url = f[5]; it->dir = f[6]; it->name = f[7]; it->path = f[8]; it->error = f[9]; it->referer = f[10];
        g_items.push_back(it);
    }
}

static void save_settings() {
    WINDOWPLACEMENT wp = {sizeof wp};
    GetWindowPlacement(g_hwnd, &wp);
    RECT r = wp.rcNormalPosition;
    std::string s = utf8(L"dir=" + g_dir + L"\n" +
                         fmt(L"win=%ld,%ld,%ld,%ld,%d\n", r.left, r.top, r.right, r.bottom, wp.showCmd == SW_SHOWMAXIMIZED));
    write_file_atomic(app_dir() + L"\\settings.txt", s);
}

static RECT g_saved_win;
static bool g_saved_max, g_have_win;
static void load_settings() {
    g_dir = downloads_dir();
    for (auto &l : split(wide(read_file(app_dir() + L"\\settings.txt")), L'\n')) {
        if (!l.compare(0, 4, L"dir=") && l.size() > 4) g_dir = l.substr(4);
        int mx = 0;
        if (!l.compare(0, 4, L"win=") &&
            swscanf(l.c_str() + 4, L"%ld,%ld,%ld,%ld,%d", &g_saved_win.left, &g_saved_win.top, &g_saved_win.right,
                    &g_saved_win.bottom, &mx) == 5) {
            g_have_win = true;
            g_saved_max = mx;
        }
    }
    if (g_dir.empty()) g_dir = L".";
}

// ------------------------------------------------------------------ jobs

struct FreeReq {
    qv_job *job;
    vector<wstring> del;  // files to delete once the job has stopped
};
static DWORD WINAPI free_thread(LPVOID p) {
    FreeReq *r = (FreeReq *)p;
    qv_free(r->job);
    for (auto &f : r->del) DeleteFileW(f.c_str());
    delete r;
    InterlockedDecrement(&g_pending_frees);
    return 0;
}
static void free_async(qv_job *j, vector<wstring> del = {}) {
    InterlockedIncrement(&g_pending_frees);
    HANDLE h = CreateThread(nullptr, 0, free_thread, new FreeReq{j, std::move(del)}, 0, nullptr);
    if (h) CloseHandle(h);
}

static void ensure_tick();

static void start_job(Item *it) {
    qv_opts o = {};
    o.url = it->url.c_str();
    o.out_dir = it->dir.c_str();
    o.out_name = it->name.empty() ? nullptr : it->name.c_str();  // same name again = resume
    o.conns = 8;
    o.max_conns = 32;  // Falcon tunes between these
    if (!it->referer.empty()) o.referer = it->referer.c_str();
    if (!it->cookie.empty()) o.cookie = it->cookie.c_str();
    if (!it->ua.empty()) o.user_agent = it->ua.c_str();
    it->job = qv_start(&o);
    it->st = QV_CONNECTING;
    it->error.clear();
    it->speed = 0;
    it->resume_next = false;
}

static int running_count() {
    int n = 0;
    for (Item *it : g_items) n += active(it);
    return n;
}

static void pump_queue() {
    for (auto i = g_items.rbegin(); i != g_items.rend(); ++i)  // oldest first
        if ((*i)->st == ST_QUEUED && running_count() < MAX_ACTIVE) start_job(*i);
}

static void enqueue(Item *it) {
    if (active(it) || it->st == QV_DONE) return;
    it->st = ST_QUEUED;
    pump_queue();
    ensure_tick();
}

static void pause_item(Item *it) {
    if (it->job) qv_pause(it->job);  // the poll loop sees PAUSED and frees it
    else if (it->st == ST_QUEUED) it->st = QV_PAUSED;
}

static void toggle_item(Item *it) {
    if (active(it) || it->st == ST_QUEUED) pause_item(it);
    else enqueue(it);
}

static void remove_item(Item *it, bool delete_file) {
    vector<wstring> del;
    if (delete_file && !it->path.empty()) {
        if (it->st == QV_DONE) {
            wstring z = it->path;
            z.push_back(0);  // double-NUL list for SHFileOperation
            SHFILEOPSTRUCTW op = {};
            op.hwnd = g_hwnd;
            op.wFunc = FO_DELETE;
            op.pFrom = z.c_str();
            op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;  // to the Recycle Bin
            SHFileOperationW(&op);
        } else {
            del.push_back(it->path + L".qvpart");
            del.push_back(it->path + L".qvpart.state");
        }
    }
    if (it->job) {
        qv_pause(it->job);
        free_async(it->job, del);
    } else
        for (auto &f : del) DeleteFileW(f.c_str());
    g_items.erase(std::find(g_items.begin(), g_items.end(), it));
    if (g_sel == it->id) g_sel = -1;
    delete it;
    pump_queue();
    save_list();
}

static void tray_notify(const wstring &title, const wstring &body) {
    if (!g_headless.empty()) return;
    NOTIFYICONDATAW nd = {sizeof nd};
    nd.hWnd = g_hwnd;
    nd.uID = TRAY_ID;
    nd.uFlags = NIF_INFO;
    wcsncpy(nd.szInfoTitle, title.c_str(), 63);
    wcsncpy(nd.szInfo, body.c_str(), 255);
    nd.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;
    nd.hBalloonIcon = g_icon;
    Shell_NotifyIconW(NIM_MODIFY, &nd);
}

static qv_seg g_segbuf[2048];

static void update_taskbar() {
    if (!g_taskbar) return;
    int64_t t = 0, d = 0;
    bool any = false;
    for (Item *it : g_items)
        if (active(it) && it->total > 0) { t += it->total; d += it->done; any = true; }
    if (!any) g_taskbar->SetProgressState(g_hwnd, TBPF_NOPROGRESS);
    else {
        g_taskbar->SetProgressState(g_hwnd, TBPF_NORMAL);
        g_taskbar->SetProgressValue(g_hwnd, (ULONGLONG)d, (ULONGLONG)t);
    }
}

static void poll() {
    double now = GetTickCount64() / 1000.0;
    bool changed = false;
    for (Item *it : g_items) {
        if (!it->job) continue;
        qv_stats s;
        qv_get(it->job, &s, g_segbuf, 2048);
        if (s.total >= 0 || s.state != QV_CONNECTING) {  // reconnecting: keep the last known progress
            it->total = s.total;
            it->done = s.done;
            it->segs.assign(g_segbuf, g_segbuf + s.nseg);
        }
        it->speed = s.speed;
        it->ttfb = s.ttfb;
        it->cact = s.conns_active;
        it->ctgt = s.conns_target;
        it->resumable = s.resumable;
        it->resumed = s.resumed;
        it->restarts = s.restarts;
        it->steals = s.steals;
        it->takeovers = s.takeovers;
        it->elapsed = it->base_elapsed + s.elapsed;
        if (s.path[0]) {
            it->path = s.path;
            it->name = base_name(it->path);
        }
        if (s.state == QV_CONNECTING || s.state == QV_RUNNING) {
            it->st = s.state;
            if (now >= it->next_sample) {
                it->hs.push_back((float)it->speed);
                it->hc.push_back((float)(s.state == QV_RUNNING ? it->ctgt : 0));
                if (it->hs.size() > 120) { it->hs.erase(it->hs.begin()); it->hc.erase(it->hc.begin()); }
                it->next_sample = now + 1.0;
            }
        } else {
            it->st = s.state;
            it->error = s.error;
            it->base_elapsed = it->elapsed;
            it->speed = 0;
            it->cact = 0;
            free_async(it->job);
            it->job = nullptr;
            changed = true;
            if (s.state == QV_DONE) {
                it->finished = (long long)time(nullptr);
                it->segs.clear();
                if (GetForegroundWindow() != g_hwnd)
                    tray_notify(L"Download complete", disp_name(it) + L"\n" + hbytes((double)it->done));
            } else if (s.state == QV_FAILED && GetForegroundWindow() != g_hwnd)
                tray_notify(L"Download failed", disp_name(it) + L"\n" + it->error);
        }
    }
    if (changed) {
        pump_queue();
        save_list();
    }
    static double last_save;
    if (now - last_save > 5) {  // progress survives a crash of the app, not only of the engine
        last_save = now;
        if (running_count()) save_list();
    }
    update_taskbar();
}

static Item *add_download(const wstring &url, const wstring &referer = L"", const wstring &cookie = L"",
                          const wstring &ua = L"") {
    for (Item *it : g_items)
        if (it->url == url && it->st != QV_DONE) {  // already in the list: select and (re)start it
            g_sel = it->id;
            enqueue(it);
            return it;
        }
    Item *it = new Item;
    it->id = g_next_id++;
    it->url = url;
    it->dir = g_dir;
    it->referer = referer;
    it->cookie = cookie;
    it->ua = ua;
    g_items.insert(g_items.begin(), it);
    g_sel = it->id;
    enqueue(it);
    save_list();
    return it;
}

static bool is_url(const wstring &s) {
    wstring l = lower(s.substr(0, 8));
    return (l.rfind(L"http://", 0) == 0 || l.rfind(L"https://", 0) == 0) && s.size() > 10 &&
           s.find_first_of(L" \t\r\n") == wstring::npos;
}

// ------------------------------------------------------------------ UI state

enum { H_NONE, H_INPUT, H_GO, H_FOLDER, H_TAB, H_ACT, H_ROW, H_ROWBTN, H_PATH };
struct Hit {
    D2D1_RECT_F r;
    int kind, arg;
};
static vector<Hit> g_hits;
static int g_hk = H_NONE, g_ha = -1;  // hovered
static int g_pk = H_NONE, g_pa = -1;  // pressed
static bool g_tracking;

static float g_scroll, g_scroll_t, g_list_top, g_list_bottom, g_content_h;

// Link box (single-line editor drawn by us).
static wstring g_in;
static int g_caret, g_anchor;
static float g_inscroll, g_in_x0;
static bool g_focus_in = true, g_drag_in, g_clip_hint;
static ULONGLONG g_blink0, g_err_until;
static IDWriteTextLayout *g_in_layout;
static wstring g_toast;  // short message under the link box
static ULONGLONG g_toast_until;
static wstring g_last_clip;

static void toast(const wstring &s) {
    g_toast = s;
    g_toast_until = GetTickCount64() + 3500;
    ensure_tick();
}

static void invalidate() { InvalidateRect(g_hwnd, nullptr, FALSE); }

static bool in_filter(const Item *it) {
    switch (g_filter) {
    case 1: return active(it) || it->st == ST_QUEUED;
    case 2: return it->st == QV_DONE;
    case 3: return !active(it) && it->st != QV_DONE && it->st != ST_QUEUED;
    default: return true;
    }
}

static vector<Item *> view() {
    vector<Item *> v;
    for (Item *it : g_items)
        if (in_filter(it)) v.push_back(it);
    return v;
}

static Item *selected() {
    Item *it = find_item(g_sel);
    return it && in_filter(it) ? it : nullptr;
}

// ------------------------------------------------------------------ drawing

static void icon_button(D2D1_RECT_F r, const wchar_t *glyph, int kind, int arg, bool enabled = true,
                        D2D1_COLOR_F col = {}) {
    bool hov = enabled && g_hk == kind && g_ha == arg, prs = hov && g_pk == kind && g_pa == arg;
    if (hov) fill(r, prs ? T.cardSel : T.cardHover, 6);
    D2D1_COLOR_F c = col.a > 0 ? col : T.text2;
    text(glyph, F_icon, r, enabled ? c : alpha(T.text3, .5f), AC);
    if (enabled) g_hits.push_back({r, kind, arg});
}

static void segment_bar(Item *it, D2D1_RECT_F r, bool colourful) {
    float w = r.right - r.left, rad = (r.bottom - r.top) / 2;
    fill(r, T.track, rad);
    if (it->st == QV_DONE) { fill(r, T.ok, rad); return; }
    if (it->total <= 0) {  // size unknown: sliding indeterminate bar while active
        if (!active(it)) return;
        float t = (float)fmod(GetTickCount64() / 1400.0, 1.0);
        float a = r.left + (w + w * .3f) * t - w * .3f;
        D2D1_RECT_F b = R(std::max(a, r.left), r.top, std::min(a + w * .3f, r.right), r.bottom);
        if (b.right > b.left) fill(b, T.accent, rad);
        return;
    }
    g_rt->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    g_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);  // no hairline seams between neighbouring blocks
    D2D1_COLOR_F base = it->st == QV_FAILED ? T.err : active(it) || it->st == ST_QUEUED ? T.accent : T.text3;
    double tot = (double)it->total;
    auto X = [&](int64_t v) { return r.left + (float)(w * std::min(1.0, std::max(0.0, v / tot))); };
    if (it->segs.empty()) {  // no live map (after a restart of the app): plain fraction
        fill(R(r.left, r.top, X(it->done), r.bottom), base, rad);
    } else {
        // Everything not still owed by a live segment is on disk.
        fill(r, colourful ? alpha(base, .45f) : base, 0);
        for (auto &s : it->segs) {
            if (s.end == INT64_MAX) continue;
            if (colourful && s.pos > s.start)
                fill(R(X(s.start), r.top, X(s.pos), r.bottom),
                     s.conn >= 0 ? C(T.seg[s.conn % 8]) : alpha(base, .45f), 0);
            if (s.end > s.pos) {
                g_br->SetColor(T.dark ? C(0x2B2B2B) : C(0xE5E5E5));
                g_rt->FillRectangle(R(X(s.pos), r.top, X(s.end), r.bottom), g_br);
            }
        }
    }
    g_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    g_rt->PopAxisAlignedClip();
}

static wstring info_line(Item *it) {
    switch (it->st) {
    case QV_DONE: {
        wstring s = hbytes((double)it->done);
        if (it->elapsed > 0.05)
            s += DOT + fmt(L"took %ls", htime(it->elapsed).c_str()) + DOT + hspeed(it->done / it->elapsed) + L" average";
        if (it->finished) {
            wchar_t b[64];
            time_t t = (time_t)it->finished;
            struct tm lt;
            localtime_s(&lt, &t);
            wcsftime(b, 64, L"%b %d, %H:%M", &lt);
            s += DOT + wstring(b);
        }
        return s;
    }
    case QV_FAILED: return it->error.empty() ? L"Failed" : it->error;
    case ST_QUEUED: return L"Waiting for a free slot" + (it->total > 0 ? DOT + hbytes((double)it->done) + L" of " + hbytes((double)it->total) : wstring());
    case QV_CONNECTING: return L"Connecting…";
    case QV_PAUSED:
        if (it->total > 0) return hbytes((double)it->done) + L" of " + hbytes((double)it->total);
        return it->done ? hbytes((double)it->done) : L"Not started";
    default: {
        wstring s = it->total > 0 ? hbytes((double)it->done) + L" of " + hbytes((double)it->total) : hbytes((double)it->done);
        s += DOT + hspeed(it->speed);
        if (it->total > 0 && it->speed > 1) s += DOT + htime((it->total - it->done) / it->speed) + L" left";
        s += DOT + fmt(L"%d connection%ls", it->ctgt, it->ctgt == 1 ? L"" : L"s");
        return s;
    }
    }
}

static void draw_row(Item *it, D2D1_RECT_F r) {
    bool sel = it->id == g_sel, hov = g_hk == H_ROW && g_ha == it->id;
    bool btnhov = g_hk == H_ROWBTN && g_ha == it->id;
    fill(r, sel ? T.cardSel : (hov || btnhov) ? T.cardHover : T.card, 7);
    outline(r, T.stroke, 7);
    if (sel) fill(R(r.left, r.top + 22, r.left + 3, r.bottom - 22), T.accent, 1.5f);
    g_hits.push_back({r, H_ROW, it->id});

    // Type badge
    wstring name = disp_name(it), ext = ext_of(name);
    int cat = category(ext);
    D2D1_RECT_F b = R(r.left + 16, r.top + 16, r.left + 56, r.top + 56);
    fill(b, C(T.cat[cat], T.dark ? .16f : .12f), 8);
    wstring lab = ext.empty() ? L"FILE" : ext.substr(0, 4);
    for (auto &c : lab) c = (wchar_t)towupper(c);
    text(lab, F_badge, b, C(T.cat[cat]), AC);

    float x = r.left + 72, right = r.right - 16;
    // Right side: status / percent and the hover action button.
    D2D1_RECT_F btn = R(right - 32, r.top + 20, right, r.top + 52);
    bool show_btn = sel || hov || btnhov;
    float status_r = right - 40;
    wstring status;
    D2D1_COLOR_F scol = T.text2;
    const wchar_t *glyph = nullptr;
    switch (it->st) {
    case QV_DONE: status = L"Done"; scol = T.ok; glyph = IC_OPENFOLDER; break;
    case QV_FAILED: status = L"Failed"; scol = T.err; glyph = IC_RETRY; break;
    case QV_PAUSED: status = it->total > 0 ? fmt(L"%.0f%%", 100.0 * it->done / it->total) : L"Paused"; scol = T.text3; glyph = IC_PLAY; break;
    case ST_QUEUED: status = L"Queued"; scol = T.text3; glyph = IC_PAUSE; break;
    case QV_CONNECTING: status = L""; glyph = IC_PAUSE; break;
    default: status = it->total > 0 ? fmt(L"%.0f%%", 100.0 * it->done / it->total) : L""; scol = T.text; glyph = IC_PAUSE;
    }
    if (it->st == QV_PAUSED) status = L"Paused" + (it->total > 0 ? DOT + status : wstring());
    text(status, F_bodyB, R(status_r - 160, r.top + 12, status_r, r.top + 34), scol, AR);
    if (show_btn) icon_button(btn, glyph, H_ROWBTN, it->id, true, it->st == QV_DONE ? T.text2 : T.accent);

    text(name, F_bodyB, R(x, r.top + 12, status_r - 160 - 8, r.top + 34), T.text);
    text(info_line(it), F_cap, R(x, r.top + 34, status_r - 4, r.top + 52), it->st == QV_FAILED ? T.err : T.text2);
    if (it->st != QV_DONE) segment_bar(it, R(x, r.top + 58, right - (show_btn ? 40 : 0), r.top + 62), false);
}

static void draw_graph(Item *it, D2D1_RECT_F r) {
    fill(r, T.dark ? C(0xFFFFFF, .03f) : C(0x000000, .025f), 6);
    if (it->hs.size() < 2) {
        text(active(it) ? L"Collecting…" : L"Speed history appears while downloading", F_cap, r, T.text3, AC);
        return;
    }
    float mx = 1, mc = 1;
    for (float v : it->hs) mx = std::max(mx, v);
    for (float v : it->hc) mc = std::max(mc, v);
    mx *= 1.15f;
    mc *= 1.3f;
    size_t N = std::max<size_t>(std::min<size_t>(it->hs.size(), 120), 30);  // short downloads still fill the chart
    float w = r.right - r.left - 8, h = r.bottom - r.top - 8, x0 = r.left + 4, y0 = r.bottom - 4;
    size_t n = it->hs.size();
    auto X = [&](size_t i) { return x0 + w * (float)(N - n + i) / (float)(N - 1); };
    ID2D1PathGeometry *area = nullptr, *line = nullptr, *conn = nullptr;
    g_d2d->CreatePathGeometry(&area);
    g_d2d->CreatePathGeometry(&line);
    g_d2d->CreatePathGeometry(&conn);
    ID2D1GeometrySink *sa, *sl, *sc;
    area->Open(&sa); line->Open(&sl); conn->Open(&sc);
    sa->BeginFigure(D2D1::Point2F(X(0), y0), D2D1_FIGURE_BEGIN_FILLED);
    for (size_t i = 0; i < n; i++) {
        D2D1_POINT_2F p = D2D1::Point2F(X(i), y0 - h * it->hs[i] / mx);
        sa->AddLine(p);
        if (i == 0) sl->BeginFigure(p, D2D1_FIGURE_BEGIN_HOLLOW);
        else sl->AddLine(p);
        D2D1_POINT_2F q = D2D1::Point2F(X(i), y0 - h * it->hc[i] / mc);
        if (i == 0) sc->BeginFigure(q, D2D1_FIGURE_BEGIN_HOLLOW);
        else {  // step line: connection count changes in jumps
            sc->AddLine(D2D1::Point2F(X(i), y0 - h * it->hc[i - 1] / mc));
            sc->AddLine(q);
        }
    }
    sa->AddLine(D2D1::Point2F(X(n - 1), y0));
    sa->EndFigure(D2D1_FIGURE_END_CLOSED);
    sl->EndFigure(D2D1_FIGURE_END_OPEN);
    sc->EndFigure(D2D1_FIGURE_END_OPEN);
    sa->Close(); sl->Close(); sc->Close();
    sa->Release(); sl->Release(); sc->Release();
    g_br->SetColor(alpha(T.accent, .18f));
    g_rt->FillGeometry(area, g_br);
    g_br->SetColor(T.accent);
    g_rt->DrawGeometry(line, g_br, 1.6f);
    g_br->SetColor(alpha(T.text2, .8f));
    g_rt->DrawGeometry(conn, g_br, 1.0f, g_dash);
    area->Release(); line->Release(); conn->Release();
}

static void stat(float x, float y, float w, const wchar_t *label, const wstring &value, D2D1_COLOR_F vc = {}) {
    text(label, F_cap, R(x, y, x + w, y + 16), T.text3);
    text(value, F_body, R(x, y + 16, x + w, y + 36), vc.a > 0 ? vc : T.text);
}

static void draw_detail(Item *it, D2D1_RECT_F r) {
    fill(r, T.card, 8);
    outline(r, T.stroke, 8);
    float x0 = r.left + 20, x1 = r.right - 20, y0 = r.top;
    float lw = (x1 - x0) * .58f, lx1 = x0 + lw;
    text(disp_name(it), F_sub, R(x0, y0 + 14, lx1, y0 + 40), T.text);
    wstring where = it->path.empty() ? it->url : it->path;
    D2D1_RECT_F pr = R(x0, y0 + 40, lx1, y0 + 58);
    bool phov = g_hk == H_PATH;
    text(where, F_cap, pr, phov ? T.accent : T.text3);
    if (!it->path.empty()) g_hits.push_back({pr, H_PATH, it->id});

    text(L"Segments", F_capB, R(x0, y0 + 68, lx1, y0 + 84), T.text2);
    text(L"one colour per connection", F_cap, R(x0, y0 + 68, lx1, y0 + 84), T.text3, AR);
    segment_bar(it, R(x0, y0 + 88, lx1, y0 + 108), true);

    float peak = 0;
    for (float v : it->hs) peak = std::max(peak, v);
    text(L"Speed", F_capB, R(x0, y0 + 118, lx1, y0 + 134), T.text2);
    text(peak > 0 ? L"peak " + hspeed(peak) + L"   - - -  connections (auto-tuned)" : L"", F_cap,
         R(x0, y0 + 118, lx1, y0 + 134), T.text3, AR);
    draw_graph(it, R(x0, y0 + 138, lx1, r.bottom - 16));

    // Stats grid
    float gx = lx1 + 28, cw = (x1 - gx) / 2, y = y0 + 12, dy = 35;
    bool run = active(it);
    double avg = it->elapsed > 0.05 ? it->done / it->elapsed : 0;
    stat(gx, y, cw, L"Size", it->total >= 0 ? hbytes((double)it->total) : L"Unknown");
    stat(gx + cw, y, cw, L"Downloaded", hbytes((double)it->done) +
                                           (it->total > 0 ? fmt(L"  (%.1f%%)", 100.0 * it->done / it->total) : L""));
    y += dy;
    stat(gx, y, cw, L"Speed", run ? hspeed(it->speed) : L"—");
    stat(gx + cw, y, cw, L"Average", avg > 0 ? hspeed(avg) : L"—");
    y += dy;
    stat(gx, y, cw, L"Time left",
         run && it->total > 0 && it->speed > 1 ? htime((it->total - it->done) / it->speed) : L"—");
    stat(gx + cw, y, cw, L"Elapsed", it->elapsed > 0 ? htime(it->elapsed) : L"—");
    y += dy;
    stat(gx, y, cw, L"Connections", run ? fmt(L"%d active, tuned to %d", it->cact, it->ctgt) : L"—");
    stat(gx + cw, y, cw, L"First byte", it->ttfb > 0 ? fmt(L"%.0f ms", it->ttfb * 1000) : L"—");
    y += dy;
    stat(gx, y, cw, L"Re-splits / takeovers", fmt(L"%d / %d", it->steals, it->takeovers));
    stat(gx + cw, y, cw, L"Reconnects", fmt(L"%d", it->restarts));
    y += dy;
    stat(gx, y, cw, L"Resume", it->st == QV_DONE ? (it->resumed ? L"Was resumed" : L"—")
                               : it->resumable || it->total > 0 ? L"Supported" : L"Not supported",
         it->resumable || it->st == QV_DONE || it->total > 0 ? D2D1_COLOR_F{} : T.warn);
    stat(gx + cw, y, cw, L"Status",
         it->st == QV_DONE ? L"Completed" : it->st == QV_FAILED ? L"Failed" : it->st == QV_PAUSED ? L"Paused"
         : it->st == ST_QUEUED ? L"Queued" : it->st == QV_CONNECTING ? L"Connecting" : L"Downloading",
         it->st == QV_DONE ? T.ok : it->st == QV_FAILED ? T.err : D2D1_COLOR_F{});
}

static void draw_input(D2D1_RECT_F r) {
    bool hov = g_hk == H_INPUT, err = GetTickCount64() < g_err_until;
    fill(r, g_focus_in ? T.inputFocus : hov ? T.inputHover : T.input, 6);
    outline(r, err ? T.err : T.stroke, 6);
    if (g_focus_in) fill(R(r.left + 4, r.bottom - 2, r.right - 4, r.bottom), err ? T.err : T.accent, 1);
    else fill(R(r.left + 6, r.bottom - 1, r.right - 6, r.bottom), alpha(T.text3, .45f));
    g_hits.push_back({r, H_INPUT, 0});
    text(IC_LINK, F_icon, R(r.left + 10, r.top, r.left + 36, r.bottom), T.text3, AC);

    float hint_w = 0;
    if (g_clip_hint && !g_in.empty()) {
        hint_w = measure(L"From clipboard", F_cap) + 20;
        D2D1_RECT_F p = R(r.right - 8 - hint_w, r.top + 9, r.right - 8, r.bottom - 9);
        fill(p, alpha(T.accent, .16f), (p.bottom - p.top) / 2);
        text(L"From clipboard", F_cap, p, T.accent, AC);
        hint_w += 8;
    }
    float tx0 = r.left + 40, tx1 = r.right - 12 - hint_w, tw = tx1 - tx0;
    g_in_x0 = tx0;
    D2D1_RECT_F tr = R(tx0, r.top + 2, tx1, r.bottom - 2);
    g_rt->PushAxisAlignedClip(tr, D2D1_ANTIALIAS_MODE_ALIASED);
    release(g_in_layout);
    if (g_in.empty()) {
        text(L"Paste a download link and press Enter", F_input, R(tx0, r.top, tx1 + 400, r.bottom), T.text3);
    }
    F_input->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    g_dw->CreateTextLayout(g_in.c_str(), (UINT32)g_in.size(), F_input, 100000, r.bottom - r.top, &g_in_layout);
    if (g_in_layout) {
        DWRITE_TEXT_METRICS m;
        g_in_layout->GetMetrics(&m);
        FLOAT cx, cy, ax, ay;
        DWRITE_HIT_TEST_METRICS hm;
        g_in_layout->HitTestTextPosition(g_caret, FALSE, &cx, &cy, &hm);
        g_in_layout->HitTestTextPosition(g_anchor, FALSE, &ax, &ay, &hm);
        if (m.widthIncludingTrailingWhitespace <= tw) g_inscroll = 0;
        else {
            if (cx - g_inscroll > tw - 2) g_inscroll = cx - tw + 2;
            if (cx - g_inscroll < 0) g_inscroll = cx;
            g_inscroll = std::min(g_inscroll, m.widthIncludingTrailingWhitespace - tw + 2);
            g_inscroll = std::max(g_inscroll, 0.f);
        }
        if (g_caret != g_anchor)
            fill(R(tx0 + std::min(cx, ax) - g_inscroll, r.top + 9, tx0 + std::max(cx, ax) - g_inscroll, r.bottom - 9),
                 alpha(T.accent, g_focus_in ? .38f : .18f));
        g_br->SetColor(T.text);
        g_rt->DrawTextLayout(D2D1::Point2F(tx0 - g_inscroll, r.top), g_in_layout, g_br);
        bool blink_on = ((GetTickCount64() - g_blink0) / 530) % 2 == 0;
        if (g_focus_in && blink_on && GetForegroundWindow() == g_hwnd)
            fill(R(tx0 + cx - g_inscroll, r.top + 10, tx0 + cx - g_inscroll + 1.2f, r.bottom - 10), T.text);
    }
    g_rt->PopAxisAlignedClip();
}

static void accent_button(D2D1_RECT_F r, const wchar_t *glyph, const wstring &label, int kind) {
    bool hov = g_hk == kind, prs = hov && g_pk == kind;
    fill(r, prs ? alpha(T.accent, .85f) : hov ? T.accentHover : T.accent, 6);
    float tw = measure(label, F_bodyB), gw = 16 + 8, x = (r.left + r.right - tw - gw) / 2;
    text(glyph, F_icon, R(x, r.top, x + 16, r.bottom), T.onAccent, AC);
    text(label, F_bodyB, R(x + gw, r.top, r.right, r.bottom), T.onAccent);
    g_hits.push_back({r, kind, 0});
}

static void paint() {
    if (!g_rt) return;
    g_hits.clear();
    g_rt->BeginDraw();
    g_rt->SetTransform(D2D1::Matrix3x2F::Identity());
    g_rt->Clear(g_mica ? D2D1::ColorF(0, 0, 0, 0) : T.bg);
    D2D1_SIZE_F sz = g_rt->GetSize();
    float W = sz.width, H = sz.height;

    // Link box + Download button
    float y = 12;
    draw_input(R(PAD, y, W - PAD - 140, y + 42));
    accent_button(R(W - PAD - 128, y, W - PAD, y + 42), IC_DOWNLOAD, L"Download", H_GO);
    y += 50;

    // Folder chip (left) and totals (right), or a transient message.
    {
        wstring f = g_dir;
        float fw = std::min(measure(f, F_cap) + 58, W / 2);
        D2D1_RECT_F fr = R(PAD, y, PAD + fw, y + 26);
        bool hov = g_hk == H_FOLDER;
        if (hov) fill(fr, T.cardHover, 5);
        text(IC_FOLDER, F_iconS, R(fr.left + 6, fr.top, fr.left + 24, fr.bottom), T.text2, AC);
        text(f, F_cap, R(fr.left + 28, fr.top, fr.right - 22, fr.bottom), T.text2);
        text(IC_CHEVRON, F_iconS, R(fr.right - 20, fr.top, fr.right - 4, fr.bottom), T.text3, AC);
        g_hits.push_back({fr, H_FOLDER, 0});
        wstring right;
        D2D1_COLOR_F rc = T.text2;
        if (GetTickCount64() < g_toast_until) right = g_toast, rc = T.warn;
        else {
            double sp = 0;
            int n = 0;
            for (Item *it : g_items)
                if (active(it)) { sp += it->speed; n++; }
            if (n) right = L"↓ " + hspeed(sp) + DOT + fmt(L"%d downloading", n);
        }
        text(right, F_cap, R(fr.right + 16, y, W - PAD, y + 26), rc, AR);
    }
    y += 40;

    // Tabs + actions
    {
        int cnt[4] = {0, 0, 0, 0};
        for (Item *it : g_items) {
            cnt[0]++;
            if (active(it) || it->st == ST_QUEUED) cnt[1]++;
            else if (it->st == QV_DONE) cnt[2]++;
            else cnt[3]++;
        }
        const wchar_t *names[4] = {L"All", L"Active", L"Completed", L"Unfinished"};
        float x = PAD;
        for (int i = 0; i < 4; i++) {
            wstring n = names[i], c = fmt(L"%d", cnt[i]);
            float w1 = measure(n, g_filter == i ? F_bodyB : F_body), w2 = measure(c, F_cap);
            D2D1_RECT_F tr = R(x, y, x + w1 + w2 + 26, y + 34);
            bool hov = g_hk == H_TAB && g_ha == i;
            if (hov && g_filter != i) fill(tr, T.cardHover, 5);
            text(n, g_filter == i ? F_bodyB : F_body, R(x + 9, y, x + 9 + w1, y + 30), g_filter == i ? T.text : T.text2);
            text(c, F_cap, R(x + 13 + w1, y, x + 13 + w1 + w2 + 2, y + 30), T.text3);
            if (g_filter == i) fill(R(x + 9 + w1 / 2 - 8, y + 30, x + 9 + w1 / 2 + 8, y + 33), T.accent, 1.5f);
            g_hits.push_back({tr, H_TAB, i});
            x = tr.right + 4;
        }
        Item *s = selected();
        float bx = W - PAD - 32;
        icon_button(R(bx, y, bx + 32, y + 32), IC_DELETE, H_ACT, 3, s != nullptr);
        bx -= 36;
        icon_button(R(bx, y, bx + 32, y + 32), IC_OPENFOLDER, H_ACT, 2, s && !s->path.empty());
        bx -= 36;
        icon_button(R(bx, y, bx + 32, y + 32), IC_OPEN, H_ACT, 1, s && s->st == QV_DONE);
        bx -= 36;
        bool run = s && (active(s) || s->st == ST_QUEUED);
        icon_button(R(bx, y, bx + 32, y + 32), run ? IC_PAUSE : IC_PLAY, H_ACT, 0, s && s->st != QV_DONE);
    }
    y += 44;

    // List (+ details of the selection)
    Item *sel = selected();
    bool detail = sel && H - y > DETAIL_H + 2 * ROW_H;
    g_list_top = y;
    g_list_bottom = detail ? H - PAD - DETAIL_H - 12 : H - PAD;
    auto v = view();
    g_content_h = v.empty() ? 0 : v.size() * (ROW_H + ROW_GAP) - ROW_GAP;
    float maxs = std::max(0.f, g_content_h - (g_list_bottom - g_list_top));
    g_scroll_t = std::min(std::max(g_scroll_t, 0.f), maxs);
    g_scroll = std::min(std::max(g_scroll, 0.f), maxs);
    D2D1_RECT_F lr = R(0, g_list_top, W, g_list_bottom);
    g_rt->PushAxisAlignedClip(lr, D2D1_ANTIALIAS_MODE_ALIASED);
    if (v.empty()) {
        float cy = (g_list_top + g_list_bottom) / 2 - 30;
        text(g_items.empty() ? IC_DOWNLOAD : IC_CHECK, F_iconL, R(0, cy - 60, W, cy), alpha(T.accent, .9f), AC);
        text(g_items.empty() ? L"No downloads yet" : L"Nothing here", F_sub, R(0, cy + 4, W, cy + 34), T.text, AC);
        text(g_items.empty() ? L"Paste a link above, or copy one anywhere — Quiver picks it up from the clipboard."
                             : L"Downloads in this view will show up here.",
             F_body, R(0, cy + 36, W, cy + 60), T.text2, AC);
    }
    for (size_t i = 0; i < v.size(); i++) {
        float top = g_list_top + i * (ROW_H + ROW_GAP) - g_scroll;
        if (top > g_list_bottom || top + ROW_H < g_list_top) continue;
        draw_row(v[i], R(PAD, top, W - PAD, top + ROW_H));
    }
    // Hits for rows outside the visible list area must not catch clicks.
    g_hits.erase(std::remove_if(g_hits.begin(), g_hits.end(),
                                [](const Hit &h) {
                                    return (h.kind == H_ROW || h.kind == H_ROWBTN) &&
                                           (h.r.bottom <= g_list_top || h.r.top >= g_list_bottom);
                                }),
                 g_hits.end());
    for (auto &h : g_hits)
        if (h.kind == H_ROW || h.kind == H_ROWBTN) {
            h.r.top = std::max(h.r.top, g_list_top);
            h.r.bottom = std::min(h.r.bottom, g_list_bottom);
        }
    if (maxs > 0) {  // overlay scrollbar
        float lh = g_list_bottom - g_list_top, th = std::max(30.f, lh * lh / (g_content_h));
        float ty = g_list_top + (lh - th) * (g_scroll / maxs);
        fill(R(W - 8, ty, W - 5, ty + th), alpha(T.text3, .6f), 1.5f);
    }
    g_rt->PopAxisAlignedClip();

    if (detail) draw_detail(sel, R(PAD, H - PAD - DETAIL_H, W - PAD, H - PAD));

    if (g_rt->EndDraw() == D2DERR_RECREATE_TARGET && g_rt == g_hrt) {
        release(g_br);
        release(g_hrt);
        g_rt = nullptr;
    }
}

// Renders the interface into an off-screen bitmap and saves it as PNG (headless mode, tests).
static void snapshot(const wstring &path) {
    static IWICImagingFactory *wic;
    if (!wic && FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                                        (void **)&wic)))
        return;
    const float scale = 1.25f;
    UINT w = (UINT)(1040 * scale), h = (UINT)(700 * scale);
    IWICBitmap *bmp = nullptr;
    if (FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return;
    ID2D1RenderTarget *rt = nullptr;
    D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96 * scale, 96 * scale);
    if (SUCCEEDED(g_d2d->CreateWicBitmapRenderTarget(bmp, p, &rt))) {
        ID2D1RenderTarget *keep_rt = g_rt;
        ID2D1SolidColorBrush *keep_br = g_br;
        bool keep_mica = g_mica;
        g_rt = rt;
        g_br = nullptr;
        g_mica = false;  // a bitmap has no backdrop behind it
        rt->CreateSolidColorBrush(D2D1::ColorF(0), &g_br);
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        vector<Hit> keep_hits = g_hits;  // the window's hit areas stay valid for its own size
        paint();
        g_hits = keep_hits;
        release(g_br);
        g_rt = keep_rt;
        g_br = keep_br;
        g_mica = keep_mica;
        rt->Release();

        wstring tmp = path + L".tmp";
        IWICStream *st = nullptr;
        IWICBitmapEncoder *enc = nullptr;
        IWICBitmapFrameEncode *fr = nullptr;
        bool ok = SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(tmp.c_str(), GENERIC_WRITE)) &&
                  SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
                  SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) &&
                  SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h));
        if (ok) {
            WICPixelFormatGUID pf = GUID_WICPixelFormat32bppPBGRA;
            ok = SUCCEEDED(fr->SetPixelFormat(&pf)) && SUCCEEDED(fr->WriteSource(bmp, nullptr)) &&
                 SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
        }
        release(fr);
        release(enc);
        release(st);
        if (ok) MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    bmp->Release();
}

// ------------------------------------------------------------------ setup helpers

static void create_target() {
    if (g_rt) return;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        g_dpi, g_dpi);
    if (FAILED(g_d2d->CreateHwndRenderTarget(
            p, D2D1::HwndRenderTargetProperties(g_hwnd, D2D1::SizeU(rc.right, rc.bottom)), &g_hrt)))
        return;
    g_rt = g_hrt;
    g_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);  // ClearType needs an opaque target
    g_rt->CreateSolidColorBrush(D2D1::ColorF(0), &g_br);
}

static void apply_backdrop() {
    if (!g_headless.empty()) return;
    BOOL dark = T.dark;
    DwmSetWindowAttribute(g_hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
    int type = 2;  // DWMSBT_MAINWINDOW = Mica
    g_mica = SUCCEEDED(DwmSetWindowAttribute(g_hwnd, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &type, sizeof type));
    MARGINS m = {-1, -1, -1, -1};
    if (g_mica) DwmExtendFrameIntoClientArea(g_hwnd, &m);
}

// Dark context menus: uxtheme's unnamed exports (ordinals 135/136), used by Explorer and Notepad.
static void allow_dark_menus() {
    HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ux) return;
    typedef int(WINAPI * SetMode)(int);
    typedef void(WINAPI * Flush)(void);
    SetMode set = (SetMode)(void *)GetProcAddress(ux, MAKEINTRESOURCEA(135));
    Flush flush = (Flush)(void *)GetProcAddress(ux, MAKEINTRESOURCEA(136));
    if (set) set(1 /*AllowDark: follow the system*/);
    if (flush) flush();
}

static void ensure_tick() { SetTimer(g_hwnd, ID_TICK, 33, nullptr); }

static bool needs_tick() {
    ULONGLONG t = GetTickCount64();
    return running_count() > 0 || std::fabs(g_scroll - g_scroll_t) > 0.5f || g_focus_in || t < g_toast_until ||
           t < g_err_until;
}

static void ensure_visible(int id) {
    auto v = view();
    for (size_t i = 0; i < v.size(); i++)
        if (v[i]->id == id) {
            float top = i * (ROW_H + ROW_GAP), h = g_list_bottom - g_list_top;
            if (top < g_scroll_t) g_scroll_t = top;
            if (top + ROW_H > g_scroll_t + h) g_scroll_t = top + ROW_H - h;
            ensure_tick();
        }
}

static void show_in_folder(Item *it) {
    wstring p = it->path;
    if (p.empty() || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) p = it->path + L".qvpart";
    PIDLIST_ABSOLUTE pidl = GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES ? ILCreateFromPathW(p.c_str()) : nullptr;
    if (pidl) {
        SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
    } else
        ShellExecuteW(g_hwnd, L"open", it->dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static void open_file(Item *it) {
    if (it->st != QV_DONE) return;
    if ((INT_PTR)ShellExecuteW(g_hwnd, L"open", it->path.c_str(), nullptr, it->dir.c_str(), SW_SHOWNORMAL) <= 32)
        show_in_folder(it);
}

static void choose_folder() {
    IFileOpenDialog *d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, (void **)&d)))
        return;
    FILEOPENDIALOGOPTIONS o;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    d->SetTitle(L"Save downloads to");
    IShellItem *cur = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(g_dir.c_str(), nullptr, IID_IShellItem, (void **)&cur))) {
        d->SetFolder(cur);
        cur->Release();
    }
    if (SUCCEEDED(d->Show(g_hwnd))) {
        IShellItem *r = nullptr;
        if (SUCCEEDED(d->GetResult(&r))) {
            wchar_t *p = nullptr;
            if (SUCCEEDED(r->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                g_dir = p;
                CoTaskMemFree(p);
                save_settings();
            }
            r->Release();
        }
    }
    d->Release();
}

static void set_clipboard(const wstring &s) {
    if (!OpenClipboard(g_hwnd)) return;
    EmptyClipboard();
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
    if (h) {
        memcpy(GlobalLock(h), s.c_str(), (s.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(h);
        SetClipboardData(CF_UNICODETEXT, h);
    }
    CloseClipboard();
}

static wstring get_clipboard() {
    wstring s;
    if (!OpenClipboard(g_hwnd)) return s;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        const wchar_t *p = (const wchar_t *)GlobalLock(h);
        if (p) s = p;
        GlobalUnlock(h);
    }
    CloseClipboard();
    return s;
}

static wstring trim(const wstring &s) {
    size_t a = s.find_first_not_of(L" \t\r\n"), b = s.find_last_not_of(L" \t\r\n");
    return a == wstring::npos ? L"" : s.substr(a, b - a + 1);
}

// ------------------------------------------------------------------ link box editing

static void in_touch() {
    g_blink0 = GetTickCount64();
    invalidate();
}
static void in_replace(const wstring &s) {
    int a = std::min(g_caret, g_anchor), b = std::max(g_caret, g_anchor);
    g_in.replace(a, b - a, s);
    g_caret = g_anchor = a + (int)s.size();
    g_clip_hint = false;
    in_touch();
}
static bool is_sep(wchar_t c) { return wcschr(L" /?&=.-_:#", c) != nullptr; }
static int word_left(int i) {
    while (i > 0 && is_sep(g_in[i - 1])) i--;
    while (i > 0 && !is_sep(g_in[i - 1])) i--;
    return i;
}
static int word_right(int i) {
    int n = (int)g_in.size();
    while (i < n && !is_sep(g_in[i])) i++;
    while (i < n && is_sep(g_in[i])) i++;
    return i;
}
static int in_index_at(float x) {
    if (!g_in_layout) return 0;
    BOOL trailing, inside;
    DWRITE_HIT_TEST_METRICS m;
    g_in_layout->HitTestPoint(x - g_in_x0 + g_inscroll, 10, &trailing, &inside, &m);
    return std::min((int)g_in.size(), (int)m.textPosition + (trailing ? 1 : 0));
}

static void submit() {
    wstring s = g_in;
    for (auto &c : s)
        if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
    int added = 0;
    for (auto &tok : split(s, L' '))
        if (is_url(tok)) {
            add_download(tok);
            added++;
        }
    if (!added) {
        if (!trim(g_in).empty()) {
            g_err_until = GetTickCount64() + 1500;
            toast(L"That isn’t an http(s) link");
        }
        return;
    }
    if (!in_filter(find_item(g_sel))) g_filter = 0;
    g_in.clear();
    g_caret = g_anchor = 0;
    g_clip_hint = false;
    g_scroll_t = 0;
    in_touch();
}

static bool input_key(WPARAM vk) {
    bool shift = GetKeyState(VK_SHIFT) < 0, ctrl = GetKeyState(VK_CONTROL) < 0;
    int n = (int)g_in.size();
    auto move = [&](int to) {
        g_caret = std::max(0, std::min(n, to));
        if (!shift) g_anchor = g_caret;
        in_touch();
    };
    bool sel = g_caret != g_anchor;
    switch (vk) {
    case VK_LEFT: move(!shift && sel ? std::min(g_caret, g_anchor) : ctrl ? word_left(g_caret) : g_caret - 1); return true;
    case VK_RIGHT: move(!shift && sel ? std::max(g_caret, g_anchor) : ctrl ? word_right(g_caret) : g_caret + 1); return true;
    case VK_HOME: move(0); return true;
    case VK_END: move(n); return true;
    case VK_BACK:
        if (!sel) g_anchor = ctrl ? word_left(g_caret) : std::max(0, g_caret - 1);
        in_replace(L"");
        return true;
    case VK_DELETE:
        if (!sel) g_anchor = ctrl ? word_right(g_caret) : std::min(n, g_caret + 1);
        in_replace(L"");
        return true;
    case VK_RETURN: submit(); return true;
    case VK_ESCAPE:
        if (!g_in.empty()) { g_in.clear(); g_caret = g_anchor = 0; g_clip_hint = false; in_touch(); }
        else { g_focus_in = false; invalidate(); }
        return true;
    case VK_TAB: g_focus_in = false; invalidate(); return true;
    }
    if (ctrl) switch (vk) {
        case 'A': g_anchor = 0; g_caret = n; in_touch(); return true;
        case 'C':
        case 'X':
            if (sel) {
                int a = std::min(g_caret, g_anchor), b = std::max(g_caret, g_anchor);
                set_clipboard(g_in.substr(a, b - a));
                if (vk == 'X') in_replace(L"");
            }
            return true;
        case 'V': {
            wstring c = get_clipboard();
            for (auto &ch : c)
                if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
            in_replace(trim(c));
            return true;
        }
        }
    return false;
}

// ------------------------------------------------------------------ commands

static void context_menu(Item *it, POINT screen) {
    HMENU m = CreatePopupMenu();
    enum { M_OPEN = 1, M_FOLDER, M_TOGGLE, M_COPY, M_REMOVE, M_DELETE };
    if (it->st == QV_DONE) AppendMenuW(m, MF_STRING, M_OPEN, L"Open");
    AppendMenuW(m, MF_STRING | (it->path.empty() ? MF_GRAYED : 0), M_FOLDER, L"Show in folder");
    if (it->st != QV_DONE)
        AppendMenuW(m, MF_STRING, M_TOGGLE,
                    active(it) || it->st == ST_QUEUED ? L"Pause" : it->st == QV_FAILED ? L"Retry" : L"Resume");
    AppendMenuW(m, MF_STRING, M_COPY, L"Copy link");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, M_REMOVE, L"Remove from list");
    AppendMenuW(m, MF_STRING | (it->path.empty() ? MF_GRAYED : 0), M_DELETE,
                it->st == QV_DONE ? L"Delete file (to Recycle Bin)" : L"Remove and delete partial file");
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, 0, g_hwnd, nullptr);
    DestroyMenu(m);
    switch (cmd) {
    case M_OPEN: open_file(it); break;
    case M_FOLDER: show_in_folder(it); break;
    case M_TOGGLE: toggle_item(it); break;
    case M_COPY: set_clipboard(it->url); break;
    case M_REMOVE: remove_item(it, false); break;
    case M_DELETE: remove_item(it, true); break;
    }
    invalidate();
}

static void click(int kind, int arg) {
    Item *s = selected();
    switch (kind) {
    case H_GO: submit(); break;
    case H_FOLDER: choose_folder(); break;
    case H_TAB: g_filter = arg; g_scroll = g_scroll_t = 0; break;
    case H_ACT:
        if (!s) break;
        if (arg == 0) toggle_item(s);
        if (arg == 1) open_file(s);
        if (arg == 2) show_in_folder(s);
        if (arg == 3) remove_item(s, false);
        break;
    case H_ROWBTN: {
        Item *it = find_item(arg);
        if (!it) break;
        g_sel = it->id;
        if (it->st == QV_DONE) show_in_folder(it);
        else toggle_item(it);
        break;
    }
    case H_PATH: if (Item *it = find_item(arg)) show_in_folder(it); break;
    }
    invalidate();
}

static void hit_test(float x, float y, int &kind, int &arg) {
    kind = H_NONE;
    arg = -1;
    for (auto i = g_hits.rbegin(); i != g_hits.rend(); ++i)
        if (in(i->r, x, y)) { kind = i->kind; arg = i->arg; return; }
}

static void list_key(WPARAM vk) {
    bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    auto v = view();
    Item *s = selected();
    int idx = -1;
    for (size_t i = 0; i < v.size(); i++)
        if (v[i] == s) idx = (int)i;
    switch (vk) {
    case VK_UP:
    case VK_DOWN:
        if (v.empty()) return;
        idx = idx < 0 ? 0 : std::max(0, std::min((int)v.size() - 1, idx + (vk == VK_DOWN ? 1 : -1)));
        g_sel = v[idx]->id;
        ensure_visible(g_sel);
        break;
    case VK_DELETE:
        if (!s) return;
        if (shift && !s->path.empty() &&
            MessageBoxW(g_hwnd, (L"Delete “" + disp_name(s) + L"”?\n\nA finished file goes to the Recycle Bin.").c_str(),
                        L"Quiver", MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
            return;
        remove_item(s, shift);
        break;
    case VK_SPACE: if (s) toggle_item(s); break;
    case VK_RETURN: if (s) open_file(s); break;
    case 'O': if (ctrl && s) show_in_folder(s); break;
    case 'L': if (ctrl) { g_focus_in = true; g_anchor = 0; g_caret = (int)g_in.size(); in_touch(); ensure_tick(); } break;
    case 'V':
        if (ctrl) {
            g_focus_in = true;
            ensure_tick();
            input_key('V');
        }
        break;
    }
    invalidate();
}

// ------------------------------------------------------------------ window

static HICON load_icon(int size) {
    return (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
}

static void add_tray() {
    NOTIFYICONDATAW nd = {sizeof nd};
    nd.hWnd = g_hwnd;
    nd.uID = TRAY_ID;
    nd.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    nd.uCallbackMessage = WM_TRAY;
    nd.hIcon = g_icon_sm;
    wcscpy(nd.szTip, L"Quiver");
    Shell_NotifyIconW(NIM_ADD, &nd);
    nd.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nd);
}

static void bring_to_front() {
    if (!g_headless.empty()) return;
    if (IsIconic(g_hwnd)) ShowWindow(g_hwnd, SW_RESTORE);
    ShowWindow(g_hwnd, SW_SHOW);
    SetForegroundWindow(g_hwnd);
}

// Payload from a second instance / the browser bridge: url \t referer \t cookie \t user-agent
static void handle_add_payload(const wstring &p) {
    auto f = split(p, L'\t');
    if (f.empty() || !is_url(trim(f[0]))) return;
    add_download(trim(f[0]), f.size() > 1 ? f[1] : L"", f.size() > 2 ? f[2] : L"", f.size() > 3 ? f[3] : L"");
    g_filter = 0;
    g_scroll_t = 0;
    invalidate();
}

static void shutdown_jobs() {
    for (Item *it : g_items)
        if (it->job || it->st == ST_QUEUED) {
            it->resume_next = true;
            if (it->job) qv_pause(it->job);
        }
    for (Item *it : g_items)
        if (it->job) {
            qv_wait(it->job, 8000);
            qv_stats s;
            qv_get(it->job, &s, nullptr, 0);
            it->done = s.done;
            it->total = s.total;
            it->elapsed = it->base_elapsed + s.elapsed;
            if (s.path[0]) { it->path = s.path; it->name = base_name(it->path); }
            if (s.state == QV_DONE) { it->st = QV_DONE; it->resume_next = false; it->finished = (long long)time(nullptr); }
            else it->st = QV_PAUSED;
            qv_free(it->job);
            it->job = nullptr;
        }
    save_list();
    for (int i = 0; i < 300 && g_pending_frees > 0; i++) Sleep(10);
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_msg_taskbar && g_msg_taskbar) {
        release(g_taskbar);
        CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_ITaskbarList3, (void **)&g_taskbar);
        return 0;
    }
    switch (msg) {
    case WM_CREATE:
        g_hwnd = h;
        g_dpi = (float)GetDpiForWindow(h);
        apply_backdrop();
        AddClipboardFormatListener(h);
        return 0;
    case WM_ACTIVATE: invalidate(); break;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        create_target();
        paint();
        EndPaint(h, &ps);
        return 0;
    }
    case WM_SIZE:
        if (g_hrt) g_hrt->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
        invalidate();
        return 0;
    case WM_DPICHANGED: {
        g_dpi = (float)HIWORD(wp);
        if (g_hrt) g_hrt->SetDpi(g_dpi, g_dpi);
        RECT *r = (RECT *)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        float s = GetDpiForWindow(h) / 96.f;
        ((MINMAXINFO *)lp)->ptMinTrackSize = {(LONG)(720 * s), (LONG)(520 * s)};
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lp && !wcscmp((const wchar_t *)lp, L"ImmersiveColorSet")) {
            load_theme();
            apply_backdrop();
            allow_dark_menus();
            invalidate();
        }
        break;
    case WM_TIMER:
        if (wp == ID_SNAP) {
            poll();
            snapshot(g_headless + L"\\latest.png");
            return 0;
        }
        if (wp == ID_TICK) {
            poll();
            g_scroll += (g_scroll_t - g_scroll) * .35f;
            if (std::fabs(g_scroll - g_scroll_t) < .5f) g_scroll = g_scroll_t;
            if (!needs_tick()) KillTimer(h, ID_TICK);
            invalidate();
        }
        return 0;
    case WM_MOUSEMOVE: {
        float x = GET_X_LPARAM(lp) * 96.f / g_dpi, y = GET_Y_LPARAM(lp) * 96.f / g_dpi;
        if (!g_tracking) {
            TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, h, 0};
            TrackMouseEvent(&t);
            g_tracking = true;
        }
        if (g_drag_in) {
            g_caret = in_index_at(x);
            in_touch();
            return 0;
        }
        int k, a;
        hit_test(x, y, k, a);
        if (k != g_hk || a != g_ha) { g_hk = k; g_ha = a; invalidate(); }
        return 0;
    }
    case WM_MOUSELEAVE:
        g_tracking = false;
        g_hk = H_NONE; g_ha = -1;
        invalidate();
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, g_hk == H_INPUT ? IDC_IBEAM
                                           : (g_hk == H_GO || g_hk == H_FOLDER || g_hk == H_TAB || g_hk == H_ACT ||
                                              g_hk == H_ROWBTN || g_hk == H_PATH) ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN: {
        float x = GET_X_LPARAM(lp) * 96.f / g_dpi, y = GET_Y_LPARAM(lp) * 96.f / g_dpi;
        SetCapture(h);
        hit_test(x, y, g_pk, g_pa);
        if (g_pk == H_INPUT) {
            g_focus_in = true;
            g_caret = in_index_at(x);
            if (GetKeyState(VK_SHIFT) >= 0) g_anchor = g_caret;
            g_drag_in = true;
            ensure_tick();
            in_touch();
        } else {
            g_focus_in = false;
            if (g_pk == H_ROW) g_sel = g_pa;
        }
        invalidate();
        return 0;
    }
    case WM_LBUTTONUP: {
        ReleaseCapture();
        float x = GET_X_LPARAM(lp) * 96.f / g_dpi, y = GET_Y_LPARAM(lp) * 96.f / g_dpi;
        int k, a;
        hit_test(x, y, k, a);
        int pk = g_pk, pa = g_pa;
        g_pk = H_NONE; g_pa = -1;
        g_drag_in = false;
        if (k == pk && a == pa && k != H_INPUT && k != H_ROW) click(k, a);
        invalidate();
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        float x = GET_X_LPARAM(lp) * 96.f / g_dpi, y = GET_Y_LPARAM(lp) * 96.f / g_dpi;
        int k, a;
        hit_test(x, y, k, a);
        if (k == H_INPUT) { g_anchor = 0; g_caret = (int)g_in.size(); in_touch(); }
        else if (k == H_ROW) {
            if (Item *it = find_item(a)) {
                if (it->st == QV_DONE) open_file(it);
                else toggle_item(it);
            }
        }
        invalidate();
        return 0;
    }
    case WM_RBUTTONUP: {
        float x = GET_X_LPARAM(lp) * 96.f / g_dpi, y = GET_Y_LPARAM(lp) * 96.f / g_dpi;
        int k, a;
        hit_test(x, y, k, a);
        if ((k == H_ROW || k == H_ROWBTN) && find_item(a)) {
            g_sel = a;
            g_focus_in = false;
            invalidate();
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ClientToScreen(h, &pt);
            context_menu(find_item(a), pt);
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
        g_scroll_t -= GET_WHEEL_DELTA_WPARAM(wp) / 120.f * (ROW_H + ROW_GAP) * 1.5f;
        ensure_tick();
        return 0;
    case WM_KEYDOWN:
        if (g_focus_in) {
            if (input_key(wp)) return 0;
            if (wp == VK_DOWN || wp == VK_UP) { g_focus_in = false; list_key(wp); }
            return 0;
        }
        if (wp == VK_TAB) { g_focus_in = true; ensure_tick(); in_touch(); return 0; }
        list_key(wp);
        return 0;
    case WM_CHAR:
        if (g_focus_in && wp >= 32 && wp != 127) in_replace(wstring(1, (wchar_t)wp));
        return 0;
    case WM_CLIPBOARDUPDATE: {
        if (GetClipboardOwner() == h) return 0;
        wstring c = trim(get_clipboard());
        if (c == g_last_clip || !is_url(c) || c.size() > 4096) return 0;
        g_last_clip = c;
        if (!downloadable_ext(ext_of(url_name(c)))) return 0;  // like IDM: only links to files
        if (!g_in.empty() && !g_clip_hint) return 0;          // never overwrite what the user typed
        for (Item *it : g_items)
            if (it->url == c) return 0;
        g_in = c;
        g_anchor = 0;
        g_caret = (int)c.size();
        g_clip_hint = true;
        g_focus_in = true;
        ensure_tick();
        in_touch();
        return 0;
    }
    case WM_COPYDATA: {
        COPYDATASTRUCT *cd = (COPYDATASTRUCT *)lp;
        if (cd->dwData == 0x51560001 && cd->cbData % 2 == 0)
            handle_add_payload(wstring((const wchar_t *)cd->lpData, cd->cbData / 2));
        bring_to_front();
        return TRUE;
    }
    case WM_TRAY:
        switch (LOWORD(lp)) {
        case WM_LBUTTONUP:
        case NIN_BALLOONUSERCLICK: bring_to_front(); break;
        case WM_CONTEXTMENU: {
            HMENU m = CreatePopupMenu();
            AppendMenuW(m, MF_STRING, 1, L"Open Quiver");
            AppendMenuW(m, MF_STRING, 2, L"Pause all");
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(m, MF_STRING, 3, L"Exit");
            SetForegroundWindow(h);
            POINT pt;
            GetCursorPos(&pt);
            int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
            DestroyMenu(m);
            if (cmd == 1) bring_to_front();
            if (cmd == 2) for (Item *it : g_items) pause_item(it);
            if (cmd == 3) PostMessageW(h, WM_CLOSE, 0, 0);
            break;
        }
        }
        return 0;
    case WM_CLOSE:
        save_settings();
        ShowWindow(h, SW_HIDE);
        shutdown_jobs();
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: {
        NOTIFYICONDATAW nd = {sizeof nd};
        nd.hWnd = h;
        nd.uID = TRAY_ID;
        Shell_NotifyIconW(NIM_DELETE, &nd);
        RemoveClipboardFormatListener(h);
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// quiver.exe [URL] [--referer R] [--cookie C] [--ua UA]
static wstring payload_from_args() {
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wstring url, ref, cookie, ua;
    for (int i = 1; i < argc; i++) {
        wstring a = argv[i];
        bool more = i + 1 < argc;
        if (a == L"--referer" && more) ref = argv[++i];
        else if (a == L"--cookie" && more) cookie = argv[++i];
        else if (a == L"--ua" && more) ua = argv[++i];
        else if (is_url(a)) url = a;
    }
    LocalFree(argv);
    return url.empty() ? L"" : url + L"\t" + ref + L"\t" + cookie + L"\t" + ua;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    g_inst = inst;
    wstring payload = payload_from_args();
    wchar_t hl[MAX_PATH];
    if (GetEnvironmentVariableW(L"QV_HEADLESS", hl, MAX_PATH)) {
        g_headless = hl;
        CreateDirectoryW(hl, nullptr);
        kClass = L"QuiverHeadless";  // separate from a real Quiver the user may have open
    }

    // One window: a second launch hands its link to the first and exits.
    CreateMutexW(nullptr, TRUE, g_headless.empty() ? L"Local\\Quiver.DownloadManager" : L"Local\\Quiver.Headless");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = nullptr;
        for (int i = 0; i < 50 && !(other = FindWindowW(kClass, nullptr)); i++) Sleep(100);
        if (other) {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            COPYDATASTRUCT cd = {0x51560001, (DWORD)((payload.size()) * sizeof(wchar_t)), (void *)payload.c_str()};
            SendMessageW(other, WM_COPYDATA, 0, (LPARAM)&cd);
        }
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr, (void **)&g_d2d);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&g_dw);
    float dash[] = {3, 3};
    g_d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                         D2D1_LINE_JOIN_MITER, 10, D2D1_DASH_STYLE_CUSTOM, 0),
                             dash, 2, &g_dash);
    make_fonts();
    load_theme();
    allow_dark_menus();
    load_settings();
    load_list();
    g_msg_taskbar = RegisterWindowMessageW(L"TaskbarButtonCreated");
    ChangeWindowMessageFilter(g_msg_taskbar, MSGFLT_ADD);

    int sys = GetSystemMetrics(SM_CXICON) * GetDpiForSystem() / 96;
    g_icon = load_icon(std::max(32, sys));
    g_icon_sm = load_icon(GetSystemMetrics(SM_CXSMICON) * GetDpiForSystem() / 96);

    WNDCLASSEXW wc = {sizeof wc};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hIcon = g_icon;
    wc.hIconSm = g_icon_sm;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);

    float s = GetDpiForSystem() / 96.f;
    HWND h = CreateWindowExW(0, kClass, L"Quiver", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             (int)(1040 * s), (int)(700 * s), nullptr, nullptr, inst, nullptr);
    if (!g_headless.empty()) {
        SetTimer(h, ID_SNAP, 1000, nullptr);  // never shown; the snapshot timer renders off-screen
    } else if (g_have_win) {
        WINDOWPLACEMENT wp = {sizeof wp};
        wp.rcNormalPosition = g_saved_win;
        wp.showCmd = g_saved_max ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
        SetWindowPlacement(h, &wp);
        if (show == SW_SHOWMINIMIZED || show == SW_SHOWMINNOACTIVE) ShowWindow(h, show);
    } else
        ShowWindow(h, show);
    if (g_headless.empty()) {
        UpdateWindow(h);
        add_tray();
    }

    for (Item *it : g_items)  // continue what was downloading when the app closed
        if (it->resume_next) enqueue(it);
    if (!g_items.empty()) g_sel = g_items[0]->id;
    if (!payload.empty()) handle_add_payload(payload);
    ensure_tick();

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    release(g_taskbar);
    CoUninitialize();
    return 0;
}
