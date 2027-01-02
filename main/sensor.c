#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/portmacro.h"
#include "esp_timer.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "sensor.h"
#include "camera.h"
#include "gcp.h"
#include "nodes.h"
#include "focus.h"
#include "elotto_link.h"
#include "stats.h"
#include "pool.h"
#include "archive.h"
#include "scorelog.h"
#include "diag.h"
#include "softdown.h"

SessionCfg g_cfg = { .k_z = RANK_W_DEFAULT, .lam = RANK_LAM_DEFAULT,
                     .k_mau = RANK_W_DEFAULT, .k_ser = RANK_W_DEFAULT,
                     .k_disp = RANK_W_DEFAULT, .k_byt = RANK_W_DEFAULT,
                     .k_sync = RANK_W_DEFAULT, .meas_passes = MEAS_PASSES_DEFAULT };
SessionCtl g_ctl;
RunStatus  g_run;
BlockStats g_blocks;

/* Rounds until Abort, every combination once WITHIN a round: results[] IS the
 * whole record, raw, in measurement order.
 *
 * Running sums, two scopes:
 *  - the BLOCK (one measuring pass) feeds the per-block σ and the /loops row;
 *  - the SESSION (diag_add_window()) feeds the pairwise matrix, the per-node σ
 *    and the drift regression.
 * No cross-item accumulator changes a measured value. */
static double s_blk_sum, s_blk_sumsq;
static int    s_blk_n;

// Random measurement order for the pass (Fisher–Yates, once per session) —
// decouples slow source drift from the combination enumeration, so drift
// spreads over random combinations instead of the lexicographic tail
static uint16_t s_perm[NUM_RUNS];

/* Administrative randomness — measurement ORDER, never measured data.
 *
 * The Fisher–Yates shuffle needs thousands of values per loop and camera
 * entropy is rate-limited, so drawing them from the camera would stall the
 * session for bits that never enter a z-score. The generator is instead SEEDED
 * from the camera once per session and run forward arithmetically. */
static uint32_t s_prng = 0x9E3779B9u;

/* Not static: nodes.c seeds the link's sequence number from it and pool.c draws
 * the test pool (?fakepool=1). One generator, one state. */
uint32_t fast_rng(void)                        /* xorshift32 */
{
    uint32_t x = s_prng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return (s_prng = x);
}

static void prng_seed(void)
{
    uint32_t w = 0;
    if (!camera_read_word(&w)) w = 0;          // camera not streaming yet
    s_prng = w ^ (uint32_t)esp_timer_get_time();
    if (!s_prng) s_prng = 0x9E3779B9u;         // xorshift32 must never sit at 0
}

/* Segments per run.
 *
 * One window for every focus display: the hold time is not a delay bolted onto
 * a run — it IS the run. The *wire* still carries the count (see
 * slave_trigger), which is what makes the length impossible for a node to get
 * wrong.
 *
 * ⚠ The camera counts are CALIBRATED ON HARDWARE, not derived on paper: the
 * sustained rate is not constant — under load the consumer preempts the capture
 * task it reads from — so re-measure before quoting any figure. RUN_SEGS_REF /
 * RUN_MS_REF in elotto_link.h carry the current calibration. RUN_GAP_MS is not
 * merely cosmetic either: the gap is when the producer gets the CPU back.
 *
 * z stays N(0,1) at any run length because it is normalised by √segments; the
 * length only sets granularity, and statistical power per second is
 * rate-limited either way.
 *
 * There is no fixed segment constant here any more: the count is solved from
 * the session's ?run= by segs_from_run_ms() in sensor.h, against RUN_SEGS_REF /
 * RUN_MS_REF in elotto_link.h. */

// Called once per session, after discovery, before any measurement.
static void camera_source_begin(void)
{
    g_ctl.noise_stalled = false;
    g_ctl.fault[0]      = '\0';
    prng_seed();
    if (!camera_is_ready())
        node_camera_failed(0, "not streaming at session start");
}

/* Segments for one run of a phase: the number scoring uses
 * g_cfg.score_segments behind score_gap_ms (?srun=), the pass
 * g_cfg.run_segments behind gap_ms (?run=). The count travels on the wire
 * (`M<seg>`) so a slave cannot disagree about it. Defaults are filled in on
 * /start if unset. */
static int segments_for(bool scoring)
{
    if (g_cfg.run_segments <= 0)
        g_cfg.run_segments = segs_from_run_ms(
            g_cfg.run_target_ms > 0 ? g_cfg.run_target_ms
                                       : RUN_S_DEFAULT * 1000);
    if (g_cfg.score_segments <= 0)
        g_cfg.score_segments = segs_from_run_ms(
            g_cfg.score_target_ms > 0 ? g_cfg.score_target_ms
            : (g_cfg.run_target_ms > 0 ? g_cfg.run_target_ms : RUN_S_DEFAULT * 1000));
    return scoring ? g_cfg.score_segments : g_cfg.run_segments;
}

static int gap_for(bool scoring)
{
    /* /start always resolves both gaps, and 0 is a legal gap. */
    int g = scoring ? g_cfg.score_gap_ms : g_cfg.gap_ms;
    return g < 0 ? SCORE_GAP_MS : g;
}

/* The master's own run, via the shared primitive in components/elotto_gcp — the
 * same object code the slaves run, so no node can compute z differently from
 * another. One LSB stream.
 *
 * Polls g_ctl.abort_requested mid-run so long windows (up to 90 s) abort within
 * ~0.13 s instead of running to completion. GCP_ABORTED is distinguished from
 * GCP_CAM_FAULT so an abort is never mistaken for a stalled camera. */
static bool master_gcp_yield(void) { return !g_ctl.abort_requested; }

static gcp_result_t gcp_zscore_run(int nseg, double *out)
{
    return gcp_zscore_raw(nseg, master_gcp_yield, out);
}

static void score_one_run(RunResult *r, WindowMeas *w);
static void   session_limit_check(void);

/* A sweep candidate. After a sweep that ran the offsets may step, so it ends the
 * span and drops the scoring windows still waiting for a soft-down check: pooled
 * around one mean, the step would read as σ. */
static bool sweep(const char *why)
{
    if (!calibrate_all(why)) return false;
    diag_close_span();
    softdown_drop_score();
    softdown_drop_pass();
    g_run.cal_did_sweep = true;
    return true;
}

/* Every measurement window starts on fresh bits: the flush drops the ring and
 * leaves the accumulators alone.
 *
 * Why it is needed: nothing consumes the ring during the gap, so it is FULL
 * when a window opens — bits produced before the item existed. Those bits are
 * not bad, they are MISLABELLED, and this rig treats crediting bits to the
 * wrong combination as the error that matters.
 *
 * Returns false if the flush did not complete inside ONSET_SETTLE_MS. The
 * caller MUST then produce no measurement.
 *
 * ⚠ A timed-out flush is worse than a late one. camera_ring_flush() drops the
 * ring at the next PAIR BOUNDARY, so if no pair arrives the ring is never
 * dropped at all — the run would then consume exactly the stale bits the flush
 * existed to remove, and nothing downstream could tell.
 *
 * VOID is the house rule: gcp_zscore_raw() refuses to return a short run rather
 * than normalise it by a √segments it never reached. A run whose provenance is
 * unknown is treated the same way — archived with k=0, never ranked. It is NOT
 * a camera fault: a pair costs 56 ms idle and 85 ms loaded, so ONSET_SETTLE_MS
 * (two pairs, one discarded) is a long stall but well short of
 * CAM_STALL_TIMEOUT_MS, and escalating a transient to a node drop would cost an
 * arm for the rest of the session. NODE_FLUSH_LIMIT of them in a row are not a
 * transient: node_flush_result() turns those into the camera fault. */
static bool onset_settle(void)
{
    camera_ring_flush(1);
    int64_t limit = esp_timer_get_time() + ONSET_SETTLE_MS * 1000LL;
    while (!camera_ring_flushed() && !g_ctl.abort_requested && esp_timer_get_time() < limit)
        vTaskDelay(1);
    if (g_ctl.abort_requested) return false;
    if (camera_ring_flushed()) return true;
    g_net.flush_timeouts++;
    printf("onset flush TIMED OUT after %d ms -- run voided (ring not dropped, "
           "so its bits would be pre-window)\n", ONSET_SETTLE_MS);
    return false;
}

// Scores each number 1..max_val with exactly ONE node-combined run (÷√k, like
// Phase 2), sweeping the numbers in random order, then picks the pool_size
// numbers with the largest ΣR. The pool is locked for
// the whole pass, so this is where selection confidence matters most.
//
// ⚠ Under H₀ the combined z is already N(0,1): its SE is 1.0, not 1/√k.
// Ranking 50/62 unit-noise draws is therefore very noisy. It changes only WHICH
// numbers enter the pool, never the Phase-2 statistics measured on them.
// A session whose pool choice must be trusted on its own wants several full
// random passes; it must NOT go back to repeats in place (onset is the payload).
// `euro_pool` selects the bonus-number pool; it only reaches the Focus panel,
// which styles a euro candidate differently from a main one.
/* One scoring run: every number `passes` times, every window with its own R
 * (rank_window()) and summed into the ScoreAcc of that pool at once: an abort
 * loses none. It picks nothing — score_pick_pool() does, once the whole
 * scoring is over — and stores no snap: the caller does (score_snap_put), so
 * accumulate mode (maxruns=0, passes=0) can keep ONE growing snap instead of
 * one per pass. `reset` false keeps the accumulator across calls (accumulate);
 * `pass_base` is added to the live pass counter so a continuous scoring shows
 * its cumulative pass number. Returns the passes closed this call. */
static int score_run(int max_val, int pool_size, bool euro_pool,
                     int passes, bool reset, int pass_base)
{
    const int ix = euro_pool ? 1 : 0;
    if (reset) score_acc_begin(ix, max_val, pool_size);
    ScoreAcc *A = score_acc(ix);
    /* The health line describes THIS scoring run's closed passes only — the
     * euro-number run must not show the main run's last span as its own. */
    score_health_reset();

    uint8_t order[51];
    int     n_order = 0;
    for (int i = 1; i <= max_val; i++)
        order[n_order++] = (uint8_t)i;
    /* scoring_total is set by the caller to scoring_passes × (main+bonus). */

    uint8_t last = 0;
    int closed = 0;   /* whole passes */
    g_run.scoring_euro = euro_pool ? 1 : 0;
    for (int pass = 0; pass < passes; pass++) {
        g_run.scoring_pass = pass_base + pass + 1;
        double zs = 0.0, zss = 0.0;   /* health line */
        int    zn = 0;
        for (int i = n_order - 1; i > 0; i--) {
            int j = (int)(fast_rng() % (uint32_t)(i + 1));
            uint8_t t = order[i]; order[i] = order[j]; order[j] = t;
        }
        if (n_order > 1 && last && order[0] == last) {
            uint8_t t = order[0]; order[0] = order[1]; order[1] = t;
        }
        for (int idx = 0; idx < n_order; idx++) {
            session_limit_check();
            if (g_ctl.abort_requested) goto snap;
            pause_gate();
            if (g_ctl.abort_requested) goto snap;
            int k = order[idx];
            focus_show_number(k, euro_pool);
            ScoreItem *row = score_row(euro_pool, k), item = {0};
            if (row) item = *row;
            WindowMeas w;
            RunResult  r;
            memset(&r, 0, sizeof(r));
            r.round = (uint16_t)g_run.round;
            r.index = k;
            if (euro_pool) r.euro[0] = (uint8_t)k;
            else           r.nums[0] = (uint8_t)k;
            score_one_run(&r, &w);
            if (g_ctl.abort_requested) goto snap;
            /* The jump board sees every window, scoring included: a camera
             * that moves during the hour of scoring is the same camera that
             * then measures the pass. Named by its place in the pass's order,
             * the round and the pass within this call: continuous scoring's
             * pass number is its round. */
            wsig_note(&r, w.wsig, r.have_mask, (uint8_t)(pass + 1), (uint8_t)(idx + 1));
            if (r.k > 0) {
                /* Each measurement counts with its own R; ΣR picks the pool. */
                bool ranked = isfinite(r.key);
                if (ranked) { A->sum[k] += (double)r.key; A->n[k]++; }
                ScoreMeas M = {
                    .key = r.key, .z = r.z_score, .round = (uint16_t)g_run.round,
                    .pass = (uint16_t)g_run.scoring_pass, .num = (uint8_t)k,
                    .euro = euro_pool, .k = r.k,
                    .disp = scorelog_c(r.disp), .nsd = scorelog_c(r.node_sd),
                    .ser = scorelog_c(run_ser(&r)), .mau = scorelog_c(r.mau),
                    .byt = scorelog_c(run_byt(&r)), .sync = scorelog_c(run_sync(&r)) };
                scorelog_add(&M);
                zs += w.z; zss += w.z * w.z; zn++;
                if (row) {
                    item.sum = (float)A->sum[k];
                    /* Saturate: continuous scoring runs far past 255 passes. */
                    if (ranked && item.sum_n < UINT16_MAX) item.sum_n++;
                    if (item.passes < UINT16_MAX) item.passes++;
                }
            }
            if (row) { item.r = r; score_row_put(row, &item); }
            g_run.scoring_done++;
            g_run.elapsed_ms = elapsed_ms_now();
            run_gap_ms(gap_for(true));
        }
        last = n_order ? order[n_order - 1] : 0;
        score_health_pass(zn, zs, zss);
        closed++;
        score_publish_live(ix);
        softdown_check_score(); /* before the sweep candidate: a trip shortens the interval */

        /* ── Sweep candidate after every scoring pass   ────────
         * So the pool is not chosen on a single operating point held for the
         * whole scoring run. Whether it actually sweeps is the dynamic
         * interval's call (calibrate_all()).
         *
         * At a pass boundary, so a pass is one operating point.
         *
         * ⚠ calibrate_all() leaves g_ctl.phase at PHASE_CALIBRATE — it is the
         * caller's job to restore it, and here the scoring is not over. */
        /*: every closed scoring pass is a candidate; calibrate_all()
         * sweeps only once the dynamic interval has run out. */
        if (pass + 1 < passes) {
            sweep(euro_pool ? "scoring pass, euro numbers" : "scoring pass");
            if (g_ctl.abort_requested) goto snap;
            g_ctl.phase = PHASE_SCORING;
        }
    }
snap:
    return closed;
}

/* Gather per-node z for this run and Stouffer-combine. Soft-downweighted
 * nodes stay in `have[]` (pairwise diagnostics still see them) but are
 * skipped in the combine when that still leaves k ≥ NODE_SOFT_MIN_COMBINE
 * (1 — a solo combine is possible). Returns k; k == 0 means VOID — caller
 * must not publish as a result.
 * *out_mask receives the bit mask of nodes that actually entered the combine. */
static int gather_and_combine(double z_master, bool master_ok,
                              double znode[MAX_NODES], bool have[MAX_NODES],
                              double *out_z, node_mask_t *out_mask)
{
    for (int i = 0; i < MAX_NODES; i++) {
        znode[i]  = 0.0;
        have[i]   = false;
    }
    if (master_ok && g_net.nodes[0].ok) {
        znode[0] = z_master;
        have[0]  = true;
    }
    for (int s = 0; s < nodes_slave_count(); s++) {
        double zs = 0.0;
        if (!g_net.nodes[s + 1].ok || !node_take_z(s, &zs)) continue;
        znode[s + 1] = zs;
        have[s + 1]  = true;
    }

    /* Soft-exclude only when at least NODE_SOFT_MIN_COMBINE non-soft nodes
     * answered this run.
     *
     * ⚠ NODE_SOFT_MIN_COMBINE is **1**. Up to three of four may drop out and a
     * SOLO combine is possible; `k` is kept per item in results[]. A bad arm
     * costs more than a small k. */
    int n_soft = 0;
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (have[i] && !g_net.nodes[i].soft_down) n_soft++;
    }
    bool use_soft = (n_soft >= NODE_SOFT_MIN_COMBINE);

    double sum = 0.0;
    int    k   = 0;
    node_mask_t mask = 0;
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (!have[i]) continue;
        if (use_soft && g_net.nodes[i].soft_down) continue;
        sum += znode[i];
        k++;
        mask |= (node_mask_t)(1u << i);
    }
    if (out_mask) *out_mask = mask;
    if (out_z) *out_z = (k > 0) ? sum / sqrt((double)k) : 0.0;
    return k;
}

/* The fewest nodes a window needs: half of those that can enter it (ok, not
 * soft-down; every ok node when all are soft-down), rounded up. Fewer = VOID: R
 * is normalised for k, but a window most of the array missed would be ranked on
 * the few cameras left as if it were a full one.
 * ⚠ Ask BEFORE the trigger: a node dropped by this very window still counts.
 * Nodes that left earlier or are soft-down do not raise the bar, so a small
 * array and a solo combine by soft-down keep working. */
static int window_min_k(void)
{
    int ok = 0, active = 0;
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (!g_net.nodes[i].ok) continue;
        ok++;
        if (!g_net.nodes[i].soft_down) active++;
    }
    return ((active ? active : ok) + 1) / 2;
}

/* ── One measured window, and the only place a window is measured ──────────
 * Trigger every node, settle, measure locally, collect the replies, combine.
 * ⚠ Add a channel HERE and both callers get it.
 *
 * What deliberately stays OUT: the focus panel (only the caller knows whether a
 * number or a draw belongs on screen) and everything archival — results[],
 * blocks. A scoring run is not an item and must never reach the pass
 * statistics. The session diagnostics (diag_add_window()) take every window.
 *
 * Returns k, and k == 0 means VOID: no usable combine, the caller must not
 * publish it as a result. */
/* The master's own last window, for its /camlog ring: taken in measure_window()
 * at the end of the window, filed by master_winlog() once the item is known.
 * A void or faulted window is not filed, as on the slaves. */
static camera_stats_t s_master_cs;
static double         s_master_mau;
static bool           s_master_win;
static void master_winlog(uint32_t tag)
{
    if (s_master_win) camera_winlog_push(tag, s_master_mau, &s_master_cs);
}

/* A Mau no camera can produce (MAU_MAX) means corrupt memory on that node, and
 * every further window would carry it: the session ends and names the node.
 * This window becomes a void. */
static void mau_check(WindowMeas *w)
{
    for (int i = 0; i < MAX_NODES && i < g_net.node_count; i++) {
        if (!w->have[i] || !(fabsf(w->u[1][i]) >= MAU_MAX)) continue;    /* NAN = none */
        snprintf(g_ctl.fault, sizeof(g_ctl.fault),
                 "Mau %.3g on %s is impossible - session aborted, reboot that node",
                 (double)w->u[1][i], i ? g_net.nodes[i].ip : "master");
        evlog("%s", g_ctl.fault);
        g_ctl.abort_requested = true;
        w->k = 0; w->mask = 0; w->z = 0.0;
        memset(w->have, 0, sizeof(w->have));
        return;
    }
}

static int measure_window(WindowMeas *w, bool scoring)
{
    int nseg = segments_for(scoring);
    /* Least free stack so far (bytes on this port), sampled between windows:
     * the high-water mark keeps the peak of the sweep in between. */
    g_run.stack_free_min = (uint32_t)uxTaskGetStackHighWaterMark(NULL);
    const int min_k = window_min_k();
    slave_trigger(nseg);
    const bool master_ok = g_net.nodes[0].ok;
    bool   fresh = master_ok ? onset_settle() : false;
    double zm = 0.0;
    gcp_result_t gres = GCP_ABORTED;
    if (master_ok && fresh) gres = gcp_zscore_run(nseg, &zm);
    bool   zok = (gres == GCP_OK);
    /* The master's own window statistics from the exact nseg * 224 bits just
     * consumed by gcp_zscore_run(). */
    double maum  = zok ? gcp_last_maurer() : NAN;
    double serm  = zok ? gcp_last_serial() : NAN;
    double bytm  = zok ? gcp_last_bytechi() : NAN;
    double wsigm = zok ? gcp_last_wsig() : NAN;
    int    mnm   = zok ? gcp_last_wsig_n() : 0;
    if (master_ok) {
        camera_get_stats(&s_master_cs);
        if (zok) {
            s_master_cs.win_sigma         = isfinite(wsigm) ? wsigm : 0.0;
            s_master_cs.win_sigma_samples = mnm;
        }
    }
    s_master_mau  = maum;
    s_master_win  = zok;
    /* The master's own time slots, at the same instant and for the same reason. */
    static float sl[MAX_NODES][EL_SLOTS];
    for (int i = 0; i < MAX_NODES; i++)
        for (int t = 0; t < EL_SLOTS; t++) sl[i][t] = NAN;
    if (zok) camera_win_slots(el_slot_us(nseg), sl[0], EL_SLOTS);
    if (master_ok) {
        focus_off();
        if (fresh && gres == GCP_CAM_FAULT) node_camera_failed(0, "stalled mid-run");
        else if (!g_ctl.abort_requested)    node_flush_result(0, fresh);
    }
    if (g_ctl.abort_requested) goto aborted;
    if (nodes_have_slaves()) nodes_collect(LINK_MEAS_MS_FOR(nseg), true);
    if (!master_ok) focus_off();
    if (g_ctl.abort_requested) goto aborted;

    if (scoring) g_run.win_n_score++; else g_run.win_n_pass++;
    w->z = 0.0; w->mask = 0;
    w->k = gather_and_combine(zm, zok, w->znode, w->have, &w->z, &w->mask);
    /* have[] stays: what the nodes did measure is good for the diagnostics. */
    if (w->k > 0 && w->k < min_k) {
        evlog("Window void: only %d node(s) in it, %d needed", w->k, min_k);
        w->k = 0; w->mask = 0; w->z = 0.0;
    }
    for (int i = 1; i < MAX_NODES && i < g_net.node_count; i++)
        if (w->have[i]) node_slots(i - 1, sl[i]);
    w->sync = el_win_ms(nseg) < SYNC_MIN_MS ? NAN : window_sync(sl, w->mask);
    /* Now, before the next 'M' overwrites the slaves' values. */
    /* Mini-runs behind a window σ: the node's own exact count (,mn=) from
     * gcp_zscore_raw(), or those of nseg for an older slave that sends none. */
    const float nominal = (float)nseg * GCP_SEGMENT_BITS / 3200.0f;
    for (int i = 0; i < MAX_NODES; i++) {
        const bool   slave = i > 0 && i < g_net.node_count;
        const NodeStatus *N = &g_net.nodes[i];
        float mau = slave ? N->cam_mau_now  : (float)maum;
        float ser = slave ? N->cam_ser_now  : (float)serm;
        float byt = slave ? N->cam_byt_now  : (float)bytm;
        int mn = slave ? N->cam_wsig_n_now : (i == 0 ? mnm : 0);
        w->wsig[i] = slave ? N->cam_wsig_now
                   : (i == 0 && zok && mnm > 0 && isfinite(wsigm))
                   ? (float)wsigm : NAN;
        const bool h = w->have[i];
        w->u[0][i] = h ? (float)w->znode[i] : NAN;
        w->u[1][i] = h ? mau : NAN;
        w->u[2][i] = h ? ser : NAN;
        w->u[3][i] = h ? disp_u(w->wsig[i], mn > 1 ? (float)mn : nominal) : NAN;
        w->u[4][i] = h ? byt : NAN;
    }
    mau_check(w);
    if (g_ctl.abort_requested) { w->sync = NAN; s_master_win = false; }
    diag_add_window(w, nseg, segments_for(g_cfg.runs_cap == 0));
    return w->k;

aborted:
    slave_abort();
    if (!master_ok) focus_off();
    w->k = 0; w->mask = 0; w->z = 0.0;
    memset(w->have, 0, sizeof(w->have));
    for (int i = 0; i < MAX_NODES; i++) {
        w->wsig[i] = NAN;
        for (int c = 0; c < 5; c++) w->u[c][i] = NAN;
    }
    w->sync = NAN;
    s_master_win = false;
    return 0;
}

/* A window's values into its row, k = 0 = VOID: no z, no column, no R. */
static void row_fill(RunResult *r, const WindowMeas *w)
{
    r->k         = (uint8_t)w->k;
    r->have_mask = w->k > 0 ? w->mask : 0;
    r->z_score   = w->k > 0 ? (float)w->z : 0.0f;
    rank_window((float (*)[MAX_NODES])w->u, r->have_mask, w->sync, r);
}

/* One scoring window into its row `r`: triggered, measured, combined and
 * ranked like an item of the pass. A void run (r->k 0) has no R and never
 * enters a sum: a camera that dropped one run must not steer the pool. */
static void score_one_run(RunResult *r, WindowMeas *w)
{
    measure_window(w, true);
    if (g_ctl.abort_requested) return;
    row_fill(r, w);
    softdown_add_score(w);
    archive_store_score(r, w, (uint16_t)g_run.scoring_pass);
    /* This node's own window log, tag 0 = a scoring run: it has no item
     * to be filed under, and leaving scoring out would put an unexplained gap
     * of ~60 windows at every round boundary in the one time series that is
     * supposed to make gaps impossible to misread. The slaves log their
     * scoring windows too, tagged with the 'M' sequence. */
    master_winlog(0);
}

/* ── The session ends by itself ───────────────────────────────────────────
 * At SESSION_MAX_MS of session time, or when the full table has less than one
 * round's worth of rows left. It takes the abort path — the measured prefix
 * published — but the state is DONE and `fault`
 * and the Log say why. */
static bool s_limit_end;

static void session_end_limit(const char *why)
{
    if (g_ctl.abort_requested) return;
    /* Appended: `fault` may already name a dropped node, and that must
     * survive the end of the session. */
    size_t fl = strlen(g_ctl.fault);
    if (fl < sizeof(g_ctl.fault))
        snprintf(g_ctl.fault + fl, sizeof(g_ctl.fault) - fl,
                 "%s%s — session ended", fl ? " · " : "", why);
    printf("%s — session ended\n", why);
    evlog("%s - session ended", why);
    s_limit_end = true;
    g_ctl.abort_requested = true;
}

static void session_limit_check(void)
{
    if (elapsed_ms_now() >= SESSION_MAX_MS)
        session_end_limit("72 h session limit reached");
}

/* Compaction (after a pass check, at the round boundary), and the session's end once the full table has no
 * room for the next one. */
static void compact_rows(void)
{
    if (pass_compact()) session_end_limit("full table of measurements is full");
}

/* Protects ring writes/wraps in record_loop() and session_reset() against
 * concurrent reads from GET /loops (HTTP task). */
static portMUX_TYPE s_loop_mux = portMUX_INITIALIZER_UNLOCKED;

bool loop_hist_copy(int seq, LoopStat *out)
{
    if (!g_blocks.loop_hist || !out || seq < 0) return false;
    portENTER_CRITICAL(&s_loop_mux);
    int cur = g_blocks.loop_hist_n;
    int oldest = cur > LOOP_HIST ? cur - LOOP_HIST : 0;
    bool ok = (seq >= oldest && seq < cur);
    if (ok) *out = g_blocks.loop_hist[seq % LOOP_HIST];
    portEXIT_CRITICAL(&s_loop_mux);
    return ok;
}

/* Append one closed block to the health ring and judge soft-down (carrying over
 * until > half of live nodes reach NODE_SOFT_MIN_N, unless `final_pass` is true
 * or a later sweep drops open sums). Returns the SoftVerdict. */
static SoftVerdict record_loop(double loop_mean, int loop_idx, bool final_pass)
{
    // Per-node mean and σ of this block's pass items.
    double mean_n[MAX_NODES] = {0}, sig_n[MAX_NODES] = {0};
    softdown_block_stats(mean_n, sig_n);

    /* Built in BSS (zero task stack) and copied into the ring once the verdict
     * is in, so /loops never sees a half-written slot on wrap. */
    static LoopStat s_loop_row;
    LoopStat *row = g_blocks.loop_hist ? &s_loop_row : NULL;

    camera_stats_t cs;
    camera_get_stats(&cs);
    slaves_diag();                    // nodes are idle between blocks

    // Close out this block's window/gap means before the next block reopens them.
    float win_ms = 0.0f, gap_ms = 0.0f;
    focus_timing_take(&win_ms, &gap_ms);

    if (row) {
        LoopStat *L = row;
        memset(L, 0, sizeof(*L));
        L->mean  = (float)loop_mean;
        L->sigma = (float)g_blocks.loop_sigma;
        L->nodes = (uint8_t)g_net.node_count;
        L->t_s   = (uint32_t)(g_run.elapsed_ms / 1000);
        // 0 when no sweep ran since the previous block — g_net.cal_ms still holds
        // the last sweep's duration (the UI estimates its progress bar from it),
        // so copying it unconditionally would log a sweep that never ran here.
        L->cal_ms = g_run.cal_did_sweep ? (uint32_t)(g_net.cal_ms > 0 ? g_net.cal_ms : 0) : 0;
        L->win_ms = win_ms;
        L->gap_ms = gap_ms;
        for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
            L->mean_n[i] = (float)mean_n[i];
            L->sig_n[i]  = (float)sig_n[i];
            L->cam_mbit[i]   = i ? g_net.nodes[i].cam_mbit : (float)cs.mbit_per_sec;
            L->cam_stalls[i] = i ? g_net.nodes[i].cam_stalls : cs.stalls;
            L->die_temp[i] = i ? g_net.nodes[i].die_temp_c : cs.die_temp_c;
            L->cam_exp[i]    = g_net.nodes[i].cam_exp;
            L->cam_gain[i]   = g_net.nodes[i].cam_gain;
            L->cam_cal_ok[i] = g_net.nodes[i].cam_cal_ok;
            L->cam_bias[i]   = g_net.nodes[i].cam_bias;
            /* What the camera did DURING this block, as opposed to what the
             * sweep found. The master reads its own stats directly; the slaves'
             * come from the 'D' reply slaves_diag() collected a few lines up,
             * with the nodes idle between blocks. */
            L->cam_sig[i]  = i ? g_net.nodes[i].cam_sigma_now : (float)cs.sigma;
            L->cam_rsig[i] = i ? g_net.nodes[i].cam_raw_sigma : (float)cs.raw_sigma;
            L->cam_px[i]   = i ? g_net.nodes[i].cam_mean_px
                               : (float)cs.mean_pixel_level;
        }
    }
    g_net.nodes[0].cam_mbit   = (float)cs.mbit_per_sec;
    g_net.nodes[0].cam_stalls = cs.stalls;

    /* Range over blocks that HAVE a σ: a σ-less block (< 4 items) must not
     * count as the first one, or sigma_lo would stay 0 for the session. */
    double s = g_blocks.loop_sigma;
    if (s > 0.0) {
        if (!(g_blocks.sigma_lo > 0.0) || s < g_blocks.sigma_lo) g_blocks.sigma_lo = s;
        if (s > g_blocks.sigma_hi) g_blocks.sigma_hi = s;
    }
    g_blocks.loops_done++;

    const SoftVerdict v = softdown_close_block(loop_idx, final_pass);

    if (v.quarantine) {
        quarantine_blocks(v.first_blk, loop_idx, v.base_slot);
        recompute_pass_ranks();
    }

    /* Stamp the verdict and publish into the ring buffer under s_loop_mux so
     * GET /loops never observes a torn or overwritten slot on ring wraparound.
     * If a carried short-pass check quarantined earlier blocks in
     * [v.first_blk .. loop_idx-1], mark them in the same critical section. */
    if (row) {
        row->soft_mask   = v.soft_mask;
        row->trip_mask   = v.trip_mask;
        row->mean_mask   = v.mean_mask;
        row->quarantined = v.quarantine ? 1 : 0;
        row->clear_sig   = v.clear_sig;
        portENTER_CRITICAL(&s_loop_mux);
        int seq = g_blocks.loop_hist_n;
        if (v.quarantine && v.first_blk < loop_idx) {
            int oldest = seq > LOOP_HIST ? seq - LOOP_HIST : 0;
            int from_b = v.first_blk > oldest ? v.first_blk : oldest;
            for (int b = from_b; b < seq; b++)
                g_blocks.loop_hist[b % LOOP_HIST].quarantined = 1;
        }
        g_blocks.loop_hist[seq % LOOP_HIST] = *row;
        __atomic_store_n(&g_blocks.loop_hist_n, seq + 1, __ATOMIC_RELEASE);
        portEXIT_CRITICAL(&s_loop_mux);
        if (seq == LOOP_HIST)
            evlog("Block history full (%d blocks) - keeping newest %d", LOOP_HIST, LOOP_HIST);
    }
    return v;
}

/* A VALID item was measured: pass mean/σ and the top list of /status from
 * results[], at most every LIVE_RANK_MS. The row's own R is final already. */
static void publish_valid(void)
{
    static int64_t s_live_us;            /* end of the last recompute */
    if (esp_timer_get_time() - s_live_us < LIVE_RANK_MS * 1000LL) return;
    recompute_pass_ranks();
    s_live_us = esp_timer_get_time();
}
/* ── Block close ───────────────────────────────────────────────────────
 * One measuring pass is one block. Closing one freezes the per-block σ, appends
 * the /loops row and checks for soft-down. Returns the SoftVerdict. */
static SoftVerdict close_block(int block_idx, bool final_pass)
{
    double m = 0.0, s = 0.0;
    if (s_blk_n >= 1) m = s_blk_sum / s_blk_n;
    if (s_blk_n >= 4) {
        double v = (s_blk_sumsq - s_blk_n * m * m) / (s_blk_n - 1);
        s = v > 0.0 ? sqrt(v) : 0.0;
    }
    g_blocks.loop_sigma = s;             // "last closed block" in /status
    SoftVerdict v = record_loop(m, block_idx, final_pass); // before the clear of the sums
    recompute_pass_ranks();
    s_blk_sum = s_blk_sumsq = 0.0;
    s_blk_n   = 0;
    return v;
}

/* What one session fixes at its start, and where it stands. */
typedef struct {
    bool    euro, scoring_only, accumulate;   /* the last two: ?maxruns=0, ?passes=0 */
    bool    meas_cont;                        /* ?mpasses=0: continuous measuring on one pool */
    int     nm, mx, fix;                      /* main numbers drawn, of how many, fixed ones */
    int     pool_nm, pool_ne;                 /* pool sizes, main and bonus */
    uint8_t pool_main[POOL_SLOTS];            /* fixed mode may hold every number */
    uint8_t pool_euro[POOL_EURO_12];
    float   pool_main_z[POOL_SLOTS], pool_euro_z[POOL_EURO_12];   /* their ΣR */
    int     round;                            /* 1.. */
    int     block;                            /* index of the open block of the pass */
    bool    space_full;                       /* results[] has no room for another round */
} Session;

typedef enum {
    ROUND_NEXT,      /* closed, go on */
    ROUND_LAST,      /* closed, the session ends */
    ROUND_ABORTED,   /* left part-way: the open block still has to be merged */
} RoundEnd;

/* Clears the last session's published state and finds the nodes. */
static void session_reset(void)
{
    /* BEFORE the state goes RUNNING, which is the moment /status starts serving
     * the pool: the previous SESSION's numbers must not survive into this one.
     * Everything up to the first scoring pass — discovery, the opening sweep —
     * would otherwise show them, and there is nothing on screen to say they
     * are stale. */
    pool_withdraw();

    g_ctl.state           = ELOTTO_RUNNING;
    g_ctl.phase           = PHASE_CALIBRATE;
    g_ctl.noise_stalled   = false;
    g_ctl.fault[0]        = '\0';
    g_run.items_done      = 0;
    archive_session_begin();
    scorelog_session_begin();
    nodes_session_begin();
    diag_session_begin();
    softdown_session_begin();
    s_limit_end = false;
    // unlimited / runs_cap / scoring_passes are session parameters from /start and are NOT reset
    // here — they tag the session.
    g_run.round           = 0;
    g_run.round_base      = 0;
    g_run.round_item_base = 0;
    g_run.round_start_ms  = 0;
    g_run.round_total     = 0;
    g_run.scoring_done    = 0;
    g_run.scoring_total   = 0;
    g_run.scoring_pass    = 0;
    g_run.scoring_euro    = 0;
    g_run.meas_pass       = 0;
    g_run.scoring_start_ms = 0;
    /* abort_requested and paused: cleared by /start, not here (see there). */
    g_run.elapsed_ms      = 0;

    g_blocks.loop_sigma      = 0.0;
    g_blocks.loops_done      = 0;
    portENTER_CRITICAL(&s_loop_mux);
    __atomic_store_n(&g_blocks.loop_hist_n, 0, __ATOMIC_RELEASE);
    portEXIT_CRITICAL(&s_loop_mux);
    g_blocks.sigma_lo        = 0.0;
    g_blocks.sigma_hi        = 0.0;
    g_run.cal_did_sweep   = false;
    // A new session must not inherit the previous one's calibration age: the
    // rig may have been idle for hours, and the opening insertion is where the
    // operating point has to be established rather than assumed.
    calibrate_forget();
    s_blk_sum = s_blk_sumsq = 0.0;  s_blk_n = 0;
    pool_session_begin();
    focus_reset();
    // Block history in PSRAM, for the life of the app (allocated once), so a
    // finished session's table stays readable.
    if (!g_blocks.loop_hist)
        g_blocks.loop_hist = heap_caps_calloc(LOOP_HIST, sizeof(LoopStat), MALLOC_CAP_SPIRAM);
    /* Open a new section in this node's own window log. The slaves do
     * the same off their latch transition, which the discovery below is about
     * to trigger — so all boundaries land within one command of each
     * other without a wire field to carry them. */
    camera_winlog_new_session();
    camera_winlog_reset_record();
    // Re-discover every session: a node that was powered off last time joins
    // this one, and one that vanished does not sit in the table as a phantom.
    nodes_discover();

    // A camera that is not ready aborts the session here.
    camera_source_begin();
    g_run.win_n_score = g_run.win_n_pass = 0;
    g_run.stack_free_min = 0;
}

/* Mode, fixed numbers and pool sizes from the /start parameters. */
static void session_plan(Session *s)
{
    bool euro = s->euro = (g_cfg.mode == MODE_EUROJACKPOT);
    int  nm   = s->nm   = euro ? 5 : 6;
    int  mx   = s->mx   = euro ? 50 : 49;
    /* ?fix= numbers in every combination; /start validated the range, this
     * only guards against a stale value from a curl-less path. */
    int  fix     = g_cfg.pool_fix;
    if (fix != 0 && (fix < (euro ? FIX_MIN_50 : FIX_MIN_49) || fix > nm)) fix = 0;
    if (g_cfg.runs_cap == 0) fix = 0;
    g_cfg.pool_fix = s->fix = fix;

    /* passes==0 is the continuous-scoring flag (only legal with maxruns==0),
     * NOT an out-of-range value to reset. */
    if (g_cfg.scoring_passes != 0 &&
        (g_cfg.scoring_passes < SCORE_PASSES_MIN || g_cfg.scoring_passes > SCORE_PASSES_MAX))
        g_cfg.scoring_passes = SCORE_PASSES_DEFAULT;
    if (g_cfg.meas_passes != 0 &&
        (g_cfg.meas_passes < MEAS_PASSES_MIN || g_cfg.meas_passes > MEAS_PASSES_MAX))
        g_cfg.meas_passes = MEAS_PASSES_DEFAULT;
    if (g_cfg.runs_cap == 0 && g_cfg.meas_passes == 0)
        g_cfg.meas_passes = MEAS_PASSES_DEFAULT;

    /* ── The scoring-only extension ────────────────────────────────────
     * maxruns==0: no combination pass. The session just scores every number,
     * round after round, until Abort or SESSION_MAX_MS — the whole results[]/block/
     * compaction machinery below is bypassed, so none of its counters move.
     *   passes>=1  : each round re-scores from scratch (fresh sums).
     *   passes==0  : ONE continuous scoring, one pass per round, sums never
     *                reset (accumulate). */
    bool scoring_only = s->scoring_only = (g_cfg.runs_cap == 0);
    bool accumulate   = s->accumulate   = scoring_only && (g_cfg.scoring_passes == 0);
    s->meas_cont      = !scoring_only && (g_cfg.meas_passes == 0);

    g_run.scoring_total = (accumulate ? 1 : g_cfg.scoring_passes)
                             * (mx + (euro ? 12 : 0));

    // Pool sizes are variables, not constants: both are derived
    // from the per-round run cap, and every count downstream is derived from
    // them.
    s->pool_nm = euro ? POOL_MAIN_50 : POOL_MAIN_49;
    s->pool_ne = euro ? POOL_EURO_12 : 0;
    if (scoring_only) {
        /* No pass → no pool. score_run() with pool_size 0 publishes an empty
         * pool; the Top-10 comes straight from the sorted scoring table. */
        s->pool_nm = s->pool_ne = 0;
    } else if (g_cfg.unlimited) {
        if (g_cfg.runs_cap < 1 || g_cfg.runs_cap > UNLIM_RUNS_MAX)
            g_cfg.runs_cap = UNLIM_RUNS_DEFAULT;
        unlimited_pool_sizes(euro, nm, fix, g_cfg.runs_cap, &s->pool_nm, &s->pool_ne);
    }
    g_run.runs_total = scoring_only ? 0
                        : comb(s->pool_nm - fix, nm - fix) * (euro ? comb(s->pool_ne, 2) : 1);
}

/* Start line of the Log, buffers, opening sweep. false = the session ends. */
static bool session_open(const Session *s)
{
    session_clock_start();
    evlog("Session started - %s, scoring %.1f s, run %.1f s, %d runs/round, %d meas passes, sweep %s, fixed %d",
          s->euro ? "Eurojackpot" : "6 of 49", g_cfg.score_target_ms / 1000.0,
          g_cfg.run_target_ms / 1000.0,
          g_cfg.runs_cap, g_cfg.meas_passes,
          g_cfg.cal_budget_ms > 0 ? "on" : "off", s->fix);

    archive_full_begin();

    /* ── Opening insertion: the camera sweep ───────────────────────────
     * Before anything is displayed, so every node has its operating point
     * before the first bit that counts. */
    sweep("session start");
    if (g_ctl.abort_requested) { slave_abort(); return false; }
    return true;
}

/* Round boundary: withdraw the old pool, then a sweep if one is due. */
static bool round_begin(Session *s)
{
    const int round = ++s->round;
    g_run.round = round;
    /* Withdraw the previous round's pool HERE, at the boundary — not further
     * down where the scoring pass starts. The sweep insertion
     * sits between the two and takes a minute or more, and `round` has
     * already advanced: the info line would spend that whole time showing
     * the PREVIOUS round's numbers under the NEW round number, which is
     * exactly the reading error withholding it is meant to prevent. */
    pool_withdraw();

    /* Rounds after the first re-establish the operating point before scoring,
     * exactly as the session start does — the scoring runs choose the pool, so
     * they should not be the ones measured on a stale sweep. One of several
     * candidate points (after each scoring pass, before the pass): it sweeps only
     * when the dynamic interval has run out. `?cal=0` never sweeps. */
    if (round > 1) {
        /* `cal_did_sweep` means "a sweep ran since the previous block"
         * (its /loops row): the round has several candidate points and
         * most of them skip. */
        g_run.cal_did_sweep = false;
        sweep("round boundary");
        if (g_ctl.abort_requested) { slave_abort(); return false; }
    }
    return true;
}

/* Scores every number and picks the pool. false = aborted. */
static bool round_score(Session *s)
{
    const bool euro = s->euro, scoring_only = s->scoring_only, accumulate = s->accumulate;
    const int  nm = s->nm, mx = s->mx, fix = s->fix, round = s->round;

    /* ── Phase 0: scoring_passes over every number, keys summed  ── */
    g_ctl.phase = PHASE_SCORING;
    /* accumulate: one pass per round and the rows carry the single growing
     * scoring, so the bar fills over a pass and the rows are not cleared. */
    g_run.scoring_total  = (accumulate ? 1 : g_cfg.scoring_passes)
                              * (mx + (euro ? 12 : 0));
    g_run.scoring_done   = 0;
    g_run.scoring_pass   = 0;
    if (!accumulate || round == 1) score_rows_begin(mx, euro);
    /* A visible break between the sweep and the scoring: the page shows the
     * calibration bar finished and the scoring bar at 0 before the first
     * number appears. Nothing is measured; every window flushes the ring
     * first anyway. The break and the scoring clock restart only when a
     * fresh scoring begins — in accumulate mode round>1 just adds another
     * pass to the scoring already running. */
    if (!accumulate || round == 1) {
        g_run.scoring_start_ms = (uint32_t)elapsed_ms_now();
        run_gap_ms(SCORE_START_PAUSE_MS);
        if (g_ctl.abort_requested) { slave_abort(); return false; }
        g_run.scoring_start_ms = (uint32_t)elapsed_ms_now();
        focus_break_gap();
    } else if (g_ctl.abort_requested) { slave_abort(); return false; }
    pool_set_draw(nm, euro ? 2 : 0);
    /* The pool sizes come from the run cap, and are re-derived every
     * round because the cap is fixed while nothing else here is. No pass in
     * scoring-only mode, so the pool stays empty. */
    if (g_cfg.unlimited && !scoring_only)
        unlimited_pool_sizes(euro, nm, fix, g_cfg.runs_cap, &s->pool_nm, &s->pool_ne);
    /* The pool is already withdrawn — at the top of the round, and at
     * session start before the state went RUNNING. Nothing to clear here. */
    memset(s->pool_main, 0, sizeof(s->pool_main));
    memset(s->pool_euro, 0, sizeof(s->pool_euro));
    /* Keep the accumulator live across rounds in accumulate mode. */
    if (!accumulate || round == 1) {
        score_acc(0)->active = score_acc(1)->active = false;
    }
    int  eff_passes  = accumulate ? 1 : g_cfg.scoring_passes;
    bool score_reset = !accumulate || (round == 1);
    int  pass_base   = accumulate ? (round - 1) : 0;
    if (g_cfg.fake_pool && !scoring_only) {
        /* TEST ?fakepool=1: no scoring, a random pool — straight to the pass. */
        fake_pick_pool(mx, s->pool_nm, fix, s->pool_main, s->pool_main_z);
        if (euro) fake_pick_pool(12, s->pool_ne, 0, s->pool_euro, s->pool_euro_z);
        evlog("Pool FAKE (random, test)");
    } else {
        /* The snap's passes are the CLOSED ones: pass_base + this call's.
         * Accumulate: rounds before this one each closed theirs, so an
         * abort before round 1's pass closes stores nothing. */
        int cm = score_run(mx, s->pool_nm, false, eff_passes, score_reset, pass_base);
        score_snap_put(score_acc(0), false, pass_base + cm, accumulate);
        if (g_ctl.abort_requested) return false;
        if (euro) {
            int ce = score_run(12, s->pool_ne, true, eff_passes, score_reset, pass_base);
            score_snap_put(score_acc(1), true, pass_base + ce, accumulate);
            if (g_ctl.abort_requested) return false;
        }
        /* The pick, once the scoring is over — main and bonus pool alike.
         * No pool without a pass. */
        if (!scoring_only) {
            if (!score_pick_pool(0, s->pool_main, s->pool_main_z, fix)) return false;
            if (euro && !score_pick_pool(1, s->pool_euro, s->pool_euro_z, 0)) return false;
        }
    }
    return true;
}

/* Measures the j-th combination of the round's order into results[]. */
static void item_measure(const Session *s, int j, int main_combos)
{
    const bool euro = s->euro;
    const int  nm = s->nm, fix = s->fix;

    /* ⛔ No block boundary inside a measuring pass. A pass is one block, so
     * every block of a session holds the same item count. */

    /* Uncapped and unrepeated within the pass: every i comes up once. */
    int i  = s_perm[j];
    int mi = i % main_combos;
    int ei = euro ? (i / main_combos) : 0;
    int slot = g_run.round_base + j;       // measurement order, session-wide
    RunResult *r = &g_arch.results[slot];
    /* ⚠ The slot is reused (compaction, earlier sessions) and
     * Eurojackpot writes only 5 of the 6 nums: clear the tail, or a
     * stale nums[5] shows up as a sixth number. */
    memset(r->nums, 0, sizeof(r->nums));
    if (fix > 0) {
        /* The fixed numbers plus the mi-th choice of the free part,
         * merged ascending. */
        uint8_t fr[6] = {0};
        if (nm > fix)
            nth_combination(s->pool_main + fix, s->pool_nm - fix, nm - fix, mi, fr);
        for (int a = 0; a < fix; a++) r->nums[a] = s->pool_main[a];
        for (int a = 0; a < nm - fix; a++) r->nums[fix + a] = fr[a];
        pool_sort(r->nums, nm);
    } else
        nth_combination(s->pool_main, s->pool_nm, nm, mi, r->nums);
    if (euro)
        nth_combination(s->pool_euro, s->pool_ne, 2, ei, r->euro);
    else
        r->euro[0] = r->euro[1] = 0;

    // The draw goes on the HTML card BEFORE the trigger, so the
    // numbers on screen match the window being sampled.
    focus_publish(FOCUS_DRAW, r->nums, nm, r->euro, euro ? 2 : 0);

    // One broadcast starts every node, then measure locally — all of
    // them integrate the same window, which is the premise the sqrt(n)
    // combine rests on. Every session flushes the ring first, so the
    // bits credited to this item were captured during it.
    // Identical to the scoring window by construction now: both go
    // through measure_window(), which is the point of it.
    WindowMeas w;
    int k = measure_window(&w, false);
    if (g_ctl.abort_requested) {
        g_run.elapsed_ms = elapsed_ms_now();
        return;
    }

    archive_store(slot, &w);
    /* The same window into this node's own ring, tagged with the
     * combination id so /camlog lines up against results[] — which
     * compaction will have eaten by the next round boundary. */
    master_winlog((uint32_t)(i + 1));
    softdown_add_item(&w);

    r->index     = i + 1;
    r->block     = (uint16_t)s->block;
    r->round     = (uint16_t)s->round;
    row_fill(r, &w);    /* R and every column, final */
    r->skip_rank = 0;   /* quarantine only at block close on soft-down trip */
    /* Once the row is complete: the board copies it, because it has to name
     * the measurement without results[], which compaction will have taken. */
    wsig_note(r, w.wsig, r->have_mask, 0, 0);
    combo_item_add(i, r->nums, r->euro, rank_key(r), (double)r->z_score, k > 0);
    if (k > 0) {
        s_blk_sum += w.z;  s_blk_sumsq += w.z * w.z;  s_blk_n++;
    }

    g_arch.runs_completed = slot + 1;  // AFTER the row is complete: readers
                                         // (/status, /extremes) trust the rows
    g_run.items_done++;               // session progress; compaction never lowers it
    /* The recompute runs inside the gap: only what it left of it is waited. */
    int64_t calc_us = esp_timer_get_time();
    if (k > 0) publish_valid();      // top/low + pass health
    g_run.elapsed_ms     = elapsed_ms_now();
    calc_us = esp_timer_get_time() - calc_us;
    run_gap_ms(gap_for(false) - (int)(calc_us / 1000));   /* < 0 = no wait */
}

/* One round: boundary, scoring, the pass over the pool, block close. */
static RoundEnd round_run(Session *s)
{
    if (!round_begin(s) || !round_score(s)) return ROUND_ABORTED;
    const bool euro = s->euro;
    const int  nm = s->nm, fix = s->fix;

    if (s->scoring_only) {
        /* No pool, no pass: the scoring span is the whole round. Loop back
         * to score again (passes>=1) or to add another pass to the one
         * growing scoring (passes==0). Ends on Abort or
         * after SESSION_MAX_MS. */
        g_run.scoring_pass = 0;
        focus_off();
        g_run.elapsed_ms = elapsed_ms_now();
        if (g_ctl.abort_requested) return ROUND_ABORTED;
        return ROUND_NEXT;
    }
    pool_log(s->pool_main, s->pool_nm, s->pool_euro, euro ? s->pool_ne : 0, fix);
    g_run.scoring_pass = 0;
    focus_off();

    /* Publish the pool that is actually about to be measured — EVERY path.
     * The UI shows it under the scoring bar for the whole run, and
     * it is the one thing that changes from round to round. */
    pool_publish(s->round, s->pool_main, s->pool_main_z, s->pool_nm,
                 s->pool_euro, s->pool_euro_z, s->pool_ne);

    /* Everything derived from the pool sizes, which are the run cap's
     * answer (unlimited_pool_sizes()). At the
     * minimum (pool == draw size) this is exactly ONE combination. */
    int main_combos = comb(s->pool_nm - fix, nm - fix);
    int euro_combos = euro ? comb(s->pool_ne, 2) : 1;
    int full_combos = main_combos * euro_combos;
    /* s_perm is NUM_RUNS wide and the shuffle below indexes the WHOLE
     * space, so the space must fit it. A pool above that is a hard stop,
     * not a silent clamp: truncating would measure a subset and publish
     * it as complete. */
    if (full_combos > NUM_RUNS) {
        snprintf(g_ctl.fault, sizeof(g_ctl.fault),
                 "combination space %d exceeds NUM_RUNS %d — pool grew past "
                 "its scored proposal; session aborted",
                 full_combos, NUM_RUNS);
        printf("pass: %s\n", g_ctl.fault);
        g_ctl.abort_requested = true;
        return ROUND_ABORTED;
    }

    /* ── The pass's own sweep  ──────────────────────────────────
     * Default Eurojackpot scoring is 1240 windows (~2.5 h at ?srun=5 and 40 %
     * gap), so without this the pass — the only phase that writes results[] —
     * could start on an operating point certified long before, while `raw_sigma`
     * is non-stationary per node on a timescale of minutes. The sweep costs its
     * budget (10 s default) against a multi-hour round.
     *
     * It is NOT a block boundary: it runs outside any measuring pass, so a rung
     * that moves here never shifts mid-block.
     *
     * It also makes the /loops camera fields answerable: camera_calibrate()
     * resets the statistics, so `cam_sig`/`cam_rsig`/`cam_px` on the pass
     * block's row now describe the pass instead of the scoring that
     * dominated the accumulation.
     *
     * Placed after the combination-space check so an aborting round does
     * not pay for a sweep, and before round_start_ms is stamped so the
     * sweep stays out of the measuring clock. */
    int  mpasses   = s->meas_cont ? 0 : g_cfg.meas_passes;
    bool meas_cont = s->meas_cont;
    /* Safety net: never repeat a single combination back-to-back in place
     * (/start already refuses mpasses != 1 when the pool holds only 1 combo). */
    if (full_combos <= 1) { mpasses = 1; meas_cont = false; }

    sweep("before the pass");
    if (g_ctl.abort_requested) { slave_abort(); return ROUND_ABORTED; }

    combo_round_begin(s->round, full_combos);
    softdown_drop_pass();

    g_run.runs_total = full_combos;
    if (!meas_cont) {
        g_run.round_item_base = g_run.items_done;
        /* Stamped HERE and not at `round++`: both sweeps and the scoring pass sit
         * between the two, and neither measures a combination. */
        g_run.round_start_ms  = (uint32_t)elapsed_ms_now();
        g_run.round_total     = full_combos * mpasses;
    }

    int  last_combo = -1;
    bool need_snap  = true;
    for (int mp = 0; meas_cont || mp < mpasses; mp++) {
        g_run.meas_pass = mp + 1;

        /* Make room rather than stop. Only when this pass would not fit, so a
         * session that never fills the buffer keeps every row it measured. */
        if (g_cfg.unlimited && g_arch.runs_completed + full_combos > NUM_RUNS) {
            compact_rows();
            softdown_drop_pass();
            need_snap = true;
        }
        if (g_ctl.abort_requested) {
            g_run.meas_pass = 0; softdown_drop_pass(); combo_round_close();
            return ROUND_LAST;
        }

        /* ⚠ runs_completed, NOT items_done. round_base is an INDEX into
         * results[]; items_done is a monotone count of items measured. */
        g_run.round_base = g_arch.runs_completed;
        int room = NUM_RUNS - g_arch.runs_completed;
        int pass_total = full_combos;
        if (pass_total > room) { pass_total = room; s->space_full = true; }
        if (pass_total <= 0) {
            s->space_full = true;
            g_run.meas_pass = 0;
            softdown_drop_pass();
            combo_round_close();
            session_end_limit("results buffer full");
            return ROUND_LAST;
        }
        if (meas_cont) {
            g_run.round_item_base = g_run.items_done;
            g_run.round_start_ms  = (uint32_t)elapsed_ms_now();
            g_run.round_total     = pass_total;
        } else if (s->space_full) {
            g_run.round_total = (g_run.items_done - g_run.round_item_base) + pass_total;
        }

        /* ── One measuring pass: every combination of THIS round's pool once,
         * in a fresh Fisher-Yates order (never back-to-back across passes). */
        for (int i = 0; i < full_combos; i++) s_perm[i] = (uint16_t)i;
        for (int i = 0; i < pass_total; i++) {
            int j = i + (int)(fast_rng() % (uint32_t)(full_combos - i));
            uint16_t t = s_perm[i]; s_perm[i] = s_perm[j]; s_perm[j] = t;
        }
        if (pass_total > 1 && last_combo >= 0 && s_perm[0] == (uint16_t)last_combo) {
            int sw = 1 + (int)(fast_rng() % (uint32_t)(pass_total - 1));
            uint16_t t = s_perm[0]; s_perm[0] = s_perm[sw]; s_perm[sw] = t;
        }

        softdown_pass_start(s->block, g_run.round_base);
        if (need_snap) { combo_pass_begin(); need_snap = false; }
        g_ctl.phase = PHASE_MEASURING;
        for (int j = 0; j < pass_total; j++) {
            session_limit_check();
            if (g_ctl.abort_requested) { slave_abort(); g_run.meas_pass = 0; softdown_drop_pass(); return ROUND_ABORTED; }
            // Between runs, never inside one: the run just finished is kept and
            // j does not advance, so nothing is lost or duplicated.
            pause_gate();
            if (g_ctl.abort_requested) { slave_abort(); g_run.meas_pass = 0; softdown_drop_pass(); return ROUND_ABORTED; }
            item_measure(s, j, main_combos);
            if (g_ctl.abort_requested) { slave_abort(); g_run.meas_pass = 0; softdown_drop_pass(); return ROUND_ABORTED; }
        }
        last_combo = pass_total > 0 ? (int)s_perm[pass_total - 1] : -1;

        /* Each measuring pass closes as its own block (/loops + soft-down).
         * Pass sums carry over until > half of live nodes reach NODE_SOFT_MIN_N;
         * compaction waits for that check (so quarantine_blocks() and
         * trip_record_range() still see every row) unless a sweep runs between
         * passes — sweep() drops open pass sums and compacts immediately.
         * On the final pass of a round (or when the next pass would force
         * compaction), judge if >= 2 nodes (or the lone live node) reached
         * NODE_SOFT_MIN_N; otherwise drop the carried sums. */
        bool final_pass = (!meas_cont && mp + 1 >= mpasses)
                          || s->space_full
                          || g_arch.runs_completed >= NUM_RUNS
                          || (g_cfg.unlimited && g_arch.runs_completed + full_combos > NUM_RUNS);
        SoftVerdict v = close_block(s->block, final_pass);
        if (v.quarantine)
            combo_pass_rollback();
        s->block++;
        if (v.checked) {
            compact_rows();
            need_snap = true;
        }
        recompute_pass_ranks();

        if (g_ctl.abort_requested) {
            g_run.meas_pass = 0; softdown_drop_pass(); compact_rows(); combo_round_close();
            return ROUND_LAST;
        }
        if (s->space_full || g_arch.runs_completed >= NUM_RUNS) {
            char why[80];
            snprintf(why, sizeof(why), "results buffer full (%d items) after round %d",
                     g_run.items_done, s->round);
            g_run.meas_pass = 0;
            softdown_drop_pass();
            compact_rows();
            combo_round_close();
            session_end_limit(why);
            return ROUND_LAST;
        }

        /* Sweep candidate between measuring passes (same mechanism as scoring passes). */
        if (meas_cont || mp + 1 < mpasses) {
            g_run.cal_did_sweep = false;
            if (sweep("measuring pass")) {
                compact_rows();
                need_snap = true;
            }
            if (g_ctl.abort_requested) {
                slave_abort(); g_run.meas_pass = 0; softdown_drop_pass(); combo_round_close();
                return ROUND_ABORTED;
            }
            g_ctl.phase = PHASE_MEASURING;
        }
    }
    g_run.meas_pass = 0;
    softdown_drop_pass();
    compact_rows();
    combo_round_close();
    if (g_ctl.abort_requested) return ROUND_LAST;
    return ROUND_NEXT;
}

/* After an abort: publish the measured prefix. */
static void session_close_open_block(const Session *s)
{
    /* Aborted. results[0..runs_completed) is already compact and already
     * published item by item. The partial block is deliberately NOT given a
     * /loops row: every stored row describes a full block. */
    recompute_pass_ranks();   /* ranks from the valid prefix */
}

/* ── The session: ROUNDS until Abort ──────────────────────────────
 *
 * calibrate → Phase 0 scoring → every combination of the scored pool measured
 * ?mpasses= times, each pass in a fresh Fisher–Yates order → score again. No gate
 * between scoring and the pass. It ends on Abort, after SESSION_MAX_MS, or when
 * the full table is full (without one: when results[] is). Every
 * measuring pass is one block: at its end the block closes — the unit of the
 * /loops row; pass soft-down sums carry across passes until > half of live
 * nodes reach NODE_SOFT_MIN_N (unless a sweep drops them or the round ends) —
 * and a camera sweep may run before the next pass or the next round.
 *
 * results[] fills in MEASUREMENT order (results[j] = j-th item measured, its
 * combination id in .index) and ACCUMULATES across rounds, so the prefix
 * [0..runs_completed) is always the complete record: publishing and an abort
 * both read it directly. ⚠ pass_compact() runs after a pass's soft-down check,
 * after a sweep between passes, before an overflowing pass, and at the round
 * boundary, after which the prefix is the extremes plus survivors, not every
 * row measured; the moments of the dropped ones are in s_drop_* (archive.c). */
void elotto_task(void *pvParam)
{
    static Session ses;
    Session *s = &ses;
    memset(s, 0, sizeof(*s));
    session_reset();
    session_plan(s);

    /* ── Rounds ────────────────────────────────────────────────────────
     * Every session is rounds: score, measure that pool ?mpasses= times,
     * score again. No pool-confirmation gate. Each round re-scores every
     * number from scratch and keeps only as many of the best as fit `runs_cap`
     * measurement runs. When it ends: comment above elotto_task().
     *
     * results[] keeps filling across rounds — nothing is cleared between them —
     * so every ranking and the pass mean/σ run on the union of all rounds
     * measured so far. Each measuring pass is closed as its own block. */
    RoundEnd end = session_open(s) ? ROUND_NEXT : ROUND_ABORTED;
    while (end == ROUND_NEXT) end = round_run(s);
    if (end == ROUND_ABORTED) session_close_open_block(s);
    diag_close_span();

    /* Tell the nodes the session is over. slave_abort() is a broadcast
     * 'A'. Sending it here covers both exits; on the abort path it is the
     * second 'A' and costs one datagram, because the slaves' g_abort is reset
     * at the head of every 'M'/'K' anyway. */
    slave_abort();
    focus_off();
    g_run.elapsed_ms = elapsed_ms_now();
    bool aborted = g_ctl.abort_requested && !s_limit_end;
    evlog("Session %s after %d items", aborted ? "aborted" : "done",
          g_run.items_done);
    g_ctl.state      = aborted ? ELOTTO_ABORTED : ELOTTO_DONE;
    g_ctl.paused     = false;   /* cleared AFTER state leaves RUNNING so /pause cannot re-arm it */
    __atomic_store_n(&g_ctl.task_alive, false, __ATOMIC_RELEASE);
    vTaskDelete(NULL);
}
