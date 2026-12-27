/* The exposure sweep: ladder, gates, selection, and its GET /calibrate table. */
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "camera.h"
#include "elotto_ota.h"   /* elotto_chunk() */
#include "camera_int.h"

static const char *TAG_CAM = "cam";

/* ── The sweep ─────────────────────────────────────────────────────────────
 *
 * Exposure ladder, in sensor line units (the integer part of regs
 * 0x3500-0x3502). Geometric, spanning BOTH sides of the power-on default (16),
 * so the downward rungs are the control, not padding.
 *
 * Capped at 512 lines: past roughly the frame's own line count the sensor
 * stretches the frame instead of just integrating longer, and frame time is
 * what pays for the bit rate. */
static const uint32_t s_cal_ladder[] = { 4, 8, 16, 32, 64, 128, 256, 512 };
#define CAL_LADDER_N  (sizeof(s_cal_ladder) / sizeof(s_cal_ladder[0]))
/* IMX219: same number of rungs, shifted up. Its 1640x1232 mode runs
 * VTS 1763 lines at 18,9 us per line (33 ms, 30 fps), so exposure up to ~1759
 * lines costs no frame rate. At gain 232 (its maximum) it needs the long end:
 * 4 and 8 lines read black. */
static const uint32_t s_cal_ladder_imx[] = { 16, 32, 64, 128, 256, 512, 1024, 1600 };
_Static_assert(sizeof(s_cal_ladder_imx) == sizeof(s_cal_ladder),
               "both ladders split the sweep budget into the same slices");

/* Hard gates. Quality first; rate is only the tie-break among candidates that
 * pass. */
#define CAL_BIAS_TOL        1e-3
#define CAL_AUTOC_TOL       0.03   /* LSB */
/* A window has to be long enough that the gate tests the SETTING and not the
 * sampling error of the window: SE(bias) = 0.5/sqrt(bits), so 2 Mbit gives
 * 3.5e-4 against a 1e-3 gate — about 3 sigma of headroom — and the 8 Mbit target
 * takes that to 1.8e-4 whenever the slice allows. A candidate too slow to reach
 * the minimum inside its slice is rejected as unmeasurable rather than scored on
 * numbers that cannot support the decision. */
#define CAL_MIN_BITS        2000000ULL
#define CAL_TARGET_BITS     8000000ULL
#define CAL_MIN_MINIRUNS    200
/* Mean-pixel ceiling — PUBLISH ONLY. The constant stays as a reading
 * aid on /calibrate; cal_gate() no longer ORs it. */
#define CAL_MAX_MEAN_PX     100.0
/* ── The DARK end of the ladder ────────────────────────────────────────────
 * The bottom rungs read too few distinct levels: pixel differences come back
 * exactly ZERO, and a zero difference has a deterministic LSB, so those rungs
 * are a partly frozen source.
 *
 * Both gates are cut below the lowest rung that behaves and above the highest
 * that does not, and they are deliberately redundant -- mean_px is the
 * physical quantity, zero_diff is the mechanism, and a rung has to clear both. */
#define CAL_MIN_MEAN_PX       5.0
#define CAL_MAX_ZERO_DIFF     0.125
/* ── What the bias gate is actually protecting ─────────────────────────────
 * A bias b turns into a per-run z offset proportional to sqrt(nseg), so the
 * bar is stated as a z offset and converted with the segment count the
 * session will run (camera_cal_set_z_scale). Two limits keep it honest:
 *
 *  - never TIGHTER than CAL_BIAS_SE_K sigma of the window's OWN sampling
 *    error (SE(bias) = 0,5/sqrt(bits)): a gate below its own noise floor
 *    rejects at random. ⚠ The bias gate is NOISE-LIMITED, not tight: the way
 *    to change that is more bits per rung, not a smaller number here.
 *  - never LOOSER than CAL_BIAS_TOL, so this can only ever tighten the gate.
 *
 * Both limits are reported per step, so a sweep says which one bound it. */
#define CAL_MAX_Z_OFFSET      1.0
#define CAL_BIAS_SE_K         3.0
/* ── Bias selection ────────────────────────────────────────────────────────
 * Selection is on |raw_bias−0,5|, never a gate.
 * ⛔ There is NO absolute bar on the raw bias: it is NON-STATIONARY on the
 * timescale of a session, so an absolute bar certified a healthy node empty.
 * What is stable is its SHAPE across the ladder, so it SELECTS and it does not
 * GATE.
 * The LSB bias bar stays the gate: toothless but bounded, and it cannot blank
 * a node. */
/* Standard errors of the CHALLENGER's own measurement that it must beat the
 * incumbent by before the rung is changed. 3 is the same "outside its own
 * noise" convention CAL_BIAS_SE_K uses.
 * ⚠ Raising this makes the array slower to follow a sensor that is actually
 * drifting, which is the failure mode on the other side. */
#define CAL_KEEP_MARGIN_K     3.0
/* ── The dispersion gate ────────────────────────────────────────────────────
 * ⛔ RELATIVE, not absolute: the raw dispersion moves with the front end's
 * operating point, so only its SHAPE across the ladder is stable, and an
 * absolute bar would blank a healthy node.
 *
 * The bar is CAL_RAW_SIGMA_K times the lowest raw_sigma among the rungs that
 * cleared every other gate — the node's own best front end, this sweep. It
 * travels with the level and, by construction, can never reject the rung it is
 * computed from: certifying-empty is impossible.
 *
 * ⚠ ONE-SIDED. A two-sided |σ−1| bar treats under-dispersed and
 * over-dispersed streams the same. The raw stream is not symmetric: every
 * physical failure — clumped zeros at the dark end, correlated structure at
 * the bright one — inflates it.
 * ⚠ This is the ONLY dispersion gate: there is one stream. */
#define CAL_RAW_SIGMA_K       1.35
/* Between two rungs of the sweep: 4 more pairs on top, as margin for the
 * sensor to apply the new exposure before the rung is scored. The ~1 min
 * drift after a rung change moves the bias, not the dispersion the sweep
 * selects on, and is handled by the settle pause after the sweep. */
#define CAL_STEP_SETTLE_PAIRS (CAL_SETTLE_PAIRS + 4)

/* z per unit of bias for the session's run length; 0 = fixed bar. */
static double s_cal_z_scale = 0.0;

void camera_cal_set_z_scale(double z_per_bias)
{
    s_cal_z_scale = (z_per_bias > 0.0) ? z_per_bias : 0.0;
}

/* The LSB bias bar for ONE window. Publish/audit only — cal_gate() no longer
 * fails on it; selection is |raw_bias−0,5|. */
static double cal_bias_bar(uint64_t bits)
{
    if (s_cal_z_scale <= 0.0 || bits == 0) return CAL_BIAS_TOL;
    double bar = CAL_MAX_Z_OFFSET / s_cal_z_scale;
    double se  = 0.5 / sqrt((double)bits);
    if (bar < CAL_BIAS_SE_K * se) bar = CAL_BIAS_SE_K * se;  // never below its own noise
    if (bar > CAL_BIAS_TOL)       bar = CAL_BIAS_TOL;        // never looser than before
    return bar;
}

/* ── The selection key and its noise ──────────────────────────────────────
 * ⛔ The key is the STREAM DISPERSION `raw_sigma`, not the bias. Lower is a
 * better rung. The bias is still measured, published per rung and in `/loops`,
 * and it still gates nothing.
 *
 * cal_key_se() is that key's own standard error. For a sample σ over m
 * mini-runs it is σ/sqrt(2(m−1)) — so the hysteresis margin scales with the
 * measurement, and a longer sweep window makes the rule pickier by itself.
 *
 * ⚠ What this trades away, and how it would show: a rung with a larger bias
 * carries a larger per-block offset for the centring to remove, and if that
 * bias wanders WITHIN a block the residual after centring is larger too. If
 * block σ gets WORSE after this change rather than better, the bias was doing
 * work this reasoning does not credit it with — replay against `/loops`. */
static bool cal_key_is_raw(const camera_cal_step_t *s)
{
    return s->raw_bits > 0 && s->raw_sigma > 0.0;
}

static double cal_key(const camera_cal_step_t *s)
{
    return cal_key_is_raw(s) ? s->raw_sigma : s->sigma;
}

static double cal_key_se(const camera_cal_step_t *s)
{
    double k = cal_key(s);
    int    m = cal_key_is_raw(s) ? s->raw_minirun_n : s->minirun_n;
    if (!(k > 0.0) || m < 2) return k > 0.0 ? k : 1.0;   /* unmeasurable: never decisive */
    return k / sqrt(2.0 * (double)(m - 1));
}

static uint32_t cal_gate(const camera_cal_step_t *s)
{
    uint32_t f = 0;
    if (s->bits < CAL_MIN_BITS || s->minirun_n < CAL_MIN_MINIRUNS) f |= CAM_CAL_FAIL_BITS;
    /* ⛔ The bias gates nothing and selects nothing. σ selects;
     * autocorr / dark / zero_diff / stuck / bits reject. cal_bias_bar() and
     * CAL_MAX_MEAN_PX are computed for /calibrate readability only. */
    if (s->autocorr_max >= CAL_AUTOC_TOL)       f |= CAM_CAL_FAIL_AUTOC;
    /* LSB σ is not ~1; RSIG is the dispersion gate, relative to this
     * ladder's own best. */
    if (s->stuck_frames != 0)                   f |= CAM_CAL_FAIL_STUCK;
    /* The dark end. Both, and only when the window actually measured something:
     * a candidate that never got frames already fails BITS, and adding DARK to
     * it would report a pixel level that was never sampled. */
    if (s->bits >= CAL_MIN_BITS) {
        /* Dark operation (IMX219) gates nothing on light. */
        if (!cam_dark()) {
            if (s->mean_pixel_level < CAL_MIN_MEAN_PX) f |= CAM_CAL_FAIL_DARK;
            if (s->zero_diff_frac > CAL_MAX_ZERO_DIFF) f |= CAM_CAL_FAIL_ZDIFF;
        }
    }
    return f;
}

/* Measure one candidate. Returns false only if the sweep was aborted. */
static bool cal_step(camera_cal_step_t *st, uint32_t exposure, uint32_t gain,
                     int64_t deadline_us, bool (*abort_cb)(void))
{
    memset(st, 0, sizeof(*st));
    st->exposure = exposure;
    st->gain     = gain;

    if (!camera_set_exposure(exposure, gain)) {
        st->fail = CAM_CAL_FAIL_APPLY;   // read-back disagreed; score nothing
        return true;
    }

    // Settle and flush BEFORE the window opens, or the score is a blend of two
    // settings: the driver still holds frames captured under the previous one
    // and the ring still holds words extracted from them.
    camera_stats_reset(CAL_STEP_SETTLE_PAIRS);
    int64_t settle_limit = esp_timer_get_time() + CAL_SETTLE_TIMEOUT_MS * 1000LL;
    while (!camera_stats_settled()) {
        if (abort_cb && abort_cb()) return false;
        if (esp_timer_get_time() > settle_limit) {
            // No frames are arriving. Clear the countdown by hand — leaving it
            // armed would make the capture task swallow the NEXT candidate's
            // pairs too, and every later step would score an empty window. Safe
            // here precisely because the capture task is demonstrably not
            // running the countdown down itself.
            cam_settle_cancel();
            st->fail = CAM_CAL_FAIL_BITS;
            ESP_LOGW(TAG_CAM, "cal: no frames at exposure=%lu -- candidate skipped",
                     (unsigned long)exposure);
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    camera_stats_t cs;
    for (;;) {
        camera_get_stats(&cs);
        if (cs.bits_extracted >= CAL_TARGET_BITS) break;
        if (esp_timer_get_time() >= deadline_us) break;
        if (abort_cb && abort_cb()) return false;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    camera_get_stats(&cs);

    st->bits             = cs.bits_extracted;
    st->minirun_n        = cs.sigma_samples;
    st->bias             = cs.bias;
    st->sigma            = cs.sigma;
    st->mbit_per_sec     = cs.mbit_per_sec;
    st->mean_pixel_level = cs.mean_pixel_level;
    st->zero_diff_frac   = cs.zero_diff_frac;
    st->raw_bias         = cs.raw_bias;
    st->raw_sigma        = cs.raw_sigma;
    st->raw_runs_z       = cs.raw_runs_z;
    st->raw_bits         = cs.raw_bits;
    st->raw_minirun_n    = cs.raw_sigma_samples;
    st->stuck_frames     = cs.stuck_frame_count;
    double amax = 0.0;
    for (int L = 0; L < 4; L++)
        if (fabs(cs.autocorr_lag[L]) > amax) amax = fabs(cs.autocorr_lag[L]);
    st->autocorr_max = amax;
    st->fail = cal_gate(st);

    /* The bias bar MOVES with the session's run length now, so a logged verdict
     * cannot be checked without it -- and z_off is what the bar is really about:
     * the per-run offset this rung would contribute if it were chosen. */
    ESP_LOGI(TAG_CAM, "cal: exp=%-5lu gain=%-4lu  bias=%.6f (%+.1e, bar %.1e, "
             "z_off %+.2f) sigma=%.4f r=%.4f mean_px=%.2f zero=%.4f %.3f Mbit/s  "
             "%.1f Mbit  %s0x%03x",
             (unsigned long)exposure, (unsigned long)gain,
             st->bias, st->bias - 0.5, cal_bias_bar(st->bits),
             (st->bias - 0.5) * s_cal_z_scale,
             st->sigma, st->autocorr_max,
             st->mean_pixel_level, st->zero_diff_frac, st->mbit_per_sec,
             st->bits / 1e6, st->fail ? "FAIL " : "pass ", (unsigned)st->fail);
    return true;
}

bool camera_calibrate(int budget_ms, bool (*abort_cb)(void), camera_cal_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->chosen = -1;
    out->z_scale = s_cal_z_scale;   // what the bias gate was scaled to, for the record
    if (!camera_is_ready()) return false;

    /* Runs arm ON for the sweep only. Disarmed again on the way out. */
    cam_want_runs(true);

    int64_t t0 = esp_timer_get_time();

    // The setting in force at entry: the power-on default on loop 0, the
    // previous loop's choice afterwards. It is both the fallback and the first
    // rung of the sweep (see below).
    uint32_t e0 = 0, g0 = 0;
    camera_get_exposure(&e0, &g0);

    if (budget_ms < 2000) budget_ms = 2000;
    // Steps: the entry setting, then the ladder.
    /* Dark operation measures one rung after the entry setting. */
    static const uint32_t dark_ladder[] = { IMX_DARK_EXPOSURE };
    const uint32_t *ladder = cam_dark() ? dark_ladder
                           : (camera_sensor_pid() == CAM_PID_IMX219) ? s_cal_ladder_imx : s_cal_ladder;
    int ladder_n = cam_dark() ? 1 : (int)CAL_LADDER_N;
    int planned = 1 + ladder_n;
    if (planned > CAM_CAL_MAX_STEPS) planned = CAM_CAL_MAX_STEPS;
    int64_t slice_us = (int64_t)budget_ms * 1000 / planned;

    int n = 0;
    /* Step 0 re-measures the setting already in force, WITHOUT changing it:
     * two consecutive windows at the same setting must agree within sampling
     * error, and from loop 2 onward this rung measures drift at a FIXED
     * operating point — the only way to tell a genuinely moving optimum from a
     * noisy sweep. */
    if (!cal_step(&out->step[n], e0, g0, t0 + slice_us, abort_cb)) goto aborted;
    n++;

    for (int i = 0; i < ladder_n && n < planned; i++) {
        if (!cal_step(&out->step[n], ladder[i], g0,
                      t0 + (int64_t)(n + 1) * slice_us, abort_cb)) goto aborted;
        n++;
    }

    out->nsteps = n;

    /* ── The RELATIVE LSB dispersion gate ────────────────────────────
     * Runs here and not in cal_gate() because it needs the whole ladder: the
     * bar is CAL_RAW_SIGMA_K times the best raw_sigma among rungs that cleared
     * everything else. See CAL_RAW_SIGMA_K for why it is relative.
     *
     * Two passes: find the reference, then apply. The reference is taken over
     * rungs with fail == 0 at this point, i.e. after every other gate, so a
     * grossly broken rung cannot become the reference and pull the bar up
     * behind itself. If nothing passed there is nothing to reference and the
     * gate does not fire — a node with no certified rung is already reporting
     * that fact, and adding a flag to it would only obscure which gate came
     * first. */
    double rsig_ref = 0.0;
    for (int i = 0; i < n; i++)
        if (!out->step[i].fail && out->step[i].raw_bits > 0 &&
            out->step[i].raw_sigma > 0.0 &&
            (rsig_ref == 0.0 || out->step[i].raw_sigma < rsig_ref))
            rsig_ref = out->step[i].raw_sigma;
    if (rsig_ref > 0.0) {
        double rbar = CAL_RAW_SIGMA_K * rsig_ref;
        for (int i = 0; i < n; i++)
            if (!out->step[i].fail && out->step[i].raw_sigma > rbar)
                out->step[i].fail |= CAM_CAL_FAIL_RSIG;
    }

    /* ── Selection ────────────────────────────────────────────────────────
     * Only rungs with fail == 0 are eligible; among them the LOWEST
     * `raw_sigma` wins. See cal_key() above for why dispersion and not
     * the bias.
     *
     * The incumbent rung is KEPT unless a challenger beats it by
     * CAL_KEEP_MARGIN_K standard errors of the challenger's own measurement,
     * so "decisively better" is measured rather than a fixed fraction. Without
     * it the sweep hops whenever two rungs sit within noise of each other, and
     * a hop is not free: the operating point moves underneath the per-block
     * mean that the drift regression is built from.
     * The incumbent must still PASS every gate — this is hysteresis, not
     * tenure; a rung that starts failing is left at once.
     *
     * ⚠ The incumbent is the rung the camera is on when the sweep STARTS
     * (e0/g0), which after a manual /expose is not what the last sweep chose.
     * Deliberate — the operator's setting is the running program, and /expose
     * already says it is not sticky past the next sweep. It does mean a
     * hand-set rung gets one sweep of protection.
     *
     * ⚠ CAL_RAW_SIGMA_K, the relative dispersion gate applied just above, can
     * no longer reject the rung this picks: the gate's reference IS the
     * ladder's lowest raw_sigma, which is exactly what the key now selects. It
     * still marks the rest of the ladder, so /calibrate keeps saying which
     * rungs were wide. Redundant here, not wrong. */
    int pick = -1;
    for (int i = 0; i < n; i++) {
        if (out->step[i].fail) continue;
        /* Dark operation never chooses: only the fixed rung is eligible, so an
         * entry setting left by /expose or /linearity is replaced, not kept. */
        if (cam_dark() && out->step[i].exposure != IMX_DARK_EXPOSURE) continue;
        if (pick < 0 || cal_key(&out->step[i]) < cal_key(&out->step[pick]))
            pick = i;
    }

    /* Hysteresis. Find the incumbent among the candidates that PASSED, then
     * keep it unless `pick` beats it by more than the challenger's own noise. */
    bool kept = false;
    if (pick >= 0) {
        int inc = -1;
        for (int i = 0; i < n; i++) {
            if (out->step[i].fail) continue;
            if (cam_dark() && out->step[i].exposure != IMX_DARK_EXPOSURE) continue;
            if (out->step[i].exposure == e0 && out->step[i].gain == g0) { inc = i; break; }
        }
        if (inc >= 0 && inc != pick) {
            double margin = CAL_KEEP_MARGIN_K * cal_key_se(&out->step[pick]);
            if (cal_key(&out->step[inc]) - cal_key(&out->step[pick]) <= margin) {
                ESP_LOGI(TAG_CAM, "cal: keeping exposure=%lu (key %.2e) over %lu "
                         "(key %.2e, margin %.2e) -- not decisive",
                         (unsigned long)out->step[inc].exposure, cal_key(&out->step[inc]),
                         (unsigned long)out->step[pick].exposure, cal_key(&out->step[pick]),
                         margin);
                pick = inc;
                kept = true;
            }
        } else if (inc >= 0 && inc == pick) {
            kept = true;
        }
    }

    /* Dark operation stays on its rung even uncertified: the fallback to the
     * entry setting exists to keep a working ladder rung, and here there is
     * no other rung to keep. The failure is reported, not hidden. */
    uint32_t use_e   = (pick >= 0) ? out->step[pick].exposure
                     : cam_dark()  ? IMX_DARK_EXPOSURE : e0;
    uint32_t use_g   = (pick >= 0) ? out->step[pick].gain     : g0;

    bool applied = camera_set_exposure(use_e, use_g);
    if (!applied && pick >= 0) {
        // It latched while being scored and refuses now. Do not run the session
        // on an unverified setting: fall back to the entry one and say so.
        ESP_LOGE(TAG_CAM, "cal: chosen exposure=%lu would not re-apply -- reverting",
                 (unsigned long)use_e);
        camera_set_exposure(e0, g0);
        use_e = e0; use_g = g0;
        pick  = -1;
    }

    out->chosen   = pick;
    out->kept     = kept && (pick >= 0);
    out->ok       = (pick >= 0);
    out->exposure = use_e;
    out->gain     = use_g;

    /* Report the measurements of the setting the camera is ACTUALLY on, whether
     * or not a gate certified it. When nothing passed we revert to the entry
     * setting, and step 0 measured exactly that. `ok` is what says certified or
     * not; these are just what was seen. */
    int rep = (pick >= 0) ? pick : 0;
    if (rep < n && out->step[rep].bits >= CAL_MIN_BITS) {
        out->bias             = out->step[rep].bias;
        out->sigma            = out->step[rep].sigma;
        out->mbit_per_sec     = out->step[rep].mbit_per_sec;
        out->autocorr_max     = out->step[rep].autocorr_max;
        out->mean_pixel_level = out->step[rep].mean_pixel_level;
        out->raw_bias         = out->step[rep].raw_bias;
        out->raw_sigma        = out->step[rep].raw_sigma;
        out->raw_runs_z       = out->step[rep].raw_runs_z;
    }

    cam_want_runs(false);   /* measurement does not rank runs */

    /* Open a clean window on the setting the session will actually run, so the
     * per-loop bias/rate in /status and /loops describe THIS loop's operating
     * point and not the last candidate the sweep happened to try. Waiting for it
     * also guarantees the first measured run draws from post-change frames. */
    camera_stats_reset(CAL_SETTLE_PAIRS);
    int64_t settle_limit = esp_timer_get_time() + CAL_SETTLE_TIMEOUT_MS * 1000LL;
    while (!camera_stats_settled() && esp_timer_get_time() < settle_limit) {
        if (abort_cb && abort_cb()) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    out->elapsed_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    ESP_LOGI(TAG_CAM, "cal: %s exposure=%lu gain=%lu (%d/%d passed, %lu ms)",
             out->ok ? "chose" : "NO gated setting -- kept",
             (unsigned long)use_e, (unsigned long)use_g,
             pick >= 0 ? 1 : 0, n, (unsigned long)out->elapsed_ms);
    return out->ok;

aborted:
    cam_want_runs(false);  /* measurement does not rank runs */
    out->nsteps = n;
    camera_set_exposure(e0, g0);
    // Re-arm rather than clear: nobody waits for it now, but the ring still holds
    // words extracted at whatever candidate the sweep died on, and the next
    // session must not draw them.
    camera_stats_reset(CAL_SETTLE_PAIRS);
    out->exposure   = e0;
    out->gain       = g0;
    out->elapsed_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    ESP_LOGW(TAG_CAM, "cal: aborted after %d step(s) -- entry setting restored", n);
    return false;
}

/* ── GET /calibrate payload, shared by master and slave ─────────────────
 *
 * Takes void* rather than httpd_req_t* to keep esp_http_server out of this
 * component's public header — the .c includes it, callers pass their request
 * straight through.
 *
 * Chunked on purpose: 12 steps of ~200 bytes overflows any sane stack buffer,
 * and the whole point of serving it is that the per-candidate rows are the
 * diagnostic. The chosen rung alone cannot show whether bias responded to
 * exposure at all. */
esp_err_t camera_cal_send_json(void *httpd_req, const camera_cal_t *c)
{
    httpd_req_t *req = (httpd_req_t *)httpd_req;
    char buf[480];

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (!c || c->nsteps <= 0) {
        httpd_resp_sendstr(req, "{\"ran\":false,\"steps\":[]}");
        return ESP_OK;
    }

    int len = snprintf(buf, sizeof(buf),
        "{\"ran\":true,\"ok\":%s,\"chosen\":%d,\"exposure\":%lu,\"gain\":%lu,"
        "\"bias\":%.6f,\"sigma\":%.4f,\"mbit_s\":%.3f,"
        "\"raw_bias\":%.6f,\"raw_sigma\":%.4f,\"raw_runs_z\":%.2f,"
        "\"kept\":%s,\"isp\":%d,"
        "\"autocorr\":%.4f,\"mean_px\":%.2f,\"ms\":%lu,\"steps\":[",
        c->ok ? "true" : "false", c->chosen,
        (unsigned long)c->exposure, (unsigned long)c->gain,
        c->bias, c->sigma, c->mbit_per_sec,
        c->raw_bias, c->raw_sigma, c->raw_runs_z,
        c->kept ? "true" : "false", camera_get_isp(),
        c->autocorr_max, c->mean_pixel_level, (unsigned long)c->elapsed_ms);
    elotto_chunk_buf(req, buf, len, sizeof(buf));

    for (int i = 0; i < c->nsteps && i < CAM_CAL_MAX_STEPS; i++) {
        const camera_cal_step_t *s = &c->step[i];
        len = snprintf(buf, sizeof(buf),
            "%s{\"exposure\":%lu,\"gain\":%lu,\"bits\":%llu,"
            "\"raw_bias\":%.6f,\"raw_sigma\":%.4f,\"raw_runs_z\":%.2f,"
            "\"raw_bits\":%llu,\"key\":%.2e,"
            "\"miniruns\":%d,\"bias\":%.6f,\"sigma\":%.4f,\"mbit_s\":%.3f,"
            "\"autocorr\":%.4f,\"mean_px\":%.2f,\"zero_diff\":%.4f,"
            "\"stuck\":%lu,\"fail\":%lu,\"pass\":%s}",
            i ? "," : "", (unsigned long)s->exposure, (unsigned long)s->gain,
            (unsigned long long)s->bits,
            s->raw_bias, s->raw_sigma, s->raw_runs_z,
            (unsigned long long)s->raw_bits, cal_key(s), s->minirun_n,
            s->bias, s->sigma, s->mbit_per_sec, s->autocorr_max,
            s->mean_pixel_level, s->zero_diff_frac,
            (unsigned long)s->stuck_frames, (unsigned long)s->fail,
            s->fail ? "false" : "true");
        elotto_chunk_buf(req, buf, len, sizeof(buf));
    }
    elotto_chunk(req, "]}", 2);
    return elotto_chunk_end(req);
}
