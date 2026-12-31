#pragma once
/* Soft-down (softdown.c): takes a camera whose σ is too loud against its peers
 * out of the combine (nodes[].soft_down) and brings it back after clean checks.
 * One check, two occasions: the close of a pass block and the end of a scoring
 * pass. */
#include "sensor.h"
#include "archive.h"

#define NODE_SOFT_TRIP_K       1.5   // trip if block σ > K × peer-median σ
/* ── |block mean| REPORTS, it no longer excludes ──────────────────────────
 *
 * An arm over this is flagged in the block's /loops row and printed. It does
 * not exclude, does not quarantine, and does not block a clear; ref_check()
 * judges the session mean. σ is the trip wire: it is invariant to the run
 * length by construction. */
#define NODE_MEAN_REPORT       1.50  // |block mean z| above this → flagged, not excluded
#define NODE_SOFT_MIN_N       20     // min runs in the block before soft-exclude
#define NODE_SOFT_SCORE_N     40     // same for the scoring check: it runs every pass, and at 20 windows
                                     // a healthy camera would trip in one check of a few hundred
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

#define NODE_SOFT_CLEAR_BLOCKS 4     // consecutive clean checks (pass block or scoring) to lift soft-down
/* Never soft-exclude below this many live nodes. ⚠ 1, not 3: a floor
 * of 3 would keep a loud node in the combine as soon as only three are left. A bad arm in the combine costs more
 * than a small k does. */
#define NODE_SOFT_MIN_COMBINE  1     // never soft-exclude below this many live nodes

/* What one check of the block σ decided. */
typedef struct {
    node_mask_t mean_mask, trip_mask, soft_mask;
    float       clear_sig;
    bool        quarantine;     /* a tripping node was in the block's combine */
} SoftVerdict;

void softdown_session_begin(void);
void softdown_add_item(const WindowMeas *w);    /* a window of the pass */
void softdown_add_score(const WindowMeas *w);   /* a window of the scoring */
/* End of a scoring pass. */
void softdown_check_score(void);
/* A sweep ran: forget the scoring windows still waiting for a check. */
void softdown_drop_score(void);
/* Mean and σ per node of the open block, MAX_NODES each. */
void softdown_block_stats(double *mean, double *sigma);
/* Checks the open block and starts the next one. The caller quarantines. */
SoftVerdict softdown_close_block(int block_idx);
