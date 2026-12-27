/* The pool: its size, the scoring's sums per number, the pick, the scoring
 * table and the archive of the sums. Measures nothing: score_run() in sensor.c
 * feeds it one closed pass at a time. */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "focus.h"
#include "stats.h"
#include "pool.h"
#include "nodes.h"

PoolStatus g_pool;

int comb(int n, int r)
{
    if (r < 0 || r > n) return 0;
    if (r == 0) return 1;
    if (r > n - r) r = n - r;
    int res = 1;
    for (int i = 0; i < r; i++)
        res = res * (n - i) / (i + 1);
    return res;
}

/* ── Unlimited mode: how big a pool fits `cap` measurement runs ────────
 *
 * **Maximise the combinations measured**, and nothing else: the chance that a
 * round's pool contains the real draw is (combinations measured)/(combinations
 * that exist) — the main/bonus split cancels out of it entirely — so leaving
 * runs unspent is the ONLY way a pool rule can hurt.
 *
 * 6-of-49 falls out of the same objective: with no second pool, more
 * combinations is more numbers (cap 100 -> 9 numbers, 84 combinations).
 *
 * Eurojackpot's C(p,5)·C(q,2) <= cap does have several splits reaching the same
 * maximum, and there P is identical, so the choice is free — that is where the
 * user's preference for bonus numbers lives: **ties go to the larger bonus
 * pool**, then to the larger main pool. It costs no coverage, which is the
 * whole reason it is a tie-break and not the objective.
 *
 * The minimum (p = draw size, q = 2) is one combination, so any cap >= 1 has a
 * solution. */
/* fix > 0 (?fix=): the first `fix` pool numbers are in every combination, so
 * the main space is C(p−fix, nm−fix) and p may grow to every number. At
 * fix == nm the main space is 1 whatever p is, so p stays nm. */
void unlimited_pool_sizes(bool euro, int nm, int fix, int cap,
                          int *out_nm, int *out_ne)
{
    int p_max = fix > 0 ? (euro ? 50 : 49)
                        : (euro ? POOL_MAIN_50 : POOL_MAIN_49);
    if (fix >= nm) p_max = nm;
    int q_min = euro ? 2 : 0;
    int q_max = euro ? POOL_EURO_12 : 0;
    int  best_p = nm, best_q = q_min;
    long best_c = 0;

    for (int p = nm; p <= p_max; p++) {
        long cm = comb(p - fix, nm - fix);
        for (int q = q_min; q <= q_max; q++) {
            long total = cm * (euro ? comb(q, 2) : 1);
            if (total > cap) continue;
            /* Strictly more combinations wins; an equal count goes to the
             * bigger bonus pool, then the bigger main pool. */
            if (total > best_c ||
                (total == best_c && (q > best_q ||
                                     (q == best_q && p > best_p)))) {
                best_c = total;
                best_p = p;
                best_q = q;
            }
        }
    }
    *out_nm = best_p;
    if (out_ne) *out_ne = best_q;
}

// k-th combination (0-based, lexicographic) from sorted pool[0..n-1], r elements
void nth_combination(const uint8_t *pool, int n, int r, int k, uint8_t *out)
{
    int start = 0;
    for (int i = 0; i < r; i++) {
        for (int j = start; j <= n - (r - i); j++) {
            int c = comb(n - 1 - j, r - 1 - i);
            if (k < c) {
                out[i] = pool[j];
                start = j + 1;
                break;
            }
            k -= c;
        }
    }
}

static ScoreAcc s_sacc[2];

ScoreAcc *score_acc(int ix) { return &s_sacc[ix]; }

void score_acc_begin(int ix, int max_val, int pool_size)
{
    memset(&s_sacc[ix], 0, sizeof(s_sacc[ix]));
    s_sacc[ix].max_val   = max_val;
    s_sacc[ix].pool_size = pool_size;
    s_sacc[ix].active    = true;
}

/* What a number is ranked on: Z*_Σ = Σ/√n over the n passes that added to it.
 * ⚠ Not the bare sum: a number that lacks a pass has a shorter sum. With the
 * same n for every number this is the order of the sums. NaN = nothing added,
 * or no pass carried a Z/σ_z (its key is a forced 0, not a measured one —
 * the rule ranked_key() applies to a pass row). */
static double score_rank_val(const ScoreAcc *A, int j)
{
    double n = (double)A->n[j];
    if (!(n > 0.0) || A->nch[SC_ZS][j] == 0) return NAN;
    return A->key[j] / sqrt(n);
}

/* The number with the largest |Z*_Σ| not yet used. Equal values keep the
 * lower number (strict >). */
static int score_pick_best(const ScoreAcc *A, const bool *used)
{
    int b = 0;
    double bs = 0.0;
    for (int j = 1; j <= A->max_val; j++) {
        if (used[j]) continue;
        double s = score_rank_val(A, j);
        if (!isfinite(s)) continue;
        s = fabs(s);
        if (!b || s > bs) { b = j; bs = s; }
    }
    return b;
}

/* The pool as it would be picked now, into /status — after every pass. */
void score_publish_live(int ix)
{
    const ScoreAcc *A = &s_sacc[ix];
    if (!A->active) return;
    bool used[51] = {false};
    int n = 0;
    for (int i = 0; i < A->pool_size; i++) {
        int b = score_pick_best(A, used);
        if (!b) break;
        used[b] = true;
        if (ix) {
            g_pool.pool_euro[n]   = (uint8_t)b;
            g_pool.pool_euro_z[n] = (float)A->key[b];
        } else {
            g_pool.pool_main[n]   = (uint8_t)b;
            g_pool.pool_main_z[n] = (float)A->key[b];
        }
        n++;
    }
    if (ix) g_pool.pool_n_euro = (uint8_t)n;
    else    g_pool.pool_n_main = (uint8_t)n;
}

/* The final pick — called once the whole scoring (both runs in Eurojackpot)
 * is over. Sorted ascending for a stable combination enumeration; out_z
 * follows the sort. */
/* `fix` > 0: the first `fix` picks (the best) are the fixed numbers; the
 * fixed part and the free part are each sorted on their own, fixed first. */
void pool_sort(uint8_t *pool, int n)
{
    for (int i = 1; i < n; i++) {
        uint8_t key = pool[i]; int j = i - 1;
        while (j >= 0 && pool[j] > key) { pool[j+1] = pool[j]; j--; }
        pool[j+1] = key;
    }
}

bool score_pick_pool(int ix, uint8_t *pool, float *out_z, int fix)
{
    const ScoreAcc *A = &s_sacc[ix];
    bool used[51] = {false};
    for (int i = 0; i < A->pool_size; i++) {
        int b = score_pick_best(A, used);
        if (b == 0) {
            snprintf(g_ctl.fault, sizeof(g_ctl.fault),
                     "scoring: only %d of %d candidates carry a Z* sum "
                     "— session aborted", i, A->pool_size);
            printf("pass: %s\n", g_ctl.fault);
            g_ctl.abort_requested = true;
            return false;
        }
        pool[i] = (uint8_t)b;
        used[b] = true;
    }
    if (fix < 0 || fix > A->pool_size) fix = 0;
    pool_sort(pool, fix);
    pool_sort(pool + fix, A->pool_size - fix);
    if (out_z)
        for (int i = 0; i < A->pool_size; i++)
            out_z[i] = (float)A->key[pool[i]];
    return true;
}

/* TEST ?fakepool=1: n distinct numbers of 1..max_val, sorted ascending. */
void fake_pick_pool(int max_val, int n, uint8_t *pool, float *out_z)
{
    uint8_t v[51];
    for (int i = 0; i < max_val; i++) v[i] = (uint8_t)(i + 1);
    for (int i = 0; i < n; i++) {
        int j = i + (int)(fast_rng() % (uint32_t)(max_val - i));
        uint8_t t = v[i]; v[i] = v[j]; v[j] = t;
    }
    for (int i = 1; i < n; i++) {
        uint8_t key = v[i]; int j = i - 1;
        while (j >= 0 && v[j] > key) { v[j+1] = v[j]; j--; }
        v[j+1] = key;
    }
    for (int i = 0; i < n; i++) { pool[i] = v[i]; if (out_z) out_z[i] = 0.0f; }
}

/* One Log line for the whole pool. */
void pool_log(const uint8_t *pm, int nm, const uint8_t *pe, int ne,
              int fix)
{
    char nums[200];
    int  np = 0;
    nums[0] = '\0';
    if (fix > 0)
        np += snprintf(nums + np, sizeof(nums) - np, " fixed");
    for (int i = 0; i < nm && np < (int)sizeof(nums) - 4; i++) {
        if (fix > 0 && i == fix)
            np += snprintf(nums + np, sizeof(nums) - np, " | free");
        np += snprintf(nums + np, sizeof(nums) - np, " %d", pm[i]);
    }
    if (ne > 0 && np < (int)sizeof(nums) - 4)
        np += snprintf(nums + np, sizeof(nums) - np, " +");
    for (int i = 0; i < ne && np < (int)sizeof(nums) - 4; i++)
        np += snprintf(nums + np, sizeof(nums) - np, " %d", pe[i]);
    evlog("Pool by largest sum of Z*:%s", nums);
}

/* ── The scoring table (ScoreItem) ────────────────────────────────────────
 * Main numbers first, bonus numbers after them — `s_score_main_n` is where the
 * bonus rows start. Display only: nothing here feeds the pool. */
static int s_score_main_n;

void score_rows_begin(int main_max, bool euro)
{
    s_score_main_n = main_max;
    ScoreItem *R = g_pool.score_rows;
    if (!R) { g_pool.score_rows_n = 0; return; }
    int n = main_max + (euro ? 12 : 0);
    if (n > SCORE_ROWS_MAX) n = SCORE_ROWS_MAX;
    memset(R, 0, (size_t)n * sizeof(ScoreItem));
    for (int i = 0; i < n; i++) {
        ScoreItem *s = &R[i];
        bool e = (i >= main_max);
        int  num = e ? i - main_max + 1 : i + 1;
        s->r.index = num;
        s->r.round = (uint16_t)g_run.round;
        if (e) s->r.euro[0] = (uint8_t)num;
        else   s->r.nums[0] = (uint8_t)num;
        s->r.node_sd = NAN;
        run_ser_set(&s->r, NAN);
        run_byt_set(&s->r, NAN);
        s->r.sync_c  = RUN_SYNC_NONE;   /* set when the pass closes */
        s->r.mau     = NAN;
        s->key       = NAN;
    }
    g_pool.score_sig_z = 0.0;
    g_pool.score_span_n = 0;
    g_pool.score_rows_n = n;
}

ScoreItem *score_row(bool euro_pool, int k)
{
    int i = euro_pool ? s_score_main_n + k - 1 : k - 1;
    if (!g_pool.score_rows || i < 0 || i >= g_pool.score_rows_n) return NULL;
    return &g_pool.score_rows[i];
}

/* ── Scoring-sum archive ───────────────────────────────────────────────
 * One snap per score_run, main and euro separately. The live rows and
 * s_sacc are cleared at the next round; this is what Save reads after Abort.
 * Cleared at the next session start, not on abort. Earliest snaps stay —
 * a later scoring past the cap is counted in s_snap_drop. */
static ScoreSnap     *s_snaps;
static volatile int   s_snap_n;
static volatile int   s_snap_drop;
/* Around one snap's copy, in and out: the continuous scoring rewrites its snap
 * every pass, and Save must not get the sums of two passes. */
static portMUX_TYPE   s_snap_mux = portMUX_INITIALIZER_UNLOCKED;

_Static_assert(SCORE_PASSES_MAX <= 255, "WsigEvent.spass and ScoreItem.passes are one byte");
_Static_assert(sizeof(ScoreSnap) <= 2048, "ScoreSnap");

static void score_snap_reset(void)
{
    if (!s_snaps) {
        s_snaps = heap_caps_calloc(SCORE_SNAP_MAX, sizeof(ScoreSnap), MALLOC_CAP_SPIRAM);
        if (!s_snaps)
            printf("score snap alloc failed (%u bytes)\n",
                   (unsigned)(SCORE_SNAP_MAX * sizeof(ScoreSnap)));
    }
    s_snap_n = 0;
    s_snap_drop = 0;
    __sync_synchronize();
}

static void score_snap_write(int slot, const ScoreAcc *A, bool euro, int passes)
{
    int mv = A->max_val > 50 ? 50 : A->max_val;
    ScoreSnap S = {
        .round  = (uint16_t)g_run.round,
        .euro   = euro ? 1 : 0,
        .nnum   = (uint8_t)mv,
        .passes = (uint16_t)(passes > UINT16_MAX ? UINT16_MAX : passes),
    };
    for (int k = 1; k <= mv; k++) {
        S.cnt[k] = (uint8_t)(A->n[k] > 255 ? 255 : A->n[k]);
        S.sum[k] = A->n[k] ? (float)A->key[k] : 0.0f;
    }
    portENTER_CRITICAL(&s_snap_mux);
    s_snaps[slot] = S;
    if (s_snap_n < slot + 1) s_snap_n = slot + 1;
    portEXIT_CRITICAL(&s_snap_mux);
}

/* passes = closed passes already added to A. 0 stores nothing. */
static void score_snap_store(const ScoreAcc *A, bool euro, int passes)
{
    if (!A || passes <= 0) return;
    if (!s_snaps) { s_snap_drop++; return; }
    int n = s_snap_n;
    if (n >= SCORE_SNAP_MAX) { s_snap_drop++; return; }
    if (A->max_val < 1) return;
    score_snap_write(n, A, euro, passes);
}

/* Scoring-only accumulate mode (maxruns=0, passes=0) is ONE growing scoring,
 * not a series: keep a single snap per pool (main → slot 0, euro → slot 1),
 * refreshed each pass, so Save and /extremes?sums=1 read the current totals
 * rather than 128 per-pass snaps that then drop. Non-accumulate appends as
 * before. */
void score_snap_put(const ScoreAcc *A, bool euro, int passes, bool accumulate)
{
    if (!accumulate) { score_snap_store(A, euro, passes); return; }
    if (!A || passes <= 0 || !s_snaps) return;
    if (A->max_val < 1) return;
    score_snap_write(euro ? 1 : 0, A, euro, passes);
}

int score_snap_count(void)   { return s_snap_n; }
int score_snap_dropped(void) { return s_snap_drop; }

bool score_snap_copy(int i, ScoreSnap *out)
{
    if (!s_snaps || i < 0) return false;
    portENTER_CRITICAL(&s_snap_mux);
    bool ok = i < s_snap_n;
    if (ok) *out = s_snaps[i];
    portEXIT_CRITICAL(&s_snap_mux);
    return ok;
}

/* Session start: the scoring table is allocated once, emptied here and again
 * per round (score_rows_begin). The previous session's sums must not survive
 * into this one. Abort does not come through here, Save still reads them. */
void pool_session_begin(void)
{
    if (!g_pool.score_rows)
        g_pool.score_rows = heap_caps_calloc(SCORE_ROWS_MAX, sizeof(ScoreItem),
                                               MALLOC_CAP_SPIRAM);
    g_pool.score_rows_n = 0;
    score_snap_reset();
    g_pool.pool_used_n = g_pool.pool_used_round = 0;
    score_health_reset();
}

void score_health_reset(void)
{
    g_pool.score_sig_z  = 0.0;
    g_pool.score_span_n = 0;
}

void pool_withdraw(void)
{
    g_pool.pool_n_main = g_pool.pool_n_euro = 0;
}

void pool_set_draw(int main_n, int euro_n)
{
    g_pool.pool_need_main = (uint8_t)main_n;
    g_pool.pool_need_euro = (uint8_t)euro_n;
}

void pool_publish(int round, const uint8_t *pm, int nm, const uint8_t *pe, int ne)
{
    g_pool.pool_used_n     = nm + (g_pool.pool_need_euro ? ne : 0);
    g_pool.pool_used_round = round;
    for (int i = 0; i < nm; i++) g_pool.pool_main[i] = pm[i];
    for (int i = 0; i < ne; i++) g_pool.pool_euro[i] = pe[i];
    g_pool.pool_n_main = (uint8_t)nm;
    g_pool.pool_n_euro = (uint8_t)ne;
}

/* Centre one scoring pass and publish its σ. The product Z* is applied by
 * the caller once Mau of this pass exists (zstar_of).
 *
 * ⚠ There is no /loops block here — a scoring run is not an item. The span
 * of this function is the block: each node's mean is over the numbers it
 * actually answered. Uncentred LSB ranks NODES; dropping the loudest
 * RAW node before that centre dropped the camera on the bright rung, not
 * the one with the real number-to-number jump. */
void score_build_keys(const float zn[][MAX_NODES],
                      const node_mask_t *mask,
                      const bool *scored, int max_val,
                      double *zc_out)
{
    /* Per-node means over the span. */
    double mz[MAX_NODES] = {0};
    int    nz[MAX_NODES] = {0};
    bool   okz[MAX_NODES] = {false};
    for (int k = 1; k <= max_val; k++) {
        if (!scored[k]) continue;
        for (int i = 0; i < MAX_NODES && i < g_net.node_count; i++) {
            if (!isnan((double)zn[k][i])) { mz[i] += (double)zn[k][i]; nz[i]++; }
        }
    }
    for (int i = 0; i < MAX_NODES; i++) {
        if (nz[i] >= 2) { mz[i] /= (double)nz[i]; okz[i] = true; }
    }
    /* Per-node σ over the span: it scales each node in the combine.
     * n >= 3 for the same reason as in center_block(): at 2 the σ is built
     * from the two values it scales. */
    double sdz[MAX_NODES] = {0};
    bool   sdok[MAX_NODES] = {false};
    {
        double vs[MAX_NODES] = {0};
        for (int k = 1; k <= max_val; k++) {
            if (!scored[k]) continue;
            for (int i = 0; i < MAX_NODES && i < g_net.node_count; i++)
                if (okz[i] && !isnan((double)zn[k][i])) {
                    double d = (double)zn[k][i] - mz[i];
                    vs[i] += d * d;
                }
        }
        for (int i = 0; i < MAX_NODES; i++) {
            if (!okz[i] || nz[i] < 3) continue;
            double v = vs[i] / (double)(nz[i] - 1);
            if (v > 0.0) { sdz[i] = sqrt(v); sdok[i] = true; }
        }
    }
    double zc[51];
    for (int k = 0; k <= max_val && k < 51; k++) zc[k] = NAN;
    for (int k = 1; k <= max_val; k++) {
        if (!scored[k]) continue;
        double sum = 0.0, rsum = 0.0, usum = 0.0;
        int    kk  = 0, rk = 0, uk = 0;
        for (int i = 0; i < MAX_NODES; i++) {
            if (!(mask[k] & (1u << i))) continue;
            if (isnan((double)zn[k][i])) continue;
            rsum += (double)zn[k][i];
            rk++;
            /* ⚠ A node with fewer than two values in this pass stays out of
             * the combine, as in center_block(): raw, its offset would be
             * this number's z and would widen the span σ. */
            if (!okz[i]) continue;
            sum += (double)zn[k][i] - mz[i];
            kk++;
            if (sdok[i]) { usum += ((double)zn[k][i] - mz[i]) / sdz[i]; uk++; }
        }
        /* Each node in its own σ over this pass, as in center_block(). Without
         * any σ: centred, unscaled. No centrable node at all (a pass of one
         * scored number): the raw combine stands; that span has no σ, so its
         * Z* is 0. */
        zc[k]  = (uk > 0) ? usum / sqrt((double)uk)
               : (kk > 0) ? sum / sqrt((double)kk)
               : (rk > 0) ? rsum / sqrt((double)rk) : NAN;
    }
    if (zc_out)   for (int k = 0; k <= max_val && k < 51; k++) zc_out[k]   = zc[k];

    /* σ of this scoring span — robust (MAD), unlike the pass block: at 12..50
     * numbers a lone extreme number would inflate the sample σ it is then
     * divided by (Euro, n = 12: a +8 reads ≈ 2,9) and lose its weight in the
     * Σ over the passes that picks the pool. Fewer
     * than two finite values publishes 0 and Z* is 0. No fallback of 1. */
    double sum = 0.0, sq = 0.0, sd = 0.0;
    double sc[51];
    int    n   = 0;
    for (int k = 1; k <= max_val; k++) {
        if (!scored[k] || isnan(zc[k])) continue;
        sum += zc[k]; sq += zc[k] * zc[k];
        sc[n] = zc[k];
        n++;
    }
    sd = robust_sigma(sc, n, sum, sq);
    /* A near-constant span (one node's bits frozen) has no usable σ: Z/σ_z
     * would be huge and that one pass would own Σ Z*. 0 → Z* 0 for the pass. */
    if (sd * sd <= 1e-9) sd = 0.0;
    g_pool.score_sig_z  = sd;
    g_pool.score_span_n = n;
}
