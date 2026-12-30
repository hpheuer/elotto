/* The statistics: sigma estimators, the per-node span columns, Sync and R.
 * Pure functions of their arguments; only rank_span() reads the session's
 * weights (g_cfg.k_*). No locks, no I/O. tools/hosttest checks this file on
 * the PC against independent references: run it after every change here. */
#include <stdlib.h>
#include <math.h>
#include "stats.h"

static int dbl_cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* Sample σ (n − 1) of n values from their sum and sum of squares; 0 when
 * n < 2 or the variance is not positive. */
double sample_sigma(int n, double sum, double sumsq)
{
    if (n < 2) return 0.0;
    double pss = sumsq - sum * sum / (double)n;
    return pss > 0.0 ? sqrt(pss / (double)(n - 1)) : 0.0;
}

/* MAD×1,4826×n/(n−0,8) (= σ for Gaussian noise; the n/(n−0,8) factor removes
 * MAD's small-sample bias, n = 12: E = 0,93 σ uncorrected, 0,996 σ corrected)
 * of n finite values, sorted in place. Falls back to sample_sigma() (from
 * sum/sumsq, the same n values) when the set is too small for a median
 * (n < 5) or the MAD degenerates to 0. */
double robust_sigma(double *v, int n, double sum, double sumsq)
{
    if (v && n >= 5) {
        qsort(v, (size_t)n, sizeof(double), dbl_cmp);
        double med = (n & 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
        for (int j = 0; j < n; j++) v[j] = fabs(v[j] - med);
        qsort(v, (size_t)n, sizeof(double), dbl_cmp);
        double mad = (n & 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
        double sig = 1.4826 * mad * (double)n / ((double)n - 0.8);
        if (sig > 0.0) return sig;
    }
    return sample_sigma(n, sum, sumsq);
}

/* A per-node column over one centring span (a block, or a scoring pass):
 * Mau. Item t has the per-node values vals[idx[t]*MAX_NODES + i] and the combine mask mask[t].
 * Each node is centred on its own mean over the span (n >= 2, otherwise it
 * stays out: an uncentred per-camera offset would rank nodes), the rest
 * Stouffer-combined, and the combine divided by its own σ over the span
 * (n >= 3). out[t] = NaN where there is nothing to say.
 * robust: that σ is MAD×1,4826 (robust_sigma(), sample σ below 5 values) —
 * the scoring pass, where at 12..50 numbers a lone extreme would inflate the
 * sample σ that divides it. The pass block keeps the sample σ. */
void node_span_col(const float *vals, const int *idx, const node_mask_t *mask,
              int n, double *out, bool robust)
{
    double rv[SPAN_ROBUST_MAX];   /* robust_sigma() sorts in place: a copy */
    double m[MAX_NODES] = {0};
    int    c[MAX_NODES] = {0};
    for (int t = 0; t < n; t++) {
        const float *row = vals + (size_t)idx[t] * MAX_NODES;
        for (int i = 0; i < MAX_NODES; i++)
            if ((mask[t] & (1u << i)) && isfinite((double)row[i])) {
                m[i] += (double)row[i]; c[i]++;
            }
    }
    for (int i = 0; i < MAX_NODES; i++) if (c[i] >= 2) m[i] /= (double)c[i];
    double s = 0.0, ss = 0.0;
    int    ns = 0;
    for (int t = 0; t < n; t++) {
        const float *row = vals + (size_t)idx[t] * MAX_NODES;
        double sum = 0.0;
        int    kk  = 0;
        for (int i = 0; i < MAX_NODES; i++)
            if ((mask[t] & (1u << i)) && c[i] >= 2 && isfinite((double)row[i])) {
                sum += (double)row[i] - m[i]; kk++;
            }
        out[t] = kk ? sum / sqrt((double)kk) : NAN;
        if (kk) {
            if (ns < SPAN_ROBUST_MAX) rv[ns] = out[t];
            s += out[t]; ss += out[t] * out[t]; ns++;
        }
    }
    double sd = 0.0;
    if (ns >= 3)
        sd = (robust && ns <= SPAN_ROBUST_MAX) ? robust_sigma(rv, ns, s, ss)
                                               : sample_sigma(ns, s, ss);
    for (int t = 0; t < n; t++)
        out[t] = (sd > 0.0 && isfinite(out[t])) ? out[t] / sd : NAN;
}

/* Δn — node agreement POOLED over every per-node channel (Z, Mau, Ser, Disp,
 * Byt) over one centring span. Per channel each node is centred on its own
 * span mean and divided by its own span σ (÷ n, n >= 3, else it stays out of
 * that channel); per item the squared deviations from the nodes' mean are summed
 * over the channels:  Δn² = Σ_c Σ_i (u_ic − ū_c)² / df,  df = Σ_c (k_c − 1).
 * With independent cameras df·Δn² is χ² with df degrees of freedom, Δn ≈ 1.
 * 10 nodes, 5 channels → df = 45, null σ of Δn ≈ 1/√(2·45) ≈ 0,105.
 * out[t] = NaN and df_out[t] = 0 where no channel has two scaled nodes. */
void node_span_agree(const float *const cols[AGREE_COLS], const int *idx,
                     const node_mask_t *mask, int n,
                     double *out, int *df_out)
{
    for (int t = 0; t < n; t++) { out[t] = 0.0; df_out[t] = 0; }
    for (int c = 0; c < AGREE_COLS; c++) {
        const float *vals = cols[c];
        if (!vals) continue;
        double s[MAX_NODES] = {0}, ss[MAX_NODES] = {0};
        int    cn[MAX_NODES] = {0};
        for (int t = 0; t < n; t++) {
            const float *row = vals + (size_t)idx[t] * MAX_NODES;
            for (int i = 0; i < MAX_NODES; i++)
                if ((mask[t] & (1u << i)) && isfinite((double)row[i])) {
                    double v = (double)row[i];
                    s[i] += v; ss[i] += v * v; cn[i]++;
                }
        }
        double m[MAX_NODES], sd[MAX_NODES];
        for (int i = 0; i < MAX_NODES; i++) {
            m[i] = sd[i] = 0.0;
            if (cn[i] < 3) continue;
            m[i] = s[i] / cn[i];
            /* ÷ n, not n − 1: the σ is taken over the same n values it then
             * scales, so Σ u² over the span is n − 1 with the sample σ and
             * E[u²] = (n−1)/n — Δn would read ≈ 0,93 at n = 7 with nothing
             * there. With ÷ n, E[u²] = 1 for every n (the n/(n−1) correction). */
            double v = (ss[i] - cn[i] * m[i] * m[i]) / cn[i];
            if (v > 0.0) sd[i] = sqrt(v);
        }
        for (int t = 0; t < n; t++) {
            const float *row = vals + (size_t)idx[t] * MAX_NODES;
            double u[MAX_NODES], um = 0.0;
            int    ku = 0;
            for (int i = 0; i < MAX_NODES; i++)
                if ((mask[t] & (1u << i)) && sd[i] > 0.0 && isfinite((double)row[i])) {
                    u[ku] = ((double)row[i] - m[i]) / sd[i];
                    um += u[ku++];
                }
            if (ku < 2) continue;
            um /= ku;
            for (int q = 0; q < ku; q++) out[t] += (u[q] - um) * (u[q] - um);
            df_out[t] += ku - 1;
        }
    }
    for (int t = 0; t < n; t++)
        out[t] = df_out[t] > 0 ? sqrt(out[t] / df_out[t]) : NAN;
}

/* The product sum c of window_sync() as a N(0,1) z under independent cameras.
 * With independent N(0,1) slot z, a slot of k nodes gives
 * ½((Σz)² − Σz²) = ½((k−1)·χ²₁ − χ²_{k−1}): a quadratic form with one weight
 * (k−1)/2 and k−1 weights −½, so c is right-skewed (skew 0,75 at 10 nodes ×
 * 10 slots), bounded far less on the − side than on the +. Squared with its
 * sign in R that skew would make + Sync outweigh every other channel; the
 * other channels are normal. The map is the saddlepoint r* of that exact
 * null (Barndorff-Nielsen): K(s) = −½ Σ_t [ln(1 − m_t s) + m_t ln(1 + s)],
 * m_t = k_t − 1, K'(ŝ) = c, ŵ = sign(ŝ)√(2(ŝc − K(ŝ))), û = ŝ√K''(ŝ),
 * z = ŵ + ln(û/ŵ)/ŵ. Mapped z: skew ≈ 0, σ ≈ 1. Monotone in c, no
 * clamp: an extreme stays an extreme. At 10 nodes × 10 slots c/√450 = +7,84
 * is z ≈ +4,72, c/√450 = +3,00 is +2,40, c/√450 = −2,40 is −3,38. */
static double sync_rstar(double c, const int *m, int nt)
{
    int mmax = 0;
    double k2 = 0.0, k3 = 0.0;   /* cumulants κ₂, κ₃ of c */
    for (int t = 0; t < nt; t++) {
        double q = (double)m[t];
        if (m[t] > mmax) mmax = m[t];
        k2 += 0.5 * q * (q + 1.0);
        k3 += q * (q + 1.0) * (q - 1.0);
    }
    if (mmax < 1 || !(k2 > 0.0) || !isfinite(c)) return NAN;
    /* Near the mean r* is 0/0: its limit, c/σ + skew/6. */
    const double centre = c / sqrt(k2) + k3 / (6.0 * k2 * sqrt(k2));
    if (fabs(c) < 1e-6 * sqrt(k2)) return centre;
    /* Solve K'(s) = c on (−1, 1/mmax); K' rises monotonically from −∞ to +∞.
     * Newton, falling back to bisection when a step leaves the bracket. */
    double lo = -1.0, hi = 1.0 / (double)mmax, s = 0.0;
    double K = 0.0, K2 = 0.0;
    for (int it = 0; it < 200; it++) {
        double K1 = 0.0;
        K = 0.0; K2 = 0.0;
        for (int t = 0; t < nt; t++) {
            double q = (double)m[t], a = 1.0 - q * s, b = 1.0 + s;
            K  += -0.5 * (log(a) + q * log(b));
            K1 +=  0.5 * (q / a - q / b);
            K2 +=  0.5 * (q * q / (a * a) + q / (b * b));
        }
        double f = K1 - c;
        if (f > 0.0) hi = s; else lo = s;
        double sn = s - f / K2;
        if (!(sn > lo && sn < hi)) sn = 0.5 * (lo + hi);
        if (fabs(sn - s) < 1e-14 * (1.0 + fabs(s))) break;
        s = sn;
    }
    double w2 = 2.0 * (s * c - K);
    double w  = copysign(sqrt(w2 > 0.0 ? w2 : 0.0), s);
    double u  = s * sqrt(K2);
    if (fabs(w) < 1e-4 || !(u / w > 0.0)) return centre;
    return w + log(u / w) / w;
}

/* The cameras' synchrony inside one window: per time slot the products of
 * every two combined nodes' slot z, (Σz)² − Σz² over 2, summed over the
 * slots, then mapped to a N(0,1) z for independent cameras (sync_rstar()).
 * Products only, never a node's own square: a camera's own dispersion is
 * Disp and must not read as agreement. NaN without two slots that hold a pair.
 * A slot z is against its window's own bias, so the nt slots of a node span
 * nt − 1 dimensions and c has the null of nt − 1 independent slots: one term
 * less, the one of the slot with the fewest nodes. Exact for equal, disjoint,
 * full slots; the split of a pair over two slots leaves a small rest.
 * ⚠ The null assumes unit-variance slot z; the block centring and σ that
 * follow (center_block(), sync_scale()) absorb a scale off 1. */
double window_sync(float sl[][EL_SLOTS], node_mask_t mask)
{
    double c = 0.0;
    int    m[EL_SLOTS], nt = 0, lo = 0;
    for (int t = 0; t < EL_SLOTS; t++) {
        double s = 0.0, ss = 0.0;
        int    k = 0;
        for (int i = 0; i < MAX_NODES; i++) {
            if (!(mask & (1u << i)) || !isfinite((double)sl[i][t])) continue;
            s += (double)sl[i][t]; ss += (double)sl[i][t] * (double)sl[i][t]; k++;
        }
        if (k < 2) continue;
        c += 0.5 * (s * s - ss);
        m[nt] = k - 1;
        if (m[nt] < m[lo]) lo = nt;
        nt++;
    }
    if (nt < 2) return NAN;
    m[lo] = m[--nt];
    return sync_rstar(c, m, nt);
}

/* Weight as used by R: NaN and anything outside (0, 1] becomes 0 (off)
 * or 1 (full). The /start parser already refuses values outside 0..1. */
static float rank_w01(double w)
{
    if (!(w > 0.0)) return 0.0f;
    return w > 1.0 ? 1.0f : (float)w;
}

/* One value against the OTHER n − 1 values of its span, as a N(0,1) z.
 * e = value − mean and ss = Σe², both over all n values: the leave-one-out t
 * follows from them exactly, t² = e²(n−2) / (ss(1−1/n) − e²), n − 2 degrees
 * of freedom, then Wallace's map from t to z. The value never enters its own
 * mean or σ, so an extreme one does not shrink itself: no (n−1)/√n bound.
 * The floor under the denominator only keeps a constant rest finite. */
static float loo_z(float e, float ss, int n)
{
    float df  = (float)(n - 2);
    float den = ss * (1.0f - 1.0f / (float)n) - e * e;
    if (den < 1e-6f * ss) den = 1e-6f * ss;
    float z = sqrtf(df * log1pf(e * e / den)) * (8.0f * df + 1.0f) / (8.0f * df + 3.0f);
    return e < 0.0f ? -z : z;
}

/* Mean and σ of Q = (1−λ)·Σa² + λ·(Σa)² over k independent nodes, a = u for a
 * two-sided channel, a = max(0, u) for a one-sided one (u ~ N(0,1)).
 * Q = Σa² + 2λ·Σ_{i<j} a_i a_j, so both moments are exact. */
static void rank_q_null(int k, float lam, bool one_sided, float *mean, float *sd)
{
    double n = k, l = lam, pr = n * (n - 1.0);
    if (!one_sided) {
        *mean = (float)n;
        *sd   = (float)sqrt(2.0 * n + 2.0 * l * l * pr);
        return;
    }
    const double p2 = 1.0 / (2.0 * M_PI);                     /* E[a]² */
    double vp = 0.5 * pr * (0.25 - p2 * p2) + pr * (n - 2.0) * p2 * (0.5 - p2);
    *mean = (float)(0.5 * n + l * pr * p2);
    *sd   = (float)sqrt(1.25 * n + 4.0 * l * l * vp + 6.0 * l * pr * p2);
}

/* R — the ranking key of every item of one centring span (a block, or a
 * scoring pass).
 *
 *   u   = a node's value against its own OTHER values of the span (loo_z())
 *   Q   = (1−λ)·Σu² + λ·(Σu)² over the k combined nodes, per channel
 *   q   = (Q − mean)/σ of Q for k independent nodes (rank_q_null())
 *   R   = (Σ_c w_c·q_c + w_sync·Sync) / √(Σ w²) over the channels present
 *
 * Σu² is how unusual the nodes are one by one, (Σu)² grows only when they
 * deviate the SAME way; λ = g_cfg.lam weighs agreement. λ 0,5, ten nodes:
 * all at +1 → Q 55, q +5,58; one node at 3,16 → Q 10, q 0; five at +1 and
 * five at −1 → Q 5, q −0,62; all at 0 → q −1,24.
 * ⛔ Mau counts only −, Disp and Byt only + (the low-entropy side), per NODE:
 * the other side is 0. Z and Ser count either sign.
 * R is signed and never clamped: 0 is an ordinary item, there is no tie group.
 * cols = Z, Mau, Ser, Disp, Byt (as node_span_agree()); sync = one raw value
 * per item or NULL. A node with fewer than 4 values in the span stays out.
 * NaN where no weighted channel has a value.
 * Single precision on purpose: the FPU has no double, and the open block is
 * re-ranked every LIVE_RANK_MS. */
void rank_span(const float *const cols[AGREE_COLS], const float *sync,
               const int *idx, const node_mask_t *mask, int n, float *out)
{
    static const int side[AGREE_COLS] = { 0, -1, 0, 1, 1 };
    const float w[AGREE_COLS] = { rank_w01(g_cfg.k_z),    rank_w01(g_cfg.k_mau),
                                  rank_w01(g_cfg.k_ser),  rank_w01(g_cfg.k_disp),
                                  rank_w01(g_cfg.k_byt) };
    const float wy = rank_w01(g_cfg.k_sync), lam = rank_w01(g_cfg.lam);
    float m[AGREE_COLS + 1][MAX_NODES], ss[AGREE_COLS + 1][MAX_NODES];
    int   cn[AGREE_COLS + 1][MAX_NODES];
    float qm[2][MAX_NODES + 1], qs[2][MAX_NODES + 1];
    for (int k = 1; k <= MAX_NODES; k++) {
        rank_q_null(k, lam, false, &qm[0][k], &qs[0][k]);
        rank_q_null(k, lam, true,  &qm[1][k], &qs[1][k]);
    }
    /* Sums in double: a raw value carries its node's offset, up to ~100 σ. */
    for (int c = 0; c <= AGREE_COLS; c++) {
        const bool   sy = c == AGREE_COLS;      /* Sync: one series, "node" 0 */
        const float *v  = sy ? sync : cols[c];
        for (int i = 0; i < (sy ? 1 : MAX_NODES); i++) {
            double s = 0.0, q = 0.0;
            int    k = 0;
            cn[c][i] = 0;
            if (!v || !((sy ? wy : w[c]) > 0.0f)) continue;
            #define VAL(t) (sy ? v[idx[t]] : v[(size_t)idx[t] * MAX_NODES + i])
            #define HAS(t) ((sy || (mask[t] & (1u << i))) && isfinite(VAL(t)))
            for (int t = 0; t < n; t++) if (HAS(t)) { s += (double)VAL(t); k++; }
            if (k < 4) continue;
            const float mu = (float)(s / k);
            for (int t = 0; t < n; t++)
                if (HAS(t)) { float e = VAL(t) - mu; q += (double)(e * e); }
            if (!(q > 1e-12)) continue;         /* a constant series has no σ */
            m[c][i] = mu; ss[c][i] = (float)q; cn[c][i] = k;
            #undef HAS
            #undef VAL
        }
    }
    for (int t = 0; t < n; t++) {
        float r = 0.0f, w2 = 0.0f;
        for (int c = 0; c < AGREE_COLS; c++) {
            float s1 = 0.0f, s2 = 0.0f;
            int   k  = 0;
            if (!cols[c] || !(w[c] > 0.0f)) continue;
            const float *row = cols[c] + (size_t)idx[t] * MAX_NODES;
            for (int i = 0; i < MAX_NODES; i++) {
                if (!cn[c][i] || !(mask[t] & (1u << i)) || !isfinite(row[i])) continue;
                float u = loo_z(row[i] - m[c][i], ss[c][i], cn[c][i]);
                k++;
                if (side[c] && u * (float)side[c] <= 0.0f) continue;
                s1 += u; s2 += u * u;
            }
            if (!k) continue;
            const int o = side[c] != 0;
            r  += w[c] * ((1.0f - lam) * s2 + lam * s1 * s1 - qm[o][k]) / qs[o][k];
            w2 += w[c] * w[c];
        }
        if (cn[AGREE_COLS][0] && isfinite(sync[idx[t]])) {
            r  += wy * loo_z(sync[idx[t]] - m[AGREE_COLS][0], ss[AGREE_COLS][0],
                             cn[AGREE_COLS][0]);
            w2 += wy * wy;
        }
        out[t] = w2 > 0.0f ? r / sqrtf(w2) : NAN;
    }
}

/* Sync over one scoring pass, in place: centred on the pass mean and divided
 * by the pass's own MAD span σ (robust_sigma(), sample σ below 5 values; NaN
 * below 3 finite values) — the MAD rule the other scoring channels use
 * (node_span_col(…, robust)), so a lone extreme does not mask itself. */
void sync_scale(double *v, int n)
{
    double s = 0.0, ss = 0.0;
    double rv[SPAN_ROBUST_MAX];   /* robust_sigma() sorts in place: a copy */
    int    ns = 0;
    for (int t = 0; t < n; t++)
        if (isfinite(v[t])) {
            s += v[t]; ss += v[t] * v[t];
            if (ns < SPAN_ROBUST_MAX) rv[ns] = v[t];
            ns++;
        }
    double mu = ns ? s / ns : 0.0;
    double sd = ns >= 3 && ns <= SPAN_ROBUST_MAX ? robust_sigma(rv, ns, s, ss)
              : ns >= 3                          ? sample_sigma(ns, s, ss)
              :                                    0.0;
    for (int t = 0; t < n; t++)
        v[t] = (sd > 0.0 && isfinite(v[t])) ? (v[t] - mu) / sd : NAN;
}
