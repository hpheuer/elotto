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

SessionCfg g_cfg = { .k_z = RANK_W_DEFAULT, .lam = RANK_LAM_DEFAULT };
SessionCtl g_ctl;
RunStatus  g_run;
BlockStats g_blocks;

/* v3: rounds until Abort, every combination once WITHIN a round. The
 * cross-loop accumulators (Σz, high/low water marks) are gone with the loops
 * themselves — results[] IS the whole record, raw, in measurement order.
 *
 * Running sums instead, two scopes:
 *  - the BLOCK (between two camera sweeps) feeds the per-block σ,
 *    the /loops row and the drift regression;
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

/* Not static: nodes.c seeds the link's sequence number from it. One generator
 * with one state, shared exactly as it was when both callers lived in this
 * file — a second instance would be a second stream, which is not what any of
 * this wants. */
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
                                         : g_cfg.run_target_ms);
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
 * NULL yield callback: the master aborts between runs, never inside one, so
 * there is nothing to poll mid-run. A false return means the run produced no
 * usable z and the caller must not score it — a short run is not a small run,
 * its z would be normalised by a √segments it never reached. */
static bool gcp_zscore_ok(int nseg, double *out)
{
    return gcp_zscore_raw(nseg, NULL, out) == GCP_OK;
}

static void score_one_run(RunResult *r, WindowMeas *w);
static void   session_limit_check(void);

/* Which nodes entered a combine of the open block. record_loop() reads it at
 * the close to decide whether a trip could have contaminated anything. */
static node_mask_t s_blk_contrib;

/* Consecutive clean blocks while a node is soft_down (sticky clear). */
static uint8_t s_soft_clean[MAX_NODES];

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
    while (!camera_ring_flushed() && esp_timer_get_time() < limit)
        vTaskDelay(1);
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
 * scoring is over — and it no longer snaps: the caller stores the snap so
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
            ScoreItem *row = score_row(euro_pool, k);
            WindowMeas w;
            RunResult  r;
            memset(&r, 0, sizeof(r));
            r.round = (uint16_t)g_run.round;
            r.index = k;
            if (euro_pool) r.euro[0] = (uint8_t)k;
            else           r.nums[0] = (uint8_t)k;
            score_one_run(&r, &w);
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
                    row->sum = (float)A->sum[k];
                    /* Saturate: continuous scoring runs far past 255 passes. */
                    if (ranked && row->sum_n < UINT16_MAX) row->sum_n++;
                    if (row->passes < UINT16_MAX) row->passes++;
                }
            }
            if (row) row->r = r;
            g_run.scoring_done++;
            g_run.elapsed_ms = elapsed_ms_now();
            run_gap_ms(gap_for(true));
        }
        last = n_order ? order[n_order - 1] : 0;
        score_health_pass(zn, zs, zss);
        closed++;
        score_publish_live(ix);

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
            if (calibrate_all(euro_pool ? "scoring pass, euro numbers" : "scoring pass"))
                g_run.cal_did_sweep = true;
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

/* ── One measured window, and the only place a window is measured ──────────
 * Trigger every node, settle, measure locally, collect the replies, combine.
 * ⚠ Add a channel HERE and both callers get it.
 *
 * What deliberately stays OUT: the focus panel (only the caller knows whether a
 * number or a draw belongs on screen) and everything archival — results[],
 * blocks, the pairwise matrix. A scoring run is not an item and must
 * never reach the pass statistics.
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

/* ── The cameras against the reference of R ─────────────────────────────
 * R takes a node's value as N(0,1) under chance. Session moments per node and
 * channel, scoring and pass alike; a node off that reference (REF_*, sensor.h)
 * would rank windows by its camera, so it is named in the Log, once per
 * channel, and flagged in /status. Excludes nothing. */
static struct { double s, ss; uint32_t n; } s_ref[MAX_NODES][AGREE_COLS];
static uint8_t s_ref_logged[MAX_NODES];

static void ref_check(const WindowMeas *w)
{
    static const char *const NAME[AGREE_COLS] = { "Z", "Mau", "Ser", "Disp", "Byt" };
    for (int i = 0; i < MAX_NODES && i < g_net.node_count; i++) {
        NodeStatus *N = &g_net.nodes[i];
        if (!w->have[i]) continue;
        N->ref_n++;
        for (int c = 0; c < AGREE_COLS; c++) {
            double v = (double)w->u[c][i];
            if (!isfinite(v)) continue;
            s_ref[i][c].s += v; s_ref[i][c].ss += v * v;
            double n = (double)++s_ref[i][c].n, m = s_ref[i][c].s / n;
            double sd = sample_sigma((int)n, s_ref[i][c].s, s_ref[i][c].ss);
            N->ref_mean[c] = (float)m;
            N->ref_sd[c]   = (float)sd;
            if (n < REF_MIN_N) continue;
            const uint8_t bit = (uint8_t)(1u << c);
            bool bad = fabs(m) > fmax(REF_MEAN_MAX, REF_SE * sd / sqrt(n)) ||
                       fabs(sd - 1.0) > fmax(REF_SD_MAX, REF_SE / sqrt(2.0 * n));
            if (bad) N->ref_bad |= bit; else N->ref_bad &= (uint8_t)~bit;
            if (bad && !(s_ref_logged[i] & bit)) {
                s_ref_logged[i] |= bit;
                evlog("%s: %s off the reference of R - mean %+.2f sigma %.2f over %d windows",
                      i == 0 ? "master" : N->ip, NAME[c], m, sd, (int)n);
            }
        }
    }
}

static int measure_window(WindowMeas *w, bool scoring)
{
    int nseg = segments_for(scoring);
    if (scoring) g_run.win_n_score++; else g_run.win_n_pass++;
    /* Least free stack so far (bytes on this port), sampled between windows:
     * the high-water mark keeps the peak of the sweep in between. */
    g_run.stack_free_min = (uint32_t)uxTaskGetStackHighWaterMark(NULL);
    slave_trigger(nseg);
    bool   fresh = onset_settle();
    double zm = 0.0;
    bool   zok = fresh && gcp_zscore_ok(nseg, &zm);
    /* The master's own window Maurer z, from the run just finished. */
    double maum = zok ? gcp_last_maurer() : NAN;
    double serm = zok ? gcp_last_serial() : NAN;
    double bytm = zok ? gcp_last_bytechi() : NAN;
    /* The master's own window σ NOW, before waiting for the slaves: its camera
     * keeps adding mini-runs to the window statistics until the next flush, so
     * read later it would span more bits than the z above, by an amount that
     * follows the network. A slave reads its own when it replies. */
    camera_get_stats(&s_master_cs);
    s_master_mau  = maum;
    s_master_win  = zok;
    /* The master's own time slots, at the same instant and for the same reason. */
    static float sl[MAX_NODES][EL_SLOTS];
    for (int i = 0; i < MAX_NODES; i++)
        for (int t = 0; t < EL_SLOTS; t++) sl[i][t] = NAN;
    if (zok) camera_win_slots(el_slot_us(nseg), sl[0], EL_SLOTS);
    focus_off();
    if (fresh && !zok) node_camera_failed(0, "stalled mid-run");
    else               node_flush_result(0, fresh);
    if (nodes_have_slaves()) nodes_collect(LINK_MEAS_MS_FOR(nseg), true);

    w->z = 0.0; w->mask = 0;
    w->k = gather_and_combine(zm, zok, w->znode, w->have, &w->z, &w->mask);
    for (int i = 1; i < MAX_NODES && i < g_net.node_count; i++)
        if (w->have[i]) node_slots(i - 1, sl[i]);
    w->sync = el_win_ms(nseg) < SYNC_MIN_MS ? NAN : window_sync(sl, w->mask);
    /* Now, before the next 'M' overwrites the slaves' values. */
    /* Mini-runs behind a window σ: the node's own count — its camera runs on
     * until the read, so it is above the nseg commanded — or, from a slave that
     * sends none (,mn=), those of nseg. */
    const float nominal = (float)nseg * GCP_SEGMENT_BITS / 3200.0f;
    for (int i = 0; i < MAX_NODES; i++) {
        const bool   slave = i > 0 && i < g_net.node_count;
        const NodeStatus *N = &g_net.nodes[i];
        float mau = slave ? N->cam_mau_now  : (float)maum;
        float ser = slave ? N->cam_ser_now  : (float)serm;
        float byt = slave ? N->cam_byt_now  : (float)bytm;
        int mn = slave ? N->cam_wsig_n_now
               : i == 0 ? s_master_cs.win_sigma_samples : 0;
        w->wsig[i] = slave ? N->cam_wsig_now
                   : (i == 0 && zok && s_master_cs.win_sigma_samples > 0)
                   ? (float)s_master_cs.win_sigma : NAN;
        const bool h = w->have[i];
        w->u[0][i] = h ? (float)w->znode[i] : NAN;
        w->u[1][i] = h ? mau : NAN;
        w->u[2][i] = h ? ser : NAN;
        w->u[3][i] = h ? disp_u(w->wsig[i], mn > 1 ? (float)mn : nominal) : NAN;
        w->u[4][i] = h ? byt : NAN;
    }
    ref_check(w);
    return w->k;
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
    row_fill(r, w);
    /* The node table's Z column is the session mean of every raw per-run z,
     * scoring included. Only that display mean: the pairwise matrix and the
     * block accumulators stay pass-only (a scoring run is not an item). */
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (!w->have[i]) continue;
        NodeStatus *N = &g_net.nodes[i];
        N->z_n++;
        N->z_mean += (w->znode[i] - N->z_mean) / (double)N->z_n;
    }
    /* This node's own window log, tag 0 = a scoring run: it has no item
     * to be filed under, and leaving scoring out would put an unexplained gap
     * of ~60 windows at every round boundary in the one time series that is
     * supposed to make gaps impossible to misread. The slaves log their
     * scoring windows too, tagged with the 'M' sequence. */
    master_winlog(0);
}

/* Effective variance of the Stouffer combine under the measured per-node σ
 * and pairwise r: Var(Σz_i/√k) = (Σσ_i² + 2 Σ_{i<j} r_ij σ_i σ_j) / k.
 * Equals 1 when every node is unit-variance and independent. */
static double compute_v_eff(void)
{
    int n = g_net.node_count;
    if (n < 1) return 1.0;
    /* Active (ok and not soft-down) nodes only. */
    int idx[MAX_NODES], k = 0;
    double sig[MAX_NODES];
    for (int i = 0; i < n && i < MAX_NODES; i++) {
        if (!g_net.nodes[i].ok || g_net.nodes[i].soft_down) continue;
        idx[k] = i;
        sig[k] = g_net.nodes[i].sigma > 0.0 ? g_net.nodes[i].sigma : 1.0;
        k++;
    }
    if (k < 1) return 1.0;
    if (k == 1) return sig[0] * sig[0];
    double num = 0.0;
    for (int a = 0; a < k; a++) {
        num += sig[a] * sig[a];
        for (int b = a + 1; b < k; b++) {
            int i = idx[a], j = idx[b];
            double r = (i < j) ? g_blocks.pair_r[i][j] : g_blocks.pair_r[j][i];
            num += 2.0 * r * sig[a] * sig[b];
        }
    }
    double v = num / (double)k;
    return (v > 1e-12) ? v : 1.0;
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

/* Round-boundary compaction, and the session's end once the full table has no
 * room for the next one. */
static void compact_rows(void)
{
    if (pass_compact()) session_end_limit("full table of measurements is full");
}

/* Independence diagnostics over every pair of nodes — free bookkeeping that
 * verifies the √n combine assumption. Ten nodes are 45 pairs, i.e. 45 ways for
 * the assumption to be false, and ONE correlated pair invalidates the combine.
 * So the worst pair is what gets published; an average would let one bad pair
 * hide behind 44 good ones.
 *
 * Moments are centered PER LOOP before merging into the session totals: pooling
 * raw values across loops would let each loop's random offset
 * (SE = 1/√n per node) masquerade as correlation.
 *
 * A pair only accumulates on runs where BOTH nodes contributed, so a node that
 * was dropped part-way through does not silently shift the other's mean. */
typedef struct {
    double sx, sy, sxx, syy, sxy;   // this loop
    int    n;
    double cxx, cyy, cxy;           // session, per-loop centered
    int    cn, cloops;
} PairAcc;

static PairAcc s_pair[MAX_NODES][MAX_NODES];   // upper triangle, i < j
static NodeAcc s_nacc[MAX_NODES];
static void pairs_reset(void)
{
    memset(s_pair, 0, sizeof(s_pair));
    memset(s_nacc, 0, sizeof(s_nacc));
}

/* Merge one run's per-node values in. `z[]` holds each node's own z and `have[]`
 * says which of them are real this run. */
static void pairs_add_run(const double *z, const bool *have)
{
    for (int i = 0; i < g_net.node_count; i++) {
        if (!have[i]) continue;
        s_nacc[i].s  += z[i];
        s_nacc[i].ss += z[i] * z[i];
        s_nacc[i].n++;
        /* Live session mean for the node table (Z / p columns). Online update
         * so /status always has a number during a long block, not only after
         * pairs_commit_block closes it. */
        {
            NodeStatus *N = &g_net.nodes[i];
            N->z_n++;
            N->z_mean += (z[i] - N->z_mean) / (double)N->z_n;
        }
        for (int j = i + 1; j < g_net.node_count; j++) {
            if (!have[j]) continue;
            PairAcc *p = &s_pair[i][j];
            p->sx  += z[i];       p->sy  += z[j];
            p->sxx += z[i] * z[i]; p->syy += z[j] * z[j];
            p->sxy += z[i] * z[j];
            p->n++;
        }
    }
}

static void pairs_commit_block(void)
{
    for (int i = 0; i < MAX_NODES; i++) {
        NodeAcc *a = &s_nacc[i];
        if (a->n >= 2) {
            double n = (double)a->n, m = a->s / n;
            a->css += a->ss - n * m * m;
            a->cn  += a->n;
            a->cloops++;
        }
        a->s = a->ss = 0.0; a->n = 0;

        for (int j = i + 1; j < MAX_NODES; j++) {
            PairAcc *p = &s_pair[i][j];
            if (p->n >= 2) {
                double n = (double)p->n, mx = p->sx / n, my = p->sy / n;
                p->cxx += p->sxx - n * mx * mx;
                p->cyy += p->syy - n * my * my;
                p->cxy += p->sxy - n * mx * my;
                p->cn  += p->n;
                p->cloops++;
            }
            p->sx = p->sy = p->sxx = p->syy = p->sxy = 0.0; p->n = 0;
        }
    }
}

static void publish_pair_stats(void)
{
    for (int i = 0; i < g_net.node_count; i++) {
        const NodeAcc *a = &s_nacc[i];
        int df = a->cn - a->cloops;          // one mean estimated per loop
        double v = (df >= 1) ? a->css / df : 0.0;
        g_net.nodes[i].sigma = v > 0.0 ? sqrt(v) : 0.0;
    }

    memset(g_blocks.pair_r, 0, sizeof(g_blocks.pair_r));
    double best = 0.0;
    int    bi = 0, bj = 0, bn = 0, count = 0;
    for (int i = 0; i < g_net.node_count; i++)
        for (int j = i + 1; j < g_net.node_count; j++) {
            const PairAcc *p = &s_pair[i][j];
            if (p->cn - p->cloops < 1 || p->cxx <= 0.0 || p->cyy <= 0.0) continue;
            count++;
            double r = p->cxy / sqrt(p->cxx * p->cyy);
            g_blocks.pair_r[i][j] = r;
            // |r| decides, but the signed value is what gets published — the
            // sign says whether nodes move together or against each other, and
            // that is the first clue to a mechanism if one ever shows up.
            if (fabs(r) >= fabs(best)) { best = r; bi = i; bj = j; bn = p->cn; }
        }
    g_blocks.pair_r_max = best;
    g_blocks.pair_r_i   = bi;
    g_blocks.pair_r_j   = bj;
    g_blocks.pair_n     = bn;
    g_blocks.pair_count = count;
    g_blocks.v_eff      = compute_v_eff();
}

/* ── Cross-block drift instrumentation ─────────────────────────────────
 * v3 publishes RAW z, so an offset drifting across the ~10 h pass lands
 * directly in the numbers — random measurement order stops it attaching to
 * particular combinations, but it still widens the extremes. This regression
 * is therefore the first diagnostic to read on a v3 session, not a footnote:
 * the master's raw per-run offset per BLOCK against the block index, slope +
 * t published. Running sums, so it stays exact past LOOP_HIST stored blocks. */
static struct { double n, sx, sxx, sy, sxy, syy; } s_drift;

/* Blocks needed before the slope is published at all.
 *
 * The regression has n−2 degrees of freedom, so at three points t has ONE —
 * where the 5 % critical value is 12.7, not 2. A flag that fires on noise is
 * worse than no flag. At the 15-min default a full Eurojackpot pass closes
 * ~38 blocks, so this floor clears in ~1.5 h. */
#define DRIFT_MIN_LOOPS 6

static void drift_add(double x, double y)
{
    s_drift.n++;
    s_drift.sx += x; s_drift.sxx += x * x;
    s_drift.sy += y; s_drift.sxy += x * y; s_drift.syy += y * y;
    if (s_drift.n < DRIFT_MIN_LOOPS) return;
    double n   = s_drift.n;
    double sxx = s_drift.sxx - s_drift.sx * s_drift.sx / n;
    double sxy = s_drift.sxy - s_drift.sx * s_drift.sy / n;
    double syy = s_drift.syy - s_drift.sy * s_drift.sy / n;
    if (sxx <= 0.0) return;
    double b     = sxy / sxx;
    double resid = syy - b * sxy;              // Σ of squared residuals
    if (resid < 0.0) resid = 0.0;
    double var_b = resid / (n - 2.0) / sxx;    // SE(slope)²
    g_blocks.drift_slope = b;
    g_blocks.drift_t     = (var_b > 0.0) ? b / sqrt(var_b) : 0.0;
}

/* The floor of the soft-down: at least floor_n nodes stay active (ok, not soft,
 * not tripping). Takes the least-bad tripping node(s) back out of want[].
 * ⚠ Only a node that is still ACTIVE can be spared: un-wanting one that is
 * already soft leaves it soft, and with no active node left the combine falls
 * back to ALL of them (gather_and_combine()), the loud ones included. */
static void soft_floor_keep(bool *want, const double *score, const bool *ok,
                            const bool *soft, int n, int floor_n)
{
    int active = 0;
    for (int i = 0; i < n; i++)
        if (ok[i] && !soft[i] && !want[i]) active++;
    while (active < floor_n) {
        int best = -1;
        for (int i = 0; i < n; i++) {
            if (!want[i] || !ok[i] || soft[i]) continue;
            if (best < 0 || score[i] < score[best]) best = i;
        }
        if (best < 0) return;
        want[best] = false;
        active++;
    }
}

/* Append one closed block to the health table. Must run BEFORE
 * pairs_commit_block(), which clears the per-block sums this reads. */
static void record_loop(double loop_mean, int loop_idx)
{
    // Per-node mean and σ for this block, straight from the raw sums.
    double mean_n[MAX_NODES] = {0}, sig_n[MAX_NODES] = {0};
    for (int i = 0; i < g_net.node_count; i++) {
        const NodeAcc *a = &s_nacc[i];
        if (a->n < 2) continue;
        double n = (double)a->n;
        mean_n[i] = a->s / n;
        double v = (a->ss - n * mean_n[i] * mean_n[i]) / (n - 1.0);
        sig_n[i] = v > 0.0 ? sqrt(v) : 0.0;
    }
    // Solo master: no per-node accumulation happened, so fall back to the
    // combined mean, which is the master's own mean in that case.
    if (s_nacc[0].n < 2) mean_n[0] = loop_mean;

    /* The row this block will occupy, or NULL past LOOP_HIST. The soft-down
     * section at the end of this function stamps its verdict onto it; past the
     * cap there is no row and the verdict is printed only. */
    LoopStat *row = NULL;

    camera_stats_t cs;
    camera_get_stats(&cs);
    slaves_diag();                    // nodes are idle between loops

    // Close out this loop's window/gap means before the next loop reopens them.
    float win_ms = 0.0f, gap_ms = 0.0f;
    focus_timing_take(&win_ms, &gap_ms);

    if (g_blocks.loop_hist && g_blocks.loop_hist_n < LOOP_HIST) {
        LoopStat *L = &g_blocks.loop_hist[g_blocks.loop_hist_n++];
        row = L;                      /* completed once the soft-down verdict is in */
        memset(L, 0, sizeof(*L));
        L->mean  = (float)loop_mean;
        L->sigma = (float)g_blocks.loop_sigma;
        L->nodes = (uint8_t)g_net.node_count;
        L->t_s   = (uint32_t)(g_run.elapsed_ms / 1000);
        // 0 when this loop skipped the sweep — g_net.cal_ms still holds the
        // last sweep's duration (the UI estimates its progress bar from it), so
        // copying it unconditionally would log a sweep that never ran here.
        L->cal_ms = g_run.cal_did_sweep
                  ? (uint16_t)(g_net.cal_ms > 65535 ? 65535 : g_net.cal_ms)
                  : 0;
        L->win_ms = win_ms;
        L->gap_ms = gap_ms;
        for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
            L->mean_n[i] = (float)mean_n[i];
            L->sig_n[i]  = (float)sig_n[i];
            L->cam_mbit[i]   = i ? g_net.nodes[i].cam_mbit : (float)cs.mbit_per_sec;
            L->cam_stalls[i] = i ? g_net.nodes[i].cam_stalls : cs.stalls;
            // The operating point this loop was measured AT (§1.5.2). Per-loop
            // re-tuning is only safe because it is recorded: without this the
            // setting change and a drift in the data look the same afterwards.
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
    // The master's RAW per-run offset this block. v3 subtracts nothing from
    // the master's z (znode[0] IS zraw), so mean_n[0] already carries the
    // whole offset. This IS the drift reference.
    double raw_off = mean_n[0];
    if (g_blocks.loops_done == 0) g_blocks.off_first = raw_off;
    g_blocks.off_last = raw_off;
    g_blocks.loops_done++;

    drift_add((double)loop_idx, raw_off);

    /* Soft downweight — sticky, min-k protected, trigger-block quarantine.
     *
     * Trip: σ > NODE_SOFT_TRIP_K × the peer median. σ ONLY — |mean| over NODE_MEAN_REPORT is
     * flagged into the block row and printed, and excludes nothing. See
     * NODE_MEAN_REPORT in sensor.h.
     * Clear: NODE_SOFT_CLEAR_BLOCKS consecutive clean blocks, where "clean" is
     * measured against the PEERS in that same block.
     * Floor: never soft-exclude so many that fewer than NODE_SOFT_MIN_COMBINE
     * ok nodes remain eligible; keep the least-bad among candidates.
     * Quarantine: the block that *triggered* a new soft-down is excluded from
     * pass mean/σ/Top-Bottom (results[] still holds every row). Never reboots. */
    bool   want[MAX_NODES] = {false};
    double score[MAX_NODES] = {0};   /* higher = worse; for triage when floor binds */
    bool   have_stats[MAX_NODES] = {false};
    double mean_i[MAX_NODES] = {0}, sig_i[MAX_NODES] = {0};
    double trip_bar = 0.0;
    bool   any_trip = false;
    node_mask_t mean_mask = 0, trip_mask = 0, soft_mask = 0;

    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        const NodeAcc *a = &s_nacc[i];
        if (a->n < NODE_SOFT_MIN_N) continue;
        double n = (double)a->n, m_i = a->s / n;
        double v = (a->ss - n * m_i * m_i) / (n - 1.0);
        double sig = v > 0.0 ? sqrt(v) : 0.0;
        mean_i[i] = m_i;
        sig_i[i]  = sig;
        have_stats[i] = true;
        if (fabs(m_i) > NODE_MEAN_REPORT) {
            mean_mask |= (node_mask_t)(1u << i);
            printf("node %d: block |mean| %.3f over the %.2f report bar "
                   "(σ %.3f, not an exclusion)\n",
                   i, m_i, NODE_MEAN_REPORT, sig);
        }
    }

    /* Trip against THIS block's own median σ. LSB σ is not ~1, so
     * an absolute 1,25 bar would fire every block. Two or more arms needed
     * or there is no peer to be loud against. */
    {
        double all_sig[MAX_NODES];
        int nall = 0;
        for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++)
            if (have_stats[i]) all_sig[nall++] = sig_i[i];
        if (nall >= 2) {
            for (int a = 1; a < nall; a++) {
                double vs = all_sig[a];
                int b = a - 1;
                while (b >= 0 && all_sig[b] > vs) { all_sig[b + 1] = all_sig[b]; b--; }
                all_sig[b + 1] = vs;
            }
            double med = (nall & 1) ? all_sig[nall / 2]
                                    : 0.5 * (all_sig[nall / 2 - 1] + all_sig[nall / 2]);
            trip_bar = NODE_SOFT_TRIP_K * med;
            if (trip_bar > 0.0) {
                for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
                    if (!have_stats[i]) continue;
                    if (sig_i[i] > trip_bar) {
                        want[i]  = true;
                        score[i] = sig_i[i] / trip_bar;
                    }
                }
            }
        }
    }

    {
        bool ok[MAX_NODES] = {false}, soft[MAX_NODES] = {false};
        int  nn = g_net.node_count < MAX_NODES ? g_net.node_count : MAX_NODES;
        for (int i = 0; i < nn; i++) {
            ok[i]   = g_net.nodes[i].ok;
            soft[i] = g_net.nodes[i].soft_down != 0;
        }
        soft_floor_keep(want, score, ok, soft, nn, NODE_SOFT_MIN_COMBINE);
    }

    /* The clear bars for THIS block, taken from the peers measured in it. A node
     * that is down is judged against the arms that are up, in the same window. */
    double peer_sig[MAX_NODES];
    int    npeer = 0;
    for (int j = 0; j < g_net.node_count && j < MAX_NODES; j++) {
        if (!g_net.nodes[j].ok || !have_stats[j]) continue;
        if (want[j] || g_net.nodes[j].soft_down) continue;   /* suspect: no reference */
        peer_sig[npeer++] = sig_i[j];
    }
    double clear_sig = NODE_SOFT_CLEAR_SIG;
    if (npeer > 0) {
        for (int a = 1; a < npeer; a++) {          /* insertion sort, n < MAX_NODES */
            double vs = peer_sig[a];
            int b = a - 1;
            while (b >= 0 && peer_sig[b] > vs)  { peer_sig[b + 1]  = peer_sig[b];  b--; }
            peer_sig[b + 1] = vs;
        }
        double med_sig  = (npeer & 1) ? peer_sig[npeer / 2]
                                      : 0.5 * (peer_sig[npeer / 2 - 1] + peer_sig[npeer / 2]);
        double cs = med_sig * NODE_SOFT_CLEAR_SIG_K;
        if (cs > clear_sig)  clear_sig  = cs;      /* floor: never tighter than before */
        /* ...and never as loose as the TRIP bar, or a block that trips the node
         * could also be counted as a clean one. */
        if (trip_bar > 0.0 && clear_sig > trip_bar * NODE_SOFT_CLEAR_MARGIN)
            clear_sig  = trip_bar * NODE_SOFT_CLEAR_MARGIN;
    }
    /* Printed every block because the bar MOVES: without it in the log a
     * clean / not-clean call cannot be checked after the fact. It also travels
     * in the block's /loops row now, so the check survives the console. */
    printf("soft-down clear bar this block: sigma<=%.3f (from %d peer(s))\n",
           clear_sig, npeer);

    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (!have_stats[i] && !g_net.nodes[i].soft_down) continue;

        if (want[i]) {
            /* Quarantine on every trip that could actually have contaminated
             * this block — i.e. the node was IN the combine while it misbehaved.
             * A soft-excluded node's excursion never entered the numbers, so
             * there is nothing to quarantine; one that was still combining did
             * contaminate them. s_blk_contrib is the mask of nodes that really
             * entered this block's combines. */
            bool contaminated = (s_blk_contrib & (1u << i)) != 0;
            printf("node %d: soft-down %s (block mean=%.3f σ=%.3f)%s\n", i,
                   g_net.nodes[i].soft_down ? "still tripped" : "tripped (sticky)",
                   mean_i[i], sig_i[i],
                   contaminated ? " — block quarantined" : " — was already out, block kept");
            if (contaminated) any_trip = true;
            /* Before anything else touches results[]: this is the only moment
             * the block's own rows still exist. */
            trip_record(loop_idx, i, mean_i[i], sig_i[i]);
            calibrate_shorten("soft-down");
            trip_mask |= (node_mask_t)(1u << i);
            evlog("Block %d: %s %s (sigma %.2f, bar %.2f)%s", loop_idx + 1,
                  i == 0 ? "master" : g_net.nodes[i].ip,
                  g_net.nodes[i].soft_down ? "still soft-down" : "SOFT-DOWN",
                  sig_i[i], trip_bar,
                  contaminated ? ", block quarantined" : "");
            g_net.nodes[i].soft_down = 1;
            s_soft_clean[i] = 0;
        } else if (g_net.nodes[i].soft_down && have_stats[i]) {
            /* σ only, matching the trip: a criterion that cannot put a node
             * down must not be able to keep it down either. */
            bool clean = (sig_i[i] > 0.0 && sig_i[i] <= clear_sig);
            if (clean) {
                if (s_soft_clean[i] < 255) s_soft_clean[i]++;
                if (s_soft_clean[i] >= NODE_SOFT_CLEAR_BLOCKS) {
                    printf("node %d: soft-down cleared after %d clean blocks "
                           "(mean=%.3f σ=%.3f)\n",
                           i, (int)s_soft_clean[i], mean_i[i], sig_i[i]);
                    g_net.nodes[i].soft_down = 0;
                    s_soft_clean[i] = 0;
                    evlog("Block %d: %s back in the combine after %d clean blocks",
                          loop_idx + 1, i == 0 ? "master" : g_net.nodes[i].ip,
                          NODE_SOFT_CLEAR_BLOCKS);
                } else {
                    printf("node %d: soft-down clean %d/%d (mean=%.3f σ=%.3f)\n",
                           i, (int)s_soft_clean[i], NODE_SOFT_CLEAR_BLOCKS,
                           mean_i[i], sig_i[i]);
                }
            } else {
                printf("node %d: soft-down streak broken at %d/%d "
                       "(mean=%.3f sigma=%.3f)\n",
                       i, (int)s_soft_clean[i], NODE_SOFT_CLEAR_BLOCKS,
                       mean_i[i], sig_i[i]);
                s_soft_clean[i] = 0;   /* streak broken */
            }
        }
    }

    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++)
        if (g_net.nodes[i].soft_down) soft_mask |= (node_mask_t)(1u << i);

    if (any_trip) {
        quarantine_block(loop_idx);
        recompute_pass_ranks();
    }

    /* Stamp the verdict onto the row this block already wrote. The LoopStat is
     * filled at the top of record_loop() because it needs the accumulators
     * before they are merged, but the exclusion decision is only reached here —
     * so the row is completed rather than written twice. */
    if (row) {
        row->soft_mask   = soft_mask;
        row->trip_mask   = trip_mask;
        row->mean_mask   = mean_mask;
        row->quarantined = any_trip ? 1 : 0;
        row->clear_sig   = (float)clear_sig;
    }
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
/* ── Block close (v3) ──────────────────────────────────────────────────
 * A block is one round. Closing one freezes the per-block σ, appends the /loops
 * row, feeds the drift regression and merges the pairwise moments. Trigger
 * is the round boundary, not a wall clock. */
static void close_block(int block_idx)
{
    double m = 0.0, s = 0.0;
    if (s_blk_n >= 4) {
        m = s_blk_sum / s_blk_n;
        double v = (s_blk_sumsq - s_blk_n * m * m) / (s_blk_n - 1);
        s = v > 0.0 ? sqrt(v) : 0.0;
    }
    g_blocks.loop_sigma = s;             // "last closed block" in /status
    record_loop(m, block_idx);           // before the clear of the sums
    recompute_pass_ranks();
    pairs_commit_block();
    publish_pair_stats();
    s_blk_sum = s_blk_sumsq = 0.0;
    s_blk_n   = 0;
    s_blk_contrib = 0;
}

/* What one session fixes at its start, and where it stands. */
typedef struct {
    bool    euro, scoring_only, accumulate;   /* the last two: ?maxruns=0, ?passes=0 */
    int     nm, mx, fix;                      /* main numbers drawn, of how many, fixed ones */
    int     pool_nm, pool_ne;                 /* pool sizes, main and bonus */
    uint8_t pool_main[POOL_SLOTS];            /* fixed mode may hold every number */
    uint8_t pool_euro[POOL_EURO_12];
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
    g_run.items_done      = 0;
    archive_session_begin();
    scorelog_session_begin();
    nodes_session_begin();
    s_limit_end = false;
    // unlimited / runs_cap / scoring_passes are session parameters from /start and are NOT reset
    // here — they tag the session.
    g_run.round           = 0;
    g_run.round_base      = 0;
    g_run.round_item_base = 0;
    g_run.round_start_ms  = 0;
    g_run.round_total     = 0;
    g_run.scoring_done    = 0;
    g_run.scoring_pass    = 0;
    /* abort_requested and paused: cleared by /start, not here (see there). */
    g_run.elapsed_ms      = 0;

    g_blocks.v_eff           = 1.0;
    memset(s_soft_clean, 0, sizeof(s_soft_clean));
    g_blocks.loop_sigma      = 0.0;
    g_blocks.loops_done      = 0;
    g_blocks.loop_hist_n     = 0;
    g_blocks.drift_slope     = 0.0;
    g_blocks.drift_t         = 0.0;
    g_blocks.off_first       = 0.0;
    g_blocks.off_last        = 0.0;
    g_blocks.sigma_lo        = 0.0;
    g_blocks.sigma_hi        = 0.0;
    g_run.cal_did_sweep   = false;
    // A new session must not inherit the previous one's calibration age: the
    // rig may have been idle for hours, and the opening insertion is where the
    // operating point has to be established rather than assumed.
    calibrate_forget();
    memset(&s_drift, 0, sizeof(s_drift));
    s_blk_sum = s_blk_sumsq = 0.0;  s_blk_n = 0;  s_blk_contrib = 0;
    memset(s_ref, 0, sizeof(s_ref));
    memset(s_ref_logged, 0, sizeof(s_ref_logged));
    pool_session_begin();
    focus_reset();
    // Block history in PSRAM, for the life of the app (allocated once), so a
    // finished session's table stays readable.
    if (!g_blocks.loop_hist)
        g_blocks.loop_hist = heap_caps_calloc(LOOP_HIST, sizeof(LoopStat), MALLOC_CAP_SPIRAM);
    g_blocks.pair_r_max      = 0.0;
    g_blocks.pair_n          = 0;
    memset(g_blocks.pair_r, 0, sizeof(g_blocks.pair_r));
    g_blocks.pair_count      = 0;
    g_blocks.pair_r_i        = g_blocks.pair_r_j = 0;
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

    /* ── The scoring-only extension ────────────────────────────────────
     * maxruns==0: no combination pass. The session just scores every number,
     * round after round, endlessly until Abort — the whole results[]/block/
     * compaction machinery below is bypassed, so none of its counters move.
     *   passes>=1  : each round re-scores from scratch (fresh sums).
     *   passes==0  : ONE continuous scoring, one pass per round, sums never
     *                reset (accumulate). */
    bool scoring_only = s->scoring_only = (g_cfg.runs_cap == 0);
    bool accumulate   = s->accumulate   = scoring_only && (g_cfg.scoring_passes == 0);

    g_run.scoring_total = (accumulate ? 1 : g_cfg.scoring_passes)
                             * (mx + (euro ? 12 : 0));

    // Pool sizes are variables, not constants: unlimited mode derives both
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
    // Pairwise independence check across all nodes (per-block centered)
    pairs_reset();
    session_clock_start();
    evlog("Session started - %s, scoring %.1f s, run %.1f s, %d runs/round, sweep %s, fixed %d",
          s->euro ? "Eurojackpot" : "6 of 49", g_cfg.score_target_ms / 1000.0,
          g_cfg.run_target_ms / 1000.0,
          g_cfg.runs_cap,
          g_cfg.cal_budget_ms > 0 ? "on" : "off", s->fix);

    archive_full_begin();

    /* ── Opening insertion: the camera sweep ───────────────────────────
     * Before anything is displayed, so every node has its operating point
     * before the first bit that counts. */
    g_run.cal_did_sweep = calibrate_all("session start");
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
     * they should not be the ones measured on a stale sweep. This is now the
     * ONLY sweep trigger; `?cal=0` is the no-calibration control. */
    if (round > 1) {
        /* `cal_did_sweep` now means "a sweep ran somewhere in this round"
         * (its /loops row): the round has several candidate points and
         * most of them skip. */
        g_run.cal_did_sweep = false;
        if (calibrate_all("round boundary")) g_run.cal_did_sweep = true;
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
        vTaskDelay(pdMS_TO_TICKS(SCORE_START_PAUSE_MS));
        if (g_ctl.abort_requested) { slave_abort(); return false; }
        g_run.scoring_start_ms = (uint32_t)elapsed_ms_now();
    } else if (g_ctl.abort_requested) { slave_abort(); return false; }
    pool_set_draw(nm, euro ? 2 : 0);
    /* Unlimited: the pool sizes come from the run cap, and are re-derived every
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
        fake_pick_pool(mx, s->pool_nm, s->pool_main, g_pool.pool_main_z);
        if (euro) fake_pick_pool(12, s->pool_ne, s->pool_euro, g_pool.pool_euro_z);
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
            if (!score_pick_pool(0, s->pool_main, g_pool.pool_main_z, fix)) return false;
            if (euro && !score_pick_pool(1, s->pool_euro, g_pool.pool_euro_z, 0)) return false;
        }
    }
    return true;
}

/* Measures the j-th combination of the round's order into results[]. */
static void item_measure(const Session *s, int j, int main_combos)
{
    const bool euro = s->euro;
    const int  nm = s->nm, fix = s->fix;

    /* ⛔ NO mid-round block boundary. A round is one block, so
     * every block of a session holds the same item count. */

    /* Uncapped and unrepeated within the round, so slot i IS this
     * round's combination i. */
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

    archive_store(slot, &w);
    /* The same window into this node's own ring, tagged with the
     * combination id so /camlog lines up against results[] — which
     * compaction will have eaten by the next round boundary. */
    master_winlog((uint32_t)(i + 1));
    pairs_add_run(w.znode, w.have);

    r->index     = i + 1;
    r->block     = (uint16_t)s->block;
    r->round     = (uint16_t)s->round;
    row_fill(r, &w);    /* R and every column, final */
    r->skip_rank = 0;   /* quarantine only at block close on soft-down trip */
    /* Once the row is complete: the board copies it, because it has to name
     * the measurement without results[], which compaction will have taken. */
    wsig_note(r, w.wsig, r->have_mask, 0, 0);
    if (k > 0) {
        s_blk_sum += w.z;  s_blk_sumsq += w.z * w.z;  s_blk_n++;
        s_blk_contrib |= w.mask;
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
         * growing scoring (passes==0). Endless until Abort. */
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
     * The UI shows it under the scoring bar for the whole run, and in
     * unlimited mode it is the one thing that changes from round to round. */
    pool_publish(s->round, s->pool_main, s->pool_nm, s->pool_euro, s->pool_ne);

    /* Everything derived from the pool sizes — the operator may have removed
     * numbers, and in unlimited mode the sizes are the cap's answer. At the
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
     * The scoring is 1240 of a Eurojackpot round's ~1340 measurement cycles,
     * so without this the pass — the only phase that writes results[] —
     * would start on an operating point certified the better part of an
     * hour earlier, while `raw_sigma` is non-stationary per node on a
     * timescale of minutes. The sweep costs its budget (10 s
     * default) against a round of tens of minutes.
     *
     * It is NOT a block boundary: the scoring span and the pass are already
     * separate, so a rung that moves here moves between blocks.
     *
     * It also makes the /loops camera fields answerable: camera_calibrate()
     * resets the statistics, so `cam_sig`/`cam_rsig`/`cam_px` on the pass
     * block's row now describe the pass instead of the scoring that
     * dominated the accumulation.
     *
     * Placed after the combination-space check so an aborting round does
     * not pay for a sweep, and before round_start_ms is stamped so the
     * sweep stays out of the measuring clock. */
    if (calibrate_all("before the pass")) g_run.cal_did_sweep = true;
    if (g_ctl.abort_requested) { slave_abort(); return ROUND_ABORTED; }

    /* Where this round lands in results[], and how much room is left. The
     * buffer is the hard stop for unlimited mode: a truncated round is still
     * a valid measured prefix, but it is the last one. */
    /* Make room rather than stop. Only when the round would not fit, so a
     * session that never fills the buffer keeps every row it measured and
     * behaves exactly as it did before compaction existed. */
    if (g_cfg.unlimited && g_arch.runs_completed + full_combos > NUM_RUNS)
        compact_rows();

    /* ⚠ runs_completed, NOT items_done. round_base is an INDEX into
     * results[]; items_done is a monotone count of items measured. They
     * were identical until compaction existed and pass_compact() started
     * lowering the one while deliberately leaving the other alone -- after
     * which this round would write past the compacted array, leave the
     * dropped rows sitting in front of it, and count them a second time on
     * top of the moments they were already merged into.
     * The tell is n, not sigma -- doubling identical values barely moves
     * mean or sigma, so the sanity check does not catch this. */
    g_run.round_base      = g_arch.runs_completed;
    g_run.round_item_base = g_run.items_done;
    /* Stamped HERE and not at `round++`: both sweeps and the scoring pass sit
     * between the two, and neither measures a combination.
     * Taking the mark at the boundary would put a minute or more of
     * preparation into the round's measuring clock and make the panel's
     * pace figure disagree with its own ETA. */
    g_run.round_start_ms  = (uint32_t)elapsed_ms_now();
    int room = NUM_RUNS - g_arch.runs_completed;
    int round_total = full_combos;
    if (round_total > room) { round_total = room; s->space_full = true; }
    if (round_total <= 0) { s->space_full = true; return ROUND_LAST; }
    g_run.round_total = round_total;
    g_run.runs_total  = round_total;

    /* ── The pass: every combination of THIS round's pool once, in random
     * order ────────────────────────────────────────────────────────────
     * Fisher–Yates over the round's space. With a fixed order, slow drift
     * over the pass would map onto the enumeration order and read as
     * structure in the numbers; randomized, it spreads evenly.
     * fast_rng() deliberately, not the camera: measurement order is
     * administrative randomness and must not spend camera entropy. */
    /* Draw a uniformly random SUBSET of the space, not its first entries.
     *
     * When a round is truncated, the ids measured must not be the
     * lexicographically first ones — in 6-of-49 the combinations built from
     * the pool's lowest numbers, and in Eurojackpot, where mi = i % main_combos
     * and ei = i / main_combos, a truncation below main_combos would pin ei
     * to the FIRST euro pair for the whole round. Only the LAST round of an
     * unlimited session truncates.
     *
     * Forward partial Fisher-Yates: after k steps s_perm[0..k-1] holds a
     * uniformly random k-subset in random order, and at k == full_combos it
     * degenerates to an ordinary full shuffle. */
    for (int i = 0; i < full_combos; i++) s_perm[i] = (uint16_t)i;
    for (int i = 0; i < round_total; i++) {
        int j = i + (int)(fast_rng() % (uint32_t)(full_combos - i));
        uint16_t t = s_perm[i]; s_perm[i] = s_perm[j]; s_perm[j] = t;
    }

    g_ctl.phase = PHASE_MEASURING;
    for (int j = 0; j < round_total; j++) {
        session_limit_check();
        if (g_ctl.abort_requested) { slave_abort(); return ROUND_ABORTED; }
        // Between runs, never inside one: the run just finished is kept and
        // j does not advance, so nothing is lost or duplicated.
        pause_gate();
        if (g_ctl.abort_requested) { slave_abort(); return ROUND_ABORTED; }
        item_measure(s, j, main_combos);
    }
    /* The round's final block. Always closed here, so a
     * round never shares a block with the one after it — the pool changed in
     * between, and scoring sat between the two. */
    close_block(s->block);
    s->block++;
    compact_rows();
    recompute_pass_ranks();

    if (g_ctl.abort_requested) return ROUND_LAST;
    if (s->space_full || g_arch.runs_completed >= NUM_RUNS) {
        snprintf(g_ctl.fault, sizeof(g_ctl.fault),
                 "unlimited: results buffer full (%d items) after round %d "
                 "— session ended",
                 g_run.items_done, s->round);
        printf("%s\n", g_ctl.fault);
        return ROUND_LAST;
    }
    return ROUND_NEXT;
}

/* After an abort: publish the measured prefix. */
static void session_close_open_block(const Session *s)
{
    /* Aborted. results[0..runs_completed) is already compact and already
     * published item by item — nothing to recompute except merging the
     * partial block's pairwise moments so the matrix stays complete. The
     * partial block is deliberately NOT given a /loops row: every stored row
     * describes a full between-insertions span. */
    pairs_commit_block();
    publish_pair_stats();
    recompute_pass_ranks();   /* ranks from the valid prefix */
}

/* ── The session (v3): ROUNDS until Abort ─────────────────────────
 *
 * calibrate → Phase 0 scoring → every combination of the scored pool measured
 * EXACTLY ONCE, in one Fisher–Yates random order → score again. No gate
 * between scoring and the pass  and no end condition but Abort. The ROUND
 * boundary is the only block boundary: the pass parks there, the block
 * closes — it is the unit the drift and pairwise diagnostics run on — and the
 * camera sweep runs before the next round scores.
 *
 * results[] fills in MEASUREMENT order (results[j] = j-th item measured, its
 * combination id in .index) and ACCUMULATES across rounds, so the prefix
 * [0..runs_completed) is always the complete record: publishing and an abort
 * both read it directly. ⚠ pass_compact() runs at every round
 * boundary, after which the prefix is the extremes plus survivors plus
 * s_drop_* moments, not every row measured. */
void elotto_task(void *pvParam)
{
    static Session ses;
    Session *s = &ses;
    memset(s, 0, sizeof(*s));
    session_reset();
    session_plan(s);

    /* ── Rounds ────────────────────────────────────────────────────────
     * Every session is rounds until Abort: score, measure that pool once,
     * score again. No pool-confirmation gate. Each round re-scores every
     * number from scratch and keeps only as many of the best as fit `runs_cap`
     * measurement runs. Rounds stop on Abort or when results[] is full.
     *
     * results[] keeps filling across rounds — nothing is cleared between them —
     * so every ranking and the pass mean/σ run on the union of all rounds
     * measured so far. Each round is closed as its own block. */
    RoundEnd end = session_open(s) ? ROUND_NEXT : ROUND_ABORTED;
    while (end == ROUND_NEXT) end = round_run(s);
    if (end == ROUND_ABORTED) session_close_open_block(s);

    /* Tell the nodes the session is over. slave_abort() is a broadcast
     * 'A'. Sending it here covers both exits; on the abort path it is the
     * second 'A' and costs one datagram, because the slaves' g_abort is reset
     * at the head of every 'M'/'K' anyway. */
    slave_abort();
    focus_off();
    g_ctl.paused     = false;
    g_run.elapsed_ms = elapsed_ms_now();
    bool aborted = g_ctl.abort_requested && !s_limit_end;
    g_ctl.state = aborted ? ELOTTO_ABORTED : ELOTTO_DONE;
    evlog("Session %s after %d items", aborted ? "aborted" : "done",
          g_run.items_done);
    vTaskDelete(NULL);
}
