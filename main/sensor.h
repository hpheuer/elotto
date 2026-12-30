#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "camera.h"
#include <math.h>
#include "elotto_link.h"

typedef uint16_t node_mask_t;   // bit i = node i; MAX_NODES below must fit

/* v3: rounds until Abort. Inside a round every combination is measured
 * exactly ONCE; results[] holds it in MEASUREMENT order and ACCUMULATES across
 * rounds, so NUM_RUNS is the hard cap on the buffer, not on the session.
 * 2000 rows. A row is 48 B (the double in RunResult forces 8-byte
 * alignment). Compaction keeps at most PASS_KEEP_EXTREME rows (1000) and the
 * next round is appended after them, so the resident peak is 1000 + ?maxruns=;
 * UNLIM_RUNS_MAX 1000 is what keeps every round whole. A combination space
 * larger than NUM_RUNS aborts — the shuffle buffer is this wide. */
#define NUM_RUNS      2000
#define TOP_N            5
/* ── Round-boundary compaction  ──────────────────────────────────────
 * Unlimited rounds keep the 1000 RANKED items with the largest R (the key
 * the pool was picked on, rank_order() in archive.c). Quarantined rows are not kept: nothing reads them once their
 * block is closed. Everything else merges into pass moments; the ranked rows among it are
 * first copied to the full table (FULL_MAX). Every session is rounds, so every round
 * boundary calls pass_compact() (no-op while n ≤ 1000). */
#define PASS_KEEP_EXTREME 1000
/* The full table: every ranked row compaction merges is first copied here
 * (PSRAM, 48 B a row, its R in it), so after the session the Top-10 and Save
 * choose from EVERY pass item measured, not from the 1000 survivors.
 * 250000 rows is ~13 MB, allocated in ten pieces; 72 h at the fastest legal
 * parameters is ~190000. Pieces that cannot be had shorten the table, and
 * the Log says by how much.
 * ⚠ When fewer than one round's worth of rows is left the session ENDS (see
 * session_end_limit()) — the table is never incomplete. */
#define FULL_MAX         250000
/* A session ends by itself after this much session time (pauses excluded). */
#define SESSION_MAX_MS   (72LL * 3600LL * 1000LL)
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
 * Not back-to-back. Each pass is centred and scaled on its own
 * (score_build_keys runs per pass), so a sweep at a pass boundary lands on a
 * centring boundary, not inside one.
 * ⚠ The scoring dominates the round: 20 passes put a Eurojackpot round near
 * 2,5 h at ?run=5. That is the operator's call. */
#define SCORE_PASSES_DEFAULT 20
#define SCORE_PASSES_MIN      1
#define SCORE_PASSES_MAX    255   // WsigEvent.spass is one byte
/* elotto_task's stack, bytes. ⚠ The deepest chain is a sweep candidate after a
 * scoring pass: score_run() (~4,8 KB of locals) → calibrate_all() →
 * camera_calibrate() → cal_step() → ESP_LOGI with float arguments, ~8,5 KB —
 * 8192 overflows it. Re-check /status `task_stack_free` (least free stack this
 * session) after adding locals anywhere on that chain. */
#define ELOTTO_TASK_STACK   16384
#define SCORE_START_PAUSE_MS 2000   // idle break before each round's scoring 
// Eurojackpot: C(12,5)·C(5,2) = 7920 — the largest configuration under the
// ~10000 the user set as the ceiling (13+5 would be 12870). 6-of-49: 5005.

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
 * ⚠ Defaults only. Every one is overridable per session on /start, so
 * changing a default here does not describe a session that overrode it. */
/* ⛔ No round-length warning. The form prints the scoring/pass split
 * instead — which names `?run=`, the parameter that actually sets the
 * length. */
#define CAL_BUDGET_DEFAULT_MS 10000      // exposure-sweep CAP, split over 9 rungs
#define CAL_BUDGET_MAX_MS   120000
/* Dynamic sweep interval. A sweep runs at a CANDIDATE point — the end
 * of every scoring pass, before the pass, the round boundary: the only places
 * no centring mean straddles — once the interval since the last sweep has run
 * out. An ok sweep (every node certified, no exposure moved) doubles the
 * interval up to the max; anything else, and every soft-down trip, puts it
 * back to the min. The session-start sweep always runs. */
#define CAL_DYN_MIN_MS      (15 * 60 * 1000)
#define CAL_DYN_MAX_MS      (120 * 60 * 1000)
/* The settle pause after a sweep that moved any node's exposure: the
 * whole array waits this long before the next window. calibrate_all() owns it;
 * here so the page's countdown bar reads the same number. */
#define CAL_SETTLE_AFTER_MS  60000
/* ⛔ ONE BLOCK IS ONE ROUND, and there is no time trigger. The round
 * boundary parks the pass, closes the block and runs the camera sweep; the block
 * is the unit that carries the drift point, the pairwise close and the /loops
 * row. `?cal=0` turns the sweep off; nothing else changes the boundary.
 *
 * ⚠ The sweep runs TWICE per round since  — at the boundary and again
 * between the scoring and the pass — but the BLOCK boundary is still only the
 * round boundary. The second sweep sits between two spans that are already
 * separate blocks (the scoring span and the pass), so it moves no operating
 * point underneath a centring and leaves n untouched.
 *
 * Why: Z' = z_ctr/σ is at most (n-1)/√n with n the block's item count, so a
 * round of one block keeps the column comparable across rounds. R is not
 * bounded by it (leave-one-out). ⚠ The last round is cut short by Abort. */
/* Per-run window (one continuous window per item) and the
 * intentional blank after it. Both are session parameters on /start (?run= &
 * ?gap=). Gap defaults to 40 % of the
 * window (5 s → 2 s, 7 s → 2.8 s ≈ 3 s) so duty stays ~70 % of the intentional
 * cycle; measured focus_gap_ms is larger because it also includes slave collect.
 * Segment count is derived from run_s via the segs↔ms cal — wall time can stretch
 * if the camera rate collapses at long windows. The cal below is a 14,7 s
 * window; 14,7..22 s is unmeasured. The upper bound is the wire's EL_SEG_MAX
 * (real seconds = EL_SEG_MAX / the measured segs-per-s), not the camera. */
/* ⚠ 0,2..22 s: 0,2 s is ~26641 segs / ~6,0 Mbit, the
 * window's first-pair fragment plus about one whole pair.
 * Auto-gap is 40 % of the window with no floor above GAP_S_MIN 0, and an
 * explicit ?gap= may be 0: the item boundary is the flush on M, not the gap
 *, so a short gap never credits one item's bits to the next. */
#define RUN_S_DEFAULT            5
/* Cap on the per-item ring flush (sensor.c onset_settle). A fresh pair costs
 * ~56 ms idle and ~85 ms under load, so the wait is normally well under this;
 * the cap only bounds the damage if the camera has stopped delivering. */
#define ONSET_SETTLE_MS        700   // two pairs now: one discarded 
#define NODE_FLUSH_LIMIT         3   // flush timeouts in a row before a node's camera
                                     // counts as failed (node_flush_result())

#define RUN_S_MIN              0.2
#define RUN_S_MAX               22
#define GAP_S_MIN                0
#define GAP_S_MAX               10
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
 * RUN_S_MAX at 22 s that holds (2930503 of EL_SEG_MAX 3000000), and the assertion below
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
 * Measured on ten IMX219 nodes at windows of 0,2 to 3 s: 162..187 ms, no trend.
 *
 * ⚠ Still an ESTIMATE; a running session shows its measured pace instead. */
#define CYCLE_LOAD_MBIT_X100  2984   // slowest node's rate under load x100 (the window cal above)
#define CYCLE_FIXED_MS         175   // per-run overhead that does not scale

/* ── Unlimited mode ───────────────────────────────────────────────────────
 * A session that does not end with the combination space. Instead of measuring
 * ONE pool exhaustively, the pass runs in ROUNDS: score every number, keep only
 * as many of the best as fit `runs_cap` measurement runs, measure that whole
 * (smaller) space once, then score again and start the next round. It stops on
 * Abort, or when results[] is full.
 *
 * ⚠ This relaxes the v3 core rule. Inside a round every combination is still
 * measured exactly once; ACROSS rounds a combination can recur, because a later
 * round's scoring may pick overlapping numbers. Each recurrence is a separate
 * measurement and gets its own row — nothing is averaged or overwritten — so
 * `round` is part of a row's identity and `index` (the combination id) is only
 * meaningful WITHIN a round: the pool it enumerates changes every round. */
#define UNLIM_RUNS_DEFAULT     100   // measurement runs per round
#define UNLIM_RUNS_MIN          10
#define UNLIM_RUNS_MAX        1000   // NUM_RUNS minus the compaction survivors
_Static_assert(UNLIM_RUNS_MAX + PASS_KEEP_EXTREME <= NUM_RUNS,
               "a round of ?maxruns= must fit beside the compaction survivors");
#define UNLIM_RUNS_STEP         10
/* ⚠ The pool split is NOT a free choice: maximise the combinations measured.
 * A pool rule is neutral exactly when it spends the whole run budget. The
 * bonus-number preference survives only as the TIE-BREAK, where it is free.
 * No weights — see unlimited_pool_sizes(). */

/* Diagnostic thresholds that appear in more than one place. */
#define PAIR_FLAG_T            3.0   // |r|·√n above this = nodes not independent
#define DRIFT_FLAG_T           3.0   // |drift_t| above this = real cross-block drift
/* ── When the OPEN block joins the ranking ────────────────────────────────
 * Items are ranked on z_ctr, and z_ctr only means anything once each node's own
 * offset has been subtracted. For a closed block that mean comes from ~100
 * items; for the open block it comes from however many it holds so far. Below
 * this count the estimate is worse than useless — with one item per node the
 * mean IS that item and centring zeroes it — so the open block stays out and
 * the tables say so. Above it, the open block is centred live every LIVE_RANK_MS
 * and ranks alongside the closed ones.
 * ⚠ A block-centred value is deflated by √(1−1/n) per node, which at n = 4 items is
 * 13 %. That is real but it is the SAME bargain every closed block already
 * makes, only noisier, and it shrinks as the block fills. */
#define PASS_OPEN_MIN_N        4    // items in the open block before it is ranked
/* The open block is re-centred and re-ranked at most this often: one walk costs
 * ~0,5 ms per item of the block, and only the live tables read it. The page
 * polls /extremes every 5 s. The block close always computes everything. */
#define LIVE_RANK_MS        5000
#define LIVE_RANK_US_ITEM    500    // that cost, for the page's round estimate
#define NODE_SOFT_TRIP_K       1.5   // trip if block σ > K × peer-median σ
/* ── |block mean| REPORTS, it no longer excludes ──────────────────────────
 *
 * Centring (center_block()) removes each node's own block mean, so a constant
 * offset is already gone from every ranked number; excluding the arm buys
 * nothing. An arm over this is still flagged in the block's /loops row and
 * printed, because a big offset is worth seeing. It does not exclude, does not
 * quarantine, and does not block a clear.
 * ⚠ σ remains a trip wire and must: it is invariant to the run length by
 * construction, and centring does NOT fix it. */
#define NODE_MEAN_REPORT       1.50  // |block mean z| above this → flagged, not excluded
#define NODE_SOFT_MIN_N       20     // min runs in the block before soft-exclude
/* ── Clearing a soft-down: bars RELATIVE to the peers in the same block ────
 *
 * The bar is the peers' own median σ for that block, times a factor. That is
 * real hysteresis (trip and clear stay far apart) AND it makes a common-mode
 * bad block stop punishing the node that is down — every arm is noisy in the
 * same block, so the reference moves with them.
 *
 * The absolute constants survive as FLOORS: the dynamic bar may never be
 * STRICTER than the old fixed one. And it is capped below the TRIP bar, or a
 * block that would trip the node could also count as clean, which is incoherent.
 * ⚠ Peers = ok, produced stats this block, not tripping this block, not
 * soft-down. With no peers left, the floors apply and the behaviour is exactly
 * what it was before. */
#define NODE_SOFT_CLEAR_SIG    1.10  // floor: σ bar is never tighter
#define NODE_SOFT_CLEAR_SIG_K  1.15  // σ bar = K x peer median σ
#define NODE_SOFT_CLEAR_MARGIN 0.95  // cap, as a fraction of the TRIP bar
/* ⚠ There is no |mean| clear bar. A criterion that cannot trip a node must
 * not be able to keep it down either. */

#define NODE_SOFT_CLEAR_BLOCKS 4     // consecutive clean blocks required to lift soft-down
/* Never soft-exclude below this many live nodes. ⚠ 1, not 3: a floor
 * of 3 would keep a loud node in the combine as soon as only three are left. A bad arm in the combine costs more
 * than a small k does. */
#define NODE_SOFT_MIN_COMBINE  1     // never soft-exclude below this many live nodes
/* Weights of the channels in R, each independently 0..1. 0 leaves that channel out.
 * ?kz= Z, ?kmau= Mau, ?kser= Ser, ?kdisp= Disp, ?kbyt= Byt, ?ksync= Sync.
 * All of them 0 is refused: nothing would rank. The form stores them only on
 * confirm=1; /status names the ones that ran. */
#define RANK_W_DEFAULT       1.0
/* ?lam= λ, 0..1: how much the agreement of the nodes counts against the
 * strength of each node on its own (rank_span()). */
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

/* v3: NO ranking modes. Each item's published Z is its own single raw
 * measurement, stored in results[] untouched: no rewrite, no subtraction, no
 * cross-item normalization. A recurrence in a later round is a separate row,
 * never an average. */

/* Entropy is camera readout noise. A node whose camera stops is reported and rebooted. */

typedef struct {
    int16_t    index;      // combination id (1-based slot in the enumeration, ≤ 7920)
    int16_t    sync_c;     // Sync in hundredths, RUN_SYNC_NONE = none — see run_sync()
    /* MAURER of the bits this item was measured from (Mau): per node the
     * NIST SP 800-22 universal-test z of its window (,mau= on the wire, the
     * master's own gcp_last_maurer()), centred on that node's mean over the
     * block, Stouffer over the combined nodes, then divided by the block's own
     * σ of that combine — unit variance within the block, read against 0.
     * − = the bits repeated sooner (more compressible) than in the rest of the
     * block. Enters R through ?kmau=, only its − side, per node.
     * NaN until the block (scoring: the pass) is centred, or no node reported.
     * Sits here to fill the padding before z_score. */
    float      mau;
    float      z_score;   // RAW combined Stouffer z (Σz_i/√k) — never rewritten
    /* BLOCK-CENTRED combine: Σ(z_i − m_i,block)/√k over the same nodes that
     * entered z_score, where m_i,block is node i's own mean over this block.
     * This is what the ranking and pass mean/σ run on.
     *
     * ⚠ It also removes any real effect that is CONSTANT across a whole block,
     * which is a pre-registration decision, not a detail: what this instrument
     * can still see is an effect that varies BETWEEN items inside a block.
     * z_score stays raw and untouched, so the uncentred view survives beside
     * it. Provisional (= z_score) until the block closes. */
    float      z_ctr;
    /* R, the ranking key: rank_span() over the item's block, from the
     * per-node archives, written by center_block() and final once the block is
     * closed. The per-node values are gone after compaction, so it cannot be
     * rebuilt from the row. NaN = not ranked yet, or never. A scoring row
     * carries its key in ScoreItem instead. */
    float      key;
    uint16_t   block;      // which block this item was measured in (v3)
    /* Which ROUND measured it, 1-based. The pool is re-scored every round, so `index` enumerates a
     * DIFFERENT combination space per round — the pair (round, index) is the
     * identity, and nums[]/euro[] are what a reader should actually key on. */
    uint16_t   round;
    node_mask_t have_mask; // bit i set ⇒ node i contributed (master = bit 0)
    uint8_t    k;          // nodes that entered the combine; 0 = VOID (incomplete)
    uint8_t    skip_rank;  // 1 = exclude from pass mean/σ/Top-Bottom (trigger block)
    uint8_t    nums[6];
    uint8_t    euro[2];
    /* ⛔ `zp_ctr` (the old second LSB channel) was DELETED: it had become a
     * bit-for-bit alias of z_ctr and its per-node archive a copy of the
     * per-node z. Nothing was lost.
     * ⚠ `raw_sigma` in /diag is a DIFFERENT number: the per-mini-run sigma of
     * one node's stream. */
    /* DISPERSION of the bits this item was measured from (Disp), built like
     * Mau: per node the camera's per-mini-run σ over its window (,wsig= on the
     * wire, the master's own win_sigma), centred on that node's mean over the
     * block, Stouffer over the combined nodes, then divided by the block's own
     * σ of that combine — unit variance within the block, read against 0.
     * + = the cameras' ones came in bursts more on this item than on the rest
     * of the block, together; − = more evenly. Enters R through ?kdisp=, only
     * its + side, per node.
     * NaN until the block (scoring: the pass) is centred, or no node reported. */
    float      disp;
    /* NODE AGREEMENT on this item, POOLED over Z, Mau, Ser, Disp and Byt
     * (node_span_agree()): per channel the contributing nodes' block-centred
     * values, each standardised by that NODE's own σ over the block; Δn² is
     * the summed squared spread over all channels ÷ Σ(k_c − 1). Small = the
     * cameras moved together on this item, large = they contradicted.
     * The paragraphs below were written for Z and hold per channel.
     *
     * Why standardise per node before comparing: the per-node LSB σ is NOT 1
     * and differs between nodes, so the raw spread of z_i would
     * mostly measure which nodes happened to contribute. After the division the
     * null is ≈ 1 for independent nodes whatever their scale.
     *
     * The mean the spread is taken around IS the combined z: Σz_i/√k = √k·mean,
     * so "deviation from the combined R" and "deviation from each other" are
     * the same number here.
     *
     * ⚠ It is a per-BLOCK quantity like z_ctr: provisional (NaN) until the
     * block has been centred, recomputed by center_block() every time.
     * ⚠ NaN when fewer than two nodes have a usable block σ — k < 2, or a node
     * with fewer than 2 runs in the block. It is never 0 for "unknown".
     * Display only: it does not enter R. */
    float      node_sd;
    /* SERIAL ORDER of the bits this item was measured from (Ser), built like
     * Mau: per node the Stouffer z of its window's lag-1..4 bit agreement
     * (,ser= on the wire, the master's own gcp_last_serial()), centred on that
     * node's mean over the block, Stouffer over the combined nodes, then
     * divided by the block's own σ of that combine — unit variance within the
     * block, read against 0. + = the cameras' bits repeated more on this item
     * than on the rest of the block, together. Enters R through ?kser=,
     * either sign.
     * NaN until the block (scoring: the pass) is centred, or no node reported.
     * Stored as ser_m (thousandths, ±32) so the row stays 48 bytes; read and
     * written through run_ser() / run_ser_set(). */
    int16_t    ser_m;
    /* BYTE FREQUENCIES of the bits this item was measured from (Byt), built
     * like Mau: per node the window's χ² of the 256 byte values as z (,byt=
     * on the wire, the master's own gcp_last_bytechi(); bchi in /camlog),
     * centred on that node's mean over the block, Stouffer over the combined
     * nodes, then divided by the block's own σ of that combine — unit
     * variance, read against 0. + = the cameras' byte values were more
     * uneven on this item than on the rest of the block, together. Enters R
     * through ?kbyt=, only its + side, per node. NaN as for Ser; stored as byt_m,
     * run_byt() / run_byt_set(). */
    int16_t    byt_m;
    /* SYNCHRONY of the cameras INSIDE this item's window (Sync): every node
     * cuts its window into EL_SLOTS time slots counted from the same instant
     * (`,sl=`, camera_win_slots()); per slot the products of every two
     * combined nodes' slot z are summed, over all slots, divided by √(number
     * of products). Then centred on the block's mean and divided by the
     * block's own σ of it — unit variance, read against 0. + = the cameras'
     * ones-rate moved together inside the window more on this item than on
     * the rest of the block. A slot z is against its window's own bias, so
     * neither Z nor a node offset is in it. Enters R through ?ksync=
     * with its sign: moving together adds, against each other subtracts. A scoring row is built the
     * same way over its pass. NaN until the block (scoring: the pass) is
     * centred, and when fewer than two nodes sent slots.
     * Stored as sync_c above (hundredths, ±327) so the row stays 48 bytes;
     * read and written through run_sync() / run_sync_set(). */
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
/* Ser and Byt in thousandths. A value standardised inside its block is at
 * most (n−1)/√n < 20 for the longest block, so ±32 never clips. */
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
_Static_assert(sizeof(RunResult) == 48, "results[] row is the internal-RAM budget");

// Nodes in the array, master included as index 0.
// 10 nodes → C(10,2) = 45 pairwise correlations.
// Every per-node mask (have_mask, soft/trip/mean_mask, the scoring masks) is a
// node_mask_t, bit i = node i.
#define MAX_NODES  10
#define MAX_SLAVES  (MAX_NODES - 1)
#define MAX_PAIRS   (MAX_NODES * (MAX_NODES - 1) / 2)
_Static_assert(MAX_NODES <= 16, "per-node masks are node_mask_t (uint16_t)");

// Per-BLOCK health record (v3; the struct and the /loops endpoint keep their
// historical names). A block is the span between two camera sweeps
// (one round); each closed block stores the numbers a drift check
// needs — raw offsets and σ per node, plus camera health at that moment — and
// /loops serves the whole table, one row per block. With raw z published,
// slow drift is the one thing that widens the extremes, so this table and the
// drift regression on it matter because raw values remain uncorrected.
/* ⚠ 1024 blocks: the drift regression survives beyond the table (running sums,
 * exact past it) but /loops, the per-block camera settings and the exclusion
 * verdicts simply stop being recorded once it is full. Costs 1024 x ~180 B =
 * ~185 KB of PSRAM. */
#define LOOP_HIST 1024           // blocks kept in the table; the drift regression
                                 // runs on running sums and is exact beyond it
typedef struct {
    float    mean;         // combined per-run raw z mean over the loop
    float    sigma;        // combined per-run σ (== loop_sigma), ideal 1.0
    uint8_t  nodes;        // nodes contributing to this loop (master included)
    // Per node, index 0 = master. A node that did not take part leaves zeros,
    // which is distinguishable from a measured 0 by `nodes` and by sig_n == 0.
    float    mean_n[MAX_NODES];   // per-node mean raw z over this block
    float    sig_n[MAX_NODES];    // per-node per-run σ over this loop, ideal 1.0
    float    cam_mbit[MAX_NODES]; // camera rate at loop end, 0 = not answered
    uint32_t cam_stalls[MAX_NODES];
    uint32_t t_s;          // elapsed seconds at loop end
    // Camera settings this loop was MEASURED AT (§1.5.2, and
    // mandatory there rather than optional). Per-loop re-tuning is what tracks
    // thermal drift, and recording the setting keeps the statistics auditable — but a
    // per-loop change nobody logged is indistinguishable from drift in the data,
    // so the setting travels with the loop it produced.
    /* Per-node die temperature at this block's close: the covariate any moved
     * offset has to be read against. Without it "something moved" is all a
     * block-to-block change can ever say.
     * ⚠ NAN = that node reported no temperature. */
    float    die_temp[MAX_NODES];
    uint32_t cam_exp[MAX_NODES];    // 0 = not calibrated this loop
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
     * reported (a slave on firmware older than 2026-08-28 sends no,px= field),
     * which is NOT the same as a dark frame.
     * ⚠ `cam_rsig` is the LSB σ. It has no null of 1 to be read against
     * and is non-stationary per node minute to minute  — record it, plot
     * it against its own history, never gate on its absolute level. */
    float    cam_sig[MAX_NODES];    // per-mini-run σ during the block
    float    cam_rsig[MAX_NODES];   // LSB per-mini-run σ during the block
    float    cam_px[MAX_NODES];     // mean raw pixel level; 0 = not reported
    uint16_t cal_ms;       // wall time the calibration cost AT THE TOP OF THIS
                           // LOOP. 0 = no sweep ran here (interval not elapsed,
                           // or ?cal=0): the cam_* fields above are then the
                           // setting carried over from an earlier loop, which
                           // is still the operating point this loop measured at
    // The measured run window and inter-run gap OF THIS LOOP. Recorded per loop
    // because the count→duration conversion is not stable (open item 4) and
    // per-loop calibration moves the camera's rate on purpose (§1.5.3), so the
    // series across loops is the only way to see the window drift rather than
    // average it away. Measured in every session.
    float    win_ms, gap_ms;
    /* ── Who was in the combine, and why ──────────────────────────────────
     *
     * soft_mask  bit i = node i was soft-down at the close of THIS block
     * trip_mask  bit i = node i tripped IN this block (σ over the bar)
     * mean_mask  bit i = |mean| over NODE_MEAN_REPORT — a flag, never an
     *            exclusion; the offsets it marks are the ones the exposure
     *            ladder makes and centring removes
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
    /* ── Unlimited mode (see the block near the top of this file) ──────
     * `unlimited` and `runs_cap` are session parameters written by /start and
     * NOT reset by elotto_task — they are the session's tag. */
    bool             unlimited;        // rounds repeat until Abort / results full
    int              runs_cap;         // measurement runs a round may spend
    int              scoring_passes;      // ?passes=, a session parameter written by /start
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
    // ── Camera calibration (round-boundary sweep) ─────────────────────
    int              cal_budget_ms;       // sweep budget per round boundary, 0 = do not
                                          // calibrate. A no-calibration session
                                          // is the matched control this change
                                          // has to be compared against, so it is
                                          // a session parameter, not a #define
} SessionCfg;

extern SessionCfg g_cfg;

/* ⚠ The only block with more than one writer. state: /start and the session
 * task. phase: the session task and calibrate_all(). abort_requested, paused:
 * the HTTP task too. fault, noise_stalled: whoever stops the session says why. */
typedef struct {
    ElottoState      state;
    ElottoPhase      phase;
    volatile bool    abort_requested;
    volatile bool    paused;              // hold BETWEEN runs (never inside one)
    volatile bool    noise_stalled;      // the array lost too many cameras to carry
                                          // on. There is no substitute source to fall
                                          // back to by design, so at n >= 3 a failed
                                          // node is dropped and rebooted and the rest
                                          // continue over √(n−1); below the floor the
                                          // session ABORTS.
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
    /* elapsed_ms at the moment this round began. Same clock elapsed_ms itself
     * runs on, so paused time is already excluded from any difference taken
     * against it. 0 outside unlimited mode and before the first round.
     * The UI's progress panel is round-relative in items, percentage and ETA;
     * without this its clock was the only figure still session-relative. */
    uint32_t         round_start_ms;
    int              round_item_base;  // items_done when this round started. The
                                       // ITEM-space twin of round_base, and the
                                       // only one a progress figure may use:
                                       // round_base is an index and compaction
                                       // moves the two apart
    int              round_base;       // results[] index this round started at.
                                       // ⚠ An INDEX, so it comes from
                                       // runs_completed. items_done counts
                                       // ITEMS and compaction makes the two
                                       // diverge; see the note at the
                                       // assignment in sensor.c
    int              round_total;      // == runs_total, published separately so a
                                       // reader never has to know which one moved
    int64_t          elapsed_ms;
    volatile int     scoring_done;
    int              scoring_total;
    int              scoring_pass;        // 1..scoring_passes while scoring, else 0;
                                          // restarts at 1 for the euro numbers
    int              scoring_euro;        // 1 while the euro numbers are scored, else 0
    uint32_t         scoring_start_ms;    // elapsed_ms when this round's scoring began,
                                          // for the scoring's own Time / ETA card
    uint32_t         win_n_score, win_n_pass;  // windows triggered per phase, per session
    uint32_t         stack_free_min;   // elotto_task's least free stack this session, bytes; 0 = not yet sampled
    bool             cal_did_sweep;       // did THIS round-boundary calibrate? Recorded per
                                          // loop (LoopStat.cal_ms = 0 when not),
                                          // because "the setting was re-derived
                                          // here" and "it was carried over" are
                                          // different facts about the data
} RunStatus;

extern RunStatus g_run;

/* What the closed blocks say about the array. Written by sensor.c. */
typedef struct {
    double           v_eff;               // Var(Σz_i/√k) under measured σ and r
                                          // (1.0 = independent unit nodes)
    double           loop_sigma;          // per-run σ of the LAST CLOSED BLOCK (1.0 = ideal)
    int              loops_done;          // BLOCKS closed and merged into the drift stats
    int              loop_hist_n;         // entries valid in loop_hist[] (<= LOOP_HIST)
    double           drift_slope;         // z-offset change per block (linear regression on
                                          // the master's raw per-run offset per block)
    double           drift_t;             // slope / SE(slope); |t| > 3 = real drift, not noise
    double           off_first, off_last; // master raw per-run z offset, first / latest block
    double           sigma_lo, sigma_hi;  // min / max per-block combined σ across the session
    // Independence check across ALL node pairs (45 of them at ten nodes). Only the
    // worst is published as a scalar: the √n gain fails if ANY pair correlates,
    // so the maximum is the number that decides, not an average that would
    // dilute one bad pair among the good ones.
    double           pair_r_max;          // largest |r| over the pairs (signed value kept)
    int              pair_r_i, pair_r_j;  // which two nodes produced it
    int              pair_n;              // runs behind that worst pair
    int              pair_count;          // pairs actually evaluated
    // The FULL matrix, not only the worst pair. The measurement topology is the
    // Risk 1 control — master on isolated power, slaves on one PoE rail — so
    // which pairs correlate is the whole question: slaves-only implicates the
    // shared rail, everything-with-everything implicates the room. Publishing a
    // maximum answers neither. Upper triangle used; index 0 is the master.
    double           pair_r[MAX_NODES][MAX_NODES];
    LoopStat        *loop_hist;           // per-block health table (LOOP_HIST entries,
                                          // PSRAM; NULL if the allocation failed, in
                                          // which case only the drift/σ aggregates exist)
} BlockStats;

extern BlockStats g_blocks;

void elotto_task(void *pvParam);

/* Administrative randomness only — measurement order, and the link's initial
 * sequence number. Seeded from the camera once per session, then run forward
 * arithmetically. It NEVER enters a z-score: spending rate-limited camera
 * entropy on a shuffle would stall the session for bits nobody measures. */
uint32_t fast_rng(void);

/* The master's most recent calibration sweep, or NULL if it has never run one.
 * The whole per-candidate table, not just the winner: the Task 1 gate is a
 * bias-vs-exposure CURVE, and a single chosen point cannot show whether bias
 * responded to exposure at all. Served by GET /calibrate. */
const camera_cal_t *elotto_last_calibration(void);
