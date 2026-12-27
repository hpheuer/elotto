#pragma once
/* The pool and the scoring's sums (pool.c). */
#include <stdint.h>
#include <stdbool.h>
#include "sensor.h"

/* One number of the scoring, in the pass's own row type: `r` is filled
 * exactly as a results[] row would be — index = the number, the number in
 * nums[0] (euro[0] for a bonus number), round, k, have_mask, z_score (raw),
 * z_ctr (provisional raw until the pass closes, then centred on the
 * pass span, like an item on its block), node_sd (Δn), ser (Ser), mau (Mau). What a
 * results[] row gets from its block instead is carried beside it: `key` (R
 * over this pass, rank_span()) and `sum`, the running ΣR the pool is picked on.
 * Holds the LATEST measurement of that number. `r.block` is unused.
 * ⚠ key is NaN while the pass holding the latest measurement is still open.
 * ⛔ Display only, and never in results[]: a scoring run is not an item and
 * must not reach pass statistics, blocks, the pairwise matrix or compaction.
 * The pool is picked from score_and_build_pool()'s own `acc`. Written by the
 * sensor task, read unlocked by the HTTP task: a torn row shows mixed values
 * for one poll, nothing else. */
typedef struct {
    RunResult r;
    float     key;       // R of this pass, NaN while open
    /* ΣR over the closed passes; the pool is picked on sum/√sum_n.
     * sum_n = passes that added to it. */
    float     sum;
    uint16_t  sum_n;
    uint16_t  passes;    // closed passes of this number
} ScoreItem;

#define SCORE_ROWS_MAX 62   // 50 main + 12 bonus (Eurojackpot)

/* One finished scoring (main numbers, or the euro numbers, each their own
 * snap): ΣR for every number, kept until the next session start. The live
 * ScoreItem rows are wiped at the next round. PSRAM, earliest SCORE_SNAP_MAX
 * kept; anything past that is counted, not stored. Index 0 of sum[]/cnt[] is
 * unused — numbers are 1..nnum. cnt 0 means nothing was added. */
#define SCORE_SNAP_MAX 128
typedef struct {
    uint16_t round;
    uint8_t  euro;                       /* 0 = main, 1 = euro */
    uint8_t  nnum;                       /* 50, 49 or 12 */
    uint16_t passes;                     /* closed passes in the sum; less if aborted.
                                          * Continuous scoring: the session's, past 255 */
    float    sum[51];
    uint16_t cnt[51];                    /* continuous scoring runs past 255 */
} ScoreSnap;

/* Written by pool.c. */
typedef struct {
    /* The scoring table (see ScoreItem): one row per number of this round's
     * scoring, cleared at every round start. score_sig_z is the
     * last closed scoring pass's own σ (the span σ its keys divide by),
     * score_span_n the numbers in that pass — the scoring's health line. */
    ScoreItem       *score_rows;          // SCORE_ROWS_MAX, PSRAM (internal RAM is the
                                          // ring's); NULL = allocation failed
    int              score_rows_n;
    double           score_sig_z;
    int              score_span_n;
    /* The pool now being measured: its size (main + bonus) and the round.
     * Set at the pick, kept until the next one — unlike pool_main/_euro,
     * which the next scoring replaces live. 0 before the first pick. */
    int              pool_used_n, pool_used_round;
    /* ── The pool scoring proposed ─────────────────────────────────────
     * Scoring picks a pool and publishes it here for /status and the UI.
     * ⛔ There is NO confirmation gate: the pass starts on the proposal and
     * `POST /pool` answers 400. The web form's `confirm=1` is only a "save my
     * form values" marker, handled as a local in the /start handler.
     *
     * Keeping fewer numbers is legitimate and shrinks the combination space
     * exactly: at pool_n_main == pool_need_main (and, for Eurojackpot,
     * pool_n_euro == 2) there is exactly ONE combination — measured once per
     * round, like everything else. */
    /* With pool_fix > 0 the first pool_fix entries are the fixed numbers
     * (sorted), the rest the free part (sorted). */
    uint8_t          pool_main[POOL_SLOTS];     // proposed/confirmed main numbers
    float            pool_main_z[POOL_SLOTS];   // their scoring z, for display
    uint8_t          pool_euro[POOL_EURO_12];   // Eurojackpot bonus pool
    float            pool_euro_z[POOL_EURO_12];
    uint8_t          pool_n_main;         // slots filled
    uint8_t          pool_n_euro;
    uint8_t          pool_need_main;      // a draw needs this many (5 or 6)
    uint8_t          pool_need_euro;      // 2 for Eurojackpot, 0 for 6-of-49
} PoolStatus;

extern PoolStatus g_pool;

/* ── The pool's sum: ΣR ──────────────────────────────────────────────
 * One accumulator per pool (0 = main numbers, 1 = bonus numbers) over the
 * closed passes of this round's scoring. Every measurement is ranked on its
 * own (R of its pass, rank_span()); a number's value is ΣR/√n over its n
 * measurements, and the pool is the numbers with the largest. R is signed
 * with mean 0 for noise, so ordinary passes do not pile up. Independent of
 * the display rows, which may fail to allocate. */
typedef struct {
    double   sum[51];        /* ΣR */
    uint32_t n[51];          /* passes that added an R. Never saturates:
                              * score_rank_val() divides by it. */
    int    max_val, pool_size;
    bool   active;
} ScoreAcc;

/* Combinations and pool size. */
int  comb(int n, int r);
void unlimited_pool_sizes(bool euro, int nm, int fix, int cap,
                          int *out_nm, int *out_ne);
void nth_combination(const uint8_t *pool, int n, int r, int k, uint8_t *out);
void pool_sort(uint8_t *pool, int n);

/* The sums of one scoring: ix 0 = main numbers, 1 = bonus numbers. */
void      pool_session_begin(void);
void      pool_withdraw(void);              /* /status shows no pool */
void      pool_set_draw(int main_n, int euro_n);  /* numbers a draw needs */
void      pool_publish(int round, const uint8_t *pm, int nm,
                       const uint8_t *pe, int ne);  /* the pool about to be measured */
void      score_health_reset(void);         /* score_sig_z / score_span_n */
ScoreAcc *score_acc(int ix);
void      score_acc_begin(int ix, int max_val, int pool_size);
void      score_build_keys(const float zn[][MAX_NODES],
                           const node_mask_t *mask,
                           const bool *scored, int max_val,
                           double *zc_out);
void      score_publish_live(int ix);
bool      score_pick_pool(int ix, uint8_t *pool, float *out_z, int fix);
void      fake_pick_pool(int max_val, int n, uint8_t *pool, float *out_z);
void      pool_log(const uint8_t *pm, int nm, const uint8_t *pe, int ne,
                   int fix);

/* The scoring table. */
void       score_rows_begin(int main_max, bool euro);
ScoreItem *score_row(bool euro_pool, int k);

/* Files the sums of `passes` closed passes; accumulate = one growing snap per pool. */
void score_snap_put(const ScoreAcc *A, bool euro, int passes, bool accumulate);
/* Scoring-sum archive (ScoreSnap). Written by the sensor task, read by HTTP.
 * count is the number of snaps published; a snap is visible only after it is
 * filled. dropped is scorings past SCORE_SNAP_MAX (or an alloc failure). */
int score_snap_count(void);
int score_snap_dropped(void);
/* A copy, whole: never the sums of two passes. */
bool score_snap_copy(int i, ScoreSnap *out);

