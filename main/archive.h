#pragma once
/* What a session keeps of its measurements (archive.c). */
#include <stdint.h>
#include <stdbool.h>
#include "sensor.h"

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
 * channels at g_status.k_dn / k_mau / k_ser / k_disp / k_byt / k_sync. 0 when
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
