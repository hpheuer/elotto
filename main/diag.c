/* Session diagnostics: the pairwise matrix, σ per node, v_eff, drift and the
 * check against the reference of R. Publishes, decides nothing (diag.h). */
#include <math.h>
#include <string.h>
#include "diag.h"
#include "nodes.h"
#include "focus.h"
#include "stats.h"

DiagStats g_diag;

/* ── The cameras against the reference of R ─────────────────────────────
 * R takes a node's value as N(0,1) under chance. Session moments per node and
 * channel, scoring and pass alike; a node off that reference (REF_*, diag.h)
 * would rank windows by its camera, so it is named in the Log, once per
 * channel, and flagged in /status. Excludes nothing. */
static struct { double s, ss; uint32_t n; } s_ref[MAX_NODES][AGREE_COLS];
static uint8_t s_ref_logged[MAX_NODES];
static struct { double s, ss; uint32_t n; } s_ref_sync;
static bool    s_ref_sync_logged;

static void ref_check(const WindowMeas *w)
{
    static const char *const NAME[AGREE_COLS] = { "Z", "Mau", "Ser", "Disp", "Byt" };
    for (int i = 0; i < MAX_NODES && i < g_net.node_count; i++) {
        NodeStatus *N = &g_net.nodes[i];
        if (!w->have[i]) continue;
        N->ref_n++;
        for (int c = 0; c < AGREE_COLS; c++) {
            double v = (double)w->u[c][i];
            if (!isfinite(v)) continue;
            s_ref[i][c].s += v; s_ref[i][c].ss += v * v;
            double n = (double)++s_ref[i][c].n, m = s_ref[i][c].s / n;
            double sd = sample_sigma((int)n, s_ref[i][c].s, s_ref[i][c].ss);
            N->ref_mean[c] = (float)m;
            N->ref_sd[c]   = (float)sd;
            if (n < REF_MIN_N) continue;
            const uint8_t bit = (uint8_t)(1u << c);
            bool bad = fabs(m) > fmax(REF_MEAN_MAX, REF_SE * sd / sqrt(n)) ||
                       fabs(sd - 1.0) > fmax(REF_SD_MAX, REF_SE / sqrt(2.0 * n));
            if (bad) N->ref_bad |= bit; else N->ref_bad &= (uint8_t)~bit;
            if (bad && !(s_ref_logged[i] & bit)) {
                s_ref_logged[i] |= bit;
                evlog("%s: %s off the reference of R - mean %+.2f sigma %.2f over %d windows",
                      i == 0 ? "master" : N->ip, NAME[c], m, sd, (int)n);
            }
        }
    }
    if (isfinite(w->sync)) {
        s_ref_sync.s += w->sync; s_ref_sync.ss += w->sync * w->sync;
        double n = (double)++s_ref_sync.n, m = s_ref_sync.s / n;
        double sd = sample_sigma((int)n, s_ref_sync.s, s_ref_sync.ss);
        if (n >= REF_MIN_N && !s_ref_sync_logged &&
            (fabs(m) > fmax(REF_MEAN_MAX, REF_SE * sd / sqrt(n)) ||
             fabs(sd - 1.0) > fmax(REF_SD_MAX, REF_SE / sqrt(2.0 * n)))) {
            s_ref_sync_logged = true;
            evlog("Sync off the reference of R - mean %+.2f sigma %.2f over %d windows",
                  m, sd, (int)n);
        }
    }
}

/* Effective variance of the Stouffer combine under the measured per-node σ
 * and pairwise r: Var(Σz_i/√k) = (Σσ_i² + 2 Σ_{i<j} r_ij σ_i σ_j) / k.
 * Equals 1 when every node is unit-variance and independent. 0 = no active node
 * has a σ yet (the first span of diag_close_span() is open). */
static double compute_v_eff(void)
{
    int n = g_net.node_count;
    /* Active (ok and not soft-down) nodes only. */
    int idx[MAX_NODES], k = 0;
    double sig[MAX_NODES];
    bool measured = false;
    for (int i = 0; i < n && i < MAX_NODES; i++) {
        if (!g_net.nodes[i].ok || g_net.nodes[i].soft_down) continue;
        if (g_net.nodes[i].sigma > 0.0) measured = true;
        idx[k] = i;
        sig[k] = g_net.nodes[i].sigma > 0.0 ? g_net.nodes[i].sigma : 1.0;
        k++;
    }
    if (!measured) return 0.0;
    if (k == 1) return sig[0] * sig[0];
    double num = 0.0;
    for (int a = 0; a < k; a++) {
        num += sig[a] * sig[a];
        for (int b = a + 1; b < k; b++) {
            int i = idx[a], j = idx[b];
            double r = (i < j) ? g_diag.pair_r[i][j] : g_diag.pair_r[j][i];
            num += 2.0 * r * sig[a] * sig[b];
        }
    }
    double v = num / (double)k;
    return (v > 1e-12) ? v : 1.0;
}

/* ── Session diagnostics: independence and drift ─────────────────────────
 * On EVERY window of the session, scoring and pass alike, whatever the round
 * looks like. Published, never used: no ranking, pool or soft-down reads it.
 *
 * Ten nodes are 45 pairs, i.e. 45 ways for the √n combine assumption to be
 * false, and ONE correlated pair invalidates it. So the worst pair is what gets
 * published; an average would let one bad pair hide behind 44 good ones.
 *
 * The windows are taken in SPANS of DIAG_SPAN_N; a sweep ends a span early,
 * and so does a change of the window length (?srun= against ?run=): a node's
 * offset in z grows with √length, so mixed lengths would step in every node.
 * Moments are centered PER SPAN before merging into the session totals: pooled
 * raw, two slowly drifting nodes, or offsets that step at a sweep, would
 * masquerade as correlation.
 *
 * A pair only accumulates on runs where BOTH nodes contributed, so a node that
 * was dropped part-way through does not silently shift the other's mean.
 * The diagonal (i == j) is the node itself: its σ. */
typedef struct {
    double sx, sy, sxx, syy, sxy;   // this span
    int    n;
    double cxx, cyy, cxy;           // session, per-span centered
    int    cn, cspans;
} PairAcc;

static PairAcc s_pair[MAX_NODES][MAX_NODES];   // upper triangle, i <= j
static int     s_span_n;                       // windows in the open span
static int64_t s_span_ms;                      // session time of its last window
static int     s_span_nseg;                    // window length all of them share
static int     s_ref_nseg;                     // window length off and drift are given in

static void pairs_commit_span(void)
{
    for (int i = 0; i < MAX_NODES; i++)
        for (int j = i; j < MAX_NODES; j++) {
            PairAcc *p = &s_pair[i][j];
            if (p->n >= 2) {
                double n = (double)p->n, mx = p->sx / n, my = p->sy / n;
                p->cxx += p->sxx - n * mx * mx;
                p->cyy += p->syy - n * my * my;
                p->cxy += p->sxy - n * mx * my;
                p->cn  += p->n;
                p->cspans++;
            }
            p->sx = p->sy = p->sxx = p->syy = p->sxy = 0.0; p->n = 0;
        }
}

static void publish_pair_stats(void)
{
    for (int i = 0; i < g_net.node_count; i++) {
        const PairAcc *a = &s_pair[i][i];
        int df = a->cn - a->cspans;          // one mean estimated per span
        double v = (df >= 1) ? a->cxx / df : 0.0;
        g_net.nodes[i].sigma = v > 0.0 ? sqrt(v) : 0.0;
    }

    memset(g_diag.pair_r, 0, sizeof(g_diag.pair_r));
    double best = 0.0;
    int    bi = 0, bj = 0, bn = 0, count = 0;
    for (int i = 0; i < g_net.node_count; i++)
        for (int j = i + 1; j < g_net.node_count; j++) {
            const PairAcc *p = &s_pair[i][j];
            if (p->cn - p->cspans < 1 || p->cxx <= 0.0 || p->cyy <= 0.0) continue;
            count++;
            double r = p->cxy / sqrt(p->cxx * p->cyy);
            g_diag.pair_r[i][j] = r;
            // |r| decides, but the signed value is what gets published — the
            // sign says whether nodes move together or against each other, and
            // that is the first clue to a mechanism if one ever shows up.
            if (fabs(r) >= fabs(best)) { best = r; bi = i; bj = j; bn = p->cn; }
        }
    g_diag.pair_r_max = best;
    g_diag.pair_r_i   = bi;
    g_diag.pair_r_j   = bj;
    g_diag.pair_n     = bn;
    g_diag.pair_count = count;
    g_diag.v_eff      = compute_v_eff();
}

/* Drift: the master's raw z per span against the session time in hours, scaled
 * to one window length (z / √length is the camera's own offset) and weighted
 * with the bits of the span. z is published RAW, so an offset drifting
 * across the session lands directly in the numbers — the random order stops it
 * attaching to particular numbers, but it still widens the extremes. */
static struct { int n; double w, x, xx, y, xy, yy; } s_drift;

static void drift_add(double x, double y, double w)
{
    s_drift.n++;
    s_drift.w += w;
    s_drift.x += w * x; s_drift.xx += w * x * x;
    s_drift.y += w * y; s_drift.xy += w * x * y; s_drift.yy += w * y * y;
    if (s_drift.n < DRIFT_MIN_SPANS) return;
    double sxx = s_drift.xx - s_drift.x * s_drift.x / s_drift.w;
    double sxy = s_drift.xy - s_drift.x * s_drift.y / s_drift.w;
    double syy = s_drift.yy - s_drift.y * s_drift.y / s_drift.w;
    if (sxx <= 0.0) return;
    double b     = sxy / sxx;
    double resid = syy - b * sxy;              // weighted Σ of squared residuals
    if (resid < 0.0) resid = 0.0;
    double var_b = resid / (s_drift.n - 2.0) / sxx;    // SE(slope)²
    g_diag.drift_slope = b;
    g_diag.drift_t     = (var_b > 0.0) ? b / sqrt(var_b) : 0.0;
}

/* Ends the open span, if it holds a window: DIAG_SPAN_N reached, a sweep,
 * another window length, or the end of the session. */
void diag_close_span(void)
{
    if (s_span_n == 0) return;
    s_span_n = 0;
    const PairAcc *m = &s_pair[0][0];          // the master, before the merge
    if (m->n >= 2) {
        double len = (double)s_span_nseg / s_ref_nseg;
        double off = m->sx / m->n / sqrt(len);
        if (g_diag.drift_spans++ == 0) g_diag.off_first = off;
        g_diag.off_last = off;
        drift_add((double)s_span_ms / 3600000.0, off, m->n * len);
    }
    pairs_commit_span();
    publish_pair_stats();
}

void diag_add_window(const WindowMeas *w, int nseg, int ref_nseg)
{
    ref_check(w);
    if (nseg != s_span_nseg) diag_close_span();
    s_span_nseg = nseg;
    s_ref_nseg  = ref_nseg;
    const double *z = w->znode;
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (!w->have[i]) continue;
        /* Session mean for the node table (Z column), live on every window. */
        NodeStatus *N = &g_net.nodes[i];
        N->z_n++;
        N->z_mean += (z[i] - N->z_mean) / (double)N->z_n;
        for (int j = i; j < g_net.node_count && j < MAX_NODES; j++) {
            if (!w->have[j]) continue;
            PairAcc *p = &s_pair[i][j];
            p->sx  += z[i];        p->sy  += z[j];
            p->sxx += z[i] * z[i]; p->syy += z[j] * z[j];
            p->sxy += z[i] * z[j];
            p->n++;
        }
    }
    s_span_ms = elapsed_ms_now();
    if (++s_span_n >= DIAG_SPAN_N) diag_close_span();
}

void diag_session_begin(void)
{
    memset(&g_diag, 0, sizeof(g_diag));
    memset(s_pair, 0, sizeof(s_pair));
    memset(&s_drift, 0, sizeof(s_drift));
    s_span_n = s_span_nseg = 0;
    memset(s_ref, 0, sizeof(s_ref));
    memset(s_ref_logged, 0, sizeof(s_ref_logged));
    memset(&s_ref_sync, 0, sizeof(s_ref_sync));
    s_ref_sync_logged = false;
}
