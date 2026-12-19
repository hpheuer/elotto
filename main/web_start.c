/* POST /start: commits the validated parameters and creates the session task,
 * plus the start form's memory in NVS. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "nvs.h"
#include "sensor.h"
#include "camera.h"
#include "elotto_ota.h"
#include "start_params.h"
#include "web.h"

/* The gap percent of the start being saved; <0 = that start sent none. */
static int s_pref_gap_pct = -1;

/* ── Start-form prefs  ─────────────────────────────────────────
 * NVS ns "elstart". Written only on POST /start?confirm=1 (the web UI).
 * Served as a trailing script on GET / so a reload fills the form. API
 * defaults stay compiled-in: omitting a query key still means the default,
 * not the last UI value. Mode is not stored. */
#define PREF_NS "elstart"

static uint8_t pref_w100(double w)
{
    if (!(w > 0.0)) return 0;
    if (w > 1.0) w = 1.0;
    return (uint8_t)(w * 100.0 + 0.5);
}

static void prefs_save(void)
{
    nvs_handle_t h;
    if (nvs_open(PREF_NS, NVS_READWRITE, &h) != ESP_OK) return;
    uint16_t run10 = (uint16_t)((g_status.run_target_ms + 50) / 100);
    uint16_t mx    = (uint16_t)g_status.runs_cap;
    nvs_set_u16(h, "run10", run10);
    nvs_set_u16(h, "srun10", (uint16_t)((g_status.score_target_ms + 50) / 100));
    nvs_set_u16(h, "maxruns", mx);
    nvs_set_u8(h,  "passes", (uint8_t)g_status.scoring_passes);
    /* The old "wpre" blob is left unread. These replace it. */
    nvs_set_u8(h,  "kdn",   pref_w100(g_status.k_dn));
    nvs_set_u8(h,  "kmau",  pref_w100(g_status.k_mau));
    nvs_set_u8(h,  "kser",  pref_w100(g_status.k_ser));
    nvs_set_u8(h,  "kdisp", pref_w100(g_status.k_disp));
    nvs_set_u8(h,  "kbyt",  pref_w100(g_status.k_byt));
    nvs_set_u8(h,  "ksync", pref_w100(g_status.k_sync));
    nvs_set_u8(h,  "kz",    pref_w100(g_status.k_z));
    nvs_set_u8(h,  "fix",   (uint8_t)g_status.pool_fix);
    if (s_pref_gap_pct >= 0) nvs_set_u8(h, "gappct", (uint8_t)s_pref_gap_pct);
    nvs_commit(h);
    nvs_close(h);
}

void prefs_send(httpd_req_t *req)
{
    nvs_handle_t h;
    if (nvs_open(PREF_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint16_t run10 = 0, srun10 = 0, maxruns = 0;
    uint8_t passes = 0;
    uint8_t kdn = 0xff, kmau = 0xff, kser = 0xff, kdisp = 0xff, kbyt = 0xff, ksync = 0xff,
            kz = 0xff, fix = 0xff, gappct = 0xff;
    bool any = false;
    /* maxruns and passes now have 0 as a real value (scoring-only / continuous),
     * so remember them on presence, not on being non-zero. The old "wpre"
     * blob is not read. */
    bool have_mx = false, have_passes = false;
    if (nvs_get_u16(h, "run10", &run10) == ESP_OK) any = true;
    if (nvs_get_u16(h, "srun10", &srun10) == ESP_OK) any = true;
    if (nvs_get_u16(h, "maxruns", &maxruns) == ESP_OK) { any = true; have_mx = true; }
    if (nvs_get_u8(h,  "passes", &passes) == ESP_OK) { any = true; have_passes = true; }
    if (nvs_get_u8(h,  "kdn",   &kdn) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "kmau",  &kmau) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "kser",  &kser) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "kdisp", &kdisp) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "kbyt",  &kbyt) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "ksync", &ksync) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "kz",    &kz) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "fix",   &fix) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "gappct", &gappct) == ESP_OK) any = true;
    nvs_close(h);
    if (!any) return;

    static char js[1900];   /* httpd serialises handlers */
    int p = 0;
    p += snprintf(js + p, sizeof(js) - p, "<script>(function(){var e;");
    if (run10 > 0)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numRunS');if(e)e.value='%.1f';",
            run10 / 10.0);
    /* No stored scoring time (older NVS) → the field follows the stored ?run=. */
    if (srun10 == 0) srun10 = run10;
    if (srun10 > 0)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numSRunS');if(e)e.value='%.1f';",
            srun10 / 10.0);
    if (have_mx)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numUnlimRuns');if(e)e.value='%u';",
            (unsigned)maxruns);
    if (have_passes)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numPasses');if(e)e.value='%u';",
            (unsigned)passes);
    /* NVS already stores whole percents (pref_w100). The fields show that
       number; doStart divides by 100. 0xff is "not stored". */
    if (kdn != 0xff)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numKdn');if(e)e.value='%u';",
            (unsigned)(kdn > 100 ? 100 : kdn));
    if (kmau != 0xff)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numKmau');if(e)e.value='%u';",
            (unsigned)(kmau > 100 ? 100 : kmau));
    if (kser != 0xff)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numKser');if(e)e.value='%u';",
            (unsigned)(kser > 100 ? 100 : kser));
    if (kdisp != 0xff)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numKdisp');if(e)e.value='%u';",
            (unsigned)(kdisp > 100 ? 100 : kdisp));
    if (kbyt != 0xff)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numKbyt');if(e)e.value='%u';",
            (unsigned)(kbyt > 100 ? 100 : kbyt));
    if (ksync != 0xff)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numKsync');if(e)e.value='%u';",
            (unsigned)(ksync > 100 ? 100 : ksync));
    if (kz != 0xff)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numKz');if(e)e.value='%u';",
            (unsigned)(kz > 100 ? 100 : kz));
    if (fix != 0xff)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numFix');if(e)e.value='%u';",
            (unsigned)(fix > 6 ? 0 : fix));
    if (gappct != 0xff)
        p += snprintf(js + p, sizeof(js) - p,
            "e=document.getElementById('numGapPct');if(e)e.value='%u';",
            (unsigned)(gappct > GAP_PCT_MAX ? GAP_PCT_MAX : gappct));
    p += snprintf(js + p, sizeof(js) - p, "paintFormula();unlimHint();})();</script>");
    if (p > 0 && p < (int)sizeof(js))
        elotto_chunk(req, js, p);
}

/* ── /start POST ──────────────────────────────────────────────────── */
/* Refuses with 409 while a session runs, rather than answering "ok" and doing
 * nothing. Same contract as /update. */
static esp_err_t start_refuse(httpd_req_t *req, const char *msg)
{
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_sendstr(req, msg);
    return ESP_OK;
}

/* Fields /start writes. Restored if the session task cannot be created, so a
 * 500 cannot relabel the finished session. */
typedef struct {
    ElottoMode   mode;
    int          runs_total;
    bool         unlimited;
    int          runs_cap;
    int          scoring_passes;
    int          run_target_ms;
    int          gap_ms;
    int          run_segments;
    int          score_target_ms, score_gap_ms, score_segments;
    int          cal_budget_ms;
    double       k_dn, k_mau, k_ser, k_disp, k_byt, k_sync, k_z;
    int          pool_fix;
    ElottoState  state;
} StartSnap;

static void start_snap_save(StartSnap *s)
{
    s->mode          = g_status.mode;
    s->runs_total    = g_status.runs_total;
    s->unlimited     = g_status.unlimited;
    s->runs_cap      = g_status.runs_cap;
    s->scoring_passes = g_status.scoring_passes;
    s->run_target_ms = g_status.run_target_ms;
    s->gap_ms        = g_status.gap_ms;
    s->run_segments  = g_status.run_segments;
    s->score_target_ms = g_status.score_target_ms;
    s->score_gap_ms    = g_status.score_gap_ms;
    s->score_segments  = g_status.score_segments;
    s->cal_budget_ms = g_status.cal_budget_ms;
    s->k_dn          = g_status.k_dn;
    s->k_mau         = g_status.k_mau;
    s->k_ser         = g_status.k_ser;
    s->k_disp        = g_status.k_disp;
    s->k_byt         = g_status.k_byt;
    s->k_sync        = g_status.k_sync;
    s->k_z           = g_status.k_z;
    s->pool_fix      = g_status.pool_fix;
    s->state         = g_status.state;
}

static void start_snap_restore(const StartSnap *s)
{
    g_status.mode          = s->mode;
    g_status.runs_total    = s->runs_total;
    g_status.unlimited     = s->unlimited;
    g_status.runs_cap      = s->runs_cap;
    g_status.scoring_passes = s->scoring_passes;
    g_status.run_target_ms = s->run_target_ms;
    g_status.gap_ms        = s->gap_ms;
    g_status.run_segments  = s->run_segments;
    g_status.score_target_ms = s->score_target_ms;
    g_status.score_gap_ms    = s->score_gap_ms;
    g_status.score_segments  = s->score_segments;
    g_status.cal_budget_ms = s->cal_budget_ms;
    g_status.k_dn          = s->k_dn;
    g_status.k_mau         = s->k_mau;
    g_status.k_ser         = s->k_ser;
    g_status.k_disp        = s->k_disp;
    g_status.k_byt         = s->k_byt;
    g_status.k_sync        = s->k_sync;
    g_status.k_z           = s->k_z;
    g_status.pool_fix      = s->pool_fix;
    g_status.state         = s->state;
}

esp_err_t start_handler(httpd_req_t *req)
{
    if (!origin_ok(req)) return ESP_OK;
    if (g_status.state == ELOTTO_RUNNING) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "session already running -- abort it first");
        return ESP_OK;
    }
    {
        /* ⚠ NOTHING in g_status is written until every parameter has validated.
         * Every refusal below is a 400, and a 400 must leave the FINISHED
         * session alone: /status still describes it, and rewriting the
         * Z* weights there would relabel what the page shows about it. Parse
         * into locals, commit once at the end. */
        StartReq parsed;
        char     err[256];
        char qry[256] = "";
        esp_err_t qe = httpd_req_get_url_query_str(req, qry, sizeof(qry));
        /* ⚠ A query longer than the buffer must NOT read as "no query at all". */
        if (qe == ESP_ERR_HTTPD_RESULT_TRUNC)
            return start_refuse(req,
                "query string too long -- /start takes at most 255 characters");
        if (!start_params_parse(qe == ESP_OK ? qry : "", &parsed, err, sizeof(err)))
            return start_refuse(req, err);

        /* ── COMMIT. No 400 past here. A 500 restores the snapshot so /status
         * of the finished session stays labelled. RUNNING is
         * claimed BEFORE the task exists so a second /start hits 409. */
        StartSnap snap;
        start_snap_save(&snap);
        g_status.mode           = parsed.mode;
        g_status.runs_total     = 0;
        g_status.unlimited      = true;
        g_status.runs_cap       = parsed.runs_cap;
        g_status.scoring_passes = parsed.passes;
        g_status.run_target_ms  = parsed.run_ms;
        g_status.gap_ms         = parsed.gap_ms;
        g_status.run_segments   = parsed.segments;
        g_status.score_target_ms = parsed.srun_ms;
        g_status.score_gap_ms   = parsed.sgap_ms;
        g_status.score_segments = parsed.ssegments;
        g_status.cal_budget_ms  = parsed.cal_ms;
        g_status.fake_pool      = parsed.fake_pool;
        g_status.k_dn           = parsed.k_dn;
        g_status.k_mau          = parsed.k_mau;
        g_status.k_ser          = parsed.k_ser;
        g_status.k_disp         = parsed.k_disp;
        g_status.k_byt          = parsed.k_byt;
        g_status.k_sync         = parsed.k_sync;
        g_status.k_z            = parsed.k_z;
        g_status.pool_fix       = parsed.fix;
        /* Cleared HERE, before RUNNING, and nowhere in the session task: an
         * /abort or /pause that arrives while the task is starting must hold. */
        g_status.abort_requested = false;
        g_status.paused          = false;
        g_status.state          = ELOTTO_RUNNING;
        /* PINNED to the core the extraction task is NOT on. See
         * ELOTTO_CAM_CONSUMER_CORE in camera.h. */
        if (xTaskCreatePinnedToCore(elotto_task, "elotto", ELOTTO_TASK_STACK, NULL, 5, NULL,
                                    ELOTTO_CAM_CONSUMER_CORE) != pdPASS) {
            start_snap_restore(&snap);
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_sendstr(req, "no heap for the session task");
            return ESP_OK;
        }
        /* After the task exists, because prefs_save() reads g_status and a
         * 500 must not have written NVS. */
        if (parsed.from_form) {
            s_pref_gap_pct = parsed.gap_pct;
            prefs_save();
        }
    }
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}
