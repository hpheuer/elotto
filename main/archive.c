/* What a session keeps of its measurements: the per-node archives, the block
 * centring and block sigma, the ranking of the rows, compaction, the full table,
 * and the two suspicion lists (camera jumps, soft-down origins).
 * Written by elotto_task, read by the HTTP task under archive_lock(). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "focus.h"
#include "stats.h"
#include "pool.h"
#include "archive.h"
#include "nodes.h"

ArchiveStatus g_arch;

/* The full table (see full_push()): rows, their Z*, rows in use. */
/* In FULL_CHUNK-row pieces: one 12 MB block need not exist in a PSRAM heap
 * the camera buffers have already cut up. s_full_cap is the rows there is
 * room for (0 = no table), s_full_n the rows in use. */
#define FULL_CHUNK  25000
#define FULL_CHUNKS (FULL_MAX / FULL_CHUNK)
static RunResult *s_full[FULL_CHUNKS];
static float     *s_full_key[FULL_CHUNKS];
static int        s_full_cap;
static int        s_full_n;
#define FULL_ROW(i) (s_full[(i) / FULL_CHUNK][(i) % FULL_CHUNK])
#define FULL_KEY(i) (s_full_key[(i) / FULL_CHUNK][(i) % FULL_CHUNK])
static bool       s_sel_valid;   /* results_extremes() keeps its selection */

/* Per-item node-z archive (PSRAM). results[j] stays lean; centring needs the
 * per-node series to recombine, drop a soft-failed node, or recompute r. */
static float *s_node_z;   // [NUM_RUNS * MAX_NODES], NaN = did not contribute
/* Per-node window σ (,wsig=), NaN = none (Disp). */
static float *s_node_disp;
/* Per-node window Maurer z, NaN = none (Mau). */
static float *s_node_mau;
/* Per-node serial z of the window, NaN = none (Ser). */
static float *s_node_ser;
/* Per-node byte-frequency z of the window, NaN = none (Byt). */
static float *s_node_byt;
/* Per-ITEM raw synchrony of the window (Sync), NaN = none: Σ of the node-pair
 * slot products over √(their number). One float per results[] row. */
static float *s_item_sync;

/* The previous window sigma each node reported, for the jump. NaN
 * until a node has reported once. Reset with the session, not per round:
 * a round boundary is not a discontinuity in the camera. */
static float s_prev_wsig[MAX_NODES];
/* Second moment of every jump this session, for wsig_sd. Not Welford: the mean
 * is zero by construction and a sum of squares over ~1e4 values of order 0,02
 * cannot lose precision in a double. */
static double s_wsig_jsq;
static int    s_wsig_jn;

/* Serialises pass_compact() (elotto_task) against the archive reader on the
 * HTTP task (results_extremes, behind /extremes).
 *
 * A MUTEX, not a spinlock. A reader walks up to NUM_RUNS rows with soft-float
 * arithmetic, i.e. it can hold the lock for milliseconds, and a spinlock would
 * disable interrupts on that core for the whole walk. A mutex only blocks the
 * competing task, so interrupts keep running; the read side is a tight
 * in-memory loop with no blocking call and no nesting, so it cannot deadlock.
 * pass_compact() waits for a reader, which is fine — it runs once per round,
 * not per poll.
 *
 * Created EAGERLY by results_archive_init() (called from app_main), not on
 * first use: a heap failure at the first locked read would otherwise degrade
 * silently. Eager creation turns it into a loud startup error instead. */
static SemaphoreHandle_t s_archive_mutex;

void results_archive_init(void)
{
    if (s_archive_mutex) return;               /* idempotent */
    s_archive_mutex = xSemaphoreCreateMutex();
    if (!s_archive_mutex) {
        /* This is the one lock between compaction and the archive readers. If
         * it cannot be created, every archive_lock() below is a no-op and the
         * race returns — so say it, loudly, at boot, not on a poll. */
        printf("sensor: FATAL — archive mutex creation failed; compaction will "
               "race the HTTP readers (no archive synchronisation)\n");
    }
}

static void archive_lock(void)
{
    if (s_archive_mutex) xSemaphoreTake(s_archive_mutex, portMAX_DELAY);
}

static void archive_unlock(void)
{
    if (s_archive_mutex) xSemaphoreGive(s_archive_mutex);
}

static void node_z_store(int j, const double *znode, const bool *have)
{
    if (!s_node_z || j < 0 || j >= NUM_RUNS) return;
    float *row = s_node_z + (size_t)j * MAX_NODES;
    for (int i = 0; i < MAX_NODES; i++)
        row[i] = (have && have[i]) ? (float)znode[i] : NAN;
}

/* Move one archive row, for pass_compact(). The source is left as it was: the
 * caller only ever moves DOWN (w < j) and overwrites what it passes on the way,
 * so a stale tail can never be read -- runs_completed is lowered to the new
 * length before anything can look. */
static void node_z_move(int from, int to)
{
    if (from == to) return;
    if (from < 0 || to < 0 || from >= NUM_RUNS || to >= NUM_RUNS) return;
    if (s_node_z)
        memcpy(s_node_z + (size_t)to   * MAX_NODES,
               s_node_z + (size_t)from * MAX_NODES,
               MAX_NODES * sizeof(float));
    /* ⚠ Every per-node archive moves WITH the z archive, in the same call.
     * Separate move loops would be separate chances to compact one and forget
     * another, and the result — an item's z paired with a neighbour's values —
     * looks entirely plausible. */
    if (s_node_disp)
        memcpy(s_node_disp + (size_t)to   * MAX_NODES,
               s_node_disp + (size_t)from * MAX_NODES,
               MAX_NODES * sizeof(float));
    if (s_node_mau)
        memcpy(s_node_mau + (size_t)to   * MAX_NODES,
               s_node_mau + (size_t)from * MAX_NODES,
               MAX_NODES * sizeof(float));
    if (s_node_ser)
        memcpy(s_node_ser + (size_t)to   * MAX_NODES,
               s_node_ser + (size_t)from * MAX_NODES,
               MAX_NODES * sizeof(float));
    if (s_node_byt)
        memcpy(s_node_byt + (size_t)to   * MAX_NODES,
               s_node_byt + (size_t)from * MAX_NODES,
               MAX_NODES * sizeof(float));
    if (s_item_sync) s_item_sync[to] = s_item_sync[from];
}

static void node_col_store(float *arch, int j, const double *v, const bool *have)
{
    if (!arch || j < 0 || j >= NUM_RUNS) return;
    float *row = arch + (size_t)j * MAX_NODES;
    for (int i = 0; i < MAX_NODES; i++)
        row[i] = (have && have[i]) ? (float)v[i] : NAN;
}

/* How many blocks are FINAL: closed, centred, and their per-node sums
 * cleared, so nothing in them can move again. The open block's index is always
 * exactly this number, since blocks close in order.
 * ⚠ NOT loops_done. That counts /loops rows, and an aborted block is centred
 * without getting one — see the abort path at the `done:` label. Reading
 * loops_done here meant an abort before the first round closed ranked
 * nothing at all. */
static int s_blocks_centred;

/* The OPEN block has been centred on its own running per-node means and holds
 * enough items for those means to be worth having (PASS_OPEN_MIN_N).
 *
 * Uncentred items must not be shown: raw per-node LSB offsets run 20..95
 * sigma, so an uncentred live table ranks WHICH NODES ANSWERED. Centring the
 * open block as it fills estimates the means from a handful of items instead of
 * a hundred — noisier, so the tables move as the estimate settles and again at
 * the block close — but they are estimates of the right thing from the first
 * few items on.
 * ⚠ The items themselves are still provisional. `pass_n_open` in /status counts
 * them and the UI marks the tables, because "provisional" here means the VALUES
 * will change, not that they are meaningless. */
static bool s_open_centred;

/* Per-block ranking σ. Indexed by results[].block. Frozen at close_block
 * so compaction can drop the rows and rank_key() still divides by the σ of the
 * WHOLE block, not of the surviving extremes. The open block is recomputed
 * from the live rows each time the tables refresh. PSRAM: BSIG_MAX × 12 B.
 * BSIG_MAX is every block a 72 h session can close (the shortest legal round
 * is ~60 runs), far past the LOOP_HIST rows /loops keeps — a row of the full
 * table must still find its σ.
 * ⚠ NOT loops_done / loop_hist: an aborted block is centred and ranked without
 * a /loops row, and still needs a σ. */
typedef struct {
    float    sig_p;    // sample σ of z_ctr over the block; 0 = unknown
    uint8_t  frozen;   // 1 = closed (or aborted-and-centred); do not recompute
} BlockRankSig;
#define BSIG_MAX 8192
static BlockRankSig *s_bsig;

/* True if this row enters pass mean/σ and the ranking tables. Void and quarantined
 * trigger-block rows stay in results[] but not in the ranking. */
/* The value every pass statistic and every ranking runs on: the block-centred
 * combine, not the raw z. One accessor so the choice is made in exactly one
 * place — mixing the two silently would be indistinguishable from a result. */
static double rank_z(const RunResult *r) { return (double)r->z_ctr; }

static bool result_ranked(const RunResult *r)
{
    return r && r->k > 0 && !r->skip_rank;
}

/* Is this item's z_ctr a centred value, i.e. may it enter a statistic?
 *
 * Two ways to qualify and they are not the same thing: a FINAL block (closed,
 * centred, sums — its values will not move again), or the OPEN block
 * once it holds enough items to estimate its own per-node means. The open
 * block's index is always s_blocks_centred exactly, because blocks close in
 * order and the counter is bumped at the close.
 *
 * ⚠ This is the whole gate. An item that fails it is not "slightly rough" —
 * uncentred it carries its nodes' raw offsets, which on the LSB channel
 * run 20..95 sigma, and one of them in a σ or a Z* scale swamps everything the
 * session actually measured. */
static bool result_centred(const RunResult *r)
{
    int b = (int)r->block;
    return b < s_blocks_centred || (s_open_centred && b == s_blocks_centred);
}

/* Sample σ of z_ctr over one block's centred items. Frozen at close so
 * compaction can drop the rows. skip_rank items still enter: the σ describes
 * the instrument of that span, not the ranking set.
 *
 * ⚠ Sample σ, not MAD — unlike the scoring span. Every item of a block shares
 * this σ, so it never changes the order inside the block; at 252..400 items a
 * lone extreme barely inflates it, and MAD, the noisier estimate, would put
 * more null items above 3 σ. */
static void block_sig_compute(int block_idx, bool freeze)
{
    if (block_idx < 0 || block_idx >= BSIG_MAX || !s_bsig) return;
    BlockRankSig *B = &s_bsig[block_idx];
    if (B->frozen && !freeze) return;

    double psum = 0.0, psq = 0.0;
    int    pn   = 0;
    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    for (int j = 0; j < ntot; j++) {
        const RunResult *r = &g_arch.results[j];
        if ((int)r->block != block_idx || r->k == 0) continue;
        if (!result_centred(r)) continue;
        double z = rank_z(r);
        psum += z; psq += z * z;
        pn++;
    }

    B->sig_p = (float)sample_sigma(pn, psum, psq);
    if (freeze) B->frozen = 1;
}

static void block_sig_refresh_open(void)
{
    if (!s_open_centred) return;
    int b = s_blocks_centred;
    if (b < 0 || b >= BSIG_MAX || !s_bsig) return;
    if (s_bsig[b].frozen) return;
    block_sig_compute(b, false);
}

static double block_sig_of(const RunResult *r)
{
    int b = r ? (int)r->block : -1;
    return (s_bsig && b >= 0 && b < BSIG_MAX) ? (double)s_bsig[b].sig_p : 0.0;
}

/* ⚠ A row has no room for Δn's degrees of freedom: they are taken as
 * (archived channels) · (k − 1). Exact when every combined node reported
 * every channel and has ≥ 3 items in the block — the normal case. */
double rank_key(const RunResult *r)
{
    if (!r) return 0.0;
    int nc = (s_node_z != NULL) + (s_node_mau != NULL) + (s_node_ser != NULL)
           + (s_node_disp != NULL) + (s_node_byt != NULL);
    int df = r->k >= 2 ? nc * ((int)r->k - 1) : 0;
    return zstar_of((double)r->z_ctr, block_sig_of(r), (double)r->node_sd,
                    df, (double)r->mau, (double)run_ser(r),
                    (double)r->disp, (double)run_byt(r), (double)run_sync(r));
}

/* ── Ranking of the held rows on one column ───────────────────────────────
 * Compaction ranks on Z* (SUM_KEY), largest |Z*| first — the key the pool was
 * picked on. The Top-10 may sort on any column and direction for display: Z*
 * by magnitude, every other column signed (`low` turns the order round).
 * The value is the item's own column as the table shows it; a row without one
 * (NaN: Z* of a block without σ, Δn with k < 2, Mau or Ser uncentred) is not
 * ranked and never kept.
 * rank_key() is soft-float double work, and with PASS_KEEP_EXTREME in the
 * thousands a per-slot scan (K × n calls) costs seconds, so each value is
 * computed ONCE and sorted: n calls plus O(n log n).
 * Fills ord[0..return) with row indices, best first. The caller owns ord
 * (NUM_RUNS entries) and any locking. */
typedef struct { double a; uint16_t j; } KeyIdx;

static int keyidx_desc(const void *x, const void *y)
{
    double a = ((const KeyIdx *)x)->a, b = ((const KeyIdx *)y)->a;
    return (a < b) - (a > b);
}

static double item_crit(const RunResult *r, int ch)
{
    switch (ch) {
    case SUM_Z:    return (double)r->z_ctr;
    case SUM_DISP: return (double)r->disp;
    case SUM_NSD:  return (double)r->node_sd;
    case SUM_SER:  return (double)run_ser(r);
    case SUM_BYT:  return (double)run_byt(r);
    case SUM_MAU:  return (double)r->mau;
    case SUM_SYNC: return (double)run_sync(r);
    default:       return rank_key(r);
    }
}

/* Z* as a RANKING value: NaN when the row's block has no σ — rank_key()
 * gives 0 there, which would top the low end without having been measured
 * as quiet. The one place that rule lives: rank_order(), the full table's
 * frozen key and its scan all go through it. */
static double ranked_key(const RunResult *r)
{
    return block_sig_of(r) > 0.0 ? rank_key(r) : NAN;
}

/* A column value as the sort key of rank_order() and of the full-table scan,
 * larger = better: Z* by magnitude (the row's key is not rewritten), every
 * other column signed; `low` turns the order round. NaN in, NaN out = the
 * row is not ranked on that column. */
static double sort_val(double v, int ch, bool low)
{
    if (!isfinite(v)) return NAN;
    if (ch == SUM_KEY) v = fabs(v);
    return low ? -v : v;
}

static int rank_order(KeyIdx *ord, int ntot, bool need_centred, int ch, bool low)
{
    int m = 0;
    for (int j = 0; j < ntot; j++) {
        const RunResult *r = &g_arch.results[j];
        if (!result_ranked(r)) continue;
        if (need_centred && !result_centred(r)) continue;
        double a = sort_val((ch == SUM_KEY) ? ranked_key(r) : item_crit(r, ch), ch, low);
        if (!isfinite(a)) continue;
        ord[m].a = a;
        ord[m].j = (uint16_t)j;
        m++;
    }
    qsort(ord, (size_t)m, sizeof(KeyIdx), keyidx_desc);
    return m;
}

/* ── The live extreme set: the Top-10 and Save  ───────────────────────
 * The up-to `max` ranked & centred rows that rank best on column `ch` in
 * direction `low` (see rank_order), copied into out[0..return) under the
 * archive lock, best first. ch < 0 = largest Z*, i.e. the live form of
 * the compaction survivors (Save); the Top-10 passes the column the operator
 * clicked, so its ten are the best of every row held, not of a pre-cut set.
 * *held (optional) receives how many rows carried a value at all;
 * *used_ch / *used_low (optional) the column and direction actually used.
 *
 * ⚠ It can only choose from what compaction kept — the 1000 largest Z*
 * plus the open round. Runs once per results-page poll, not per item, on the
 * HTTP task — hence its own scratch (the sensor task's compaction may be
 * selecting at the same moment). result_ranked / result_centred gate it to the
 * same rows every statistic uses, so an uncentred open-block item with its raw
 * node offsets can never appear. */
int results_extremes(RunResult *out, int max, int ch, bool low, int *held,
                     int *used_ch, bool *used_low)
{
    if (ch < 0 || ch >= SCORE_SUM_N) { ch = SUM_KEY; low = false; }
    if (used_ch)  *used_ch  = ch;
    if (used_low) *used_low = low;
    if (held) *held = 0;
    if (!out || max <= 0) return 0;
    static KeyIdx *ord;
    if (!ord) ord = heap_caps_malloc((size_t)NUM_RUNS * sizeof(KeyIdx), MALLOC_CAP_SPIRAM);
    if (!ord) return 0;
    /* sel[] and every caller's buffer are this long. */
    if (max > PASS_KEEP_EXTREME) max = PASS_KEEP_EXTREME;
    archive_lock();
    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    int m, total;

    /* The session is over: choose from the full table as well. One pass over
     * it, keeping the `max` best in `sel` (sorted, seeded with the held rows'
     * best) — no sort of the whole table. id ≥ 0 is a results[] row, < 0 the
     * full-table row ~id. While a session runs the held rows are the set: a
     * scan this long belongs nowhere near the consumer core.
     * Nothing moves once the session is over, so the selection is kept and a
     * repeat of the same request (the page polls every 5 s) copies it out
     * without a scan; the next session start drops it (s_sel_valid). */
    typedef struct { double a; int32_t id; } FullSel;
    static FullSel *sel;
    static int c_ch, c_low, c_max, c_n, c_total;
    bool full = g_ctl.state != ELOTTO_RUNNING && s_full_n > 0;
    if (full && !sel)
        sel = heap_caps_malloc((size_t)PASS_KEEP_EXTREME * sizeof(FullSel), MALLOC_CAP_SPIRAM);
    if (full && sel) {
        if (!(s_sel_valid && c_ch == ch && c_low == (int)low && c_max == max)) {
            m = rank_order(ord, ntot, true, ch, low);
            total = m;
            if (m > max) m = max;
            int c = 0;
            for (; c < m; c++) { sel[c].a = ord[c].a; sel[c].id = (int32_t)ord[c].j; }
            for (int i = 0; i < s_full_n; i++) {
                if (FULL_ROW(i).skip_rank) continue;   /* quarantined: Save only */
                double a = sort_val((ch == SUM_KEY) ? (double)FULL_KEY(i)
                                                    : item_crit(&FULL_ROW(i), ch), ch, low);
                if (!isfinite(a)) continue;
                total++;
                if (c >= max && !(a > sel[c - 1].a)) continue;
                int lo = 0, hi = c;                 /* first slot worse than a */
                while (lo < hi) {
                    int mid = (lo + hi) / 2;
                    if (sel[mid].a >= a) lo = mid + 1; else hi = mid;
                }
                int end = (c < max) ? c : max - 1;
                memmove(&sel[lo + 1], &sel[lo], (size_t)(end - lo) * sizeof(FullSel));
                sel[lo].a  = a;
                sel[lo].id = ~(int32_t)i;
                if (c < max) c++;
            }
            c_ch = ch; c_low = (int)low; c_max = max; c_n = c; c_total = total;
            s_sel_valid = true;
        }
        m = c_n;
        total = c_total;
        for (int i = 0; i < m; i++)
            out[i] = sel[i].id >= 0 ? g_arch.results[sel[i].id] : FULL_ROW(~sel[i].id);
    } else {
        m = rank_order(ord, ntot, true, ch, low);
        total = m;
        if (m > max) m = max;
        for (int i = 0; i < m; i++) out[i] = g_arch.results[ord[i].j];
    }
    if (held) *held = total;
    archive_unlock();
    return m;
}

/* ── The full table, row by row (Save) ────────────────────────────────────
 * results_full_span() is the index space: the full table's rows, then the
 * rows still in results[]. results_full_rows() copies the ranked, centred
 * items of slots [from, to) — at most `max` — with their Z* (rank_key(), the
 * cell every table prints) under ONE lock, quarantined rows included (the
 * caller flags them by skip_rank), skips a void row still in results[], and
 * sets *next to the slot to go on from. Meant for a
 * finished session — the caller refuses while one runs. */
int results_full_span(void)
{
    archive_lock();
    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    int n = s_full_n + ntot;
    archive_unlock();
    return n;
}

int results_full_rows(int from, int to, RunResult *out, double *key, int max, int *next)
{
    int n = 0, i = from < 0 ? 0 : from;
    archive_lock();
    int nf = s_full_n;
    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    if (to > nf + ntot) to = nf + ntot;
    for (; i < to && n < max; i++) {
        const RunResult *r;
        if (i < nf) {
            r = &FULL_ROW(i);
        } else {
            r = &g_arch.results[i - nf];
            if (r->k == 0 || !result_centred(r)) continue;
        }
        out[n] = *r;
        key[n] = rank_key(r);
        n++;
    }
    archive_unlock();
    *next = i;
    return n;
}

/* ── The full table (FULL_MAX, sensor.h) ─────────────────────────────────
 * Every ranked row pass_compact() merges, in the order it left results[],
 * and every QUARANTINED one (skip_rank — never selected, written by Save
 * with its flag), with its ranked_key() frozen beside it for the scan (the block is closed,
 * its σ and the session's weights are fixed). The CELL is never read from it:
 * every table and Save print rank_key() of the row. A row is here or in
 * results[], never both. Written by the sensor task under the archive lock,
 * read by results_extremes() once the session is over. */
static void full_push(const RunResult *r)
{
    if (s_full_n >= s_full_cap) return;
    FULL_ROW(s_full_n) = *r;
    FULL_KEY(s_full_n) = (float)ranked_key(r);
    s_full_n++;
}

/* Offer one item's per-node camera sigmas to the jump board, keeping the
 * WSIG_KEEP_N largest |jump| of the whole session.
 *
 * A fixed insertion-sorted array rather than a pass over results[]: results[]
 * is compacted at every round boundary, so a table computed from it would show
 * the current round and nothing else. The board is the only structure here
 * that outlives compaction, so it copies what it needs.
 *
 * ⚠ One item can put several nodes on the board. That is deliberate: two
 * nodes jumping on the SAME item is a shared cause, one node jumping alone is
 * that camera. Collapsing them to one row per item would erase the
 * distinction that matters most.
 * ⚠ Only a node that was IN the item's combine enters the board — its jump is
 * the only kind that reached a z. Every node's jump still feeds wsig_sd. */
void wsig_note(const RunResult *r, const float *wsig, node_mask_t mask,
               uint8_t spass, uint8_t spos)
{
    for (int i = 0; i < MAX_NODES; i++) {
        float now = wsig[i];
        if (!isfinite(now)) continue;             /* node did not report */
        float prev = s_prev_wsig[i];
        s_prev_wsig[i] = now;                     /* advance regardless */
        if (!isfinite(prev)) continue;            /* first window: no jump yet */

        float jump = now - prev;
        float mag  = jump < 0.0f ? -jump : jump;

        /* The scale FIRST, from every jump including the quiet ones -- that is
         * the whole point of it. Taking it only from the ones that clear the
         * floor would measure the floor instead of the noise. Mean is zero by
         * construction (a stationary camera returns to where it was), so the
         * plain second moment is the spread. */
        s_wsig_jn++;
        s_wsig_jsq += (double)jump * (double)jump;
        g_arch.wsig_sd_n = s_wsig_jn;
        g_arch.wsig_sd   = (s_wsig_jn > 1) ? sqrt(s_wsig_jsq / (double)s_wsig_jn) : 0.0;

        /* No floor: the board keeps the largest of whatever happened, and
         * the x-sigma column says whether they matter. See WSIG_KEEP_N. */
        if (!(mask & (1u << i))) continue;        /* not in the combine */

        if (!g_arch.wsig_top) continue;

        /* Binary search on |jump|, biggest first, then one memmove. Under the
         * archive lock: wsig_board_copy() reads the whole board from the
         * HTTP task. /status reads the first WSIG_TOP_N unlocked — a torn row
         * shows mixed values for one poll, nothing else. */
        archive_lock();
        WsigEvent *B = g_arch.wsig_top;
        int n = g_arch.wsig_n, lo = 0, hi = n;
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            float e = B[mid].jump;
            if (e < 0.0f) e = -e;
            if (mag > e) hi = mid; else lo = mid + 1;
        }
        int at = lo;
        if (at >= WSIG_KEEP_N) { archive_unlock(); continue; }  /* smaller than every kept row */
        int tail = (n < WSIG_KEEP_N ? n : WSIG_KEEP_N - 1) - at;
        if (tail > 0) memmove(&B[at + 1], &B[at], (size_t)tail * sizeof(WsigEvent));
        if (n < WSIG_KEEP_N) g_arch.wsig_n = n + 1;

        WsigEvent *e = &B[at];
        e->round   = r->round;
        e->index   = r->index;
        e->node    = (uint8_t)i;
        e->spass   = spass;
        e->spos    = spos;
        memcpy(e->nums, r->nums, sizeof(e->nums));
        memcpy(e->euro, r->euro, sizeof(e->euro));
        e->prev = prev;
        e->now  = now;
        e->jump = jump;
        e->t_ms = esp_timer_get_time() / 1000;
        /* Values follow: a pass item from its results[] row (wsig_refresh),
         * a scoring run when its pass closes (wsig_fill_scoring). */
        e->slot = (spass == 0 && r >= g_arch.results && r < g_arch.results + NUM_RUNS)
                  ? (uint16_t)(r - g_arch.results) : (uint16_t)WSIG_NO_SLOT;
        e->k = 0;
        e->z_raw = e->z_ctr = e->disp = e->nsd = e->ser = e->byt = e->mau = e->key = NAN;
        archive_unlock();
    }
}

/* A board row takes its measurement's values. `key` is that measurement's
 * Z*, NaN while it has none. A void run (k = 0) has no z of any kind. */
static void wsig_values(WsigEvent *e, const RunResult *r, float key)
{
    e->k     = r->k;
    e->z_raw = r->k ? (float)r->z_score : NAN;
    e->z_ctr = r->k ? r->z_ctr : NAN;
    e->disp  = r->disp;
    e->nsd   = r->node_sd;
    e->ser   = run_ser(r);
    e->byt   = run_byt(r);
    e->mau   = r->mau;
    e->key   = key;
}

/* Copy a pass item's values from its results[] row. The caller holds the
 * archive lock. `freeze`: compaction is about to move the rows, so the slot
 * stops meaning anything — keep the values, drop the slot. The block is
 * closed by then, so they are final. */
static void wsig_refresh(bool freeze, int limit)
{
    WsigEvent *B = g_arch.wsig_top;
    if (!B) return;
    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    int n = g_arch.wsig_n < limit ? g_arch.wsig_n : limit;
    for (int i = 0; i < n; i++) {
        WsigEvent *e = &B[i];
        if (e->spass != 0 || e->slot == WSIG_NO_SLOT) continue;
        if (e->slot < ntot) {
            const RunResult *r = &g_arch.results[e->slot];
            if (r->round == e->round && r->index == e->index) {
                wsig_values(e, r, (r->k && result_centred(r)) ? (float)rank_key(r) : NAN);
            }
        }
        if (freeze) e->slot = WSIG_NO_SLOT;
    }
}

/* A scoring pass closed: its runs on the board take that number's values,
 * which the ScoreItem row now holds for exactly this pass. */
void wsig_fill_scoring(bool euro_pool, uint8_t spass)
{
    WsigEvent *B = g_arch.wsig_top;
    if (!B) return;
    archive_lock();
    for (int i = 0; i < g_arch.wsig_n; i++) {
        WsigEvent *e = &B[i];
        if (e->spass != spass || e->round != (uint16_t)g_run.round) continue;
        if ((e->euro[0] != 0) != euro_pool) continue;
        const ScoreItem *row = score_row(euro_pool, e->index);
        if (!row) continue;
        wsig_values(e, &row->r, row->key);
    }
    archive_unlock();
}

/* /status: refresh only the rows it publishes (the first WSIG_TOP_N), so the
 * card's Z* is current without walking the whole board on every poll. */
void wsig_board_refresh_top(void)
{
    if (!g_arch.wsig_top) return;
    archive_lock();
    wsig_refresh(false, WSIG_TOP_N);
    archive_unlock();
}

int wsig_board_copy(WsigEvent *out, int max)
{
    if (!out || max <= 0 || !g_arch.wsig_top) return 0;
    archive_lock();
    wsig_refresh(false, max);
    int n = g_arch.wsig_n;
    if (n > max) n = max;
    memcpy(out, g_arch.wsig_top, (size_t)n * sizeof(WsigEvent));
    archive_unlock();
    return n;
}

/* Record WHICH measurements carried a tripping block's spread.
 *
 * Called from record_loop() at the moment the trip fires, which is the only
 * moment the answer exists: the block's rows are still in results[] and their
 * per-node z is still in the archive, and one round later compaction has taken
 * both. `block_idx` is 0-based here and stored 1-based, matching what /loops
 * displays.
 *
 * Keeps the TRIPX_TOP_N items furthest from the block mean, by |z - mean|. The
 * archive is the raw per-node z, so this sees exactly what the sigma was
 * computed from. */
void trip_record(int block_idx, int node, double mean, double sigma)
{
    if (g_arch.trip_n >= TRIPX_MAX) return;   /* first trips are the ones worth having */
    if (!s_node_z || node < 0 || node >= MAX_NODES) return;
    if (!(sigma > 0.0)) return;

    TripRec *t = &g_arch.trip_hist[g_arch.trip_n];
    memset(t, 0, sizeof(*t));
    t->block = (uint16_t)(block_idx + 1);
    t->node  = (uint8_t)node;
    t->sigma = (float)sigma;
    t->mean  = (float)mean;
    t->t_ms  = esp_timer_get_time() / 1000;

    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    for (int j = 0; j < ntot; j++) {
        const RunResult *r = &g_arch.results[j];
        if ((int)r->block != block_idx || r->k == 0) continue;
        float z = s_node_z[(size_t)j * MAX_NODES + node];
        if (!isfinite(z)) continue;                 /* node did not contribute */
        double dev = ((double)z - mean) / sigma;
        double mag = dev < 0.0 ? -dev : dev;

        int at = t->n;
        for (int q = 0; q < t->n; q++) {
            double e = t->it[q].dev;
            if (e < 0.0) e = -e;
            if (mag > e) { at = q; break; }
        }
        if (at >= TRIPX_TOP_N) continue;
        for (int q = (t->n < TRIPX_TOP_N ? t->n : TRIPX_TOP_N - 1); q > at; q--)
            t->it[q] = t->it[q - 1];
        if (t->n < TRIPX_TOP_N) t->n++;

        TripItem *e = &t->it[at];
        e->round = r->round;
        e->index = r->index;
        memcpy(e->nums, r->nums, sizeof(e->nums));
        memcpy(e->euro, r->euro, sizeof(e->euro));
        e->z   = z;
        e->dev = (float)dev;
    }
    if (t->n > 0) {
        g_arch.trip_n++;
        printf("trip origin: block %d node %d sigma %.3f — worst item %d/%d at %.2f sigma\n",
               (int)t->block, node, t->sigma, (int)t->it[0].index,
               (int)t->it[0].round, (double)t->it[0].dev);
    }
}

/* Quarantine every measured item in `block_idx` from pass ranking. results[]
 * keeps the rows (skip_rank=1). Called when that block *triggered* a soft-down. */
void quarantine_block(int block_idx)
{
    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    int n = 0;
    archive_lock();
    for (int j = 0; j < ntot; j++) {
        if ((int)g_arch.results[j].block == block_idx &&
            g_arch.results[j].k > 0 &&
            !g_arch.results[j].skip_rank) {
            g_arch.results[j].skip_rank = 1;
            n++;
        }
    }
    archive_unlock();
    if (n > 0)
        printf("pass: quarantine block %d (%d items) — soft-down trigger\n",
               block_idx, n);
}

/* ── What compaction left behind ──────────────────────────────────────────
 * Moments of the items pass_compact() dropped, so every pass statistic stays
 * EXACT over the whole session while results[] holds only the survivors.
 *
 * ⚠ This is the load-bearing part of compaction, and the failure mode if it is
 * ever bypassed does not look like a failure. The survivors are the extremes by
 * construction, so a statistic that forgets these sums reports the mean and σ
 * OF THE TABLES: σ ≈ 2 and rising with every compaction, from an instrument
 * whose null gate then fires on its own bookkeeping. Anything that reduces over
 * results[] to describe the SESSION has to add these; anything that reduces to
 * describe the TABLES (top/low, zmax) must not. */
static double s_drop_sum, s_drop_sumsq;
static int    s_drop_n, s_drop_void, s_drop_excl;

/* Recompute pass mean/σ/χ² and Top-N / Bottom-N from the ranked prefix.
 * O(n·TOP_N) after each valid item. Z* is rank_key() itself, so nothing
 * here rescales the tables — no session moments of the key exist. */
void recompute_pass_ranks(void)
{
    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    /* The block σ is only read here: archive_center_open() and
     * archive_close_block() write it, under the archive lock. */

    /* Seeded with what compaction dropped, so mean/σ/χ² describe every item the
     * session measured and not just the rows still held.
     *
     * ⚠ CENTRED BLOCKS ONLY — see result_centred(). rank_z() is z_ctr, and
     * z_ctr is the provisional RAW value until the block it belongs to has been
     * centred — so an uncentred item carries its nodes' offsets, and a mean or
     * a σ taken over it is measuring the array's own bias, not the null.
     * Everything downstream inherits the gate — pass σ, Σz²/n, the valid-item
     * count — which is the point: they all have to describe one set.
     * ⚠ "Centred" INCLUDES the open block once it is self-centred, from
     * PASS_OPEN_MIN_N (4) items on — so the null evidence carries items whose
     * per-node means come from a handful of measurements (SE ~ sigma/2 at the
     * bar) and is measurably unsettled early in every block, tightening as the
     * block fills and shifting once at the close. Read pass_sigma at a block
     * boundary, not at its start. pass_mean/σ/χ² run on z_ctr.
     * The compaction seeds are safe: pass_compact() runs at a round boundary,
     * i.e. after close_block(), so everything it merged was centred.
     * ⚠ VOID and EXCLUDED are counted over EVERYTHING. They are archive facts,
     * not statistics, and hiding a void run until its block closes would make
     * results[] and the live counter disagree. */
    double sum = s_drop_sum, sumsq = s_drop_sumsq;
    int    nv  = s_drop_n, nvoid = s_drop_void, nexcl = s_drop_excl, nopen = 0;
    for (int j = 0; j < ntot; j++) {
        const RunResult *r = &g_arch.results[j];
        if (r->k == 0) { nvoid++; continue; }
        if (r->skip_rank) { nexcl++; continue; }
        if (!result_centred(r)) { nopen++; continue; }
        double z = rank_z(r);
        sum += z;
        sumsq += z * z;
        nv++;
    }
    g_arch.pass_n_valid = nv;
    g_arch.pass_n_open  = nopen;
    g_arch.pass_n_void  = nvoid;
    g_arch.pass_n_excl  = nexcl;
    g_arch.pass_chi2    = sumsq;
    if (nv <= 0) {
        g_arch.pass_mean = g_arch.pass_sigma = g_arch.pass_stouffer = 0.0;
        g_arch.result_count = 0;
        g_arch.comparisons = 0;
        return;
    }
    double mean = sum / (double)nv;
    double ss = sumsq - (double)nv * mean * mean;
    double sigma = (nv > 1 && ss > 0.0) ? sqrt(ss / (double)(nv - 1)) : 0.0;
    g_arch.pass_mean     = mean;
    g_arch.pass_sigma    = sigma;
    g_arch.pass_stouffer = mean * sqrt((double)nv);

    /* ── Two channels, two jobs ────────────────────────────────────────────
     * Everything ABOVE runs on rank_z() and stays there: pass mean/σ/χ² are
     * instrument health on the LSB stream.
     *
     * Everything BELOW — the published tables — runs on rank_key() in units
     * of the item's own block σ. top[] is the largest rank_key (≥ 0).
     * No session moments of
     * the key are kept: Z* is already standardised, and over a compacted
     * results[] such a mean/σ would describe the surviving EXTREMES, not
     * the session. */
    /* Built into LOCAL lists and published at the end: /status reads
     * top[] from the HTTP task, and zeroing the counts
     * before refilling them let a poll land on an empty or half-built table.
     * The count moves last, but the reader takes no lock: a poll that races the
     * copy can mix rows of the old and the new list. Display only, and the next
     * poll is right again. */
    RunResult ltop[TOP_N];
    int       ltn = 0;

    for (int j = 0; j < ntot; j++) {
        const RunResult *r = &g_arch.results[j];
        if (!result_ranked(r) || !result_centred(r)) continue;

        double mag = fabs(ranked_key(r));   /* σ-free block → NaN, not a 0 row */
        if (!isfinite(mag)) continue;
        if (ltn < TOP_N || mag > fabs(rank_key(&ltop[ltn - 1]))) {
            if (ltn < TOP_N) ltn++;
            int p = ltn - 1;
            while (p > 0 && fabs(rank_key(&ltop[p - 1])) < mag) {
                ltop[p] = ltop[p - 1];
                p--;
            }
            ltop[p] = *r;
        }

    }

    for (int i = 0; i < ltn; i++) g_arch.top[i] = ltop[i];
    g_arch.result_count = ltn;

    g_arch.comparisons = nv;
}

/* ── Round-boundary compaction ─────────────────────────────────────────────
 * Merge everything except the K largest Z* into moments, so
 * an unlimited session runs until it is aborted instead of stopping at
 * NUM_RUNS.
 *
 * Called at every round boundary, after close_block() so every z_ctr is
 * FINAL. n ≤ PASS_KEEP_EXTREME is a no-op, so a short session keeps every row.
 * A second call before a round starts if the next space would not fit in the
 * remaining buffer. Compaction costs rows that can never be recovered.
 *
 * Survivors: the PASS_KEEP_EXTREME items with the largest Z* (rank_order). Kept in MEASUREMENT ORDER, and s_node_z moves
 * with them.
 *
 * ⚠ results[] stops being a complete prefix here. Nothing may infer "the
 * session measured runs_completed items" afterwards; items_done says that.
 *
 * ⚠ Without the full table (s_full_cap 0) nothing is compacted: the dropped
 * rows would be gone. Every row stays in results[], and the session ends when
 * that is full (NUM_RUNS).
 *
 * Returns true when the full table has no room for another compaction: the
 * caller ends the session. */
bool pass_compact(void)
{
    if (s_full_cap == 0) return false;
    int n = g_arch.runs_completed;
    if (n > NUM_RUNS) n = NUM_RUNS;
    if (n <= 0) return false;

    const int K = PASS_KEEP_EXTREME;
    if (n <= K) return false;
    uint8_t *keep = heap_caps_calloc((size_t)n, 1, MALLOC_CAP_SPIRAM);
    if (!keep) {                            /* no room to choose: keep everything */
        printf("pass: compaction skipped — no heap for the survivor mask\n");
        return false;
    }

    /* Keep the K largest Z* (rank_order). The
     * scratch is the sensor task's own — the HTTP
     * task's results_extremes() may select concurrently, outside the lock.
     *
     * Ranked rows only. A QUARANTINED row (k > 0, skip_rank) has no reader
     * once its block is closed — it is out of every statistic, and the
     * block σ and the soft-down origins were taken at the close — so it merges
     * into the counters like a void row. */
    KeyIdx *ord = heap_caps_malloc((size_t)n * sizeof(KeyIdx), MALLOC_CAP_SPIRAM);
    if (!ord) {
        heap_caps_free(keep);
        printf("pass: compaction skipped — no heap for the key order\n");
        return false;
    }
    int m = rank_order(ord, n, false, SUM_KEY, false);
    if (m > K) m = K;
    for (int i = 0; i < m; i++) keep[ord[i].j] = 1;
    heap_caps_free(ord);

    /* Merge the losers into the moments, then close the gaps in place. Forward
     * copy with w <= j, so the array is rewritten under itself safely and the
     * surviving rows keep their relative order.
     *
     * This whole phase is the critical section: it rewrites results[] and
     * s_node_z in place and then lowers runs_completed, and an HTTP reader
     * (results_extremes) may be walking either array right
     * now. The selection above only reads, so it needs no lock. */
    archive_lock();
    wsig_refresh(true, WSIG_KEEP_N);   /* before any row moves: the board keeps the values */
    int w = 0, dropped = 0;
    for (int j = 0; j < n; j++) {
        const RunResult *r = &g_arch.results[j];
        if (!keep[j]) {
            if (r->k == 0)          s_drop_void++;
            else if (r->skip_rank) {
                /* Out of every statistic, but its z is kept: this is the block
                 * a camera was loud in. Save writes it, flagged. */
                s_drop_excl++;
                full_push(r);
            } else {
                double z = rank_z(r);
                s_drop_sum   += z;
                s_drop_sumsq += z * z;
                s_drop_n++;
                /* 0 means "no value for this item", the same convention
                 * rank_key() uses — it must not be counted as one. */
                full_push(r);
            }
            dropped++;
            continue;
        }
        if (w != j) {
            g_arch.results[w] = *r;
            node_z_move(j, w);
        }
        w++;
    }
    g_arch.runs_completed = w;   /* rows held; items_done is unchanged */
    g_arch.compacted     += dropped;
    archive_unlock();

    heap_caps_free(keep);

    printf("pass: compacted at round boundary — %d of %d rows dropped, %d kept "
           "(%d items measured, mean %.6f σ %.6f unchanged)\n",
           dropped, n, w, g_run.items_done, g_arch.pass_mean, g_arch.pass_sigma);

    /* One compaction merges at most UNLIM_RUNS_MAX rows (NUM_RUNS − the
     * survivors), so this much room guarantees the next one fits whole. */
    return s_full_cap - s_full_n < UNLIM_RUNS_MAX;
}

/* Re-derive z_ctr for every item of a block by subtracting each node's own mean
 * over that block, then recombining over the SAME nodes that produced z_score
 * (have_mask, so k is unchanged and the √k scaling still holds). Reads acc
 * (sensor.c s_nacc), which holds this block's per-node sums until
 * pairs_commit_block() clears them at the close.
 *
 * ⚠ Called at every block close AND live during the open block
 * (archive_center_open()) — acc is a running sum, so the same arithmetic over a
 * partial block is simply a noisier estimate of the same offsets, and it is
 * re-derived from the s_node_z archive every time rather than applied
 * cumulatively. What it does NOT do is decide whether a block counts as
 * centred: that is s_blocks_centred / s_open_centred, set by the callers, so
 * that a live re-centring cannot promote an open block to final.
 *
 * Returns the nodes that entered the block's combines: record_loop() decides by
 * it whether a trip could have contaminated anything.
 *
 * ⚠ Call it with archive_lock() held, together with the s_blocks_centred /
 * s_open_centred and block σ update that belongs to it: /extremes ranks the
 * same rows on the HTTP task and must see all of it or none.
 *
 * A node with fewer than 2 runs in the block gets no correction (its mean would
 * be the single value itself, which would zero that node's contribution). A
 * session with a pass never runs without the PSRAM archive: elotto_task() ends
 * it before the opening sweep. */
static node_mask_t center_block(int block_idx, const NodeAcc *acc)
{
    /* Contribution mask first: it comes from have_mask in results[], not from
     * the archive. */
    int nt = g_arch.runs_completed;
    if (nt > NUM_RUNS) nt = NUM_RUNS;
    node_mask_t contrib = 0;
    for (int j = 0; j < nt; j++) {
        const RunResult *r = &g_arch.results[j];
        if ((int)r->block == block_idx && r->k > 0) contrib |= r->have_mask;
    }

    if (!s_node_z) return contrib;

    double m[MAX_NODES] = {0};
    bool   ok[MAX_NODES] = {false};
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (acc[i].n >= 2) {
            m[i]  = acc[i].s / (double)acc[i].n;
            ok[i] = true;
        }
    }

    /* Per-node σ over this block, for the node-agreement column (RunResult.
     * node_sd). Same accumulator and the same >= 2 rule as the means above —
     * a node the block cannot centre is a node the block cannot scale either,
     * so it drops out of the agreement figure instead of entering it raw.
     * ⚠ Needs n >= 3: at n == 2 the sample σ is |z1-z2|/√2 of the very two
     * runs it would then be used to standardise. */
    double sd[MAX_NODES] = {0};
    bool   sdok[MAX_NODES] = {false};
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (acc[i].n < 3) continue;
        double n = (double)acc[i].n;
        double mm = acc[i].s / n;
        double v  = (acc[i].ss - n * mm * mm) / (n - 1.0);
        if (v > 0.0) { sd[i] = sqrt(v); sdok[i] = true; }
    }

    /* ⚠ Centring is load-bearing: the per-node LSB bias runs at 1e-3..7e-3 and
     * lands in the z at full size, so uncentred z would rank NODES rather than
     * items.
     * ⚠ And it costs the most: an effect CONSTANT across a block is removed
     * with that offset. What survives is variation between items inside one
     * block — which is the pre-registered bargain. */
    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    int n = 0;
    for (int j = 0; j < ntot; j++) {
        RunResult *r = &g_arch.results[j];
        if ((int)r->block != block_idx || r->k == 0) continue;
        const float *row = s_node_z + (size_t)j * MAX_NODES;
        double sum = 0.0, rsum = 0.0;
        int    kk  = 0, rk = 0;
        double u[MAX_NODES];        // per-node deviation in that node's own σ
        int    ku = 0;
        for (int i = 0; i < MAX_NODES; i++) {
            if (!(r->have_mask & (1u << i))) continue;
            if (isnan(row[i])) continue;
            rsum += (double)row[i];
            rk++;
            /* ⚠ A node with fewer than two values in this block has no mean to
             * subtract and stays OUT of the combine: entered raw, its offset
             * (20..95 σ) would be this item's z and would widen the block σ
             * for every other item. Same rule as node_span_col(). */
            if (!ok[i]) continue;
            double c = (double)row[i] - m[i];
            sum += c;
            kk++;
            if (sdok[i]) u[ku++] = c / sd[i];
        }
        if (ku > 0) {
            /* Each node in ITS OWN σ over this block, then Stouffer: every
             * node carries the same weight and the combine has unit variance
             * whichever nodes answered. Unscaled, a loud node sets the sum.
             * A node without a σ (fewer than three values) stays out. */
            double us = 0.0;
            for (int t = 0; t < ku; t++) us += u[t];
            r->z_ctr = (float)(us / sqrt((double)ku));
            n++;
        } else if (kk > 0) {
            /* No node has a σ yet (a block of two items): centred, unscaled. */
            r->z_ctr = (float)(sum / sqrt((double)kk));
            n++;
        } else if (rk > 0) {
            /* No node of this item can be centred (a block of one item): the
             * raw combine stands. Such a block has no σ, so its Z* is 0. */
            r->z_ctr = (float)(rsum / sqrt((double)rk));
            n++;
        }
        r->node_sd = NAN;   /* Δn: node_span_agree() below */
    }
    /* Mau, Ser, Disp, Byt and Δn over the same items, centred and scaled on
     * this block alone. */
    if (s_node_z || s_node_mau || s_node_ser || s_node_disp || s_node_byt) {
        static int     bidx[NUM_RUNS];
        static node_mask_t bmask[NUM_RUNS];
        static double  bout[NUM_RUNS];
        static int     bdf[NUM_RUNS];
        int nb = 0;
        for (int j = 0; j < ntot; j++) {
            const RunResult *r = &g_arch.results[j];
            if ((int)r->block != block_idx || r->k == 0) continue;
            bidx[nb] = j; bmask[nb] = r->have_mask; nb++;
        }
        if (s_node_mau) {
            node_span_col(s_node_mau, bidx, bmask, nb, bout, false);
            for (int t = 0; t < nb; t++) g_arch.results[bidx[t]].mau = (float)bout[t];
        }
        if (s_node_ser) {
            node_span_col(s_node_ser, bidx, bmask, nb, bout, false);
            for (int t = 0; t < nb; t++) run_ser_set(&g_arch.results[bidx[t]], bout[t]);
        }
        if (s_node_byt) {
            node_span_col(s_node_byt, bidx, bmask, nb, bout, false);
            for (int t = 0; t < nb; t++) run_byt_set(&g_arch.results[bidx[t]], bout[t]);
        }
        if (s_node_disp) {
            node_span_col(s_node_disp, bidx, bmask, nb, bout, false);
            for (int t = 0; t < nb; t++) g_arch.results[bidx[t]].disp = (float)bout[t];
        }
        {
            const float *cols[AGREE_COLS] = { s_node_z, s_node_mau, s_node_ser,
                                              s_node_disp, s_node_byt };
            node_span_agree(cols, bidx, bmask, nb, bout, bdf);
            for (int t = 0; t < nb; t++)
                g_arch.results[bidx[t]].node_sd = (float)bout[t];
        }
    }
    /* Sync: one value per item, centred and scaled on this block alone. */
    if (s_item_sync) {
        double s = 0.0, ss = 0.0;
        int    ns = 0;
        for (int j = 0; j < ntot; j++) {
            const RunResult *r = &g_arch.results[j];
            if ((int)r->block != block_idx || r->k == 0) continue;
            double v = (double)s_item_sync[j];
            if (isfinite(v)) { s += v; ss += v * v; ns++; }
        }
        double mu  = ns ? s / ns : 0.0;
        double sdv = ns >= 3 ? sample_sigma(ns, s, ss) : 0.0;
        for (int j = 0; j < ntot; j++) {
            RunResult *r = &g_arch.results[j];
            if ((int)r->block != block_idx || r->k == 0) continue;
            double v = (double)s_item_sync[j];
            run_sync_set(r, (sdv > 0.0 && isfinite(v)) ? (v - mu) / sdv : NAN);
        }
    }
    if (n > 0)
        printf("block %d: centred %d items (node means %+.3f %+.3f %+.3f %+.3f)\n",
               block_idx, n, m[0], m[1], m[2], m[3]);
    return contrib;
}

/* Re-centre the OPEN block on its own running per-node means. It does NOT mark
 * the block final: the values still move, with every item and at the close. */
node_mask_t archive_center_open(int block_idx, const NodeAcc *acc)
{
    archive_lock();
    node_mask_t contrib = center_block(block_idx, acc);
    s_open_centred = true;
    block_sig_refresh_open();
    archive_unlock();
    return contrib;
}

/* Centre a block for the last time: at its close, or the open one on an abort.
 * ⚠ Before pairs_commit_block(), which clears `acc`: afterwards its z_ctr cannot
 * change again. The ranking σ is frozen here, while every row of the block is
 * still in results[] — compaction at the round boundary would otherwise leave
 * rank_key() dividing by the σ of the survivors.
 * ⚠ An aborted block gets no /loops row, so loops_done does not move — if the
 * ranking gate read loops_done, an abort in round 1 would rank nothing at all
 * over a complete, correctly centred pass. */
node_mask_t archive_close_block(int block_idx, const NodeAcc *acc)
{
    archive_lock();
    node_mask_t contrib = center_block(block_idx, acc);
    if (block_idx + 1 > s_blocks_centred) s_blocks_centred = block_idx + 1;
    s_open_centred = false;              // the next block starts with nothing in it
    block_sig_compute(block_idx, true);
    archive_unlock();
    return contrib;
}

/* Archive every node that produced a z (including soft-down ones), so a later
 * recombine is possible. wsig = the instrument's own noise in that window. */
void archive_store(int slot, const WindowMeas *w, const float wsig[MAX_NODES])
{
    node_z_store(slot, w->znode, w->have);
    node_col_store(s_node_mau, slot, w->mau, w->havemau);
    node_col_store(s_node_ser, slot, w->ser, w->haveser);
    node_col_store(s_node_byt, slot, w->byt, w->havebyt);
    if (slot < 0 || slot >= NUM_RUNS) return;
    if (s_item_sync) s_item_sync[slot] = (w->k > 0) ? (float)w->sync : NAN;
    if (s_node_disp)
        for (int n = 0; n < MAX_NODES; n++)
            s_node_disp[(size_t)slot * MAX_NODES + n] = wsig[n];
}

/* One float archive in PSRAM: allocated once, emptied every session. */
static void col_begin(float **col, size_t n)
{
    if (!*col) *col = heap_caps_malloc(n * sizeof(float), MALLOC_CAP_SPIRAM);
    if (*col)
        for (size_t i = 0; i < n; i++) (*col)[i] = NAN;
}

/* Session start: everything the previous session left is dropped. Called with
 * runs_completed already 0. A buffer that cannot be had stays NULL and costs
 * its column; archive_missing() says whether the session can live without. */
void archive_session_begin(void)
{
    g_arch.runs_completed = 0;
    g_arch.compacted      = 0;
    g_arch.result_count   = 0;
    g_arch.comparisons    = 0;
    g_arch.pass_mean  = g_arch.pass_sigma = g_arch.pass_chi2 = g_arch.pass_stouffer = 0.0;
    g_arch.pass_n_valid = g_arch.pass_n_open = g_arch.pass_n_void = g_arch.pass_n_excl = 0;
    s_drop_sum = s_drop_sumsq = 0.0;
    s_drop_n = s_drop_void = s_drop_excl = 0;
    archive_lock();
    s_full_n  = 0;
    s_sel_valid = false;
    archive_unlock();
    s_blocks_centred = 0;   /* with loops_done: both count blocks, differently */
    s_open_centred   = false;
    if (!s_bsig)
        s_bsig = heap_caps_calloc(BSIG_MAX, sizeof(BlockRankSig), MALLOC_CAP_SPIRAM);
    else
        memset(s_bsig, 0, BSIG_MAX * sizeof(BlockRankSig));
    /* results[] stays internal; these do not. ~56 KB per node archive. */
    const size_t cells = (size_t)NUM_RUNS * MAX_NODES;
    col_begin(&s_node_z,    cells);
    col_begin(&s_node_disp, cells);
    col_begin(&s_node_mau,  cells);
    col_begin(&s_node_ser,  cells);
    col_begin(&s_node_byt,  cells);
    col_begin(&s_item_sync, NUM_RUNS);
    /* The board and the per-node history behind it start empty every session:
     * a jump across a reboot or a parameter change is not an event. */
    memset(g_arch.trip_hist, 0, sizeof(g_arch.trip_hist));
    g_arch.trip_n = 0;
    if (!g_arch.wsig_top)
        g_arch.wsig_top = heap_caps_calloc(WSIG_KEEP_N, sizeof(WsigEvent),
                                             MALLOC_CAP_SPIRAM);
    g_arch.wsig_n = 0;
    for (int i = 0; i < MAX_NODES; i++) s_prev_wsig[i] = NAN;
    s_wsig_jsq = 0.0; s_wsig_jn = 0;
    g_arch.wsig_sd = 0.0; g_arch.wsig_sd_n = 0;
}

/* The full table. Without it the session runs on results[] alone: no
 * compaction, NUM_RUNS measurements at most. Called after the Log's start line,
 * so the operator can see what it says. */
void archive_full_begin(void)
{
    archive_lock();
    int full_cap = 0;
    for (int c = 0; c < FULL_CHUNKS; c++) {
        if (!s_full[c])
            s_full[c] = heap_caps_malloc((size_t)FULL_CHUNK * sizeof(RunResult),
                                         MALLOC_CAP_SPIRAM);
        if (!s_full_key[c])
            s_full_key[c] = heap_caps_malloc((size_t)FULL_CHUNK * sizeof(float),
                                             MALLOC_CAP_SPIRAM);
        if (!s_full[c] || !s_full_key[c]) {
            heap_caps_free(s_full[c]);
            heap_caps_free(s_full_key[c]);
            s_full[c]     = NULL;
            s_full_key[c] = NULL;
            break;
        }
        full_cap += FULL_CHUNK;
    }
    s_full_cap = full_cap;
    archive_unlock();
    /* A short table ends the session early (pass_compact()), so say how short. */
    if (full_cap == 0)
        evlog("No memory for the full table - session ends after %d measurements", NUM_RUNS);
    else if (full_cap < FULL_MAX)
        evlog("Full table: room for %d of %d measurements only", full_cap, FULL_MAX);
}

/* The buffer a session WITH A PASS cannot do without and does not have, or
 * NULL. Without the z archive nothing is centred and the rows would rank
 * NODES; without the block σ no row has a key; a weighted channel without its
 * archive would drop out of Z* unseen. Each of them gives a plausible table
 * that is wrong. */
const char *archive_missing(void)
{
    bool dn = g_cfg.k_dn > 0.0;   /* Δn pools all five channels */
    return
        !s_node_z                                         ? "node z archive" :
        !s_bsig                                           ? "block sigma table" :
        (!s_node_mau  && (dn || g_cfg.k_mau  > 0.0))   ? "Mau archive"  :
        (!s_node_ser  && (dn || g_cfg.k_ser  > 0.0))   ? "Ser archive"  :
        (!s_node_disp && (dn || g_cfg.k_disp > 0.0))   ? "Disp archive" :
        (!s_node_byt  && (dn || g_cfg.k_byt  > 0.0))   ? "Byt archive"  :
        (!s_item_sync && g_cfg.k_sync > 0.0)           ? "Sync archive" : NULL;
}
