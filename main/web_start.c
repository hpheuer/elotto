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
#include "pool.h"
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
    uint16_t run10 = (uint16_t)((g_cfg.run_target_ms + 50) / 100);
    uint16_t mx    = (uint16_t)g_cfg.runs_cap;
    nvs_set_u16(h, "run10", run10);
    nvs_set_u16(h, "srun10", (uint16_t)((g_cfg.score_target_ms + 50) / 100));
    nvs_set_u16(h, "maxruns", mx);
    nvs_set_u8(h,  "passes", (uint8_t)g_cfg.scoring_passes);
    nvs_set_u8(h,  "mpasses", (uint8_t)g_cfg.meas_passes);
    /* The old "wpre" blob is left unread. These replace it. */
    nvs_set_u8(h,  "lam",   pref_w100(g_cfg.lam));
    nvs_set_u8(h,  "kmau",  pref_w100(g_cfg.k_mau));
    nvs_set_u8(h,  "kser",  pref_w100(g_cfg.k_ser));
    nvs_set_u8(h,  "kdisp", pref_w100(g_cfg.k_disp));
    nvs_set_u8(h,  "kbyt",  pref_w100(g_cfg.k_byt));
    nvs_set_u8(h,  "ksync", pref_w100(g_cfg.k_sync));
    nvs_set_u8(h,  "kz",    pref_w100(g_cfg.k_z));
    nvs_set_u8(h,  "fix",   (uint8_t)g_cfg.pool_fix);
    if (s_pref_gap_pct >= 0) nvs_set_u8(h, "gappct", (uint8_t)s_pref_gap_pct);
    nvs_commit(h);
    nvs_close(h);
}

void prefs_send(httpd_req_t *req)
{
    nvs_handle_t h;
    if (nvs_open(PREF_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint16_t run10 = 0, srun10 = 0, maxruns = 0;
    uint8_t passes = 0, mpasses = 0;
    uint8_t lam = 0xff, kmau = 0xff, kser = 0xff, kdisp = 0xff, kbyt = 0xff, ksync = 0xff,
            kz = 0xff, fix = 0xff, gappct = 0xff;
    bool any = false;
    /* maxruns, passes and mpasses have 0 as a real value (scoring-only / continuous),
     * so remember them on presence, not on being non-zero. The old "wpre"
     * blob is not read. */
    bool have_mx = false, have_passes = false, have_mpasses = false;
    if (nvs_get_u16(h, "run10", &run10) == ESP_OK) any = true;
    if (nvs_get_u16(h, "srun10", &srun10) == ESP_OK) any = true;
    if (nvs_get_u16(h, "maxruns", &maxruns) == ESP_OK) { any = true; have_mx = true; }
    if (nvs_get_u8(h,  "passes", &passes) == ESP_OK) { any = true; have_passes = true; }
    if (nvs_get_u8(h,  "mpasses", &mpasses) == ESP_OK) { any = true; have_mpasses = true; }
    if (nvs_get_u8(h,  "lam",   &lam) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "kmau",  &kmau) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "kser",  &kser) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "kdisp", &kdisp) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "kbyt",  &kbyt) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "ksync", &ksync) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "kz",    &kz) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "fix",   &fix) == ESP_OK) any = true;
    if (nvs_get_u8(h,  "gappct", &gappct) == ESP_OK) any = true;
    nvs_close(h);
    /* Weights stored without a λ belong to the key before R: the form opens on
     * its defaults instead. */
    if (lam == 0xff) kmau = kser = kdisp = kbyt = ksync = kz = 0xff;
    if (!any) return;

    static char js[1900];   /* httpd serialises handlers */
    int p = 0;
#define JS_ADD(...) do { \
    if (p < (int)sizeof(js) - 1) { \
        int _n = snprintf(js + p, sizeof(js) - (size_t)p, __VA_ARGS__); \
        if (_n > 0) p = (p + _n < (int)sizeof(js)) ? p + _n : (int)sizeof(js) - 1; \
    } \
} while (0)
    JS_ADD("<script>(function(){var e;");
    if (run10 > 0)
        JS_ADD("e=document.getElementById('numRunS');if(e)e.value='%.1f';",
               run10 / 10.0);
    /* No stored scoring time (older NVS) → the field follows the stored ?run=. */
    if (srun10 == 0) srun10 = run10;
    if (srun10 > 0)
        JS_ADD("e=document.getElementById('numSRunS');if(e)e.value='%.1f';",
               srun10 / 10.0);
    if (have_mx)
        JS_ADD("e=document.getElementById('numUnlimRuns');if(e)e.value='%u';",
               (unsigned)maxruns);
    if (have_passes)
        JS_ADD("e=document.getElementById('numPasses');if(e)e.value='%u';",
               (unsigned)passes);
    if (have_mpasses)
        JS_ADD("e=document.getElementById('numMPasses');if(e)e.value='%u';",
               (unsigned)mpasses);
    if (lam != 0xff)
        JS_ADD("e=document.getElementById('numLam');if(e)e.value='%u';",
               (unsigned)(lam > 100 ? 100 : lam));
    if (kmau != 0xff)
        JS_ADD("e=document.getElementById('numKmau');if(e)e.value='%u';",
               (unsigned)(kmau > 100 ? 100 : kmau));
    if (kser != 0xff)
        JS_ADD("e=document.getElementById('numKser');if(e)e.value='%u';",
               (unsigned)(kser > 100 ? 100 : kser));
    if (kdisp != 0xff)
        JS_ADD("e=document.getElementById('numKdisp');if(e)e.value='%u';",
               (unsigned)(kdisp > 100 ? 100 : kdisp));
    if (kbyt != 0xff)
        JS_ADD("e=document.getElementById('numKbyt');if(e)e.value='%u';",
               (unsigned)(kbyt > 100 ? 100 : kbyt));
    if (ksync != 0xff)
        JS_ADD("e=document.getElementById('numKsync');if(e)e.value='%u';",
               (unsigned)(ksync > 100 ? 100 : ksync));
    if (kz != 0xff)
        JS_ADD("e=document.getElementById('numKz');if(e)e.value='%u';",
               (unsigned)(kz > 100 ? 100 : kz));
    if (fix != 0xff)
        JS_ADD("e=document.getElementById('numFix');if(e)e.value='%u';",
               (unsigned)(fix > 6 ? 0 : fix));
    if (gappct != 0xff)
        JS_ADD("e=document.getElementById('numGapPct');if(e)e.value='%u';",
               (unsigned)(gappct > GAP_PCT_MAX ? GAP_PCT_MAX : gappct));
    JS_ADD("paintFormula();unlimHint();})();</script>");
#undef JS_ADD
    if (p > 0 && p < (int)sizeof(js) - 1)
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

esp_err_t start_handler(httpd_req_t *req)
{
    if (!origin_ok(req)) return ESP_OK;
    if (elotto_ota_updating()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "firmware update in progress");
        return ESP_OK;
    }
    if (g_ctl.state == ELOTTO_RUNNING ||
        __atomic_load_n(&g_ctl.task_alive, __ATOMIC_ACQUIRE)) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "session already running -- abort it first");
        return ESP_OK;
    }
    {
        /* ⚠ NOTHING published is written until every parameter has validated.
         * Every refusal below is a 400, and a 400 must leave the FINISHED
         * session alone: /status still describes it, and rewriting the
         * R weights there would relabel what the page shows about it. Parse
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
        const SessionCfg  old_cfg   = g_cfg;
        const RunStatus   old_run   = g_run;
        const ElottoState old_state = g_ctl.state;
        const ElottoPhase old_phase = g_ctl.phase;
        g_cfg.mode           = parsed.mode;
        g_cfg.unlimited      = true;
        g_cfg.runs_cap       = parsed.runs_cap;
        g_cfg.scoring_passes = parsed.passes;
        g_cfg.meas_passes    = parsed.mpasses;
        g_cfg.run_target_ms  = parsed.run_ms;
        g_cfg.gap_ms         = parsed.gap_ms;
        g_cfg.run_segments   = parsed.segments;
        g_cfg.score_target_ms = parsed.srun_ms;
        g_cfg.score_gap_ms   = parsed.sgap_ms;
        g_cfg.score_segments = parsed.ssegments;
        g_cfg.cal_budget_ms  = parsed.cal_ms;
        g_cfg.fake_pool      = parsed.fake_pool;
        g_cfg.lam            = parsed.lam;
        g_cfg.k_mau          = parsed.k_mau;
        g_cfg.k_ser          = parsed.k_ser;
        g_cfg.k_disp         = parsed.k_disp;
        g_cfg.k_byt          = parsed.k_byt;
        g_cfg.k_sync         = parsed.k_sync;
        g_cfg.k_z            = parsed.k_z;
        g_cfg.pool_fix       = parsed.fix;
        /* Withdraw the previous pool and clear live progress before claiming
         * RUNNING so /status never serves stale previous-session progress/pool
         * while elotto_task starts up. */
        pool_withdraw();
        g_run.runs_total      = 0;
        g_run.items_done      = 0;
        g_run.round           = 0;
        g_run.round_base      = 0;
        g_run.round_item_base = 0;
        g_run.round_total     = 0;
        g_run.round_start_ms  = 0;
        g_run.scoring_done    = 0;
        g_run.scoring_total   = 0;
        g_run.scoring_pass    = 0;
        g_run.scoring_euro    = 0;
        g_run.meas_pass       = 0;
        g_run.scoring_start_ms = 0;
        g_run.elapsed_ms      = 0;
        /* Cleared HERE, before RUNNING, and nowhere in the session task: an
         * /abort or /pause that arrives while the task is starting must hold. */
        g_ctl.abort_requested = false;
        g_ctl.paused          = false;
        g_ctl.noise_stalled   = false;
        g_ctl.fault[0]        = '\0';
        g_ctl.phase           = PHASE_CALIBRATE;
        __atomic_store_n(&g_ctl.task_alive, true, __ATOMIC_RELEASE);
        g_ctl.state           = ELOTTO_RUNNING;
        /* PINNED to the core the extraction task is NOT on. See
         * ELOTTO_CAM_CONSUMER_CORE in camera.h. */
        if (xTaskCreatePinnedToCore(elotto_task, "elotto", ELOTTO_TASK_STACK, NULL, 5, NULL,
                                    ELOTTO_CAM_CONSUMER_CORE) != pdPASS) {
            g_cfg        = old_cfg;
            g_run        = old_run;
            g_ctl.phase  = old_phase;
            g_ctl.state  = old_state;
            __atomic_store_n(&g_ctl.task_alive, false, __ATOMIC_RELEASE);
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_sendstr(req, "no heap for the session task");
            return ESP_OK;
        }
        /* After the task exists, because prefs_save() reads g_cfg and a
         * 500 must not have written NVS. */
        if (parsed.from_form) {
            s_pref_gap_pct = parsed.gap_pct;
            prefs_save();
        }
    }
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}
