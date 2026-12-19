#pragma once
/* What a session keeps of its measurements (archive.c). */
#include <stdint.h>
#include <stdbool.h>
#include "sensor.h"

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
 * A trip is a property of a whole block: sigma is the spread of one node's z
 * over that round's ?maxruns= items, and it does not exist until the block
 * closes. The answer is taken at the only moment it exists: inside
 * record_loop(), where the block's items are still in results[] and their
 * per-node z is still in the archive. Same trick as the jump board — copy what
 * names the measurement, do not hope the row survives.
 *
 * ⚠ `dev` is (z - block mean) / block sigma: how far that item sat from the
 * middle of the very spread it helped create. It is NOT a z-score against the
 * null and must not be read as one. At n=`?maxruns=` (default 100) a value near 3 is ordinary;
 * the point is the SHAPE — ONE item far out is a single excursion, three of
 * them close together mean the block was simply wide. */
typedef struct {
    uint16_t round, index;
    uint8_t  nums[6], euro[2];
    float    z;          // that node's RAW z on this item
    float    dev;        // (z - block mean) / block sigma
} TripItem;

#define TRIPX_TOP_N 3    // items per trip: enough to tell one spike from a wide block
#define TRIPX_MAX   6    // trips remembered per session

typedef struct {
    uint16_t block;      // 1-based, the number /loops shows, NOT results[].block
    uint8_t  node;       // discovery order, 0 = master
    uint8_t  n;          // items filled, 0..TRIPX_TOP_N
    float    sigma;      // the block sigma that tripped
    float    mean;       // the block mean it was measured about
    /* Board uptime at the trip (ms). No RTC: the UI does
     * wall = now − (uptime_ms − t_ms). 0 = not stamped (pre-this-field). */
    int64_t  t_ms;
    TripItem it[TRIPX_TOP_N];
} TripRec;

typedef struct {
    uint16_t round;      // (round, index) is the identity in unlimited mode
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
    /* The measurement's own values, NaN until known. A pass item takes them
     * from results[slot] (refreshed on every read, frozen when compaction
     * moves the rows); a scoring run from its ScoreItem when its pass closes.
     * slot = results[] row at the note, WSIG_NO_SLOT for a scoring run or a
     * frozen row. */
    uint16_t slot;
    uint8_t  k;          // nodes in the combine, 0 = not known yet
    float    z_raw;      // z_score
    float    z_ctr;      // Z
    float    disp;       // Disp
    float    nsd;        // Δn
    float    ser;        // Ser
    float    byt;        // Byt
    float    mau;        // Mau
    float    key;        // Z*
} WsigEvent;
#define WSIG_NO_SLOT 0xffffu

#define WSIG_TOP_N 10      /* /status and the card */
#define WSIG_KEEP_N 100    /* the whole board, PSRAM (~7 KB): /extremes?jumps=1, Save */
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
     * statistics but no longer individually in results[]. 0 for any session
     * that never filled the buffer, which is most of them.
     * ⚠ Non-zero means results[] holds the extremes plus whatever else
     * survived, not a sample of the session. Never compute a distribution
     * from its rows. */
    int              compacted;
    int              comparisons;         // == VALID items so far (voids excluded)
    /* ── Pass-level health (GCP primary endpoints) ─────────────────────
     * Under H₀ with a working instrument: mean ≈ 0, σ ≈ 1, Σz² ≈ n.
     * Ranking is secondary: read these three before any table. Updated after
     * every valid item from the valid prefix.
     * ⚠ They are PUBLISHED, not enforced. The software draws no
     * verdict from them and excludes nothing on them — exclusion is soft-down
     * and block quarantine, and neither reads this block. */
    double           pass_mean;           // mean of valid rank_z() (z_ctr) so far
    double           pass_sigma;          // sample σ (df = n−1) of valid z_ctr
    double           pass_chi2;           // Σ z² over valid items (≈ χ²(n) under H₀)
    double           pass_stouffer;       // mean · √n — test of a common offset
    int              pass_n_valid;        // ranked items in CLOSED blocks — the set
                                          // every pass statistic is computed over
    /* Ranked items whose block is still OPEN. Measured and archived, but not yet
     * assessable: z_ctr holds the provisional RAW value until close_block()
     * centres it, so these carry the per-node offsets and belong in no
     * statistic. They join pass_n_valid at the next block close. ⚠ Published so
     * "measured" and "assessed" can be told apart — they differ by up to one
     * block, and a reader who assumes they are the same will misread n. */
    int              pass_n_open;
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
    RunResult        top[TOP_N];          // largest |rank_key|, row keeps its sign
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
    double  mau[MAX_NODES];             /* window Maurer z, raw (Mau) */
    double  ser[MAX_NODES];             /* window serial z, raw (Ser) */
    double  byt[MAX_NODES];             /* window byte-frequency z, raw (Byt) */
    bool    have[MAX_NODES], havemau[MAX_NODES], haveser[MAX_NODES], havebyt[MAX_NODES];
    node_mask_t mask;
    int     k;
    double  sync;                       /* window synchrony, raw (Sync); NaN = none */
} WindowMeas;

/* Per-node running sums (sensor.c s_nacc). */
typedef struct {
    double s, ss;                   // this loop
    int    n;
    double css;                     // session, per-loop centered
    int    cn, cloops;
} NodeAcc;

/* ── Readers (HTTP task) ── */
/* Create the archive mutex that serialises pass_compact() against the archive
 * reader on the HTTP task (results_extremes). Called once from app_main before
 * any HTTP reader can run. Eager, not lazy: a heap failure here is a loud
 * startup error instead of a silent return to unlocked behaviour on the first
 * poll. Idempotent. */
void results_archive_init(void);

/* Z* of one row: z_ctr / block σ with the Δn, Mau, Ser, Disp, Byt and Sync
 * channels at g_cfg.k_dn / k_mau / k_ser / k_disp / k_byt / k_sync. 0 when
 * that block has no σ.
 * The ONE accessor every table and every survivor choice goes through. */
double rank_key(const RunResult *r);

/* The up-to `max` ranked & centred rows best on column `ch` (a ScoreSum) in
 * direction `low`, best first, copied into out[0..return) under the archive
 * lock. ch < 0 = largest Z* (the compaction rule, Save).
 * *held, if given, receives how many rows carried a value in that column;
 * *used_ch / *used_low the column and direction actually used. */
int results_extremes(RunResult *out, int max, int ch, bool low, int *held,
                     int *used_ch, bool *used_low);

/* Every ranked pass item of a finished session, row by row (Save's full
 * table): the index space is the full table's rows, then those still in
 * results[]. results_full_rows() copies the ranked, centred items of slots
 * [from, to) and the quarantined ones (skip_rank set), at most `max`, with
 * their Z* (rank_key()) under one lock;
 * *next is the slot to go on from. Returns the rows copied. */
int results_full_span(void);
int results_full_rows(int from, int to, RunResult *out, double *key, int max, int *next);
/* The camera-jump board, biggest |jump| first, up to `max` rows. Pass items
 * still in results[] are refreshed from their row first, so an open block
 * shows its provisional values. Takes the archive lock. */
int wsig_board_copy(WsigEvent *out, int max);
void wsig_board_refresh_top(void);

/* ── The measuring side (elotto_task) ── */
void        archive_session_begin(void);
void        archive_full_begin(void);
const char *archive_missing(void);
void        archive_store(int slot, const WindowMeas *w, const float wsig[MAX_NODES]);
node_mask_t archive_center_open(int block_idx, const NodeAcc *acc);
node_mask_t archive_close_block(int block_idx, const NodeAcc *acc);
void        recompute_pass_ranks(void);
bool        pass_compact(void);
void        quarantine_block(int block_idx);
void        trip_record(int block_idx, int node, double mean, double sigma);
void        wsig_note(const RunResult *r, const float *wsig, node_mask_t mask,
                      uint8_t spass, uint8_t spos);
void        wsig_fill_scoring(bool euro_pool, uint8_t spass);
