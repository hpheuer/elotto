#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "camera.h"
#include <math.h>
#include "elotto_link.h"

typedef uint16_t node_mask_t;   // bit i = node i; MAX_NODES below must fit

/* Rounds until Abort. Inside a measuring pass every combination is measured
 * exactly ONCE, and a round has ?mpasses= of them; results[] holds it in MEASUREMENT order and ACCUMULATES across
 * rounds, so NUM_RUNS is the hard cap on the buffer, not on the session.
 * 2000 rows of 44 B. Compaction keeps at most PASS_KEEP_EXTREME rows (1000) and the
 * next pass is appended after them, so the resident peak is 1000 + ?maxruns=;
 * UNLIM_RUNS_MAX 1000 is what keeps every pass whole. A combination space
 * larger than NUM_RUNS aborts — the shuffle buffer is this wide. */
#define NUM_RUNS      2000
#define TOP_N            5
/* ── Compaction  ──────────────────────────────────────
 * The rounds keep the 1000 RANKED items with the largest R (the key
 * the pool was picked on, rank_order() in archive.c). Quarantined rows are not
 * kept in results[]: they count in s_drop_excl (not in pass moments) and are
 * copied to the full table (FULL_MAX), flagged for Save. Ranked losers merge
 * into pass moments and go to the full table; void rows only increment
 * s_drop_void. pass_compact() runs after a pass's soft-down check, after a
 * sweep between passes, before an overflowing pass, and at every round
 * boundary (no-op while n ≤ 1000). */
#define PASS_KEEP_EXTREME 1000
/* The full table: every ranked or quarantined row compaction drops from
 * results[] is copied here (PSRAM, 44 B a row, its R in it), so after the
 * session the Top-10 and Save choose from EVERY pass item measured, not just
 * the 1000 survivors.
 * 250000 rows is ~11 MB, allocated in ten pieces. At the fastest legal
 * parameters (0,2 s window + 0 s gap + ~0,18 s fixed overhead ≈ 0,4 s an item)
 * they are full after ~28 h, before the 72 h limit.
 * Pieces that cannot be had shorten the table, and the Log says by how much.
 * ⚠ When fewer than one round's worth of rows is left the session ENDS (see
 * session_end_limit()) — the table is never incomplete. */
#define FULL_MAX         250000
/* A session ends by itself after this much session time (pauses excluded). */
#define SESSION_MAX_MS   (72LL * 3600LL * 1000LL)
#define MAU_MAX          1000.0f   // |Mau| of one node from here on ends the session (mau_check())
#define POOL_MAIN_49    15   // C(15,6) = 5005 combinations
#define POOL_MAIN_50    12   // C(12,5) =  792 combinations
#define POOL_EURO_12     5   // C(5,2)  =   10 combinations
/* Fixed-number mode (?fix=x): the x best-scored main numbers sit in EVERY
 * combination of the pass; the other nm−x come from the next-best numbers.
 * 6 of 49: x = 3..6, Eurojackpot: x = 2..5 (the bonus pool is sized as
 * always). 0 = off. The free part may grow to every remaining number
 * (x = nm−1 needs only C(p−x,1) ≤ maxruns), so the pool arrays hold 50. */
#define POOL_SLOTS      50
#define FIX_MIN_49       3
#define FIX_MIN_50       2
/* Phase-0 scoring: every number `?passes=` times (g_cfg.scoring_passes),
 * fresh shuffle each pass, keys summed, then the pool is the top by that sum.
 * Not back-to-back. Every window is ranked on its own (rank_window()).
 * The scoring dominates the round: 20 passes put a Eurojackpot round near
 * 2,5 h at ?srun=5 with the automatic gap (GAP_AUTO_PCT). */
#define SCORE_PASSES_DEFAULT 20
#define SCORE_PASSES_MIN      1
#define SCORE_PASSES_MAX    255   // WsigEvent.spass is one byte
/* Measuring passes (?mpasses=): how often every combination of a round's pool
 * is measured in fresh Fisher-Yates orders (never back-to-back at the boundary).
 * 1 = once per round; >1 = repeated passes with ΣR accumulated per combination;
 * 0 = continuous measuring of the first round's pool until Abort/limit. */
#define MEAS_PASSES_DEFAULT   1
#define MEAS_PASSES_MIN       1
#define MEAS_PASSES_MAX     255
/* elotto_task's stack, bytes. ⚠ The deepest chain is a sweep candidate after a
 * scoring pass: score_run() → calibrate_all() → camera_calibrate() →
 * cal_step() → ESP_LOGI with float arguments: ~3,1 KB used, measured after such
 * a sweep. Large locals anywhere on that chain add to it: re-check /status
 * `task_stack_free` (least free stack this session) after adding some. */
#define ELOTTO_TASK_STACK   16384
#define SCORE_START_PAUSE_MS 2000   // idle break before each round's scoring 
/* POOL_MAIN_49 / POOL_MAIN_50 / POOL_EURO_12 are upper bounds: the pool a round
 * measures is sized to ?maxruns= (unlimited_pool_sizes()), and with ?fix= the
 * main pool may grow past them. */

/* ── Session parameters: ONE definition each ──────────────────────────────
 *
 * Every value below is defined HERE and nowhere else. The HTML input
 * attribute, the JavaScript clamp and the C validator in start_params.c all
 * read from this one place.
 *
 * The pages in main/www/ name these as {{RUN_S_MAX}}; the build puts the value
 * in through EL_STR() (main/www/gen_page.py). A limit changed here
 * now changes the form field, the clamp and the validator together.
 *
 * The *_DEFAULT values are only defaults: /start can override them, and
 * /status names the ones a session runs with. */
/* ⛔ No round-length warning. The form prints the scoring/pass split
 * instead — which names `?run=`, the parameter that actually sets the
 * length. */
#define CAL_BUDGET_DEFAULT_MS 10000      // exposure-sweep CAP, split over 9 rungs
#define CAL_BUDGET_MAX_MS   120000
/* Dynamic sweep interval. A sweep runs at a CANDIDATE point — the end
 * of every scoring pass, before the pass, between two measuring passes, the round boundary — once the interval since the last sweep has run
 * out. An ok sweep (every node certified, no exposure moved) doubles the
 * interval up to the max; anything else, and every soft-down trip, puts it
 * back to the min. The session-start sweep always runs. */
#define CAL_DYN_MIN_MS      (15 * 60 * 1000)
#define CAL_DYN_MAX_MS      (120 * 60 * 1000)
/* The settle pause after a sweep that moved any node's exposure: the
 * whole array waits this long before the next window. calibrate_all() owns it;
 * here so the page's countdown bar reads the same number. */
#define CAL_SETTLE_AFTER_MS  60000
/* ⛔ ONE BLOCK IS ONE MEASURING PASS, and there is no time trigger. The end of
 * the pass closes the block, and a camera sweep may follow; the block is the unit
 * that carries the /loops row. Pass soft-down sums carry across passes until more
 * than half of live nodes reach NODE_SOFT_MIN_N (or are checked at round end /
 * before forced compaction if >= 2 nodes reached it; a sweep between passes drops
 * open sums and compacts). `?cal=0` turns the sweep off; nothing else changes the boundary.
 *
 * ⚠ A sweep is not a block boundary. Its candidate points (CAL_DYN_MIN_MS above)
 * all lie outside a measuring pass, so no operating point moves inside a block's
 * statistics. A candidate point inside a pass would break that.
 * ⛔ No ranking runs on a block: R and the columns come from their own window
 * alone (rank_window()). ⚠ The last pass is cut short by Abort. */
/* Per-run window (one continuous window per item) and the
 * intentional blank after it. Both are session parameters on /start (?run= &
 * ?gap=). Gap defaults to 40 % of the
 * window (5 s → 2 s, 7 s → 2.8 s ≈ 3 s) so duty stays ~70 % of the intentional
 * cycle; measured focus_gap_ms is larger because it also includes slave collect.
 * Segment count is derived from run_s via the segs↔ms cal — wall time can stretch
 * if the camera rate collapses at long windows. That cal (elotto_link.h) is a 14,7 s
 * window; 14,7..90 s is unmeasured. The upper bound is the wire's EL_SEG_MAX
 * (real seconds = EL_SEG_MAX / the measured segs-per-s), not the camera. */
/* 0,2..90 s: 0,2 s is ~26641 segs / ~6,0 Mbit, about three frame pairs of an
 * IMX219 (1640×1232 = ~2,0 Mbit a pair).
 * Auto-gap is 40 % of the window with no floor above GAP_S_MIN 0, and an
 * explicit ?gap= may be 0: the item boundary is the flush on M, not the gap
 *, so a short gap never credits one item's bits to the next. */
#define RUN_S_DEFAULT            5
/* Cap on the per-item ring flush (sensor.c onset_settle). A fresh pair costs
 * ~56 ms idle and ~85 ms under load, so the wait is normally well under this;
 * the cap only bounds the damage if the camera has stopped delivering. */
#define ONSET_SETTLE_MS        700   // two pairs: one discarded
#define NODE_FLUSH_LIMIT         3   // flush timeouts in a row before a node's camera
                                     // counts as failed (node_flush_result())

/* Sync has no value in a window shorter than this: too few frame pairs, each
 * split over two time slots, so window_sync()'s null (independent slots) does not
 * hold. The page's Chance leaves Sync out on the same bar. */
#define SYNC_MIN_MS            500

#define RUN_S_MIN              0.2
#define RUN_S_MAX               90
#define GAP_S_MIN                0
#define GAP_S_MAX                2
/* ?gappct=: the gap of each phase as a whole percent of that phase's own
 * window, clamped to GAP_S_MAX. Neither ?gap= nor ?gappct= → GAP_AUTO_PCT.
 * The start form sends ?gappct= and starts at GAP_PCT_FORM_DEFAULT; that
 * changes no API default. */
#define GAP_PCT_MAX            100
#define GAP_AUTO_PCT            40
#define GAP_PCT_FORM_DEFAULT     5
/* The segs↔ms calibration RUN_SEGS_REF / RUN_MS_REF lives in elotto_link.h:
 * the nodes cut their time slots by it too. */
/* The wire caps the segment count at EL_SEG_MAX, and a receiver REFUSES an
 * out-of-range value (seg_from_cmd() in the slave: the run is void on that node).
 * The master must therefore never ASK for more than the wire allows. With
 * RUN_S_MAX at 90 s that holds (14060312 of EL_SEG_MAX 15000000), and the assertion below
 * makes the compiler re-check it after any future recalibration instead of
 * leaving it to whoever edits RUN_MS_REF next. */
_Static_assert(((long long)RUN_S_MAX * 1000 * RUN_SEGS_REF) / RUN_MS_REF <= EL_SEG_MAX,
               "RUN_S_MAX x the segs<->ms calibration exceeds the wire's EL_SEG_MAX: "
               "the longest window the UI offers cannot be delivered. Lower "
               "RUN_S_MAX, or raise EL_SEG_MAX (shared by both firmwares).");

/* Segment count for a requested wall window, from RUN_SEGS_REF / RUN_MS_REF in
 * elotto_link.h — that header carries the calibration; do not restate the numbers
 * here. Longer requests may stretch past the target: the camera rate falls
 * under sustained load, and that stretch IS the limit the operator is probing
 * with the ?run= field. */
static inline int segs_from_run_ms(int run_ms)
{
    if (run_ms < 100) run_ms = 100;
    long long n = ((long long)run_ms * RUN_SEGS_REF + RUN_MS_REF / 2) / RUN_MS_REF;
    if (n < 500) n = 500;
    if (n > EL_SEG_MAX) n = EL_SEG_MAX;   /* the wire's limit, elotto_link.h */
    return (int)n;
}

/* ── Wall time of ONE measured item, for the pre-start estimate ────────
 * The UI has to answer "how long will a round take?" BEFORE anything runs, so
 * it needs a model; once a session is live, /status carries the measured pace
 * and the ETA comes from that instead.
 *
 *   run_bits  = GCP_SEGMENT_BITS * segments      (segments from run_s)
 *   cycle_ms ~= run_bits / rate + CYCLE_FIXED_MS + gap_ms
 *
 * CYCLE_LOAD_MBIT_X100 is the per-node rate UNDER LOAD, not the idle rate:
 * during a session the GCP consumer outranks the extraction task. The model
 * must use the SLOWEST node, not an average — the slowest node sets how long a
 * run takes. It is the rate of the window calibration in elotto_link.h.
 *
 * CYCLE_FIXED_MS is what is left over per run and does not scale with the
 * window: the ring flush, the trigger, the reply collect and the publish.
 *
 * An ESTIMATE; a running session shows its measured pace instead. */
#define CYCLE_LOAD_MBIT_X100  3500   // slowest node's rate under load x100 (the window cal in elotto_link.h)
#define CYCLE_FIXED_MS         175   // per-run overhead that does not scale

/* ── Rounds ───────────────────────────────────────────────────────────────
 * Every session runs in ROUNDS: score every number, keep as many of the best as
 * fit `runs_cap` (?maxruns=) measurement runs, measure that whole space once,
 * then score again. It ends on Abort, after SESSION_MAX_MS, or when the full
 * table is full (without one: when results[] is). runs_cap 0 = scoring only, no
 * pass.
 *
 * ⚠ Inside a round every combination is measured exactly once; ACROSS rounds a
 * combination can recur, because a later round's scoring may pick overlapping
 * numbers. Each recurrence is a separate measurement and gets its own row —
 * nothing is averaged or overwritten — so `round` is part of a row's identity
 * and `index` (the combination id) is only meaningful WITHIN a round: the pool
 * it enumerates changes every round. */
#define UNLIM_RUNS_DEFAULT     100   // measurement runs per round
#define UNLIM_RUNS_MIN           1
#define UNLIM_RUNS_MAX        1000   // NUM_RUNS minus the compaction survivors
_Static_assert(UNLIM_RUNS_MAX + PASS_KEEP_EXTREME <= NUM_RUNS,
               "a round of ?maxruns= must fit beside the compaction survivors");
#define UNLIM_RUNS_STEP          1
/* ⚠ The pool split is NOT a free choice: maximise the combinations measured.
 * A pool rule is neutral exactly when it spends the whole run budget. The
 * bonus-number preference survives only as the TIE-BREAK, where it is free.
 * No weights — see unlimited_pool_sizes(). */

/* pass mean/σ and the top list of /status are recomputed at most this often
 * while a block is open (one walk over results[]); /extremes ranks live. */
#define LIVE_RANK_MS        5000
/* Weights of the channels in R, each independently 0..1. 0 leaves that channel out.
 * ?kz= Z, ?kmau= Mau, ?kser= Ser, ?kdisp= Disp, ?kbyt= Byt, ?ksync= Sync.
 * All of them 0 is refused: nothing would rank. The form stores them only on
 * confirm=1; /status names the ones that ran. */
#define RANK_W_DEFAULT       1.0
/* ?lam= λ, 0..1: how much the agreement of the nodes counts against the
 * strength of each node on its own (rank_window()). */
#define RANK_LAM_DEFAULT     0.5

/* Stringify, so the HTML/JS copies of the numbers above are the SAME token the
 * C code compiles. Two levels are required: the inner one would otherwise
 * stringify the macro's name instead of its value. */
#define EL_STR2(x) #x
#define EL_STR(x)  EL_STR2(x)

typedef enum { MODE_EUROJACKPOT = 0, MODE_LOTTO_649 = 1 } ElottoMode;
typedef enum { ELOTTO_IDLE, ELOTTO_RUNNING, ELOTTO_DONE, ELOTTO_ABORTED } ElottoState;
// PHASE_CALIBRATE is appended, not inserted: it runs FIRST in a round but
// the enum values are wired into the UI and /status by number.
typedef enum { PHASE_SCORING, PHASE_MEASURING,
               PHASE_CALIBRATE } ElottoPhase;

/* ⛔ NO ranking modes. Each item's published Z is its own single raw
 * measurement, stored in results[] untouched: no rewrite, no subtraction, no
 * cross-item normalization. A recurrence in a later round is a separate row,
 * never an average. */

/* Entropy is camera readout noise. A node whose camera stops is reported and rebooted. */

typedef struct {
    int16_t    index;      // combination id: 1-based place in this round's enumeration,
                           // ≤ UNLIM_RUNS_MAX. In a scoring window: the number
    int16_t    sync_c;     // Sync in hundredths, RUN_SYNC_NONE = none — see run_sync()
    /* Every column below is of this window alone, Σu/√k over the combined
     * nodes, u = a node's value as N(0,1) under chance (rank_window()):
     * read against 0, σ 1. NaN / none = no node reported it.
     * Mau: the NIST SP 800-22 universal-test z (,mau= on the wire). − = the
     * bits repeated sooner (more compressible). In R through ?kmau=, only its
     * − side, per node. */
    float      mau;
    float      z_score;   // RAW combined Stouffer z (Σz_i/√k) — never rewritten
    /* R, the ranking key (rank_window()), final with the window. NaN = no
     * weighted channel has a value: not ranked. */
    float      key;
    uint16_t   block;      // which block this item was measured in
    /* Which ROUND measured it, 1-based. The pool is re-scored every round, so `index` enumerates a
     * DIFFERENT combination space per round — the pair (round, index) is the
     * identity, and nums[]/euro[] are what a reader should actually key on. */
    uint16_t   round;
    node_mask_t have_mask; // bit i set ⇒ node i contributed (master = bit 0)
    uint8_t    k;          // nodes that entered the combine; 0 = VOID (incomplete)
    uint8_t    skip_rank;  // 1 = exclude from pass mean/σ and every ranking (trigger block)
    uint8_t    nums[6];
    uint8_t    euro[2];
    /* Disp: the camera's per-mini-run σ over its window (,wsig=, the master's
     * own win_sigma) as disp_u(). + = the ones came in bursts, − = more
     * evenly. In R through ?kdisp=, either sign (both over- and under-dispersion). */
    float      disp;
    /* Δn, NODE AGREEMENT on this window, pooled over Z, Mau, Ser, Disp and Byt:
     * the spread of the nodes' u around their mean (rank_window()). ≈ 1 for
     * independent nodes; small = they moved together, large = they
     * contradicted. NaN below two nodes, never 0. Not in R. */
    float      node_sd;
    /* Ser: Wilson–Hilferty z of χ²₄ = Σ acz[1..4]² (,ser=). + = serial structure
     * at lags 1..4. In R through ?kser=, only its + side, per node. Thousandths,
     * ±32: read and written through run_ser() / run_ser_set(). */
    int16_t    ser_m;
    /* Byt: χ² of the 256 byte values as z (,byt=; bchi in /camlog). + = more
     * uneven. In R through ?kbyt=, only its + side, per node. Stored as Ser. */
    int16_t    byt_m;
    /* Sync (sync_c above, hundredths, ±327): the cameras' synchrony INSIDE the
     * window. Every node cuts its window into EL_SLOTS time slots counted from
     * the same instant (`,sl=`, camera_win_slots()); per slot the products of
     * every two combined nodes' slot z, summed over the slots, as a N(0,1) z
     * (window_sync()). + = the ones-rates moved together. A slot z is against
     * its window's own bias, so neither Z nor a node offset is in it. In R
     * through ?ksync= with its sign. None below two nodes with slots. */
} RunResult;

#define RUN_SYNC_NONE INT16_MIN
static inline float run_sync(const RunResult *r)
{
    return r->sync_c == RUN_SYNC_NONE ? NAN : (float)r->sync_c / 100.0f;
}
static inline void run_sync_set(RunResult *r, double v)
{
    if (!isfinite(v)) { r->sync_c = RUN_SYNC_NONE; return; }
    if (v > 327.0) v = 327.0;
    if (v < -327.0) v = -327.0;
    r->sync_c = (int16_t)(v * 100.0 + (v < 0 ? -0.5 : 0.5));
}
/* Ser and Byt in thousandths, clipped at ±32 (display; R takes the raw value). */
#define RUN_COL_NONE INT16_MIN
static inline float run_col_get(int16_t m)
{
    return m == RUN_COL_NONE ? NAN : (float)m / 1000.0f;
}
static inline int16_t run_col_put(double v)
{
    if (!isfinite(v)) return RUN_COL_NONE;
    if (v > 32.0) v = 32.0;
    if (v < -32.0) v = -32.0;
    return (int16_t)(v * 1000.0 + (v < 0 ? -0.5 : 0.5));
}
static inline float run_ser(const RunResult *r) { return run_col_get(r->ser_m); }
static inline float run_byt(const RunResult *r) { return run_col_get(r->byt_m); }
static inline void  run_ser_set(RunResult *r, double v) { r->ser_m = run_col_put(v); }
static inline void  run_byt_set(RunResult *r, double v) { r->byt_m = run_col_put(v); }
_Static_assert(sizeof(RunResult) == 44, "results[] row is the internal-RAM budget");

// Nodes in the array, master included as index 0.
// 10 nodes → C(10,2) = 45 pairwise correlations.
// Every per-node mask (have_mask, soft/trip/mean_mask, the jump board's mask)
// is a node_mask_t, bit i = node i.
#define MAX_NODES  10
#define MAX_SLAVES  (MAX_NODES - 1)
_Static_assert(MAX_NODES <= 16, "per-node masks are node_mask_t (uint16_t)");

// Health record of one block (= one measuring pass), one row of /loops: raw
// offset and σ per node, camera health at the close, the soft-down verdict.
/* Ring buffer of the newest LOOP_HIST closed blocks. 1024 x 472 B = 472 KB of PSRAM. */
#define LOOP_HIST 1024
typedef struct {
    float    mean;         // combined per-run raw z mean over this block
    float    sigma;        // combined per-run σ (== loop_sigma), ideal 1.0
    uint8_t  nodes;        // nodes discovered this session (master included) = the
                           // entries used below, NOT how many took part
    // Per node, index 0 = master. A node that answered no window of the block has
    // mean_n AND sig_n 0; sig_n alone is also 0 after a single window.
    float    mean_n[MAX_NODES];   // per-node mean raw z over this block
    float    sig_n[MAX_NODES];    // per-node per-run σ over this block, ideal 1.0
    float    cam_mbit[MAX_NODES]; // camera rate at block close, 0 = not answered
    uint32_t cam_stalls[MAX_NODES];
    uint32_t t_s;          // elapsed seconds at block close
    /* Per-node die temperature at this block's close: the covariate any moved
     * offset has to be read against. Without it "something moved" is all a
     * block-to-block change can ever say.
     * ⚠ NAN = that node reported no temperature. */
    float    die_temp[MAX_NODES];
    /* The camera setting this block was measured at: a change nobody logged
     * would look like drift. */
    uint32_t cam_exp[MAX_NODES];    // 0 = never calibrated
    uint16_t cam_gain[MAX_NODES];
    uint8_t  cam_cal_ok[MAX_NODES]; // 0 = kept its previous setting, no gate passed
    float    cam_bias[MAX_NODES];   // bias of the window that chose it
    /* ── What the camera actually did DURING this block ───────────────────
     * Everything above is what the last SWEEP measured — `cam_bias` is the bias
     * of the window that chose the rung, so two consecutive blocks on the same
     * setting carry byte-identical values and say nothing about either. These
     * three are read at block CLOSE, from the master's own camera_get_stats()
     * and each slave's 'D' reply, i.e. they describe the block's own bits.
     * ⚠ `cam_px` separates "light leaked in" from "the sensor moved". 0 = not
     * measured, which is NOT the same as a dark frame.
     * ⚠ `cam_rsig` is the LSB σ. It has no null of 1 to be read against
     * and is non-stationary per node minute to minute  — record it, plot
     * it against its own history, never gate on its absolute level. */
    float    cam_sig[MAX_NODES];    // per-mini-run σ during the block
    float    cam_rsig[MAX_NODES];   // LSB per-mini-run σ during the block
    float    cam_px[MAX_NODES];     // mean raw pixel level; 0 = not measured
    uint32_t cal_ms;       // wall time of the last sweep since the previous block. 0 = none ran
                           // (interval not elapsed, or ?cal=0): cam_exp,
                           // cam_gain, cam_cal_ok and cam_bias are then carried
                           // over from an earlier block
    // Mean run window and inter-run gap of this block: the duration of a fixed
    // segment count follows the camera's rate, which drifts.
    float    win_ms, gap_ms;
    /* ── Who was in the combine, and why ──────────────────────────────────
     *
     * soft_mask  bit i = node i was soft-down at the close of THIS block
     * trip_mask  bit i = node i tripped IN this block (σ over the bar)
     * mean_mask  bit i = |mean| over NODE_MEAN_REPORT — a flag, never an
     *            exclusion
     * clear_sig  the peer-referenced σ bar this block was judged against; it
     *            MOVES per block, so a clean/not-clean call cannot be rechecked
     *            without it
     * quarantined  this block's items were skipped for ranking */
    node_mask_t soft_mask, trip_mask, mean_mask;
    uint8_t  quarantined;
    float    clear_sig;
} LoopStat;

/* The table columns, for the Top-10 sort (/extremes?sort=, by name). The pool
 * and the compaction rank on SUM_KEY (R) only. */
typedef enum { SUM_KEY = 0, SUM_Z, SUM_DISP, SUM_NSD, SUM_SER, SUM_MAU, SUM_BYT, SUM_SYNC,
               SCORE_SUM_N } ScoreSum;

/* ── Published state ──────────────────────────────────────────────────
 * One global per owner, declared in the owner's header; the HTTP task reads
 * them all, unlocked unless the field says otherwise:
 *   g_cfg g_ctl g_run g_blocks  here        session (sensor.c)
 *   g_diag   diag.h      diagnostics: pair matrix, σ per node, drift, reference
 *   g_arch   archive.h   rows, pass statistics, jump board, trips
 *   g_pool   pool.h      the pool and the scoring table
 *   g_net    nodes.h     the nodes, transport, sweeps
 *   g_focus  focus.h     the display and its timing
 *   g_eth    eth.h       the master's own link (elotto.c)
 * ⚠ Only the owner writes its block. Exceptions are named at the block. */
/* The session parameters: what /start was given. web_start.c writes them before
 * the session task exists; the task only repairs a value out of range (one that
 * did not come through the parser) and fills a missing segment count.
 * Constant for the rest of the session. */
typedef struct {
    ElottoMode       mode;
    /* ── Rounds (see the block near the top of this file) ──────────────
     * `unlimited` and `runs_cap` are session parameters written by /start and
     * NOT reset by elotto_task — they are the session's tag. */
    bool             unlimited;        // always true: /start refuses unlimited=0
    int              runs_cap;         // measurement runs a round may spend
    int              scoring_passes;   // ?passes=, a session parameter written by /start
    int              meas_passes;      // ?mpasses=, measuring passes per round (0 = continuous)
    /* ── R: channel weights and λ ───────────────────────────────────
     * Each 0..1, independent; 0 leaves that channel out. They rank; they do
     * not test. pass_mean/pass_sigma/pass_chi2 stay on z alone. */
    double           lam;                 // ?lam=  weight of node agreement (λ)
    double           k_mau;               // ?kmau= weight of Mau
    double           k_ser;               // ?kser= weight of Ser
    double           k_byt;               // ?kbyt= weight of Byt
    double           k_sync;              // ?ksync= weight of Sync
    double           k_disp;              // ?kdisp= weight of Disp
    double           k_z;                 // ?kz=   weight of Z
    int              pool_fix;            // ?fix=  numbers in every combination, 0 = off
    bool             fake_pool;           // TEST ?fakepool=1: no scoring, random pool
    /* Two windows: the pass (?run=) and the number scoring (?srun=, omitted =
     * ?run=). Each phase measures and gaps on its own pair; the sweep uses
     * the pass pair, a scoring-only session (maxruns=0) the scoring pair. */
    int              run_target_ms;       // pass window (from ?run=)
    int              gap_ms;              // pass blank between runs (?gap=)
    int              score_target_ms;     // scoring window (from ?srun=)
    int              score_gap_ms;        // scoring blank (?gap=, else 40 % of srun)
    int              score_segments;      // segment count of the scoring window
    int              run_segments;        // segment count of the pass window
    // ── Camera calibration ────────────────────────────────────────────
    int              cal_budget_ms;       // budget of one sweep (?cal=), 0 = never
                                          // sweep: the control session without
                                          // calibration
} SessionCfg;

extern SessionCfg g_cfg;

/* ⚠ The only block with more than one writer. state: /start and the session
 * task. phase: the session task and calibrate_all(). abort_requested, paused:
 * the HTTP task too. fault, noise_stalled: whoever stops the session says why. */
typedef struct {
    volatile ElottoState state;
    volatile ElottoPhase phase;
    volatile bool    task_alive;          // true from /start until elotto_task deletes itself
    volatile bool    abort_requested;
    volatile bool    paused;              // hold BETWEEN runs (never inside one)
    volatile bool    noise_stalled;      // the array lost too many cameras to carry
                                          // on. There is no substitute source to fall
                                          // back to by design: a failed node is dropped
                                          // and rebooted while at least 2 nodes remain
                                          // (1 if the master runs alone); dropping below
                                          // that floor ABORTS the session.
    char             fault[112];          // human-readable reason, "" when healthy.
                                          // A camera failure has to reach the operator
                                          // as words — a node silently missing from
                                          // the combine is the failure mode this whole
                                          // policy exists to prevent
} SessionCtl;

extern SessionCtl g_ctl;

/* Where the session stands. Written by sensor.c (runs_total also by /start). */
typedef struct {
    /* Items measured this session, across every round. Monotone: a compaction
     * never lowers it, because the measurement happened. This is what /status
     * publishes as `completed` and what round_item_base is taken from. */
    volatile int     items_done;
    int              runs_total;       // combinations in the CURRENT round
    int              round;            // 1-based; 0 before the first round starts
    /* elapsed_ms when this round's PASS began (sweeps and scoring come before
     * it). Same clock as elapsed_ms, so paused time is already excluded from a
     * difference between the two. 0 until the first pass of the session begins;
     * during a later round's scoring still the previous pass's value. */
    uint32_t         round_start_ms;
    int              round_item_base;  // items_done when this round's measuring
                                       // started (?mpasses=0: this pass). The
                                       // ITEM-space twin of round_base, and the
                                       // only one a progress figure may use:
                                       // round_base is an index and compaction
                                       // moves the two apart
    int              round_base;       // results[] index this measuring pass started at.
                                       // ⚠ An INDEX, so it comes from
                                       // runs_completed. items_done counts
                                       // ITEMS and compaction makes the two
                                       // diverge; see the note at the
                                       // assignment in sensor.c
    int              round_total;      // measurements in the CURRENT round: runs_total ×
                                       // passes (?mpasses=0: those of one pass)
    int64_t          elapsed_ms;
    volatile int     scoring_done;
    int              scoring_total;
    int              scoring_pass;        // 1..scoring_passes while scoring, else 0;
                                          // restarts at 1 for the euro numbers
    int              scoring_euro;        // 1 while the euro numbers are scored, else 0
    int              meas_pass;           // 1..meas_passes while measuring, else 0 (1.. in continuous)
    uint32_t         scoring_start_ms;    // elapsed_ms when this round's scoring began,
                                          // for the scoring's own Time / ETA card
    uint32_t         win_n_score, win_n_pass;  // windows triggered per phase, per session
    uint32_t         stack_free_min;   // elotto_task's least free stack this session, bytes; 0 = not yet sampled
    bool             cal_did_sweep;       // did a sweep run since the previous block? The
                                          // opening sweep counts to round 1.
                                          // LoopStat.cal_ms = 0 when not
} RunStatus;

extern RunStatus g_run;

/* What the closed blocks say about the array. Written by sensor.c. */
typedef struct {
    double           loop_sigma;          // per-run σ of the LAST CLOSED BLOCK (1.0 = ideal)
    int              loops_done;          // BLOCKS closed
    int              loop_hist_n;         // total blocks written to loop_hist[] ring (newest LOOP_HIST kept)
    double           sigma_lo, sigma_hi;  // min / max per-block combined σ across the session
    LoopStat        *loop_hist;           // per-block health table (LOOP_HIST entries,
                                          // PSRAM; NULL if the allocation failed, in
                                          // which case only the σ aggregates exist)
} BlockStats;

extern BlockStats g_blocks;

/* Thread-safe copy of block `seq` (0-based) from g_blocks.loop_hist[]. Returns
 * false if the slot has already been overwritten by ring wraparound or cleared
 * by a new session start. */
bool loop_hist_copy(int seq, LoopStat *out);

void elotto_task(void *pvParam);

/* Administrative randomness only — measurement order, and the link's initial
 * sequence number. Seeded from the camera once per session, then run forward
 * arithmetically. It NEVER enters a z-score: spending rate-limited camera
 * entropy on a shuffle would stall the session for bits nobody measures. */
uint32_t fast_rng(void);

/* The master's last sweep, or NULL if it has never run one: every candidate with
 * the gate bits it failed (CAM_CAL_FAIL_*), not just the winner. Served by
 * GET /calibrate. */
const camera_cal_t *elotto_last_calibration(void);
