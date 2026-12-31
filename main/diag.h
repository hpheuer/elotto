#pragma once
/* The session's diagnostics (diag.c): are the cameras independent (pairwise
 * matrix, σ per node, v_eff), does the master drift, does every camera fit the
 * reference R assumes. On every window, scoring and pass alike. ⛔ Watches only:
 * no ranking, pool or soft-down reads it. */
#include "sensor.h"
#include "archive.h"

/* Diagnostic thresholds that appear in more than one place. */
#define PAIR_FLAG_T            3.0   // |r|·√n above this = nodes not independent
/* Spans needed before the slope is published at all: with n−2 degrees of
 * freedom t at three points has ONE, where the 5 % critical value is 12.7, not
 * 2. A flag that fires on noise is worse than no flag. */
#define DRIFT_MIN_SPANS        6
#define DRIFT_FLAG_T           3.0   // |drift_t| above this = real drift over the session
#define DIAG_SPAN_N             50   // windows per span of the session diagnostics (diag_close_span())
/* ── The cameras against the reference of R (ref_check()) ─────────────────
 * R takes every node value as N(0,1) under chance. A node's session mean or σ
 * in a channel is reported (Log, /status `ref_bad`) when it is off by more than
 * the bar AND by more than REF_SE standard errors. It excludes nothing. */
#define REF_MIN_N            200    // windows before a node is judged
#define REF_MEAN_MAX        0.10    // |mean| bar, in σ of one window
#define REF_SD_MAX          0.10    // |σ − 1| bar
#define REF_SE               5.0

/* Written by diag.c, read by /status and /loops. */
typedef struct {
    double           v_eff;               // Var(Σz_i/√k) under measured σ and r, 0 = not measured
                                          // (1.0 = independent unit nodes)
    int              drift_spans;         // spans behind the drift (diag_close_span())
    double           drift_slope;         // z-offset change per hour (linear regression on
                                          // the master's raw z per span)
    double           drift_t;             // slope / SE(slope); |t| > DRIFT_FLAG_T = real drift, not noise
    double           off_first, off_last; // master raw per-run z offset, first / latest span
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
} DiagStats;

extern DiagStats g_diag;

void diag_session_begin(void);
/* One measured window of nseg segments; ref_nseg = the window length the
 * published offset and drift are given in. */
void diag_add_window(const WindowMeas *w, int nseg, int ref_nseg);
/* Ends the open span: after a sweep and at the end of the session. */
void diag_close_span(void);
