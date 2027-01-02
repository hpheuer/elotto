#pragma once
/* What a session keeps of its measurements (archive.c). */
#include <stdint.h>
#include <stdbool.h>
#include "sensor.h"
#include "stats.h"

/* One camera-sigma JUMP: a single measurement on a single node, where that
 * node's window sigma moved furthest from what the same node measured on the
 * item before it.
 *
 * Why the jump and not the level: the level drifts slowly with the operating
 * point, so an absolute bar would flag one node's rung rather than an event.
 * A jump is differenced against that node's own previous window and so is
 * blind to where it sits. A disturbance that lasts produces a jump up when it
 * starts and one down when it ends — both are real, both belong on the board,
 * which is why it ranks |jump| and keeps the sign in prev/now.
 *
 * ⚠ `prev` is the previous item THIS NODE reported a window sigma for, not
 * the previous item overall: a node that voided or was unreachable in
 * between leaves a gap, and the jump then spans it.
 * ⚠ nums/euro are copied in rather than looked up later, because results[]
 * is compacted at every round boundary and the row would be gone. This board
 * has to survive that — it exists precisely because the rows do not. */
/* What a soft-down trip was MADE OF.
 *
 * A trip is a property of a whole check: sigma is the spread of one node's raw
 * z over the measurements the check covers, and it does not exist until the
 * check is made. Both kinds keep the TRIPX_TOP_N measurements furthest from
 * the mean, copied at the trip because their source does not last:
 *   pass block   trip_record(), at the block close: the round's ?maxruns=
 *                items, from results[] and the per-node z archive, which
 *                compaction clears.
 *   scoring      trip_record_score(), at the check after a scoring pass: the
 *                node's windows since its last check, from the scoring ring in
 *                archive.c, which overwrites its oldest and is emptied by a
 *                sweep.
 *
 * ⚠ `dev` is (z - mean) / sigma of that check: how far the measurement sat from
 * the middle of the very spread it helped create. It is NOT a z-score against
 * the null and must not be read as one. A value near 3 is ordinary; the point
 * is the SHAPE — ONE measurement far out is a single excursion, three of them
 * close together mean the check was simply wide. */
typedef struct {
    uint16_t round, index;
    uint16_t spass;      // 0 = pass item; 1..scoring_passes = scoring pass
    uint8_t  nums[6], euro[2];
    float    z;          // that node's RAW z on this item
    float    dev;        // (z - mean) / sigma
} TripItem;

#define TRIPX_TOP_N     3  // items per trip: enough to tell one spike from a wide block
#define TRIPX_PASS_MAX  6  // pass-block trips remembered per session (guaranteed quota)
#define TRIPX_SCORE_MAX 6  // scoring trips remembered per session (separate quota)
#define TRIPX_MAX       (TRIPX_PASS_MAX + TRIPX_SCORE_MAX)

typedef struct {
    uint16_t block;      // 1-based pass block (/loops); 0 = scoring trip
    uint16_t round;      // scoring trip: round (1-based); 0 for pass block
    uint16_t spass;      // scoring trip: scoring_pass at the check; 0 for pass block
    uint8_t  euro;       // scoring trip: 1 = euro numbers, 0 = main numbers
    uint8_t  node;       // discovery order, 0 = master
    uint8_t  n;          // items filled, 0..TRIPX_TOP_N
    float    sigma;      // the sigma that tripped
    float    mean;       // the mean it was measured about
    /* Board uptime at the trip (ms). No RTC: the UI does
     * wall = now − (uptime_ms − t_ms). 0 = not stamped (pre-this-field). */
    int64_t  t_ms;
    TripItem it[TRIPX_TOP_N];
} TripRec;

typedef struct {
    uint16_t round;      // (round, index) is the identity
    uint16_t index;      // combination id WITHIN that round
    uint8_t  node;       // discovery order, 0 = master
    uint8_t  nums[6];
    uint8_t  euro[2];
    /* 0 = an item of the pass; 1..scoring_passes = a scoring run in that pass
     * of the round's scoring, `index` is then the scored number (in nums[0],
     * or euro[0] for a bonus number) and (round, index) is NOT an item
     * identity. ⚠ Continuous scoring (?maxruns=0&passes=0) scores ONE pass per
     * round: spass is always 1 there and `round` is the session's pass number
     * (the UI names it so). */
    uint8_t  spass;
    /* A scoring run's place in its pass's Fisher–Yates order, 1 = the first
     * window after whatever preceded the pass (a sweep, the previous pass);
     * 0 = an item of the pass. */
    uint8_t  spos;
    float    prev;       // that node's window sigma on its previous item
    float    now;        // and on this one
    float    jump;       // now - prev; the board ranks |jump|
    /* Master uptime when the jump was noted (ms). No RTC: the UI does
     * wall = now − (uptime_ms − t_ms). */
    int64_t  t_ms;
    /* The measurement's own values, as its row. */
    uint8_t  k;          // nodes in the combine
    float    z;          // Z
    float    disp;       // Disp
    float    nsd;        // Δn
    float    ser;        // Ser
    float    byt;        // Byt
    float    mau;        // Mau
    float    key;        // R
} WsigEvent;

#define WSIG_TOP_N 10      /* /status and the card */
#define WSIG_KEEP_N 100    /* the whole board, PSRAM (~7 KB): /extremes?jumps=1, Save */

#define COMBOSUM_MAX 50000 /* PSRAM, 28 B each (~1.4 MB max, allocated in chunks on demand) */
#define COMBOSUM_TOP   100 /* max rows returned by /extremes?combos=1&n= */

typedef enum { COMBO_SORT_SCORE = 0, COMBO_SORT_SUM, COMBO_SORT_Z, COMBO_SORT_MAX,
               COMBO_SORT_N } ComboSort;

/* Accumulated R/Z of one combination across the Measuring passes of one round.
 * Ranked on score = sum_r / √n (same criterion as scoring's ΣR/√n).
 * Void windows and soft-down quarantined blocks never enter sum_r / n. */
typedef struct {
    uint16_t round;      /* 1-based round whose pool produced this combination */
    uint16_t index;      /* 1-based combination id within that round */
    uint8_t  nums[6];
    uint8_t  euro[2];
    uint16_t n;          /* valid ranked measurements that added to sum_r */
    uint16_t passes;     /* passes attempted (quarantined passes rolled back) */
    float    sum_r;      /* ΣR over the n measurements */
    float    sum_z;      /* ΣZ over the n measurements */
    float    max_r;      /* largest single R (NaN when n == 0) */
} ComboSum;
_Static_assert(sizeof(ComboSum) == 28, "ComboSum PSRAM row budget");
/* ⚠ There is deliberately NO minimum jump. Noise-vs-finding is decided by
 * wsig_sd and the x-sigma column: ten rows at 2..3 sigma ARE the quiet
 * session, stated in the units that say so, and a real event pushes one of
 * them into double digits. Publish the number, draw no verdict. */

/* Written by archive.c; the session task also fills the row it is measuring and
 * advances runs_completed once that row is complete. */
typedef struct {
    /* ROWS CURRENTLY IN results[] — not the session's item count. The two were
     * the same number until round-boundary compaction made results[] a subset
     * rather than a prefix. Everything that walks the array
     * bounds itself with this; everything that reports PROGRESS uses
     * items_done. ⚠ Using this one for progress makes the counter go backwards
     * the first time a compaction runs. */
    volatile int     runs_completed;
    /* Items dropped by compaction, i.e. measured and merged into the pass
     * statistics but not individually in results[]. 0 until a round boundary
     * finds more than PASS_KEEP_EXTREME rows.
     * ⚠ Non-zero means results[] holds the extremes plus whatever else
     * survived, not a sample of the session. Never compute a distribution
     * from its rows. */
    int              compacted;
    int              comparisons;         // == VALID items so far (voids excluded)
    /* ── Pass-level health (GCP primary endpoints) ─────────────────────
     * Under H₀ with a working instrument: mean ≈ 0, σ ≈ 1, Σz² ≈ n.
     * Ranking is secondary: read these three before any table. Updated after
     * LIVE_RANK_MS and at every block close, from the valid prefix.
     * ⚠ They are PUBLISHED, not enforced. The software draws no
     * verdict from them and excludes nothing on them — exclusion is soft-down
     * and block quarantine, and neither reads this block. */
    double           pass_mean;           // mean of the valid combined z so far
    double           pass_sigma;          // sample σ (df = n−1) of the same
    double           pass_chi2;           // Σ z² over valid items (≈ χ²(n) under H₀)
    double           pass_stouffer;       // mean · √n — test of a common offset
    int              pass_n_valid;        // ranked items — the set every pass
                                          // statistic is computed over
    int              pass_n_void;         // incomplete combines (k=0), archived only
    int              pass_n_excl;         // k>0 but skip_rank (trigger-block quarantine)
    /* The camera-sigma jump board. Biggest |jump| first, session-wide.
     * ⚠ This is a SUSPICION list, not a ranking: what stands at the top is
     * the item whose bits were least quiet while they were taken, i.e. the
     * one whose z deserves the least trust. It must never be read like
     * top[], and it excludes nothing by itself — the software
     * publishes the number and draws no verdict. */
    /* What each soft-down trip was made of. Oldest kept, newest dropped
     * once full: the FIRST trip of a session is the one worth keeping — a
     * sticky node that keeps failing its gate produces all the rest. */
    TripRec          trip_hist[TRIPX_MAX];
    int              trip_n;
    /* PSRAM, WSIG_KEEP_N rows, biggest |jump| first. /status reads the first
     * WSIG_TOP_N unlocked; everything else goes through wsig_board_copy(). */
    WsigEvent       *wsig_top;
    int              wsig_n;              // entries in use, 0..WSIG_KEEP_N
    /* Measured spread of the jump itself, over every node-item of this
     * session. It is what turns a jump into a judgement.
     * ⚠ Published so the READER can scale, not so the software can: nothing
     * gates on it. Without it a board full of 3-sigma noise looks exactly
     * like a board holding one real event. */
    double           wsig_sd;
    int              wsig_sd_n;           // node-items behind wsig_sd
    int              result_count;       // valid entries in top[] (published)
    RunResult        top[TOP_N];          // largest R first
    /* The pass, in MEASUREMENT order: results[j] is the j-th item measured
     * (its combination id is results[j].index). Compact by construction, so
     * the prefix [0 .. runs_completed) is always the complete record — an
     * abort needs no compaction. */
    RunResult        results[NUM_RUNS];
} ArchiveStatus;

extern ArchiveStatus g_arch;

/* One measured window, all nodes (measure_window() in sensor.c). */
typedef struct {
    double  z;
    double  znode[MAX_NODES];
    bool    have[MAX_NODES];
    /* Every node's values as N(0,1) under chance, NaN = none: Z, Mau, Ser,
     * Disp (disp_u()), Byt — what rank_window() takes. */
    float   u[AGREE_COLS][MAX_NODES];
    float   wsig[MAX_NODES];            /* window σ (jump board); NaN = none */
    node_mask_t mask;
    int     k;
    double  sync;                       /* window synchrony (Sync); NaN = none */
} WindowMeas;

/* ── Readers (HTTP task) ── */
/* Create the archive mutex that serialises pass_compact() against the archive
 * reader on the HTTP task (results_extremes). Called once from app_main before
 * any HTTP reader can run. Eager, not lazy: a heap failure here is a loud
 * startup error instead of a silent return to unlocked behaviour on the first
 * poll. Idempotent. */
void results_archive_init(void);

/* R of one row, the ranking key (rank_window()); NaN = not ranked. */
double rank_key(const RunResult *r);

/* The up-to `max` ranked rows best on column `ch` (a ScoreSum) in
 * direction `low`, best first, copied into out[0..return) under the archive
 * lock. ch < 0 = largest R (the compaction rule, Save).
 * *held, if given, receives how many rows carried a value in that column;
 * *used_ch / *used_low the column and direction actually used. */
int results_extremes(RunResult *out, int max, int ch, bool low, int *held,
                     int *used_ch, bool *used_low);

/* Every ranked pass item of a finished session, row by row (Save's full
 * table): the index space is the full table's rows, then those still in
 * results[]. results_full_rows() copies the ranked items of slots
 * [from, to) and the quarantined ones (skip_rank set), at most `max`, with
 * their R (rank_key()) under one lock;
 * *next is the slot to go on from. Returns the rows copied. */
int results_full_span(void);
int results_full_rows(int from, int to, RunResult *out, double *key, int max, int *next);
/* The camera-jump board, biggest |jump| first, up to `max` rows. Takes the
 * archive lock. */
int wsig_board_copy(WsigEvent *out, int max);
/* Soft-down origins, chronological, up to `max` entries. Takes the archive lock. */
int trip_hist_copy(TripRec *out, int max);

/* Combination sums across Measuring passes (active when g_cfg.meas_passes != 1). */
int combo_sum_top(ComboSum *out, int max, int sort_by, bool low, int *total, int *held);
int combo_sum_count(void);
int combo_sum_dropped(void);
int combo_sum_rows(int from, int to, ComboSum *out, int max, int *next);

/* ── The measuring side (elotto_task) ── */
void        archive_session_begin(void);
void        archive_full_begin(void);
void        archive_store(int slot, const WindowMeas *w);
void        archive_store_score(const RunResult *r, const WindowMeas *w, uint16_t pass);
void        archive_drop_score(void);
void        combo_round_begin(int round, int full_combos);
void        combo_round_close(void);
void        combo_pass_begin(void);
void        combo_item_add(int combo_idx, const uint8_t nums[6], const uint8_t euro[2],
                           double key, double z, bool valid);
void        combo_pass_rollback(void);
void        recompute_pass_ranks(void);
bool        pass_compact(void);
void        quarantine_block(int block_idx);
void        quarantine_blocks(int first_blk, int last_blk, int start_slot);
void        trip_record(int block_idx, int node, double mean, double sigma);
void        trip_record_range(int first_blk, int last_blk, int start_slot,
                              int node, double mean, double sigma);
void        trip_record_score(int node, int count, double mean, double sigma);
void        wsig_note(const RunResult *r, const float *wsig, node_mask_t mask,
                      uint8_t spass, uint8_t spos);
