/* What a session keeps of its measurements: the rows, their ranking, compaction, the full table,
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

/* The full table (see full_push()): rows, their R, rows in use. */
/* In FULL_CHUNK-row pieces: one 11 MB block need not exist in a PSRAM heap
 * the camera buffers have already cut up. s_full_cap is the rows there is
 * room for (0 = no table), s_full_n the rows in use. */
#define FULL_CHUNK  25000
#define FULL_CHUNKS (FULL_MAX / FULL_CHUNK)
_Static_assert(FULL_MAX % FULL_CHUNK == 0, "FULL_MAX must be a multiple of FULL_CHUNK");
static RunResult *s_full[FULL_CHUNKS];
static int        s_full_cap;
static int        s_full_n;
#define FULL_ROW(i) (s_full[(i) / FULL_CHUNK][(i) % FULL_CHUNK])
static bool       s_sel_valid;   /* results_extremes() keeps its selection */

/* Per-node raw z of every row since the last compaction (PSRAM), for the
 * soft-down origins (trip_record()) alone. ⚠ Not moved by pass_compact(): valid
 * for the rows of the block being closed only. */
static float *s_node_z;   // [NUM_RUNS * MAX_NODES], NaN = did not contribute

/* Recent scoring windows with per-node raw z (PSRAM ring), for scoring
 * soft-down origins (trip_record_score()). Holds well over one check plus any
 * carry-over (50 main or 48 bonus, plus up to 39 from a node short on windows). */
#define SCORE_TRIP_CAP 128
typedef struct {
    uint16_t round;
    uint16_t pass;
    uint8_t  num;
    uint8_t  euro;
    float    z[MAX_NODES];   /* NAN = node did not contribute */
} ScoreTripWin;
static ScoreTripWin *s_score_win;
static int           s_score_head;
static int           s_score_n;

/* ── Combination sums across Measuring passes (PSRAM, on demand) ──────────
 * Allocated in COMBOSUM_CHUNK-row pieces only when g_cfg.meas_passes != 1, so
 * default single-pass sessions spend 0 extra PSRAM. The current open round
 * accumulates in double precision (s_csum_work) and snapshots at each pass
 * start (s_csum_base) so a soft-down quarantined pass rolls back bit-exactly. */
#define COMBOSUM_CHUNK  10000
#define COMBOSUM_CHUNKS (COMBOSUM_MAX / COMBOSUM_CHUNK)
_Static_assert(COMBOSUM_MAX % COMBOSUM_CHUNK == 0, "COMBOSUM_MAX must be a multiple of COMBOSUM_CHUNK");
static ComboSum *s_csum[COMBOSUM_CHUNKS];
static int       s_csum_cap;
static int       s_csum_n;
static int       s_csum_round_base;
static int       s_csum_round_len;
static bool      s_csum_open;
static int       s_csum_dropped;
static bool      s_csum_full_logged;
static bool      s_csum_oom_logged;
#define CSUM_ROW(i) (s_csum[(i) / COMBOSUM_CHUNK][(i) % COMBOSUM_CHUNK])

/* Top COMBOSUM_TOP rows across all CLOSED rounds, per sort criterion & direction
 * (4 * 2 * 100 * 28 B = 22.4 KB PSRAM, allocated lazily). combo_sum_top() only
 * merges this cache with the open round (<= 1100 rows total) outside the lock,
 * so live /extremes?combos=1 polls stay O(1) even with 50000 stored rows. */
static ComboSum *s_csum_top;
static int       s_csum_top_n[COMBO_SORT_N][2];
static int       s_csum_closed_ranked;
static ComboSum *s_csum_snap;    /* [UNLIM_RUNS_MAX], HTTP snapshot outside lock */
#define CSUM_TOP(sb, lo) (s_csum_top + ((sb) * 2 + (lo)) * COMBOSUM_TOP)

typedef struct {
    double   sum_r;
    double   sum_z;
    float    max_r;
    uint16_t n;
    uint16_t passes;
} ComboWork;
static ComboWork *s_csum_work;   /* [UNLIM_RUNS_MAX], PSRAM */
static ComboWork *s_csum_base;   /* [UNLIM_RUNS_MAX], PSRAM — pre-pass snapshot */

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

/* True if this row enters pass mean/σ and the ranking tables. Void and quarantined
 * trigger-block rows stay in results[] but not in the ranking. */
static bool result_ranked(const RunResult *r)
{
    return r && r->k > 0 && !r->skip_rank;
}

/* R of a row, the ranking key; NaN = not ranked. */
double rank_key(const RunResult *r)
{
    return r ? (double)r->key : NAN;
}

/* ── Ranking of the held rows on one column ───────────────────────────────
 * Compaction ranks on R (SUM_KEY), largest R first — the key the pool was
 * picked on. The Top-10 may sort on any column and direction for display: R
 * by magnitude, every other column signed (`low` turns the order round).
 * The value is the item's own column as the table shows it; a row without one
 * (NaN: Δn with k < 2, a channel no node reported) is not ranked and never
 * kept.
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
    case SUM_Z:    return (double)r->z_score;
    case SUM_DISP: return (double)r->disp;
    case SUM_NSD:  return (double)r->node_sd;
    case SUM_SER:  return (double)run_ser(r);
    case SUM_BYT:  return (double)run_byt(r);
    case SUM_MAU:  return (double)r->mau;
    case SUM_SYNC: return (double)run_sync(r);
    default:       return rank_key(r);
    }
}

/* A column value as the sort key of rank_order() and of the full-table scan,
 * larger = better, every column signed; `low` turns the order round. NaN in, NaN out = the
 * row is not ranked on that column. */
static double sort_val(double v, bool low)
{
    if (!isfinite(v)) return NAN;
    return low ? -v : v;
}

static int rank_order(KeyIdx *ord, int ntot, int ch, bool low)
{
    int m = 0;
    for (int j = 0; j < ntot; j++) {
        const RunResult *r = &g_arch.results[j];
        if (!result_ranked(r)) continue;
        double a = sort_val(item_crit(r, ch), low);
        if (!isfinite(a)) continue;
        ord[m].a = a;
        ord[m].j = (uint16_t)j;
        m++;
    }
    qsort(ord, (size_t)m, sizeof(KeyIdx), keyidx_desc);
    return m;
}

/* ── The live extreme set: the Top-10 and Save  ───────────────────────
 * The up-to `max` ranked rows that rank best on column `ch` in
 * direction `low` (see rank_order), copied into out[0..return) under the
 * archive lock, best first. ch < 0 = largest R, i.e. the live form of
 * the compaction survivors (Save); the Top-10 passes the column the operator
 * clicked, so its ten are the best of every row held, not of a pre-cut set.
 * *held (optional) receives how many rows carried a value at all;
 * *used_ch / *used_low (optional) the column and direction actually used.
 *
 * ⚠ It can only choose from what compaction kept — the 1000 largest R
 * plus the open round. Runs once per results-page poll, not per item, on the
 * HTTP task — hence its own scratch (the sensor task's compaction may be
 * selecting at the same moment). result_ranked() gates it to the same rows
 * every statistic uses. */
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
            m = rank_order(ord, ntot, ch, low);
            total = m;
            if (m > max) m = max;
            int c = 0;
            for (; c < m; c++) { sel[c].a = ord[c].a; sel[c].id = (int32_t)ord[c].j; }
            for (int i = 0; i < s_full_n; i++) {
                if (FULL_ROW(i).skip_rank) continue;   /* quarantined: Save only */
                double a = sort_val(item_crit(&FULL_ROW(i), ch), low);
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
        m = rank_order(ord, ntot, ch, low);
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
 * rows still in results[]. results_full_rows() copies the ranked
 * items of slots [from, to) — at most `max` — with their R (rank_key(), the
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
            if (r->k == 0) continue;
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
 * with its flag). It is here or in
 * results[], never both. Written by the sensor task under the archive lock,
 * read by results_extremes() once the session is over. */
static void full_push(const RunResult *r)
{
    if (s_full_n >= s_full_cap) return;
    FULL_ROW(s_full_n) = *r;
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
        e->k    = r->k;
        e->z    = r->z_score;
        e->disp = r->disp;
        e->nsd  = r->node_sd;
        e->ser  = run_ser(r);
        e->byt  = run_byt(r);
        e->mau  = r->mau;
        e->key  = r->key;
        if (n < WSIG_KEEP_N) g_arch.wsig_n = n + 1;
        archive_unlock();
    }
}

int wsig_board_copy(WsigEvent *out, int max)
{
    if (!out || max <= 0 || !g_arch.wsig_top) return 0;
    archive_lock();
    int n = g_arch.wsig_n;
    if (n > max) n = max;
    memcpy(out, g_arch.wsig_top, (size_t)n * sizeof(WsigEvent));
    archive_unlock();
    return n;
}

static void trip_offer(TripRec *t, uint16_t round, uint16_t index, uint16_t spass,
                       const uint8_t nums[6], const uint8_t euro[2],
                       float z, double mean, double sigma)
{
    if (!isfinite(z)) return;
    double dev = ((double)z - mean) / sigma;
    double mag = dev < 0.0 ? -dev : dev;

    int at = t->n;
    for (int q = 0; q < t->n; q++) {
        double e = t->it[q].dev;
        if (e < 0.0) e = -e;
        if (mag > e) { at = q; break; }
    }
    if (at >= TRIPX_TOP_N) return;
    for (int q = (t->n < TRIPX_TOP_N ? t->n : TRIPX_TOP_N - 1); q > at; q--)
        t->it[q] = t->it[q - 1];
    if (t->n < TRIPX_TOP_N) t->n++;

    TripItem *e = &t->it[at];
    e->round = round;
    e->index = index;
    e->spass = spass;
    memcpy(e->nums, nums, sizeof(e->nums));
    memcpy(e->euro, euro, sizeof(e->euro));
    e->z   = z;
    e->dev = (float)dev;
}

static int trip_count_kind(bool scoring)
{
    int n = 0;
    for (int i = 0; i < g_arch.trip_n && i < TRIPX_MAX; i++)
        if ((g_arch.trip_hist[i].block == 0) == scoring) n++;
    return n;
}

static bool trip_commit(const TripRec *rec, bool scoring)
{
    if (!rec || rec->n == 0) return false;
    const int cap = scoring ? TRIPX_SCORE_MAX : TRIPX_PASS_MAX;
    bool ok = false;
    archive_lock();
    if (g_arch.trip_n < TRIPX_MAX && trip_count_kind(scoring) < cap) {
        g_arch.trip_hist[g_arch.trip_n++] = *rec;
        ok = true;
    }
    archive_unlock();
    return ok;
}

int trip_hist_copy(TripRec *out, int max)
{
    if (!out || max <= 0) return 0;
    archive_lock();
    int n = g_arch.trip_n;
    if (n > TRIPX_MAX) n = TRIPX_MAX;
    if (n > max) n = max;
    if (n > 0) memcpy(out, g_arch.trip_hist, (size_t)n * sizeof(TripRec));
    archive_unlock();
    return n;
}

/* Record WHICH measurements carried a tripping block's spread.
 *
 * Called from soft_judge() at the moment the trip fires, which is the only
 * moment the answer exists: the block's rows are still in results[] and their
 * per-node z is still in the archive, and one round later compaction has taken
 * both. `block_idx` is 0-based here and stored 1-based, matching what /loops
 * displays.
 *
 * Keeps the TRIPX_TOP_N items furthest from the block mean, by |z - mean|. The
 * archive is the raw per-node z, so this sees exactly what the sigma was
 * computed from. */
void trip_record_range(int first_blk, int last_blk, int start_slot,
                       int node, double mean, double sigma)
{
    if (g_arch.trip_n >= TRIPX_MAX || trip_count_kind(false) >= TRIPX_PASS_MAX) return;
    if (!s_node_z || node < 0 || node >= MAX_NODES) return;
    if (!(sigma > 0.0)) return;

    TripRec rec;
    memset(&rec, 0, sizeof(rec));
    rec.block = (uint16_t)(last_blk + 1);
    rec.node  = (uint8_t)node;
    rec.sigma = (float)sigma;
    rec.mean  = (float)mean;
    rec.t_ms  = esp_timer_get_time() / 1000;

    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    int start = start_slot;
    if (start < 0 || start > ntot) start = 0;
    const uint16_t fb16 = (uint16_t)first_blk;
    const uint16_t span = (uint16_t)(last_blk - first_blk);
    for (int j = start; j < ntot; j++) {
        const RunResult *r = &g_arch.results[j];
        if ((uint16_t)(r->block - fb16) > span) continue;
        float z = s_node_z[(size_t)j * MAX_NODES + node];
        trip_offer(&rec, r->round, r->index, 0, r->nums, r->euro, z, mean, sigma);
    }
    if (trip_commit(&rec, false)) {
        printf("trip origin: block %d node %d sigma %.3f — worst item %d/%d at %.2f sigma\n",
               (int)rec.block, node, rec.sigma, (int)rec.it[0].index,
               (int)rec.it[0].round, (double)rec.it[0].dev);
    }
}

void trip_record(int block_idx, int node, double mean, double sigma)
{
    trip_record_range(block_idx, block_idx, g_run.round_base, node, mean, sigma);
}

/* Record WHICH scoring numbers carried a scoring soft-down trip.
 * Walks the scoring ring backwards from newest to oldest, taking at most
 * `count` finite entries for `node` — the exact windows that entered
 * s_score_nsum[node]. Stored with block = 0 so /status and the UI tell it
 * apart from a pass-block trip. */
void trip_record_score(int node, int count, double mean, double sigma)
{
    if (g_arch.trip_n >= TRIPX_MAX || trip_count_kind(true) >= TRIPX_SCORE_MAX) return;
    if (!s_score_win || node < 0 || node >= MAX_NODES || count <= 0) return;
    if (!(sigma > 0.0)) return;

    TripRec rec;
    memset(&rec, 0, sizeof(rec));
    rec.block = 0;
    rec.round = (uint16_t)g_run.round;
    rec.spass = (uint16_t)g_run.scoring_pass;
    rec.euro  = (uint8_t)(g_run.scoring_euro ? 1 : 0);
    rec.node  = (uint8_t)node;
    rec.sigma = (float)sigma;
    rec.mean  = (float)mean;
    rec.t_ms  = esp_timer_get_time() / 1000;

    int seen = 0;
    for (int step = 0; step < s_score_n && seen < count; step++) {
        int idx = (s_score_head - 1 - step + SCORE_TRIP_CAP) % SCORE_TRIP_CAP;
        const ScoreTripWin *sw = &s_score_win[idx];
        float z = sw->z[node];
        if (!isfinite(z)) continue;
        seen++;
        uint8_t nums[6] = {0}, euro[2] = {0};
        if (sw->euro) euro[0] = sw->num;
        else          nums[0] = sw->num;
        trip_offer(&rec, sw->round, sw->num, sw->pass, nums, euro, z, mean, sigma);
    }
    if (trip_commit(&rec, true)) {
        printf("trip origin: scoring pass %d (round %d%s) node %d sigma %.3f — "
               "worst %s %d (pass %d/%d) at %.2f sigma\n",
               (int)rec.spass, (int)rec.round, rec.euro ? ", euro" : "", node, rec.sigma,
               rec.it[0].euro[0] ? "euro" : "num", (int)rec.it[0].index,
               (int)rec.it[0].spass, (int)rec.it[0].round, (double)rec.it[0].dev);
    }
}

/* Quarantine every measured item in blocks [first_blk..last_blk] from pass
 * ranking. results[] keeps the rows (skip_rank=1). */
void quarantine_blocks(int first_blk, int last_blk, int start_slot)
{
    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    int start = start_slot;
    if (start < 0 || start > ntot) start = 0;
    const uint16_t fb16 = (uint16_t)first_blk;
    const uint16_t span = (uint16_t)(last_blk - first_blk);
    int n = 0;
    archive_lock();
    for (int j = start; j < ntot; j++) {
        if ((uint16_t)(g_arch.results[j].block - fb16) <= span &&
            g_arch.results[j].k > 0 &&
            !g_arch.results[j].skip_rank) {
            g_arch.results[j].skip_rank = 1;
            n++;
        }
    }
    archive_unlock();
    if (n > 0)
        printf("pass: quarantine block %d..%d (%d items) — soft-down trigger\n",
               first_blk, last_blk, n);
}

void quarantine_block(int block_idx)
{
    quarantine_blocks(block_idx, block_idx, g_run.round_base);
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

/* Recompute pass mean/σ/χ² and the Top-N from the ranked prefix.
 * O(n·TOP_N), at most every LIVE_RANK_MS inside a block and at its close. */
void recompute_pass_ranks(void)
{
    int ntot = g_arch.runs_completed;
    if (ntot > NUM_RUNS) ntot = NUM_RUNS;
    /* Seeded with what compaction dropped, so mean/σ/χ² describe every item the
     * session measured and not just the rows still held. They run on the raw
     * combined z: 0 and 1 under chance. */
    double sum = s_drop_sum, sumsq = s_drop_sumsq;
    int    nv  = s_drop_n, nvoid = s_drop_void, nexcl = s_drop_excl;
    for (int j = 0; j < ntot; j++) {
        const RunResult *r = &g_arch.results[j];
        if (r->k == 0) { nvoid++; continue; }
        if (r->skip_rank) { nexcl++; continue; }
        double z = (double)r->z_score;
        sum += z;
        sumsq += z * z;
        nv++;
    }
    g_arch.pass_n_valid = nv;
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
     * Everything ABOVE runs on the combined z: pass mean/σ/χ² are
     * instrument health on the LSB stream.
     *
     * Everything BELOW — the published tables — runs on rank_key(), largest
     * first. No session moments of R are kept: over a compacted results[]
     * they would describe the surviving EXTREMES, not the session. */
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
        if (!result_ranked(r)) continue;

        double mag = rank_key(r);
        if (!isfinite(mag)) continue;
        if (ltn < TOP_N || mag > rank_key(&ltop[ltn - 1])) {
            if (ltn < TOP_N) ltn++;
            int p = ltn - 1;
            while (p > 0 && rank_key(&ltop[p - 1]) < mag) {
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
 * Merge everything except the K largest R into moments, so
 * a session can measure more than NUM_RUNS items.
 *
 * Called at every round boundary, after close_block(): the quarantine is
 * decided by then. n ≤ PASS_KEEP_EXTREME is a no-op, so a short session keeps every row.
 * A second call before a round starts if the next space would not fit in the
 * remaining buffer. Compaction costs rows that can never be recovered.
 *
 * Survivors: the PASS_KEEP_EXTREME items with the largest R (rank_order). Kept in MEASUREMENT ORDER.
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

    /* Keep the K largest R (rank_order). The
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
    int m = rank_order(ord, n, SUM_KEY, false);
    if (m > K) m = K;
    for (int i = 0; i < m; i++) keep[ord[i].j] = 1;
    heap_caps_free(ord);

    /* Merge the losers into the moments, then close the gaps in place. Forward
     * copy with w <= j, so the array is rewritten under itself safely and the
     * surviving rows keep their relative order.
     *
     * This whole phase is the critical section: it rewrites results[]
     * in place and then lowers runs_completed, and an HTTP reader
     * (results_extremes) may be walking it right
     * now. The selection above only reads, so it needs no lock. */
    archive_lock();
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
                double z = (double)r->z_score;
                s_drop_sum   += z;
                s_drop_sumsq += z * z;
                s_drop_n++;
                full_push(r);
            }
            dropped++;
            continue;
        }
        if (w != j) g_arch.results[w] = *r;
        w++;
    }
    g_arch.runs_completed = w;   /* rows held; items_done is unchanged */
    g_arch.compacted     += dropped;
    archive_unlock();

    heap_caps_free(keep);

    printf("pass: compacted at round boundary — %d of %d rows dropped, %d kept "
           "(%d items measured, mean %.6f σ %.6f unchanged)\n",
           dropped, n, w, g_run.items_done, g_arch.pass_mean, g_arch.pass_sigma);

    /* One compaction can push up to NUM_RUNS - w rows (UNLIM_RUNS_MAX when
     * w == PASS_KEEP_EXTREME, and up to NUM_RUNS when w == 0 across consecutive
     * quarantined rounds), so reserving NUM_RUNS - w guarantees the next
     * compaction never silently drops a row in full_push(). */
    return s_full_cap - s_full_n < NUM_RUNS - w;
}

/* The per-node z of one row (soft-down nodes included). */
void archive_store(int slot, const WindowMeas *w)
{
    if (!s_node_z || slot < 0 || slot >= NUM_RUNS) return;
    float *row = s_node_z + (size_t)slot * MAX_NODES;
    for (int i = 0; i < MAX_NODES; i++) row[i] = w->u[0][i];
}

/* One scoring window's per-node raw z into the ring for trip_record_score(). */
void archive_store_score(const RunResult *r, const WindowMeas *w, uint16_t pass)
{
    if (!s_score_win || !r || !w) return;
    ScoreTripWin *sw = &s_score_win[s_score_head];
    sw->round = r->round;
    sw->pass  = pass;
    sw->num   = (uint8_t)r->index;
    sw->euro  = r->euro[0] ? 1 : 0;
    for (int i = 0; i < MAX_NODES; i++)
        sw->z[i] = w->have[i] ? (float)w->znode[i] : NAN;
    s_score_head = (s_score_head + 1) % SCORE_TRIP_CAP;
    if (s_score_n < SCORE_TRIP_CAP) s_score_n++;
}

/* A sweep dropped the open scoring sums: drop the matching ring entries too. */
void archive_drop_score(void)
{
    s_score_head = 0;
    s_score_n    = 0;
}

/* 0 = ok, -1 = COMBOSUM_MAX reached, -2 = PSRAM allocation failed. */
static int combo_ensure_cap(int need)
{
    if (need > COMBOSUM_MAX) return -1;
    while (s_csum_cap < need) {
        int c = s_csum_cap / COMBOSUM_CHUNK;
        if (c >= COMBOSUM_CHUNKS) return -1;
        if (!s_csum[c])
            s_csum[c] = heap_caps_malloc((size_t)COMBOSUM_CHUNK * sizeof(ComboSum),
                                         MALLOC_CAP_SPIRAM);
        if (!s_csum[c]) return -2;
        s_csum_cap += COMBOSUM_CHUNK;
    }
    return 0;
}

static double combo_crit(const ComboSum *c, int sort_by)
{
    if (!c || c->n == 0) return NAN;
    switch (sort_by) {
    case COMBO_SORT_SUM: return (double)c->sum_r;
    case COMBO_SORT_Z:   return (double)c->sum_z / sqrt((double)c->n);
    case COMBO_SORT_MAX: return (double)c->max_r;
    default:             return (double)c->sum_r / sqrt((double)c->n);
    }
}

static void combo_top_offer(ComboSum *T, int *tn, int max, const ComboSum *r,
                            int sort_by, bool low)
{
    double v = combo_crit(r, sort_by);
    if (!isfinite(v)) return;
    double a = low ? -v : v;
    int n = *tn;
    if (n >= max) {
        double last = combo_crit(&T[n - 1], sort_by);
        if (!(a > (low ? -last : last))) return;
    }
    int lo = 0, hi = n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        double mv = combo_crit(&T[mid], sort_by);
        if ((low ? -mv : mv) >= a) lo = mid + 1; else hi = mid;
    }
    int end = (n < max) ? n : max - 1;
    if (end > lo) memmove(&T[lo + 1], &T[lo], (size_t)(end - lo) * sizeof(ComboSum));
    T[lo] = *r;
    if (n < max) *tn = n + 1;
}

void combo_round_close(void)
{
    if (!s_csum_open || s_csum_round_len <= 0) return;
    archive_lock();
    int base = s_csum_round_base, len = s_csum_round_len;
    for (int i = 0; i < len; i++) {
        const ComboSum *r = &CSUM_ROW(base + i);
        if (r->n == 0) continue;
        s_csum_closed_ranked++;
        if (s_csum_top) {
            for (int sb = 0; sb < COMBO_SORT_N; sb++) {
                combo_top_offer(CSUM_TOP(sb, 0), &s_csum_top_n[sb][0], COMBOSUM_TOP, r, sb, false);
                combo_top_offer(CSUM_TOP(sb, 1), &s_csum_top_n[sb][1], COMBOSUM_TOP, r, sb, true);
            }
        }
    }
    s_csum_open = false;
    s_csum_round_len = 0;
    archive_unlock();
}

void combo_round_begin(int round, int full_combos)
{
    if (s_csum_open) combo_round_close();
    if (g_cfg.meas_passes == 1 || full_combos <= 0 || full_combos > UNLIM_RUNS_MAX)
        return;
    if (!s_csum_work)
        s_csum_work = heap_caps_malloc((size_t)UNLIM_RUNS_MAX * sizeof(ComboWork),
                                       MALLOC_CAP_SPIRAM);
    if (!s_csum_base)
        s_csum_base = heap_caps_malloc((size_t)UNLIM_RUNS_MAX * sizeof(ComboWork),
                                       MALLOC_CAP_SPIRAM);
    if (!s_csum_top)
        s_csum_top = heap_caps_malloc((size_t)COMBO_SORT_N * 2 * COMBOSUM_TOP * sizeof(ComboSum),
                                      MALLOC_CAP_SPIRAM);
    if (!s_csum_snap)
        s_csum_snap = heap_caps_malloc((size_t)UNLIM_RUNS_MAX * sizeof(ComboSum),
                                       MALLOC_CAP_SPIRAM);
    if (!s_csum_work || !s_csum_base || !s_csum_top || !s_csum_snap) {
        archive_lock();
        s_csum_dropped++;
        archive_unlock();
        if (!s_csum_oom_logged) {
            evlog("Combination sum archive: PSRAM allocation failed");
            s_csum_oom_logged = true;
        }
        return;
    }
    int rc = combo_ensure_cap(s_csum_n + full_combos);
    if (rc != 0) {
        archive_lock();
        s_csum_dropped++;
        archive_unlock();
        if (rc == -2 && !s_csum_oom_logged) {
            evlog("Combination sum archive: PSRAM allocation failed (%d combinations held)", s_csum_n);
            s_csum_oom_logged = true;
        } else if (rc == -1 && !s_csum_full_logged) {
            evlog("Combination sum archive full (%d of %d combinations) - later rounds omitted",
                  s_csum_n, COMBOSUM_MAX);
            s_csum_full_logged = true;
        }
        return;
    }
    archive_lock();
    s_csum_round_base = s_csum_n;
    s_csum_round_len  = full_combos;
    for (int i = 0; i < full_combos; i++) {
        ComboSum *c = &CSUM_ROW(s_csum_round_base + i);
        memset(c, 0, sizeof(*c));
        c->round = (uint16_t)round;
        c->index = (uint16_t)(i + 1);
        c->max_r = NAN;
        s_csum_work[i] = (ComboWork){ .sum_r = 0.0, .sum_z = 0.0, .max_r = NAN, .n = 0, .passes = 0 };
    }
    s_csum_n += full_combos;
    s_csum_open = true;
    archive_unlock();
}

void combo_pass_begin(void)
{
    if (!s_csum_open || s_csum_round_len <= 0) return;
    memcpy(s_csum_base, s_csum_work, (size_t)s_csum_round_len * sizeof(ComboWork));
}

void combo_item_add(int combo_idx, const uint8_t nums[6], const uint8_t euro[2],
                    double key, double z, bool valid)
{
    if (!s_csum_open || combo_idx < 0 || combo_idx >= s_csum_round_len) return;
    ComboWork *w = &s_csum_work[combo_idx];
    if (w->passes < UINT16_MAX) w->passes++;
    if (valid && isfinite(key) && w->n < UINT16_MAX) {
        w->sum_r += key;
        if (isfinite(z)) w->sum_z += z;
        if (w->n == 0 || (float)key > w->max_r) w->max_r = (float)key;
        w->n++;
    }
    archive_lock();
    ComboSum *c = &CSUM_ROW(s_csum_round_base + combo_idx);
    memcpy(c->nums, nums, sizeof(c->nums));
    memcpy(c->euro, euro, sizeof(c->euro));
    c->n      = w->n;
    c->passes = w->passes;
    c->sum_r  = (float)w->sum_r;
    c->sum_z  = (float)w->sum_z;
    c->max_r  = w->max_r;
    archive_unlock();
}

void combo_pass_rollback(void)
{
    if (!s_csum_open || s_csum_round_len <= 0) return;
    memcpy(s_csum_work, s_csum_base, (size_t)s_csum_round_len * sizeof(ComboWork));
    archive_lock();
    for (int i = 0; i < s_csum_round_len; i++) {
        ComboSum *c = &CSUM_ROW(s_csum_round_base + i);
        const ComboWork *w = &s_csum_work[i];
        c->n      = w->n;
        c->passes = w->passes;
        c->sum_r  = (float)w->sum_r;
        c->sum_z  = (float)w->sum_z;
        c->max_r  = w->max_r;
    }
    archive_unlock();
}

/* Constant-time lock hold: copies only the closed-rounds top cache (<= 100)
 * plus the current open round (<= 1000), then merges and evaluates sqrt()
 * completely outside archive_lock(). */
int combo_sum_top(ComboSum *out, int max, int sort_by, bool low, int *total, int *held)
{
    if (total) *total = 0;
    if (held)  *held  = 0;
    if (!out || max <= 0) return 0;
    if (max > COMBOSUM_TOP) max = COMBOSUM_TOP;
    if (sort_by < 0 || sort_by >= COMBO_SORT_N) sort_by = COMBO_SORT_SCORE;

    static ComboSum closed[COMBOSUM_TOP];   /* httpd serialises handlers */
    int closed_n = 0, open_n = 0, closed_ranked = 0, held_n = 0;

    archive_lock();
    held_n = s_csum_n;
    closed_ranked = s_csum_closed_ranked;
    if (s_csum_top) {
        closed_n = s_csum_top_n[sort_by][low ? 1 : 0];
        if (closed_n > max) closed_n = max;
        if (closed_n > 0)
            memcpy(closed, CSUM_TOP(sort_by, low ? 1 : 0), (size_t)closed_n * sizeof(ComboSum));
    }
    if (s_csum_open && s_csum_round_len > 0 && s_csum_snap) {
        open_n = s_csum_round_len;
        if (open_n > UNLIM_RUNS_MAX) open_n = UNLIM_RUNS_MAX;
        for (int i = 0; i < open_n; i++)
            s_csum_snap[i] = CSUM_ROW(s_csum_round_base + i);
    }
    archive_unlock();

    /* Merge closed top (already sorted) + open round outside the lock. */
    int out_n = closed_n;
    if (out_n > 0) memcpy(out, closed, (size_t)out_n * sizeof(ComboSum));
    int open_ranked = 0;
    for (int i = 0; i < open_n; i++) {
        const ComboSum *r = &s_csum_snap[i];
        if (r->n == 0) continue;
        open_ranked++;
        combo_top_offer(out, &out_n, max, r, sort_by, low);
    }

    if (total) *total = closed_ranked + open_ranked;
    if (held)  *held  = held_n;
    return out_n;
}

int combo_sum_count(void)
{
    archive_lock();
    int n = s_csum_n;
    archive_unlock();
    return n;
}

int combo_sum_dropped(void)
{
    archive_lock();
    int d = s_csum_dropped;
    archive_unlock();
    return d;
}

int combo_sum_rows(int from, int to, ComboSum *out, int max, int *next)
{
    int n = 0, i = from < 0 ? 0 : from;
    archive_lock();
    if (to > s_csum_n) to = s_csum_n;
    for (; i < to && n < max; i++) {
        const ComboSum *c = &CSUM_ROW(i);
        if (c->passes == 0 && c->n == 0) continue;
        out[n++] = *c;
    }
    archive_unlock();
    if (next) *next = i;
    return n;
}

/* Session start: everything the previous session left is dropped. Called with
 * runs_completed already 0. */
void archive_session_begin(void)
{
    archive_lock();
    g_arch.runs_completed = 0;
    g_arch.compacted      = 0;
    g_arch.result_count   = 0;
    g_arch.comparisons    = 0;
    g_arch.pass_mean  = g_arch.pass_sigma = g_arch.pass_chi2 = g_arch.pass_stouffer = 0.0;
    g_arch.pass_n_valid = g_arch.pass_n_void = g_arch.pass_n_excl = 0;
    s_drop_sum = s_drop_sumsq = 0.0;
    s_drop_n = s_drop_void = s_drop_excl = 0;
    s_full_n    = 0;
    s_sel_valid = false;
    s_csum_n    = 0;
    s_csum_round_base = 0;
    s_csum_round_len  = 0;
    s_csum_open = false;
    s_csum_dropped = 0;
    s_csum_closed_ranked = 0;
    memset(s_csum_top_n, 0, sizeof(s_csum_top_n));
    s_csum_full_logged = false;
    s_csum_oom_logged  = false;
    g_arch.trip_n = 0;
    memset(g_arch.trip_hist, 0, sizeof(g_arch.trip_hist));
    g_arch.wsig_n = 0;
    archive_unlock();
    /* Without it only the soft-down origins are missing. */
    if (!s_node_z)
        s_node_z = heap_caps_malloc((size_t)NUM_RUNS * MAX_NODES * sizeof(float),
                                    MALLOC_CAP_SPIRAM);
    if (!s_score_win)
        s_score_win = heap_caps_malloc((size_t)SCORE_TRIP_CAP * sizeof(ScoreTripWin),
                                       MALLOC_CAP_SPIRAM);
    archive_drop_score();
    if (!g_arch.wsig_top)
        g_arch.wsig_top = heap_caps_calloc(WSIG_KEEP_N, sizeof(WsigEvent),
                                             MALLOC_CAP_SPIRAM);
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
        if (!s_full[c]) break;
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
