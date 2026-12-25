/* The long screenshot: the selection keeps growing while the user scrolls.
 *
 * The capture window is gone; a thin frame marks the region, a small bar below it
 * has the buttons, and a strip beside it shows what has been put together so far.
 * The user can scroll the page with the wheel or keyboard. Automatic scrolling
 * uses the wheel while the captured window still has the focus.
 *
 * Several times a second the region is read from the screen. A frame that differs
 * from the one before is placed on the canvas (the long picture so far) by its rows:
 *
 *   Every row of pixels gets one hash per vertical strip (STRIPS of them, the margins
 *   left out: a scroll bar moves at its own speed). Each row of the frame whose hash
 *   is rare among the canvas rows near the last position votes for the position that
 *   would put it on the canvas row with the same hash. Rows of plain background are
 *   everywhere and vote for nothing. Neither does anything that looks as it did in
 *   the frame before: what stays in place while the page moves (a side bar, a header)
 *   knows nothing about where the page went. The position with the most votes wins
 *   if it is clear of the runner-up; otherwise the frame is left out and the bar says
 *   to scroll back a little, until a frame fits again.
 *
 *   A new frame can extend either end of the canvas. Join it inside the overlap so
 *   fixed headers, footers, and transient link previews are not repeated at each step.
 */
#pragma GCC optimize("O2")
#include "common.h"
#include "config.h"
#include "draw.h"
#include "image.h"
#include "image_edit.h"
#include "lang.h"
#include "ocr.h"
#include "overlay.h"
#include "pin.h"
#include "shot.h"
#include "ov_layout.inc"
#include <dwmapi.h>
#include <math.h>

#define LONG_CLASS L"sniplite.long"
#define SIG_LUMA 24
#define SIG_CHROMA 6
#define MAX_ANCHORS 96
#define MAX_ROWS 32000        /* of the long picture */
#define MAX_PIXELS 40000000   /* and of its size: 160 MB */
#define TICK_MS 25
#define TICK_QUIET_MS 60      /* while nothing changes (still responsive to sudden wheel flicks) */
#define TIMER_GRAB 1
#define TIMER_AUTO 2
#define AUTO_STEP_MS 1100     /* a wheel step, then time for the page to settle */
#define AUTO_SETTLE_MS 800
#define HK_CANCEL 1
#define HK_DONE 2
#define HK_SAVE 3

#define ABSDIFF(a, b) ((a) > (b) ? (a) - (b) : (b) - (a))

/* 32-byte coarse per-row signature: resistant to RDP/cloud-desktop lossy
 * compression, YUV420 chroma subsampling, and subpixel resampling jitter. */
typedef struct {
    uint8_t luma[SIG_LUMA];     /* 24 horizontal sub-strip mean lumas */
    uint8_t chroma[SIG_CHROMA]; /* 6 horizontal (R - B) / 2 + 128 means */
    uint8_t act;                /* row horizontal contrast/texture energy */
    uint8_t bg;                 /* row median luma (approx background) */
} RowSig;

typedef struct {
    int y;
    uint32_t mask;    /* strips changed vs ref_sig */
    uint32_t fg_mask; /* changed strips that differ from row median */
    int nbits;
    int fg_bits;
} Anchor;

enum { BT_OCR, BT_OCRCOPY, BT_EDIT, BT_PIN, BT_SAVE, BT_CLOSE, BT_OK, BT_COUNT };
#define BT_AUTO 100      /* the status side of the bar: click to pause or resume */
static const int kIcon[BT_COUNT] = {IC_OCR, IC_OCRCOPY, IC_PEN, IC_PIN, IC_SAVE, IC_CLOSE, IC_OK};
static const int kActionText[BT_COUNT] = {S_TIP_OCR, S_TIP_OCRCOPY, S_LONG_EDIT, S_TIP_PIN, S_TIP_SAVE, S_TIP_QUIT, S_TIP_COPY};
static const int kActionOrder[BT_COUNT] = {BT_OK, BT_SAVE, BT_PIN, BT_EDIT, BT_OCR, BT_OCRCOPY, BT_CLOSE};

extern uint8_t O[]; /* the capture's state (ov_layout.inc) */
extern const uint32_t *ui_pal; /* the bars' colors, by P_* (ov_base.S, main.c) */

#ifdef SNIPLITE_LONG_DIAG
#define DIAG_EV_MAX 48
typedef struct {
    int diff, dark, na, at, most, next, ok, rej;
    int b0, okp0, md0, b1, okp1, md1;
    int delta, ext, tb, ov, rows, pos;
} DiagEv;
#endif

static struct {
    bool on, first, lost, full;
    bool horizontal; /* rightward capture: the canvas is the screen region transposed */
    int screen_w, screen_h; /* the selected region's width and height on screen */
    Img raw;         /* horizontal mode: the untransposed frame */
    bool reading; /* the text panel shows the picture's text: nothing is added meanwhile */
    bool saving;  /* a modal dialog may dispatch queued window messages */
    RECT rc; /* the region on the screen */
    int w, h;
    float s;
    HWND frame, bar, view;
    Img shot;         /* the frame just read */
    bool grab_failed;
    uint32_t *canvas, *pixel_reserve, *hash_reserve;
    int rows, max_rows, first_row; /* first_row is relative to the original viewport, even when negative */
    int pos;          /* the canvas row at the top of the last frame that fitted */
    RowSig *c_sig;    /* per-row signature on the canvas */
    RowSig *f_sig, *ref_sig, *tick_sig; /* current frame, last placed frame, last tick */
    int x0, sw;       /* margin and active span */
    Anchor *anc;
    int *vote;
    int quiet;        /* ticks without a change */
    uint32_t *thumb;  /* scaled scanlines, cached only for the visible preview */
    int *thumb_tags;
    int tw, tcap;
    Img barimg;
    RECT status, button[BT_COUNT];
    int icon;
    HFONT bar_font;
    const WCHAR *bar_face;
    int hover, down;  /* the bar's button under the mouse, pressed; -1 none */
    bool tracking, enter_key, esc_key, save_key;
    Binding save;
    bool auto_on, auto_paused, auto_done, auto_manual; /* the page is scrolled for the user */
    int auto_rows;    /* rows when the last wheel step was sent */
    int auto_delta;   /* rows the last wheel step moved the page */
    int auto_miss;    /* steps that brought nothing new */
    bool auto_sent;
    bool auto_moved;  /* a step of this run brought new rows: steps that bring none mean the end */
    HWND target;
    DWORD target_pid;
    bool cursor_saved; /* the wheel needs the cursor over the page: it was moved once */
    POINT cursor_at;
    uint64_t settle;  /* no grab before this tick: the page is still moving */
    int dbg_ticks, dbg_grab_fail, dbg_hash_change, dbg_place_ok, dbg_place_bad, dbg_extend;
    int dbg_best, dbg_second, dbg_fallback;
    int dbg_wheel_ok, dbg_wheel_fail, dbg_auto_miss, dbg_target_bad;
    int dbg_at, dbg_most, dbg_next, dbg_delta, dbg_ov, dbg_tb;
    int dbg_na, dbg_rej, dbg_b0, dbg_okp0, dbg_md0, dbg_b1, dbg_okp1, dbg_md1;
#ifdef SNIPLITE_LONG_DIAG
    DiagEv ev[DIAG_EV_MAX];
#endif
    int ev_n;
} L;
static unsigned begun; /* long screenshots so far: one that waited for a dialog can tell whether it is still the one */

/* Opt-in diagnostics for the "only one screen" case. Set SNIPLITE_LONG_LOG to a
 * file path to get one line per long-capture run; without it nothing is written. */
static void long_log_dump(void)
{
    WCHAR path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"SNIPLITE_LONG_LOG", path, COUNTOF(path));
#ifdef SNIPLITE_LONG_DIAG
    /* Diagnostic build: default to long_diag.txt next to the exe (env vars are
     * lost when a non-elevated launcher starts an elevated process). */
    if (!n || n >= COUNTOF(path)) {
        n = GetModuleFileNameW(NULL, path, COUNTOF(path));
        if (n && n < COUNTOF(path)) {
            int i = (int)n;
            while (i > 0 && path[i - 1] != L'\\' && path[i - 1] != L'/')
                i--;
            if (i + 13 < COUNTOF(path)) {
                static const WCHAR name[] = L"long_diag.txt";
                for (int k = 0; name[k]; k++)
                    path[i + k] = name[k];
                path[i + 13] = 0;
                n = 1;
            } else n = 0;
        }
    }
#endif
    if (!n || n >= COUNTOF(path))
        return;
#ifdef SNIPLITE_LONG_DIAG
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
#else
    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
#endif
    if (f == INVALID_HANDLE_VALUE)
        return;
    WCHAR buf[1024];
    int len = wsprintfW(buf,
        L"ticks=%d grabfail=%d hashchange=%d placeOK=%d placeBAD=%d extend=%d "
        L"rows=%d h=%d w=%d quiet=%d auto=%d lost=%d full=%d "
        L"best=%d second=%d fallback=%d wheelOK=%d wheelFAIL=%d autoMiss=%d targetBad=%d\r\n",
        L.dbg_ticks, L.dbg_grab_fail, L.dbg_hash_change, L.dbg_place_ok,
        L.dbg_place_bad, L.dbg_extend, L.rows, L.h, L.w, L.quiet,
        (int)L.auto_on, (int)L.lost, (int)L.full,
        L.dbg_best, L.dbg_second, L.dbg_fallback,
        L.dbg_wheel_ok, L.dbg_wheel_fail, L.dbg_auto_miss, L.dbg_target_bad);
    DWORD written;
    WriteFile(f, buf, (DWORD)len * sizeof(WCHAR), &written, NULL);
#ifdef SNIPLITE_LONG_DIAG
    for (int i = 0; i < L.ev_n; i++) {
        len = wsprintfW(buf,
            L"EV %02d diff=%d na=%d at=%d most=%d next=%d ok=%d rej=%d b0=%d(%d%%/%d) b1=%d(%d%%/%d) delta=%d ext=%d tb=%d ov=%d rows=%d pos=%d\r\n",
            i, L.ev[i].diff, L.ev[i].na, L.ev[i].at, L.ev[i].most, L.ev[i].next,
            L.ev[i].ok, L.ev[i].rej,
            L.ev[i].b0, L.ev[i].okp0, L.ev[i].md0,
            L.ev[i].b1, L.ev[i].okp1, L.ev[i].md1,
            L.ev[i].delta, L.ev[i].ext, L.ev[i].tb, L.ev[i].ov,
            L.ev[i].rows, L.ev[i].pos);
        WriteFile(f, buf, (DWORD)len * sizeof(WCHAR), &written, NULL);
    }
#endif
    CloseHandle(f);
}

#ifdef SNIPLITE_LONG_DIAG
static int frame_diff(void)
{
    int d = 0;
    for (int y = 0; y < L.h; y++)
        for (int s = 0; s < SIG_LUMA; s++)
            d += ABSDIFF(L.f_sig[y].luma[s], L.tick_sig[y].luma[s]) >= 2;
    return d;
}

static int frame_dark_pct(void)
{
    int n = 0, dark = 0, total = L.w * L.h;
    for (int i = 0; i < total; i += 32) {
        uint32_t v = L.shot.px[i];
        if ((v & 0xFF) <= 12 && ((v >> 8) & 0xFF) <= 12 && ((v >> 16) & 0xFF) <= 12)
            dark++;
        n++;
    }
    return n ? dark * 100 / n : 0;
}

static void diag_event(int at, int most, int next, int ok, int delta, int ext, int tb, int ov)
{
    if (L.ev_n >= DIAG_EV_MAX)
        return;
    L.ev[L.ev_n] = (DiagEv){frame_diff(), frame_dark_pct(), L.dbg_na, at, most, next,
                            ok, L.dbg_rej, L.dbg_b0, L.dbg_okp0, L.dbg_md0,
                            L.dbg_b1, L.dbg_okp1, L.dbg_md1,
                            delta, ext, tb, ov, L.rows, L.pos};
    L.ev_n++;
}
#else
#define diag_event(...) ((void)0)
#endif

static int px(float v) { return (int)lroundf(v * L.s); }

/* Horizontal capture reuses the vertical stitcher on a transposed frame:
 * canvas row = screen x, canvas column = screen y. The output is transposed back. */
static void transpose_to_shot(void)
{
    for (int x = 0; x < L.screen_w; x++) {
        for (int y = 0; y < L.screen_h; y++)
            L.shot.px[(size_t)x * L.screen_h + y] = L.raw.px[(size_t)y * L.screen_w + x];
    }
}

static bool long_output(Img *out, bool *owned)
{
    memset(out, 0, sizeof *out);
    *owned = false;
    if (!L.horizontal) {
        out->px = L.canvas;
        out->w = L.w;
        out->h = L.rows;
        return true;
    }
    if (!img_create(out, L.rows, L.w))
        return false;
    *owned = true;
    for (int x = 0; x < L.rows; x++) {
        const uint32_t *src = L.canvas + (size_t)x * L.w;
        for (int y = 0; y < L.w; y++)
            out->px[(size_t)y * out->w + x] = src[y];
    }
    return true;
}

static void long_output_free(Img *out, bool owned)
{
    if (owned)
        img_destroy(out);
}

/* ---- rows ---- */

static inline int luma_px(uint32_t p)
{
    int b = p & 0xFF, g = (p >> 8) & 0xFF, r = (p >> 16) & 0xFF;
    return (r * 77 + g * 150 + b * 29) >> 8;
}

static inline int popcnt24(uint32_t m)
{
    int c = 0;
    for (int i = 0; i < SIG_LUMA; i++)
        c += (int)((m >> i) & 1u);
    return c;
}

/* Compute coarse luma/chroma/contrast profile for each row of L.shot.
 * Averaging over ~50-70px sub-strips eliminates per-pixel quantization
 * boundary flips on RDP / cloud-desktop video compression. */
static void sig_frame(void)
{
    int span = L.sw;
    for (int y = 0; y < L.h; y++) {
        const uint32_t *row = L.shot.px + (size_t)y * L.w + L.x0;
        uint32_t lsum[SIG_LUMA] = {0};
        int32_t csum[SIG_CHROMA] = {0};
        int lcnt[SIG_LUMA] = {0}, ccnt[SIG_CHROMA] = {0};
        int px_diff = 0, prev_l = -1;
        for (int i = 0; i < span; i++) {
            uint32_t p = row[i];
            int b = p & 0xFF, g = (p >> 8) & 0xFF, r = (p >> 16) & 0xFF;
            int l = (r * 77 + g * 150 + b * 29) >> 8;
            int s = (i * SIG_LUMA) / span;
            int cs = (i * SIG_CHROMA) / span;
            lsum[s] += (uint32_t)l;
            lcnt[s]++;
            csum[cs] += (r - b);
            ccnt[cs]++;
            if (prev_l >= 0)
                px_diff += ABSDIFF(l, prev_l);
            if ((i & 1) == 0)
                prev_l = l;
        }
        uint8_t sorted[SIG_LUMA];
        int lmin = 255, lmax = 0;
        for (int s = 0; s < SIG_LUMA; s++) {
            uint8_t v = (uint8_t)(lcnt[s] ? lsum[s] / (uint32_t)lcnt[s] : 0);
            L.f_sig[y].luma[s] = v;
            sorted[s] = v;
            if (v < lmin) lmin = v;
            if (v > lmax) lmax = v;
        }
        for (int cs = 0; cs < SIG_CHROMA; cs++) {
            int avg = ccnt[cs] ? csum[cs] / ccnt[cs] : 0;
            L.f_sig[y].chroma[cs] = (uint8_t)CLAMPI(128 + avg / 2, 0, 255);
        }
        for (int i = 1; i < SIG_LUMA; i++) {
            uint8_t v = sorted[i];
            int j = i - 1;
            while (j >= 0 && sorted[j] > v) {
                sorted[j + 1] = sorted[j];
                j--;
            }
            sorted[j + 1] = v;
        }
        int act = (lmax - lmin) / 2 + (px_diff * 2) / MAXI(1, span);
        L.f_sig[y].act = (uint8_t)CLAMPI(act, 0, 255);
        L.f_sig[y].bg = sorted[SIG_LUMA / 2];
    }
}

static bool sig_near_equal(const RowSig *a, const RowSig *b, int h)
{
    for (int y = 0; y < h; y++) {
        for (int s = 0; s < SIG_LUMA; s++)
            if (ABSDIFF(a[y].luma[s], b[y].luma[s]) >= 2)
                return false;
        for (int cs = 0; cs < SIG_CHROMA; cs++)
            if (ABSDIFF(a[y].chroma[cs], b[y].chroma[cs]) >= 3)
                return false;
    }
    return true;
}

static bool sig_same_row(const RowSig *a, const RowSig *b)
{
    for (int s = 0; s < SIG_LUMA; s++)
        if (ABSDIFF(a->luma[s], b->luma[s]) > 3)
            return false;
    return true;
}

static void eval_candidate(int at, const Anchor *anc, int na, int *out_inliers, int *out_overlap, int *out_score)
{
    int inliers = 0, overlap = 0, score = 0;
    for (int k = 0; k < na; k++) {
        int y = anc[k].y;
        int cr = at + y;
        if (cr < 0 || cr >= L.rows)
            continue;
        overlap++;
        uint32_t m = anc[k].mask;
        int good_s = 0, good_fg = 0, sum_good = 0, hard_bad = 0;
        for (int s = 0; s < SIG_LUMA; s++) {
            if (m & (1u << s)) {
                int dl = ABSDIFF(L.f_sig[y].luma[s], L.c_sig[cr].luma[s]);
                if (dl <= 7) {
                    good_s++;
                    sum_good += dl;
                    if (anc[k].fg_mask & (1u << s))
                        good_fg++;
                } else if (dl > 12) {
                    hard_bad++;
                }
            }
        }
        /* Allow at most 1 boundary strip to straddle a fixed sidebar/tooltip */
        if (good_s >= 3 && hard_bad <= 1 && good_s * 5 >= anc[k].nbits * 4 &&
            (anc[k].fg_bits == 0 || good_fg * 4 >= anc[k].fg_bits * 3)) {
            int mean_err = sum_good / good_s;
            inliers++;
            score += (9 - mean_err);
        }
    }
    *out_inliers = inliers;
    *out_overlap = overlap;
    *out_score = score;
}

/* Verify candidate placement directly against canvas RGB pixels on foreground/edge
 * columns. exact_dx=true tests raw dx=0 alignment (sharpest for distinguishing
 * similar table rows); exact_dx=false uses 3-tap smoothing and +/-1px tolerance
 * as fallback for fractional-DPI horizontal resampling. */
static bool verify_pixels_mode(int at, const Anchor *anc, int na, bool exact_dx, bool allow_smooth,
                               int *out_ok_pct, int *out_mean_dpx, int *out_bad_rows)
{
    int span = L.sw;
    if (span < 8)
        return false;
    int overlap_rows = 0;
    for (int k = 0; k < na; k++) {
        int cr = at + anc[k].y;
        if (cr >= 0 && cr < L.rows)
            overlap_rows++;
    }
    if (overlap_rows < 6)
        return false;

    int step = MAXI(1, overlap_rows / 48);
    int checked_rows = 0, ok_rows = 0, bad_rows = 0;
    int64_t sum_ok_dpx = 0;
    int seen = 0;
    for (int k = 0; k < na && checked_rows < 48; k++) {
        int y = anc[k].y;
        int cr = at + y;
        if (cr < 0 || cr >= L.rows)
            continue;
        if ((seen++ % step) != 0)
            continue;
        const uint32_t *srow = L.shot.px + (size_t)y * L.w + L.x0;
        const uint32_t *crow = L.canvas + (size_t)cr * L.w + L.x0;
        int col_step = MAXI(1, span / 240);
        int bg = L.f_sig[y].bg;
        int64_t row_sum = 0;
        int row_good = 0, row_tot = 0;
        for (int i = 4; i + 2 < span; i += col_step) {
            int s = (i * SIG_LUMA) / span;
            if (!(anc[k].mask & (1u << s)))
                continue;
            if (!allow_smooth) {
                int sl = luma_px(srow[i]), cl = luma_px(crow[i]);
                int sl_prev = luma_px(srow[i - 4]), cl_prev = luma_px(crow[i - 4]);
                if (ABSDIFF(sl, sl_prev) < 8 && ABSDIFF(cl, cl_prev) < 8 &&
                    ABSDIFF(sl, bg) < 12 && ABSDIFF(cl, bg) < 12)
                    continue;
            }
            uint32_t p1 = srow[i];
            int r1 = ((int)((srow[i - 1] >> 16) & 255) + 2 * (int)((p1 >> 16) & 255) + (int)((srow[i + 1] >> 16) & 255)) >> 2;
            int g1 = ((int)((srow[i - 1] >> 8) & 255) + 2 * (int)((p1 >> 8) & 255) + (int)((srow[i + 1] >> 8) & 255)) >> 2;
            int b1 = ((int)(srow[i - 1] & 255) + 2 * (int)(p1 & 255) + (int)(srow[i + 1] & 255)) >> 2;
            int d;
            if (exact_dx) {
                uint32_t p2 = crow[i];
                d = ABSDIFF((int)(p1 & 255), (int)(p2 & 255)) +
                    ABSDIFF((int)((p1 >> 8) & 255), (int)((p2 >> 8) & 255)) +
                    ABSDIFF((int)((p1 >> 16) & 255), (int)((p2 >> 16) & 255));
            } else {
                d = 999;
                for (int dx = -1; dx <= 1; dx++) {
                    uint32_t p2 = crow[i + dx];
                    int r2 = ((int)((crow[i + dx - 1] >> 16) & 255) + 2 * (int)((p2 >> 16) & 255) + (int)((crow[i + dx + 1] >> 16) & 255)) >> 2;
                    int g2 = ((int)((crow[i + dx - 1] >> 8) & 255) + 2 * (int)((p2 >> 8) & 255) + (int)((crow[i + dx + 1] >> 8) & 255)) >> 2;
                    int b2 = ((int)(crow[i + dx - 1] & 255) + 2 * (int)(p2 & 255) + (int)(crow[i + dx + 1] & 255)) >> 2;
                    int dd = ABSDIFF(r1, r2) + ABSDIFF(g1, g2) + ABSDIFF(b1, b2);
                    if (dd < d)
                        d = dd;
                }
            }
            row_sum += d;
            if (d <= (exact_dx ? 48 : 60))
                row_good++;
            row_tot++;
        }
        if (row_tot >= 2) {
            checked_rows++;
            int rmd = (int)(row_sum / row_tot);
            if (rmd <= (exact_dx ? 42 : 54) && row_good * 10 >= row_tot * 6) {
                ok_rows++;
                sum_ok_dpx += rmd;
            } else if (rmd > 65 && row_good * 10 < row_tot * 5) {
                bad_rows++;
            }
        }
    }
    if (checked_rows < 6)
        return allow_smooth ? false : verify_pixels_mode(at, anc, na, exact_dx, true, out_ok_pct, out_mean_dpx, out_bad_rows);
    *out_ok_pct = ok_rows * 100 / checked_rows;
    *out_mean_dpx = ok_rows ? (int)(sum_ok_dpx / ok_rows) : 999;
    if (out_bad_rows)
        *out_bad_rows = bad_rows;
    return *out_ok_pct >= (exact_dx ? 50 : 45) && *out_mean_dpx <= (exact_dx ? 36 : 45);
}

static bool verify_stationary(const Anchor *all_anc, int na_all)
{
    if (na_all >= 12) {
        int okp = 0, md = 0, bad = 0;
        if (!verify_pixels_mode(L.pos, all_anc, na_all, true, false, &okp, &md, &bad))
            return false;
        return okp >= 70 && md <= 24;
    }
    int span = L.sw;
    if (span < 8)
        return true;
    int tex_rows = 0;
    for (int y = 0; y < L.h; y++)
        if (L.pos + y >= 0 && L.pos + y < L.rows && L.f_sig[y].act >= 5)
            tex_rows++;
    int step = tex_rows ? MAXI(1, tex_rows / 48) : MAXI(1, L.h / 48);
    int checked = 0, ok_rows = 0, seen = 0;
    for (int y = 0; y < L.h && checked < 48; y++) {
        int cr = L.pos + y;
        if (cr < 0 || cr >= L.rows)
            continue;
        if (tex_rows >= 6 && L.f_sig[y].act < 5)
            continue;
        if ((seen++ % step) != 0)
            continue;
        const uint32_t *srow = L.shot.px + (size_t)y * L.w + L.x0;
        const uint32_t *crow = L.canvas + (size_t)cr * L.w + L.x0;
        int col_step = MAXI(1, span / 120);
        int bg = L.f_sig[y].bg;
        int64_t row_sum = 0;
        int row_good = 0, row_tot = 0;
        for (int i = 4; i + 2 < span; i += col_step) {
            int sl = luma_px(srow[i]), cl = luma_px(crow[i]);
            if (tex_rows >= 6 && ABSDIFF(sl, bg) < 10 && ABSDIFF(cl, bg) < 10 &&
                ABSDIFF(sl, luma_px(srow[i - 4])) < 8 && ABSDIFF(cl, luma_px(crow[i - 4])) < 8)
                continue;
            uint32_t p1 = srow[i], p2 = crow[i];
            int d = ABSDIFF((int)(p1 & 255), (int)(p2 & 255)) +
                    ABSDIFF((int)((p1 >> 8) & 255), (int)((p2 >> 8) & 255)) +
                    ABSDIFF((int)((p1 >> 16) & 255), (int)((p2 >> 16) & 255));
            row_sum += d;
            if (d <= 54)
                row_good++;
            row_tot++;
        }
        if (row_tot >= 2) {
            checked++;
            if ((int)(row_sum / row_tot) <= 48 && row_good * 10 >= row_tot * 6)
                ok_rows++;
        }
    }
    return checked >= 4 && ok_rows * 10 >= checked * 5;
}

static bool place(int *at)
{
    int h = L.h, na_all = 0;
    L.dbg_rej = L.dbg_b0 = L.dbg_okp0 = L.dbg_md0 = L.dbg_b1 = L.dbg_okp1 = L.dbg_md1 = 0;
    for (int y = 0; y < h; y++) {
        if (L.f_sig[y].act < 5)
            continue;
        uint32_t m = 0, fg = 0;
        for (int s = 0; s < SIG_LUMA; s++) {
            int dl = ABSDIFF(L.f_sig[y].luma[s], L.ref_sig[y].luma[s]);
            int dc = ABSDIFF(L.f_sig[y].chroma[s / 4], L.ref_sig[y].chroma[s / 4]);
            if (dl >= 4 || (dl >= 2 && dc >= 8)) {
                m |= (1u << s);
                if (ABSDIFF(L.f_sig[y].luma[s], L.f_sig[y].bg) >= 5)
                    fg |= (1u << s);
            }
        }
        int nb = popcnt24(m), fb = popcnt24(fg);
        if (nb >= 3 && fb >= 1)
            L.anc[na_all++] = (Anchor){y, m, fg, nb, fb};
    }
    L.dbg_na = na_all;

    if (na_all < 12) {
        L.dbg_most = L.dbg_next = 0;
        L.dbg_fallback++;
        *at = L.pos;
        bool st = verify_stationary(L.anc, na_all);
        L.dbg_rej = st ? 6 : 1;
        return st;
    }

    Anchor anc[MAX_ANCHORS];
    int na = 0;
    if (na_all <= MAX_ANCHORS) {
        memcpy(anc, L.anc, (size_t)na_all * sizeof(Anchor));
        na = na_all;
    } else {
        for (int b = 0; b < MAX_ANCHORS; b++)
            anc[na++] = L.anc[(b * na_all) / MAX_ANCHORS];
    }

    int min_ov = 24;
    int lo_at = MAXI(L.pos - h + min_ov, min_ov - h);
    int hi_at = MINI(L.pos + h - min_ov, L.rows - min_ov);
    int step = h > 700 ? 2 : 1;
    int ncand = hi_at - lo_at + 1;

    #define MAX_PEAKS 8
    int best_at[MAX_PEAKS] = {0}, best_sc[MAX_PEAKS] = {-1, -1, -1, -1, -1, -1, -1, -1};
    int best_in[MAX_PEAKS] = {0}, best_ov[MAX_PEAKS] = {0};
    int np = 0;
    int need_inliers = MAXI(10, MINI(24, MINI(na_all / 2, h / 16)));
    if (ncand > 0) {
        int *rate_vote = L.vote + ncand;
        memset(L.vote, 0, (size_t)ncand * 2 * sizeof(int));
        for (int cand = lo_at; cand <= hi_at; cand += step) {
            if (cand == L.pos)
                continue;
            int inl = 0, ov = 0, sc = 0;
            eval_candidate(cand, anc, na, &inl, &ov, &sc);
            L.vote[cand - lo_at] = sc;
            /* Smoothed match-rate prevents tiny edge overlaps (ov=3) from stealing rate peaks */
            int min_coarse_inl = MAXI(3, MINI(6, ov / 2));
            if (ov >= 4 && inl >= min_coarse_inl && inl * 10 >= ov * 3)
                rate_vote[cand - lo_at] = (sc * 1000) / (ov + 8);
        }
        /* Pick top 4 peaks by raw score, then top 4 additional peaks by match rate */
        for (int mode = 0; mode < 2; mode++) {
            const int *arr = mode == 0 ? L.vote : rate_vote;
            int target_p = mode == 0 ? 4 : MAX_PEAKS;
            while (np < target_p) {
                int ba = lo_at - 1, bs = 0;
                for (int cand = lo_at; cand <= hi_at; cand += step) {
                    int sc = arr[cand - lo_at];
                    if (sc <= bs)
                        continue;
                    bool near_prev = false;
                    for (int q = 0; q < np; q++) {
                        if (ABSDIFF(cand, best_at[q]) <= 8) {
                            near_prev = true;
                            break;
                        }
                    }
                    if (!near_prev) {
                        bs = sc;
                        ba = cand;
                    }
                }
                if (bs <= 0)
                    break;
                int rba = ba, rbs = -1, rbi = 0, rbo = 0;
                int rlo = MAXI(lo_at, ba - 3), rhi = MINI(hi_at, ba + 3);
                for (int cand = rlo; cand <= rhi; cand++) {
                    if (cand == L.pos)
                        continue;
                    int inl = 0, ov = 0, sc = 0;
                    eval_candidate(cand, L.anc, na_all, &inl, &ov, &sc);
                    if (sc > rbs) {
                        rbs = sc;
                        rba = cand;
                        rbi = inl;
                        rbo = ov;
                    }
                }
                best_at[np] = rba;
                best_sc[np] = rbs;
                best_in[np] = rbi;
                best_ov[np] = rbo;
                np++;
            }
        }
    }

    L.dbg_most = best_in[0];
    L.dbg_next = best_in[1];
    L.dbg_b0 = best_at[0];
    L.dbg_b1 = best_at[1];
    if (best_in[0] > L.dbg_best)
        L.dbg_best = best_in[0];
    if (best_in[1] > L.dbg_second)
        L.dbg_second = best_in[1];

    /* If L.pos still strongly matches the changed rows in pixels (e.g. chroma shift + popup),
     * prefer staying at L.pos over tiny micro-shifts. */
    /* If L.pos still strongly matches the changed rows in pixels (e.g. chroma shift + popup),
     * do not let a mediocre candidate override L.pos. */
    int stat_okp = 0, stat_md = 999, stat_bad = 0;
    bool stat_good = verify_pixels_mode(L.pos, L.anc, na_all, true, false, &stat_okp, &stat_md, &stat_bad);

    bool any_eligible = false, any_vpx = false, saw_ambig = false;
    for (int pass = 0; pass < 2; pass++) {
        bool exact_dx = (pass == 0);
        int okp[MAX_PEAKS] = {0}, md[MAX_PEAKS] = {0}, badr[MAX_PEAKS] = {0}, ov_rows[MAX_PEAKS] = {0};
        bool vok[MAX_PEAKS] = {false};
        int best_p = -1;
        int64_t best_rank = -1;
        int max_auto_step = L.auto_on && L.auto_delta > 0 ? MAXI(280, L.auto_delta * 2 + 100) : 0;
        for (int p = 0; p < np && best_sc[p] > 0; p++) {
            int cur_ov = MINI(best_at[p] + h, L.rows) - MAXI(best_at[p], 0);
            ov_rows[p] = cur_ov;
            int cur_need = MINI(need_inliers, MAXI(8, best_ov[p] / 2));
            if (best_in[p] < cur_need || best_in[p] * 10 < best_ov[p] * 3)
                continue;
            any_eligible = true;
            vok[p] = verify_pixels_mode(best_at[p], L.anc, na_all, exact_dx, false, &okp[p], &md[p], &badr[p]);
            if (pass == 0 && p == 0) {
                L.dbg_okp0 = okp[0];
                L.dbg_md0 = md[0];
            } else if (pass == 0 && p == 1) {
                L.dbg_okp1 = okp[1];
                L.dbg_md1 = md[1];
            }
            if (!vok[p])
                continue;
            /* Small overlaps (< 32 rows) require exact dx=0 alignment and stricter pixel match */
            if (cur_ov < 32 && (!exact_dx || okp[p] < 70 || md[p] > 24)) {
                vok[p] = false;
                continue;
            }
            if (stat_good && ((ABSDIFF(best_at[p], L.pos) <= 6 && stat_okp >= okp[p] && stat_md <= md[p] + 2) ||
                              (stat_okp >= 85 && stat_md <= 30 && okp[p] < stat_okp - 10))) {
                vok[p] = false;
                continue;
            }
            any_vpx = true;
            /* Strongly prefer pixel-clean candidates with zero bad rows and forward auto-scroll continuity */
            int64_t rank = (int64_t)okp[p] * (int64_t)best_in[p];
            if (okp[p] >= 98 && badr[p] == 0)
                rank *= 2;
            if (max_auto_step && best_at[p] > L.pos && best_at[p] - L.pos <= max_auto_step)
                rank *= 4;
            if (rank > best_rank) {
                best_rank = rank;
                best_p = p;
            }
        }
        if (best_p >= 0) {
            /* If pass=0 only verified a giant jump or small-overlap alias while peak 0 is continuous
             * and nearly passed exact_dx (okp0 >= 35%), let pass=1 (3-tap) evaluate peak 0 first. */
            if (exact_dx && !vok[0] && best_p != 0 && L.dbg_okp0 >= 35 &&
                ((max_auto_step && !(best_at[best_p] > L.pos && best_at[best_p] - L.pos <= max_auto_step) &&
                  best_at[0] > L.pos && best_at[0] - L.pos <= max_auto_step) ||
                 ov_rows[0] >= 2 * ov_rows[best_p])) {
                continue;
            }
            bool unique = true;
            bool p_in_auto = max_auto_step && best_at[best_p] > L.pos && best_at[best_p] - L.pos <= max_auto_step;
            for (int q = 0; q < np && best_sc[q] > 0; q++) {
                if (q == best_p || !vok[q] || ABSDIFF(best_at[q], best_at[best_p]) <= 8)
                    continue;
                bool q_in_auto = max_auto_step && best_at[q] > L.pos && best_at[q] - L.pos <= max_auto_step;
                bool clearly_better = (best_in[best_p] * 2 >= best_in[q] * 3) ||
                                      (okp[best_p] >= okp[q] + 12) ||
                                      (okp[best_p] >= 98 && badr[best_p] == 0 && okp[q] < 98 && best_in[best_p] * 10 >= best_in[q] * 7) ||
                                      (okp[best_p] >= 95 && badr[best_p] == 0 && badr[q] > 0 && best_in[best_p] * 10 >= best_in[q] * 7) ||
                                      (okp[best_p] >= 65 && okp[best_p] >= okp[q] + 4 && badr[best_p] < badr[q]) ||
                                      (okp[best_p] >= okp[q] && md[best_p] * 3 <= md[q] * 2 - 4) ||
                                      (ov_rows[best_p] >= 2 * ov_rows[q] && best_in[best_p] * 10 >= best_in[q] * 13 && okp[best_p] >= 65) ||
                                      (p_in_auto && !q_in_auto && okp[best_p] >= 65);
                if (!clearly_better) {
                    unique = false;
                    saw_ambig = true;
                    break;
                }
            }
            if (unique) {
                L.dbg_rej = 0;
                *at = best_at[best_p];
                return true;
            }
        }
        if (any_vpx)
            break; /* do not fall back to blurry 3-tap if exact_dx had pixel matches */
    }

    L.dbg_fallback++;
    *at = L.pos;
    if ((stat_good && stat_okp >= 70 && stat_md <= 30) || verify_stationary(L.anc, na_all)) {
        L.dbg_rej = 6;
        return true;
    }
    L.dbg_rej = saw_ambig ? 4 : any_vpx ? 4 : any_eligible ? 3 : 2;
    return false;
}

/* Preview rows are anchored to the original document coordinates, so prepending
 * pixels leaves already sampled interior rows valid. */
static int floor_ratio(int v, int scale, int divisor)
{
    int product = v * scale;
    return product >= 0 ? product / divisor : -((-product + divisor - 1) / divisor);
}

static void store_rows(int start, int from, int count)
{
    memcpy(L.canvas + (size_t)start * L.w, L.shot.px + (size_t)from * L.w, (size_t)count * L.w * 4);
    memcpy(L.c_sig + start, L.f_sig + from, (size_t)count * sizeof(RowSig));
    if (!L.thumb_tags)
        return;
    int lo = floor_ratio(L.first_row + start, L.tw, L.w);
    int hi = floor_ratio(L.first_row + start + count - 1, L.tw, L.w);
    for (int i = 0; i < L.tcap; ++i)
        if (L.thumb_tags[i] >= lo - 1 && L.thumb_tags[i] <= hi + 1)
            L.thumb_tags[i] = INT_MIN;
}

/* 64-bit virtual address space leaves headroom on either side. Only the new
 * rows are committed. Neither an upward step nor a reversal copies the canvas. */
static bool grow_rows(int count, bool above)
{
    uint32_t *pixels = above ? L.canvas - (size_t)count * L.w : L.canvas + (size_t)L.rows * L.w;
    RowSig *sigs = above ? L.c_sig - count : L.c_sig + L.rows;
    if (!VirtualAlloc(pixels, (size_t)count * L.w * 4, MEM_COMMIT, PAGE_READWRITE) ||
        !VirtualAlloc(sigs, (size_t)count * sizeof(RowSig), MEM_COMMIT, PAGE_READWRITE))
        return false;
    if (above) {
        L.canvas = pixels;
        L.c_sig = sigs;
        L.first_row -= count;
        L.pos += count;
    }
    L.rows += count;
    L.full = L.rows == L.max_rows;
    return true;
}

static bool grab(void)
{
    /* Plain SRCCOPY, never CAPTUREBLT. CAPTUREBLT composites WS_EX_LAYERED
     * windows into the captured pixels, which pulls this tool's own preview
     * window (a dark-grey thumbnail) into the stitch as a black rectangle.
     * The page content is a normal window and needs no CAPTUREBLT to read.
     *
     * Do NOT hide/show our windows around the read. Every window already
     * carries WDA_EXCLUDEFROMCAPTURE, so pure SRCCOPY keeps them out of the
     * captured pixels. Cycling ShowWindow(SW_HIDE/SW_SHOWNOACTIVATE) on each
     * tick makes the frame and preview visibly flicker to the user.
     *
     * But wait for DWM composition before reading and flush GDI afterwards.
     * On cloud/RDP and GPU-composited desktops a plain BitBlt from the screen
     * DC can read the frame from before the page scrolled: every tick hashes
     * the same pixels, stitching sees no movement and saves only the first
     * screen. DwmFlush/GdiFlush make each read observe the new frame, with no
     * visible flicker. */
    DwmFlush();
    HDC scr = GetDC(NULL);
    if (!scr)
        return false;
    bool ok = L.horizontal
        ? BitBlt(L.raw.dc, 0, 0, L.screen_w, L.screen_h, scr, L.rc.left, L.rc.top, SRCCOPY)
        : BitBlt(L.shot.dc, 0, 0, L.w, L.h, scr, L.rc.left, L.rc.top, SRCCOPY);
    ReleaseDC(NULL, scr);
    if (ok)
        GdiFlush();
    if (ok && L.horizontal)
        transpose_to_shot();
    return ok;
}

/* ---- the windows ---- */

static void bar_text(WCHAR *t, int cap, uint32_t *color)
{
    *color = ui_pal[P_NOTE];
    if (L.lost) {
        lstrcpynW(t, T(LONG_LOST), cap);
        *color = ui_pal[P_WARN];
    } else if (L.full) {
        lstrcpynW(t, T(LONG_FULL), cap);
    } else if (L.auto_on) {
        lstrcpynW(t, T(LONG_AUTO), cap);
    } else if (L.auto_done) {
        lstrcpynW(t, T(LONG_AUTO_END), cap);
    } else if (L.auto_manual) {
        lstrcpynW(t, T(LONG_AUTO_MANUAL), cap);
    } else if (L.auto_paused) {
        lstrcpynW(t, T(LONG_AUTO_PAUSED), cap);
    } else if (L.rows <= L.h) {
        lstrcpynW(t, T(LONG_HINT), cap);
    } else if (L.horizontal) {
        wsprintfW(t, L"%d \x00D7 %d", L.rows, L.w);
    } else {
        wsprintfW(t, L"%d \x00D7 %d", L.w, L.rows);
    }
}

/* The work area is in physical pixels. Keep full-size targets and move the
 * status to its own line first; wrap the commands before shrinking them. */
static bool bar_layout(RECT work, bool text_tools, int *width, int *height)
{
    int available_w = work.right - work.left, available_h = work.bottom - work.top;
    int pad = MAXI(1, MINI(px(4), MINI(available_w, available_h) / 8));
    int inner_w = available_w - 2 * pad, inner_h = available_h - 2 * pad;
    int status_w = px(240), status_h = px(22), gap = px(2), button = px(30);
    int count = text_tools ? BT_COUNT : BT_COUNT - 2;
    if (inner_w <= 0 || inner_h <= 0)
        return false;

    int cols = count, x, y;
    if (status_w + count * button <= inner_w && button <= inner_h) {
        *width = 2 * pad + status_w + count * button;
        *height = 2 * pad + button;
        L.status = (RECT){pad, pad, pad + status_w, pad + button};
        x = L.status.right;
        y = pad;
    } else {
        button = MINI(button, MINI(inner_w, inner_h - status_h - gap));
        int rows = 0;
        for (; button > 0; --button) {
            cols = MINI(count, inner_w / button);
            rows = (count + cols - 1) / cols;
            if (status_h + gap + rows * button <= inner_h)
                break;
        }
        if (button <= 0)
            return false;
        /* Give long translated labels room without reducing the button targets. */
        if (inner_w < px(160) && px(36) + gap + rows * button <= inner_h)
            status_h = px(36);
        *width = 2 * pad + MINI(inner_w, MAXI(status_w, cols * button));
        *height = 2 * pad + status_h + gap + rows * button;
        L.status = (RECT){pad, pad, *width - pad, pad + status_h};
        x = pad;
        y = L.status.bottom + gap;
    }
    L.icon = MAXI(1, MINI(px(20), button - 4));
    for (int i = 0, shown = 0; i < BT_COUNT; ++i) {
        int id = kActionOrder[i];
        if (!text_tools && (id == BT_OCR || id == BT_OCRCOPY))
            continue;
        int left = x + (shown % cols) * button, top = y + (shown / cols) * button;
        L.button[id] = (RECT){left, top, left + button, top + button};
        ++shown;
    }
    return true;
}

static void bar_caption(WCHAR *text, int cap, uint32_t *color)
{
    if (L.hover < 0 || L.hover >= BT_COUNT) {
        bar_text(text, cap, color);
        return;
    }
    const WCHAR *label = g_tr[kActionText[L.hover]], *end = label;
    while (*end && !(end[0] == L' ' && end[1] == L' '))
        end++;
    int used = MINI((int)(end - label), cap - 1);
    lstrcpynW(text, label, used + 1);
    if (L.hover == BT_OK && L.enter_key)
        lstrcpynW(text + used, L"  Enter", cap - used);
    else if (L.hover == BT_CLOSE && L.esc_key)
        lstrcpynW(text + used, L"  Esc", cap - used);
    else if (L.hover == BT_SAVE && L.save_key && cap - used > 2) {
        WCHAR name[48];
        hotkey_format(L.save.mod, L.save.vk, name);
        lstrcpynW(text + used, L"  ", cap - used);
        lstrcpynW(text + used + 2, name, cap - used - 2);
    }
    *color = ui_pal[P_ICON];
}

static HFONT bar_font(void)
{
    const WCHAR *face = T(FONT);
    if (L.bar_face != face) {
        HFONT font = CreateFontW(-px(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
        if (font) {
            if (L.bar_font)
                DeleteObject(L.bar_font);
            L.bar_font = font;
        }
        L.bar_face = face;
    }
    return L.bar_font ? L.bar_font : GetStockObject(DEFAULT_GUI_FONT);
}

/* the bar, into its picture: what the picture is now, and the buttons */
static void bar_draw(void)
{
    RECT rc = {0, 0, L.barimg.w, L.barimg.h};
    Surf s = surf_img(&L.barimg, 0, 0);
    d_fill(&s, rc, ui_pal[P_BG]);
    d_frame(&s, rc, px(1), ui_pal[P_ICON_OFF]);
    if (L.target && L.hover == BT_AUTO)
        d_fill(&s, rect_inflate(L.status, -px(2)), ui_pal[L.down == BT_AUTO ? P_DOWN : P_HOVER]);
    for (int i = 0; i < BT_COUNT; i++) {
        RECT b = L.button[i];
        if (IsRectEmpty(&b))
            continue;
        bool enabled = i == BT_CLOSE || (!L.first && L.rows != 0);
        if (enabled && (i == L.hover || i == BT_OK || (i == BT_OCR && L.reading))) {
            int palette = i == L.down ? P_DOWN : i == L.hover ? P_HOVER : P_ON;
            int inset = MINI(px(2), (b.right - b.left - 1) / 2);
            d_fill(&s, rect_inflate(b, -inset), ui_pal[palette]);
        }
        float x = (b.left + b.right - L.icon) * .5f, y = (b.top + b.bottom - L.icon) * .5f;
        d_icon(&s, kIcon[i], x, y, (float)L.icon, ui_pal[!enabled ? P_ICON_OFF : i == BT_OK ? P_OK : P_ICON]);
    }
    WCHAR t[96];
    uint32_t color;
    bar_caption(t, COUNTOF(t), &color);
    HGDIOBJ old = SelectObject(L.barimg.dc, bar_font());
    SetBkMode(L.barimg.dc, TRANSPARENT);
    SetTextColor(L.barimg.dc, RGB(color >> 16, color >> 8 & 255, color & 255));
    RECT tr = L.status;
    tr.left += px(6);
    tr.right -= px(2);
    UINT flags = DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS;
    if (tr.bottom - tr.top > px(30)) {
        RECT measure = tr;
        flags |= DT_WORDBREAK | DT_EDITCONTROL;
        DrawTextW(L.barimg.dc, t, -1, &measure, flags | DT_CALCRECT);
        tr.top += MAXI(0, (tr.bottom - measure.bottom) / 2);
    } else {
        flags |= DT_VCENTER | DT_SINGLELINE;
    }
    DrawTextW(L.barimg.dc, t, -1, &tr, flags);
    SelectObject(L.barimg.dc, old);
}

static void bar_paint(HWND h)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    bar_draw();
    BitBlt(dc, 0, 0, L.barimg.w, L.barimg.h, L.barimg.dc, 0, 0, SRCCOPY);
    EndPaint(h, &ps);
}

/* the strip: the end of the long picture so far, and a mark where the page is now */
static void view_draw(HDC dc, RECT rc)
{
    int first = -floor_ratio(-L.first_row, L.tw, L.w);
    int end = floor_ratio(L.first_row + L.rows, L.tw, L.w);
    int shown = MINI(end - first, L.tcap);
    int center = floor_ratio(L.first_row + L.pos + L.h / 2, L.tw, L.w);
    int from = CLAMPI(center - shown / 2, first, end - shown);
    if (shown > 0) {
        for (int k = from; k < from + shown; ++k) {
            int slot = (k % L.tcap + L.tcap) % L.tcap;
            if (L.thumb_tags[slot] == k)
                continue;
            int ya = floor_ratio(k, L.w, L.tw) - L.first_row;
            int yb = floor_ratio(k + 1, L.w, L.tw) - L.first_row;
            uint32_t *dst = L.thumb + (size_t)slot * L.tw;
            for (int x = 0; x < L.tw; x++) {
                int xa = x * L.w / L.tw, xb = (x + 1) * L.w / L.tw;
                unsigned r = 0, g = 0, b = 0, n = (unsigned)((xb - xa) * (yb - ya));
                for (int y = ya; y < yb; ++y) {
                    const uint32_t *row = L.canvas + (size_t)y * L.w;
                    for (int i = xa; i < xb; ++i) {
                        uint32_t v = row[i];
                        b += v & 255; g += (v >> 8) & 255; r += (v >> 16) & 255;
                    }
                }
                dst[x] = (r / n) << 16 | (g / n) << 8 | b / n;
            }
            L.thumb_tags[slot] = k;
        }
        int slot = (from % L.tcap + L.tcap) % L.tcap;
        for (int y = 0; y < shown; slot = 0) {
            int lines = MINI(shown - y, L.tcap - slot);
            BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), L.tw, -lines, 1, 32, BI_RGB}, {{0}}};
            SetDIBitsToDevice(dc, 0, y, L.tw, lines, 0, 0, 0, lines, L.thumb + (size_t)slot * L.tw, &bi, DIB_RGB_COLORS);
            y += lines;
        }
    }
    RECT rest = {0, shown, rc.right, rc.bottom};
    HBRUSH dark = CreateSolidBrush(RGB(40, 40, 40)), accent = CreateSolidBrush(RGB(ACCENT >> 16, ACCENT >> 8 & 255, ACCENT & 255));
    FillRect(dc, &rest, dark);
    if (!L.lost && shown > 0) {
        RECT now = {0, floor_ratio(L.first_row + L.pos, L.tw, L.w) - from, rc.right, floor_ratio(L.first_row + L.pos + L.h, L.tw, L.w) - from};
        now.top = MAXI(now.top, 0), now.bottom = MINI(now.bottom, MAXI(shown, 1));
        if (now.bottom > now.top) {
            FrameRect(dc, &now, accent);
            now = rect_inflate(now, -1);
            if (now.bottom > now.top)
                FrameRect(dc, &now, accent);
        }
    }
    DeleteObject(dark);
    DeleteObject(accent);
}

static void view_paint(HWND h)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    view_draw(dc, rc);
    EndPaint(h, &ps);
}

static void auto_stop(bool done, bool manual);

/* Join within the overlap, away from either viewport edge. Fixed full-width
 * headers and footers further restrict which rows both frames saw cleanly. */
static bool extend_frame(int at)
{
    bool above = at < 0;
    int delta = above ? -at : at + L.h - L.rows;
    L.dbg_delta = delta;
    if (delta <= 0 || L.full)
        return true;
    int overlap = L.h - delta, top = 0, bottom = 0;
    L.dbg_ov = overlap;
    if (overlap <= 0)
        return false;
    while (top < overlap && sig_same_row(&L.f_sig[top], &L.ref_sig[top]))
        ++top;
    while (bottom < overlap - top) {
        int y = L.h - 1 - bottom;
        if (!sig_same_row(&L.f_sig[y], &L.ref_sig[y]))
            break;
        ++bottom;
    }
    L.dbg_tb = top + bottom;
    if (top >= overlap || bottom >= overlap)
        return false;
    if (top + bottom >= overlap) {
        /* Fixed header + footer covered overlap; only allow conservative seam when strong match */
        if (L.dbg_most < 24)
            return false;
        top = bottom = 0;
    }
    /* Keep the older observation through most of the overlap. Refresh its
     * trailing edge, where a browser's link status can cover part of a row. */
    int margin = MINI(64, MAXI(1, L.h / 8));
    int seam = above ? MINI(overlap / 2, margin) : MAXI(overlap / 2, overlap - margin);
    seam = CLAMPI(seam, top, overlap - bottom);
    int add = MINI(delta, L.max_rows - L.rows);
    int old_rows = L.rows;
    if (!grow_rows(add, above))
        return false;
    if (above)
        store_rows(0, delta - add, add + seam);
    else
        store_rows(old_rows - overlap + seam, seam, overlap - seam + add);
    return true;
}

static bool stitch_frame(void)
{
    sig_frame();
    size_t sig_bytes = (size_t)L.h * sizeof(RowSig);
    if (L.first) {
        if (!grow_rows(L.h, false))
            return false;
        store_rows(0, 0, L.h);
        memcpy(L.ref_sig, L.f_sig, sig_bytes);
        memcpy(L.tick_sig, L.f_sig, sig_bytes);
        L.first = false;
        return true;
    }
    if (sig_near_equal(L.f_sig, L.tick_sig, L.h))
        return false; /* frame unchanged: page not scrolling, or codec shimmer */

    L.dbg_hash_change++;
    int at, old_pos = L.pos, origin = L.first_row, ext = -1;
    bool was_lost = L.lost;
    L.dbg_delta = L.dbg_ov = L.dbg_tb = 0;
    L.lost = !place(&at);
    L.dbg_at = at;
    if (L.lost)
        L.dbg_place_bad++;
    else
        L.dbg_place_ok++;
    if (!L.lost && at != old_pos) {
        if (L.auto_on && at < old_pos)
            auto_stop(false, true);
        ext = extend_frame(at) ? 1 : 0;
        if (ext == 1) {
            L.dbg_extend++;
            if (L.auto_on && at > old_pos)
                L.auto_delta = at - old_pos;
            L.pos = CLAMPI(at + origin - L.first_row, 0, L.rows - L.h);
            memcpy(L.ref_sig, L.f_sig, sig_bytes);
        } else {
            L.dbg_rej = 5;
            L.lost = true;
        }
    } else if (!L.lost) {
        memcpy(L.ref_sig, L.f_sig, sig_bytes);
    }
    diag_event(at, L.dbg_most, L.dbg_next, !L.lost, L.dbg_delta,
               ext, L.dbg_tb, L.dbg_ov);
    memcpy(L.tick_sig, L.f_sig, sig_bytes);
    /* Do not reset L.quiet if the frame stayed stationary at old_pos */
    if (!L.lost && at == old_pos && !was_lost)
        return false;
    return true;
}

static void stitch_free(void)
{
    if (L.pixel_reserve)
        VirtualFree(L.pixel_reserve, 0, MEM_RELEASE);
    if (L.hash_reserve)
        VirtualFree(L.hash_reserve, 0, MEM_RELEASE);
    L.pixel_reserve = L.hash_reserve = NULL;
    img_destroy(&L.shot);
    mem_free(L.f_sig);
    mem_free(L.ref_sig);
    mem_free(L.tick_sig);
    mem_free(L.anc);
    mem_free(L.vote);
    L.canvas = NULL;
    L.c_sig = L.f_sig = L.ref_sig = L.tick_sig = NULL;
    L.anc = NULL;
    L.vote = NULL;
}

/* a region w by h: everything the stitching needs, the canvas empty */
static bool stitch_start(int w, int h)
{
    if (w < 32 || h < 32)
        return false;
    if (L.horizontal && !img_create(&L.raw, L.screen_w, L.screen_h))
        return false;
    int max_rows = MINI(MAX_ROWS, MAX_PIXELS / w);
    if (h > max_rows)
        return false;
    L.w = w, L.h = h;
    L.first = true, L.lost = L.full = false;
    L.rows = L.pos = L.first_row = 0;
    L.dbg_ticks = L.dbg_grab_fail = L.dbg_hash_change = L.dbg_place_ok = L.dbg_place_bad = L.dbg_extend = 0;
    L.dbg_best = L.dbg_second = L.dbg_fallback = 0;
    L.dbg_wheel_ok = L.dbg_wheel_fail = L.dbg_auto_miss = L.dbg_target_bad = 0;
    L.dbg_at = L.dbg_most = L.dbg_next = L.dbg_delta = L.dbg_ov = L.dbg_tb = 0;
    L.ev_n = 0;
    L.max_rows = max_rows;
    L.x0 = w / 16;
    L.sw = w - 2 * L.x0;
    if (L.sw < SIG_LUMA) {
        L.x0 = 0;
        L.sw = w;
    }
    size_t headroom = (size_t)(max_rows - h);
    L.pixel_reserve = VirtualAlloc(NULL, (headroom + max_rows) * w * 4, MEM_RESERVE, PAGE_READWRITE);
    L.hash_reserve = VirtualAlloc(NULL, (headroom + max_rows) * sizeof(RowSig), MEM_RESERVE, PAGE_READWRITE);
    L.canvas = L.pixel_reserve ? L.pixel_reserve + headroom * w : NULL;
    L.c_sig = L.hash_reserve ? (RowSig *)L.hash_reserve + headroom : NULL;
    L.f_sig = mem_alloc((size_t)h * sizeof(RowSig));
    L.ref_sig = mem_alloc((size_t)h * sizeof(RowSig));
    L.tick_sig = mem_alloc((size_t)h * sizeof(RowSig));
    L.anc = mem_alloc((size_t)h * sizeof(Anchor));
    L.vote = mem_alloc((size_t)(2 * h + 1) * 2 * sizeof(int));
    return L.canvas && L.c_sig && L.f_sig && L.ref_sig && L.tick_sig && L.anc && L.vote && img_create(&L.shot, w, h);
}

static void long_end(bool opening_editor);
static void long_done(int button);
static void hotkeys(bool on);

/* the text panel is gone: the keys and the scrolling are the long screenshot's again */
static void reading_end(void)
{
    L.reading = false;
    hotkeys(true);
    if (L.auto_on)
        SetTimer(L.bar, TIMER_AUTO, AUTO_STEP_MS, NULL);
    SetTimer(L.bar, TIMER_GRAB, TICK_MS, NULL);
    InvalidateRect(L.bar, NULL, FALSE);
}

static void tick(void)
{
    if (ov_active()) { /* a capture began: this one is over */
        long_end(false);
        return;
    }
    if (L.reading) { /* until the text panel is closed */
        if (ocr_picture_shown())
            return;
        reading_end();
    }
    if (L.settle && GetTickCount64() < L.settle)
        return; /* the page is still easing into its new place */
    L.settle = 0;
    L.dbg_ticks++;
    bool was_first = L.first, was_lost = L.lost;
    int rows = L.rows, pos = L.pos;
    L.grab_failed = !grab();
    if (L.grab_failed)
        L.dbg_grab_fail++;
    if (L.grab_failed || !stitch_frame()) {
        int quiet_after = L.lost ? 40 : 30;
        if (++L.quiet == quiet_after && !L.auto_on)
            SetTimer(L.bar, TIMER_GRAB, TICK_QUIET_MS, NULL);
        return;
    }
    if (L.quiet >= 30 || was_first || L.auto_on)
        SetTimer(L.bar, TIMER_GRAB, TICK_MS, NULL);
    L.quiet = 0;
    if (L.view && (rows != L.rows || pos != L.pos || was_lost != L.lost))
        InvalidateRect(L.view, NULL, FALSE);
    if (rows != L.rows || was_lost != L.lost)
        InvalidateRect(L.bar, NULL, FALSE);
}

static int bar_hit(LPARAM lp)
{
    POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)};
    for (int i = 0; i < BT_COUNT; i++) {
        if (PtInRect(&L.button[i], p))
            return i;
    }
    if (PtInRect(&L.status, p))
        return BT_AUTO;
    return -1;
}

/* ---- automatic scrolling ---- */

static POINT region_center(void)
{
    return (POINT){L.rc.left + L.screen_w / 2, L.rc.top + L.screen_h / 2};
}

static HWND window_at(POINT point)
{
    return GetAncestor(WindowFromPoint(point), GA_ROOT);
}

static bool target_ready(POINT center)
{
    DWORD pid = 0;
    /* Cloud desktops often keep a shell/client window in the foreground even
     * while the page under the cursor is the one receiving the wheel. */
    return L.target && window_at(center) == L.target &&
           GetWindowThreadProcessId(L.target, &pid) && pid == L.target_pid;
}

static void restore_cursor(void)
{
    if (!L.cursor_saved)
        return;
    POINT c, center = region_center();
    if (GetCursorPos(&c) && c.x == center.x && c.y == center.y && target_ready(center))
        SetCursorPos(L.cursor_at.x, L.cursor_at.y);
    L.cursor_saved = false;
}

static void auto_stop(bool done, bool manual)
{
    restore_cursor();
    L.auto_on = false;
    L.auto_done = done;
    L.auto_manual = manual;
    L.auto_paused = !done && !manual;
    if (L.bar) {
        KillTimer(L.bar, TIMER_AUTO);
        SetTimer(L.bar, TIMER_GRAB, TICK_QUIET_MS, NULL);
        InvalidateRect(L.bar, NULL, FALSE);
    }
}

static void auto_toggle(void)
{
    if (L.auto_on) {
        auto_stop(false, false);
        return;
    }
    if (!L.target)
        return;
    L.auto_on = true;
    L.auto_paused = L.auto_done = L.auto_manual = false;
    L.auto_miss = 0;
    L.auto_delta = 0;
    L.auto_sent = L.auto_moved = false;
    L.auto_rows = L.rows;
    SetTimer(L.bar, TIMER_AUTO, 250, NULL);
    SetTimer(L.bar, TIMER_GRAB, TICK_MS, NULL);
    InvalidateRect(L.bar, NULL, FALSE);
}

/* Move the pointer at most once, only to the window whose pixels are being captured. */
static bool auto_wheel(void)
{
    POINT center = region_center(), c;
    if (!target_ready(center)) {
        L.dbg_target_bad++;
        return false;
    }
    if (!GetCursorPos(&c))
        return false;
    if (!PtInRect(&L.rc, c) || window_at(c) != L.target) {
        if (L.auto_sent || L.cursor_saved || !SetCursorPos(center.x, center.y))
            return false;
        L.cursor_at = c;
        L.cursor_saved = true;
        if (!GetCursorPos(&c) || c.x != center.x || c.y != center.y || !target_ready(center))
            return false;
    }
    /* Small steps: consecutive frames need enough rows in common to stitch them. */
    int notches = CLAMPI((L.horizontal ? L.screen_w : L.screen_h) / 300, 2, 4);
    INPUT in = {0};
    in.type = INPUT_MOUSE;
    if (L.horizontal) {
        in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
        in.mi.mouseData = (DWORD)(WHEEL_DELTA * notches);
    } else {
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        in.mi.mouseData = (DWORD)(-WHEEL_DELTA * notches);
    }
    return SendInput(1, &in, sizeof in) == 1; /* refused: another desktop has the input, or a program above us */
}

static void auto_step(void)
{
    if (!L.on || !L.auto_on || L.reading)
        return;
    if (L.full) {
        auto_stop(false, false);
        return;
    }
    if (L.first || L.grab_failed) {
        SetTimer(L.bar, TIMER_AUTO, 250, NULL);
        return;
    }
    if (L.lost) { /* the frame no longer fits: let the user bring it back by hand */
        auto_stop(false, false);
        return;
    }
    if (L.auto_sent) {
        if (L.rows == L.auto_rows) {
            /* Three steps without a new row: the end of the page when the steps had moved it before,
             * else the wheel does not move this page and it is scrolled by hand. */
            if (++L.auto_miss >= 3) {
                L.dbg_auto_miss++;
                auto_stop(L.auto_moved, !L.auto_moved);
                return;
            }
        } else {
            L.auto_miss = 0;
            L.auto_moved = true;
        }
    }
    L.auto_rows = L.rows;
    if (!auto_wheel()) {
        L.dbg_wheel_fail++;
        auto_stop(false, true);
        return;
    }
    L.dbg_wheel_ok++;
    L.auto_sent = true;
    L.settle = GetTickCount64() + AUTO_SETTLE_MS;
    SetTimer(L.bar, TIMER_AUTO, AUTO_STEP_MS, NULL);
    SetTimer(L.bar, TIMER_GRAB, TICK_MS, NULL);
}

static LRESULT CALLBACK long_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_ERASEBKGND)
        return 1;
    if (m == WM_MOUSEACTIVATE)
        return MA_NOACTIVATE; /* the keyboard stays with the page being scrolled */
    if (h == L.view && m == WM_PAINT) {
        view_paint(h);
        return 0;
    }
    if (h == L.frame && m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        HBRUSH accent = CreateSolidBrush(RGB(ACCENT >> 16, ACCENT >> 8 & 255, ACCENT & 255));
        FillRect(dc, &ps.rcPaint, accent);
        DeleteObject(accent);
        EndPaint(h, &ps);
        return 0;
    }
    if (h != L.bar || !L.on)
        return DefWindowProcW(h, m, wp, lp);
    switch (m) {
    case WM_PAINT: bar_paint(h); return 0;
    case WM_TIMER:
        if (L.saving)
            return 0;
        if (wp == TIMER_AUTO)
            auto_step();
        else
            tick();
        return 0;
    case WM_HOTKEY:
        if (wp == HK_DONE && L.enter_key && lp == MAKELPARAM(0, VK_RETURN))
            long_done(BT_OK);
        else if (wp == HK_SAVE && L.save_key && lp == MAKELPARAM(L.save.mod, L.save.vk))
            long_done(BT_SAVE);
        else if (wp == HK_CANCEL && L.esc_key && lp == MAKELPARAM(0, VK_ESCAPE))
            long_done(BT_CLOSE);
        return 0;
    case WM_MOUSEMOVE: {
        int at = bar_hit(lp);
        if (at != L.hover) {
            L.hover = at;
            InvalidateRect(h, NULL, FALSE);
        }
        if (!L.tracking) {
            TRACKMOUSEEVENT tme = {sizeof tme, TME_LEAVE, h, 0};
            L.tracking = TrackMouseEvent(&tme);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        L.tracking = false;
        L.hover = L.down = -1;
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        L.down = bar_hit(lp);
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_LBUTTONUP: {
        int at = bar_hit(lp), was = L.down;
        L.down = -1;
        InvalidateRect(h, NULL, FALSE);
        if (at >= 0 && at == was)
            long_done(at);
        return 0;
    }
    }
    return DefWindowProcW(h, m, wp, lp);
}

static HWND make(DWORD ex, int x, int y, int w, int h)
{
    HWND wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | ex, LONG_CLASS, L"sniplite", WS_POPUP, x, y, w, h, NULL,
                               NULL, GetModuleHandleW(NULL), NULL);
    if (wnd) {
        SetWindowDisplayAffinity(wnd, 0x11); /* WDA_EXCLUDEFROMCAPTURE: never part of what is read from the screen */
        if (ex & WS_EX_LAYERED)
            SetLayeredWindowAttributes(wnd, 0, 255, LWA_ALPHA);
    }
    return wnd;
}

/* While capture owns these commands, the foreground page still receives scrolling. */
static void hotkeys(bool on)
{
    if (on) {
        if (!L.esc_key)
            L.esc_key = RegisterHotKey(L.bar, HK_CANCEL, 0, VK_ESCAPE);
        if (!L.enter_key)
            L.enter_key = RegisterHotKey(L.bar, HK_DONE, 0, VK_RETURN);
        if (!L.save_key && L.save.vk)
            L.save_key = RegisterHotKey(L.bar, HK_SAVE, L.save.mod | MOD_NOREPEAT, L.save.vk);
    } else {
        if (L.esc_key) UnregisterHotKey(L.bar, HK_CANCEL);
        if (L.enter_key) UnregisterHotKey(L.bar, HK_DONE);
        if (L.save_key) UnregisterHotKey(L.bar, HK_SAVE);
        L.esc_key = L.enter_key = L.save_key = false;
    }
}

static void long_end(bool opening_editor)
{
    if (!L.on)
        return;
    long_log_dump();
    restore_cursor();
    L.on = false;
    if (L.bar) {
        KillTimer(L.bar, TIMER_GRAB);
        KillTimer(L.bar, TIMER_AUTO);
        hotkeys(false);
    }
    if (L.reading)
        ocr_picture_hide();
    HWND w[3] = {L.frame, L.bar, L.view};
    for (int i = 0; i < 3; i++)
        if (w[i])
            DestroyWindow(w[i]);
    img_destroy(&L.raw);
    stitch_free();
    if (L.bar_font)
        DeleteObject(L.bar_font);
    img_destroy(&L.barimg);
    mem_free(L.thumb);
    mem_free(L.thumb_tags);
    memset(&L, 0, sizeof L);
    capture_note(opening_editor ? END_LONG_EDIT : END_LONG_DONE, NULL, true);
}

static void long_show(int cmd)
{
    HWND windows[] = {L.frame, L.view, L.bar};
    for (int i = 0; i < COUNTOF(windows); i++)
        if (windows[i])
            ShowWindow(windows[i], cmd);
}

/* The text of the long picture as it is now. In the panel (it stands beside the region
 * and the strip, and the picture stops growing while it shows), or to the clipboard,
 * which ends the long screenshot like copying the picture does. */
static void long_text(bool panel)
{
    if (L.reading) { /* the button again: the panel goes, scrolling goes on */
        ocr_picture_hide();
        reading_end();
        return;
    }
    bool auto_was = L.auto_on;
    KillTimer(L.bar, TIMER_AUTO); /* the text panel owns the picture while it is open */
    RECT beside = L.rc, view;
    if (L.view && GetWindowRect(L.view, &view))
        beside = rect_union(beside, view);
    Img out;
    bool owned;
    bool made = long_output(&out, &owned);
    bool sent = made && ocr_picture(out.px, out.w, out.h, beside, panel ? L.bar : NULL);
    long_output_free(&out, owned);
    if (!sent) { /* The picture stays if OCR is unavailable or cannot accept it. */
        if (auto_was)
            SetTimer(L.bar, TIMER_AUTO, AUTO_STEP_MS, NULL);
        MessageBeep(MB_ICONWARNING);
        return;
    }
    if (!panel) {
        long_end(false);
        return;
    }
    L.reading = true;
    hotkeys(false); /* Enter and Esc are for the panel's text now */
    SetTimer(L.bar, TIMER_GRAB, 300, NULL);
    InvalidateRect(L.bar, NULL, FALSE);
}

void long_cancel(void) { long_end(false); }

/* a button of the bar, Enter (like its check mark) or Esc (like its cross) */
static void long_done(int button)
{
    if (!L.on || L.saving)
        return;
    if (button == BT_AUTO) {
        auto_toggle();
        return;
    }
    if (button == BT_CLOSE && !L.first && L.rows) { /* a picture would be lost: the user may be asked first */
        unsigned mine = begun;
        bool keys = !L.reading;
        if (keys)
            hotkeys(false); /* Esc and Enter are the question's while it shows */
        L.saving = true;    /* suspend stitching and other toolbar commands while the bar holds the question */
        bool go = leave_ok(L.bar);
        if (!L.on || mine != begun)
            return; /* ended meanwhile: a capture began */
        L.saving = false;
        if (!go) {
            if (keys && !L.reading)
                hotkeys(true);
            return;
        }
    }
    if (button == BT_CLOSE) {
        long_end(false);
        return;
    }
    if (L.first || !L.rows) {
        MessageBeep(MB_ICONWARNING);
        return;
    }
    if (button == BT_OCR || button == BT_OCRCOPY) {
        long_text(button == BT_OCR);
        return;
    }
    if (L.reading) {
        ocr_picture_hide();
        L.reading = false;
        hotkeys(true); /* as long_end and the save dialog expect them */
    }
    L.auto_on = false;
    L.auto_paused = true;
    KillTimer(L.bar, TIMER_GRAB);
    KillTimer(L.bar, TIMER_AUTO);
    HWND daemon = *(HWND *)(O + OV_DAEMON);
    bool done = false; /* false: the dialog was cancelled, or the pin or the copy failed */
    CaptureCopy copied = COPY_NO_OUTPUT;
    Img out;
    bool out_owned = false;
    bool out_ready = long_output(&out, &out_owned);
    if (button == BT_SAVE) {
        WCHAR path[MAX_PATH * 2];
        unsigned mine = begun;
        L.saving = true;
        long_show(SW_HIDE);
        hotkeys(false); /* Enter and Esc are the dialog's now */
        done = save_dialog(path, COUNTOF(path), (L.rc.left + L.rc.right) / 2, (L.rc.top + L.rc.bottom) / 2);
        if (!L.on || mine != begun)
            goto output_done; /* ended while the dialog was open, maybe by a capture that began another */
        if (done && out_ready) {
            done = capture_saved(path, out.px, out.w, out.w, out.h);
            if (!done) {
                MessageBoxW(NULL, T(OV_SAVE_FAILED), L"sniplite", MB_OK | MB_ICONWARNING | MB_TOPMOST);
                if (!L.on || mine != begun)
                    goto output_done;
            }
        }
        L.saving = false;
    } else if (button == BT_EDIT) {
        done = out_ready && image_edit_begin(out.px, out.w, out.h, NULL, MonitorFromRect(&L.rc, MONITOR_DEFAULTTONEAREST));
    } else if (button == BT_PIN) {
        Img im;
        done = out_ready && img_create(&im, out.w, out.h);
        if (done) {
            for (int y = 0; y < out.h; y++)
                memcpy(im.px + (size_t)y * out.w, out.px + (size_t)y * out.w, (size_t)out.w * 4);
            done = capture_pin(&im, 0, 0, true);
        }
    } else {
        copied = out_ready ? capture_copy(daemon, out.px, out.w, out.w, out.h) : COPY_NO_OUTPUT;
        done = copied != COPY_NO_OUTPUT;
    }
    if (!done) {
        if (button == BT_SAVE) {
            long_show(SW_SHOWNOACTIVATE);
            hotkeys(true);
        } else {
            MessageBeep(MB_ICONWARNING);
        }
        L.quiet = 0;
        SetTimer(L.bar, TIMER_GRAB, TICK_MS, NULL);
        goto output_done;
    }
    if (button == BT_SAVE || button == BT_EDIT || copied == COPY_EXPLICIT) {
        long_end(button == BT_EDIT);
        goto output_done;
    }
    /* the end comes before also_save, so the picture outlives it */
    uint32_t *reserve = L.pixel_reserve;
    int x = (L.rc.left + L.rc.right) / 2, y = (L.rc.top + L.rc.bottom) / 2;
    L.pixel_reserve = NULL;
    long_end(false);
    also_save(out.px, out.w, out.h, x, y);
    VirtualFree(reserve, 0, MEM_RELEASE);

output_done:
    long_output_free(&out, out_owned);
}

/* The overlay's top-to-bottom window list was captured before it took the focus. */
static void select_auto_target(POINT point)
{
    typedef struct { HWND hwnd; RECT bounds; } CaptureWindow;
    _Static_assert(sizeof(CaptureWindow) == WIN_BYTES && offsetof(CaptureWindow, bounds) == WIN_RC, "capture window layout");
    const CaptureWindow *windows = *(const CaptureWindow **)(O + OV_WIN);
    int count = *(const int *)(O + OV_NWIN);
    for (int i = 0; i < count; ++i) {
        if (!PtInRect(&windows[i].bounds, point))
            continue;
        DWORD pid = 0;
        HWND candidate = windows[i].hwnd;
        if (GetWindowThreadProcessId(candidate, &pid) && pid != GetCurrentProcessId()) {
            L.target = candidate;
            L.target_pid = pid;
        }
        break;
    }
}

/* A start that fails leaves the capture open; tell the user instead of only beeping. */
static void long_start_failed(POINT at, int w, int h)
{
    WCHAR dim[48];
    wsprintfW(dim, L"%d \x00D7 %d", w, h);
    notice_corner(T(LONG_START_FAILED), dim, at, 4000);
}

/* Called by the capture, which closes when the new controls are ready. */
static bool long_begin_ex(bool horizontal)
{
    long_end(false);
    L.horizontal = horizontal;
    begun++;
    const Shot *sh = (const Shot *)(O + OV_SHOT);
    const RECT *sel = (const RECT *)(O + OV_SEL);
    RECT rc = {sh->vx + sel->left, sh->vy + sel->top, sh->vx + sel->right, sh->vy + sel->bottom};
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    POINT at = {(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
    if (w < 32 || h < 32)
        goto fail;
    MONITORINFO mi = {sizeof mi};
    if (!GetMonitorInfoW(MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST), &mi))
        goto fail;
    L.rc = rc, L.s = dpi_scale_at(at);
    L.screen_w = w, L.screen_h = h;
    L.save = scroll_save_binding();
    L.hover = L.down = -1;
    L.on = true;
    select_auto_target(at);
    L.auto_on = L.target != NULL;
    L.auto_manual = !L.auto_on;
    if (!stitch_start(L.horizontal ? h : w, L.horizontal ? w : h))
        goto fail;

    WNDCLASSW wc = {0};
    wc.lpfnWndProc = long_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = LONG_CLASS;
    RegisterClassW(&wc);
    const RECT *mon = &mi.rcMonitor;
    int t = MAXI(px(2), 2), gap = t + px(6);

    /* the frame: a ring just outside the region */
    L.frame = make(WS_EX_LAYERED | WS_EX_TRANSPARENT, rc.left - t, rc.top - t, w + 2 * t, h + 2 * t);
    if (L.frame) {
        HRGN ring = CreateRectRgn(0, 0, w + 2 * t, h + 2 * t), hole = CreateRectRgn(t, t, t + w, t + h);
        if (!ring || !hole || CombineRgn(ring, ring, hole, RGN_DIFF) == ERROR ||
            !SetWindowRgn(L.frame, ring, FALSE)) {
            DeleteObject(ring);
            DestroyWindow(L.frame);
            L.frame = NULL;
        }
        DeleteObject(hole);
    }
    /* the strip with the long picture: right of the region, else left of it, else none */
    int tw = CLAMPI(w / 5, px(90), px(180)), vx = rc.right + gap;
    if (vx + tw > mon->right)
        vx = rc.left - gap - tw;
    if (!L.horizontal && vx >= mon->left && tw < w) {
        L.tw = tw;
        L.tcap = MINI(h, (int)((int64_t)L.max_rows * tw / w) + 1);
        L.thumb_tags = mem_alloc((size_t)L.tcap * sizeof(int));
        if (L.thumb_tags)
            for (int i = 0; i < L.tcap; ++i)
                L.thumb_tags[i] = INT_MIN;
        L.thumb = mem_alloc((size_t)L.tcap * tw * 4);
        L.view = L.thumb && L.thumb_tags ? make(WS_EX_LAYERED | WS_EX_TRANSPARENT, vx, rc.top, tw, h) : NULL;
        if (!L.view)
            L.tw = 0;
    }
    /* The bar fits the monitor's work area, including when its buttons wrap. */
    int bw, bh;
    RECT work = mi.rcWork;
    if (!bar_layout(work, ocr_there != 0, &bw, &bh))
        goto fail;
    int bx = CLAMPI(rc.right - bw, work.left, work.right - bw), by = rc.bottom + gap;
    if (by + bh > work.bottom)
        by = rc.top - gap - bh >= work.top ? rc.top - gap - bh : rc.bottom - bh - px(6);
    by = CLAMPI(by, work.top, work.bottom - bh);
    L.bar = make(0, bx, by, bw, bh);
    if (!L.bar || !img_create(&L.barimg, bw, bh))
        goto fail;
    if (!SetTimer(L.bar, TIMER_GRAB, 150, NULL))
        goto fail;
    int round = 2; /* DWMWCP_ROUND, Windows 11; ignored before */
    DwmSetWindowAttribute(L.bar, 33, &round, sizeof round);
    hotkeys(true);
    if (L.auto_on && !SetTimer(L.bar, TIMER_AUTO, 800, NULL)) {
        L.auto_on = false;
        L.auto_manual = true;
    }
    long_show(SW_SHOWNOACTIVATE);
    capture_note(END_LONG, NULL, true);
    return true;
fail:
    long_end(false);
    long_start_failed(at, w, h);
    return false;
}

bool long_begin(void) { return long_begin_ex(false); }
bool long_begin_right(void) { return long_begin_ex(true); }
