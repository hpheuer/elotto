/* The per-window log behind GET /camlog. */
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "camera.h"
#include "elotto_ota.h"   /* elotto_chunk() */
#include "camera_int.h"

static const char *TAG_CAM = "cam";

/* ── The per-window log  ──────────────────────────────────────────
 *
 * See camera.h for why this is here rather than on the master. The ring itself
 * is internal RAM, not PSRAM: 512 * 76 B = 39 KB, and it is written from the
 * consumer once per window and read from the HTTP task — both of which would
 * rather not take a PSRAM stall on a path that already owns the statistics lock. It is
 * allocated lazily on the first push so a node that never measures never pays
 * for it, and a failed allocation degrades to "no log", never to a crash. */
typedef struct {
    uint32_t t_ms;        /* node uptime when the window was pushed */
    uint32_t tag;         /* caller's label; 0 = no item (a scoring run) */
    uint32_t ses;         /* session ordinal at the push; see new_session */
    float    wsig;        /* per-window sigma */
    int32_t  wn;          /* mini-runs behind wsig; 0 = below WIN_SIGMA_MIN_N */
    float    rsig, rbias; /* LSB sigma/bias, cumulative since the sweep */
    float    sig, bias;   /* likewise cumulative */
    float    px;          /* mean pixel level -- a light leak shows here */
    float    ac1;         /* lag-1 autocorrelation, cumulative since the sweep */
    float    zdiff;       /* zero-diff fraction */
    float    mau;         /* Maurer universal-test z of THIS window, NaN = none */
    float    acz[4];      /* lag-1..4 bit agreement z of THIS window, NaN = none */
    float    bchi;        /* byte χ² z of THIS window, NaN = none */
} cam_winlog_t;

/* The serial statistics handed over for the window about to be pushed, and
 * their session record: the ring forgets a window after CAM_WINLOG_N pushes,
 * this does not. Index 0..3 = lag 1..4, 4 = bchi. */
#define CAM_SER_N 5
static float s_ser_now[CAM_SER_N] = { NAN, NAN, NAN, NAN, NAN };
static struct {
    uint32_t n;                  /* windows that carried a value */
    uint32_t hit[CAM_SER_N];     /* of those, |z| > 3 */
    float    max[CAM_SER_N];     /* the largest |z|, signed */
    uint32_t tag[CAM_SER_N];     /* and the window it came from */
} s_serstat;

void camera_winlog_set_serial(const float acz[4], float bchi)
{
    for (int i = 0; i < 4; i++) s_ser_now[i] = acz[i];
    s_ser_now[4] = bchi;
}

static cam_winlog_t *s_winlog;
static uint32_t      s_winlog_head;    /* next slot to write */
static uint32_t      s_winlog_n;       /* entries held, <= CAM_WINLOG_N */
static uint32_t      s_winlog_dropped; /* entries overwritten since boot */
/* Starts at 1, not 0: an entry pushed before anyone declared a session (a bare
 * /camtest, a manual sweep) is still a real window and must not be tagged with
 * the same value a "no session yet" reader would treat as missing. */
static uint32_t      s_winlog_ses = 1;

void camera_winlog_new_session(void)
{
    /* No lock and no wipe. It is a single 32-bit store that only ever
     * increases, read by pushes on one task and by the HTTP task; the worst a
     * race can do is stamp one window with the previous ordinal, which is
     * exactly as informative at a boundary. */
    s_winlog_ses++;
}

void camera_winlog_reset_record(void)
{
    if (!cam_lock()) return;
    memset(&s_serstat, 0, sizeof(s_serstat));
    cam_unlock();
}

void camera_winlog_push(uint32_t tag, double mau, const camera_stats_t *cs)
{
    if (!cs) return;
    if (!cam_lock()) return;
    if (!s_winlog) {
        /* calloc, not malloc: a partially written ring read by /camlog before
         * the first push completes would serve uninitialised floats as camera
         * statistics. */
        s_winlog = calloc(CAM_WINLOG_N, sizeof(cam_winlog_t));
        if (!s_winlog) {
            cam_unlock();
            ESP_LOGW(TAG_CAM, "winlog: %d entries would not allocate -- log off",
                     CAM_WINLOG_N);
            return;
        }
    }
    cam_winlog_t *e = &s_winlog[s_winlog_head];
    e->t_ms  = (uint32_t)(esp_timer_get_time() / 1000);
    e->tag   = tag;
    e->ses   = s_winlog_ses;
    e->wsig  = (float)cs->win_sigma;
    e->wn    = cs->win_sigma_samples;
    e->rsig  = (float)cs->raw_sigma;
    e->rbias = (float)cs->raw_bias;
    e->sig   = (float)cs->sigma;
    e->bias  = (float)cs->bias;
    e->px    = (float)cs->mean_pixel_level;
    e->ac1   = cam_has_autocorr() ? (float)cs->autocorr_lag[0] : NAN;
    e->zdiff = (float)cs->zero_diff_frac;
    e->mau   = (float)mau;
    bool any = false;
    for (int i = 0; i < CAM_SER_N; i++) {
        float v = s_ser_now[i];
        s_ser_now[i] = NAN;                 /* one window, one use */
        if (i < 4) e->acz[i] = v; else e->bchi = v;
        if (!isfinite((double)v)) continue;
        any = true;
        if (fabsf(v) > 3.0f) s_serstat.hit[i]++;
        if (fabsf(v) > fabsf(s_serstat.max[i])) { s_serstat.max[i] = v; s_serstat.tag[i] = tag; }
    }
    if (any) s_serstat.n++;
    s_winlog_head = (s_winlog_head + 1) % CAM_WINLOG_N;
    if (s_winlog_n < CAM_WINLOG_N) s_winlog_n++;
    else                           s_winlog_dropped++;
    cam_unlock();
}

esp_err_t camera_winlog_send_json(void *httpd_req)
{
    httpd_req_t *req = (httpd_req_t *)httpd_req;
    char buf[512];

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (!s_winlog || s_winlog_n == 0 || !cam_lock()) {
        snprintf(buf, sizeof(buf),
                 "{\"n\":0,\"dropped\":0,\"cap\":%d,\"ses\":%lu,"
                 "\"rec\":{\"n\":0,\"hit\":[0,0,0,0,0],\"max\":[0.00,0.00,0.00,0.00,0.00],"
                 "\"tag\":[0,0,0,0,0]},\"win\":[]}",
                 CAM_WINLOG_N, (unsigned long)s_winlog_ses);
        httpd_resp_sendstr(req, buf);
        return ESP_OK;
    }

    /* Snapshot the indices under the lock, then serialise outside it: chunked
     * sends block on the socket, and holding the lock across a TCP write would
     * stall the capture task's publish_stats() for as long as the client takes
     * to read. A push during the send overwrites the oldest entry, which shows
     * up as a `dropped` that moved -- honest, and better than a stalled sensor. */
    uint32_t n = s_winlog_n, head = s_winlog_head, drop = s_winlog_dropped;
    typeof(s_serstat) ss = s_serstat;
    cam_unlock();

    int len = snprintf(buf, sizeof(buf),
        "{\"n\":%lu,\"dropped\":%lu,\"cap\":%d,\"ses\":%lu,"
        "\"rec\":{\"n\":%lu,\"hit\":[%lu,%lu,%lu,%lu,%lu],"
        "\"max\":[%.2f,%.2f,%.2f,%.2f,%.2f],\"tag\":[%lu,%lu,%lu,%lu,%lu]},\"win\":[",
        (unsigned long)n, (unsigned long)drop, CAM_WINLOG_N,
        (unsigned long)s_winlog_ses, (unsigned long)ss.n,
        (unsigned long)ss.hit[0], (unsigned long)ss.hit[1], (unsigned long)ss.hit[2],
        (unsigned long)ss.hit[3], (unsigned long)ss.hit[4],
        (double)ss.max[0], (double)ss.max[1], (double)ss.max[2],
        (double)ss.max[3], (double)ss.max[4],
        (unsigned long)ss.tag[0], (unsigned long)ss.tag[1], (unsigned long)ss.tag[2],
        (unsigned long)ss.tag[3], (unsigned long)ss.tag[4]);
    elotto_chunk_buf(req, buf, len, sizeof(buf));

    /* Oldest first: head is the next slot to write, so the oldest of n entries
     * sits n back from it. */
    uint32_t start = (head + CAM_WINLOG_N - n) % CAM_WINLOG_N;
    for (uint32_t i = 0; i < n; i++) {
        if (req->user_ctx == ELOTTO_SEND_FAILED) break;
        cam_winlog_t e;
        if (!cam_lock()) break;
        e = s_winlog[(start + i) % CAM_WINLOG_N];
        cam_unlock();
        /* `wlo`: wsig more than 3 SE BELOW 1, SE = 1/√(2(wn−1)). Negative
         * serial correlation shrinks the mini-run spread, and nothing else in
         * the project looks downward — soft-down and the sweep gate are
         * one-sided. A flag to read, never an exclusion. */
        int wlo = (e.wn > 1) &&
                  (double)e.wsig < 1.0 - 3.0 / sqrt(2.0 * (double)(e.wn - 1));
        char mau[16], ac1[16];
        if (isfinite((double)e.mau)) snprintf(mau, sizeof(mau), "%.3f", (double)e.mau);
        else                         snprintf(mau, sizeof(mau), "null");
        if (isfinite((double)e.ac1)) snprintf(ac1, sizeof(ac1), "%.4f", (double)e.ac1);
        else                         snprintf(ac1, sizeof(ac1), "null");
        /* acz[4] and bchi, each null when the window carried none. */
        char ser[80];
        int  sp = 0;
        for (int k = 0; k < CAM_SER_N; k++) {
            float v = k < 4 ? e.acz[k] : e.bchi;
            const char *pre = k == 0 ? "\"acz\":[" : k == 4 ? "],\"bchi\":" : ",";
            if (isfinite((double)v)) {
                if (v > 9999.0f)  v = 9999.0f;     /* keeps `ser` inside its buffer */
                if (v < -9999.0f) v = -9999.0f;
                sp += snprintf(ser + sp, sizeof(ser) - (size_t)sp, "%s%.2f", pre, (double)v);
            } else {
                sp += snprintf(ser + sp, sizeof(ser) - (size_t)sp, "%snull", pre);
            }
        }
        len = snprintf(buf, sizeof(buf),
            "%s{\"ses\":%lu,\"t_ms\":%lu,\"tag\":%lu,\"wsig\":%.4f,\"wn\":%ld,"
            "\"wlo\":%d,\"mau\":%s,%s,"
            "\"rsig\":%.4f,\"rbias\":%.6f,\"sig\":%.4f,\"bias\":%.6f,"
            "\"px\":%.2f,\"ac1\":%s,\"zdiff\":%.4f}",
            i ? "," : "", (unsigned long)e.ses,
            (unsigned long)e.t_ms, (unsigned long)e.tag,
            (double)e.wsig, (long)e.wn, wlo,
            mau, ser,
            (double)e.rsig, (double)e.rbias,
            (double)e.sig, (double)e.bias, (double)e.px, ac1,
            (double)e.zdiff);
        elotto_chunk_buf(req, buf, len, sizeof(buf));
    }
    elotto_chunk(req, "]}", 2);
    return elotto_chunk_end(req);
}
