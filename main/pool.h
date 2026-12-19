#pragma once
/* The pool and the scoring's sums (pool.c). */
#include <stdint.h>
#include <stdbool.h>
#include "sensor.h"

/* ── The pool's sum: Σ Z*  ─────────────────────────────────────────────
 * One accumulator per pool (0 = main numbers, 1 = bonus numbers) over the
 * closed passes of this round's scoring. The pool is the numbers with the
 * largest Σ Z*. Σ Z* is NOT a sum of the per-pass Z* (those are ≥ 0, so noise
 * would pile up with n and a number's sign flips would not cancel): each Z*
 * channel is summed with its sign (`ch`), and Z*_Σ = zstar_combine(S_c/√n_c).
 * `key` holds √n·Z*_Σ, so score_rank_val()'s Σ/√n is Z*_Σ itself.
 * Z/σ_z = +2, −2 over two passes: S/√n = 0, not 2. Independent of the display
 * rows, which may fail to allocate. */
enum { SC_ZS = 0,   /* Z/σ_z of the pass */
       SC_ZD,       /* z_Δ, dn_z() of Δn */
       SC_MAU, SC_SER, SC_DISP, SC_BYT, SC_SYNC, SC_N };
typedef struct {
    double   ch[SC_N][51];
    uint32_t nch[SC_N][51];  /* passes that added to ch; 0 = channel missing */
    double   key[51];        /* √n · Z*_Σ */
    uint32_t n[51];          /* passes that added a Z*. Never saturates:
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
const ScoreSnap *score_snap_at(int i);

