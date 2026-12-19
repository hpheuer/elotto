/* The statistics: sigma estimators, the per-node span columns, Sync and Z*.
 * Pure functions of their arguments; only zstar_combine() reads the session's
 * weights (g_status.k_*). No locks, no I/O. tools/hosttest checks this file on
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
 * sign in Z* that skew would make + Sync outweigh every other channel; the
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
 * Disp and must not read as agreement. NaN without a pair.
 * ⚠ The null assumes unit-variance slot z; the block centring and σ that
 * follow (center_block(), sync_scale()) absorb a scale off 1. */
double window_sync(float sl[][EL_SLOTS], node_mask_t mask)
{
    double c = 0.0;
    int    m[EL_SLOTS], nt = 0;
    for (int t = 0; t < EL_SLOTS; t++) {
        double s = 0.0, ss = 0.0;
        int    k = 0;
        for (int i = 0; i < MAX_NODES; i++) {
            if (!(mask & (1u << i)) || !isfinite((double)sl[i][t])) continue;
            s += (double)sl[i][t]; ss += (double)sl[i][t] * (double)sl[i][t]; k++;
        }
        if (k < 2) continue;
        c += 0.5 * (s * s - ss);
        m[nt++] = k - 1;
    }
    return nt > 0 ? sync_rstar(c, m, nt) : NAN;
}

/* Weight as used by Z*: NaN and anything outside (0, 1] becomes 0 (off)
 * or 1 (full). The /start parser already refuses values outside 0..1. */
static double zstar_w01(double w)
{
    if (!(w > 0.0)) return 0.0;
    return w > 1.0 ? 1.0 : w;
}

/* Standard normal quantile Φ⁻¹(p), 0 < p < 1 (Acklam, |rel. error| < 1,2e-9). */
static double norm_quantile(double p)
{
    static const double a[6] = { -3.969683028665376e+01, 2.209460984245205e+02,
        -2.759285104469687e+02, 1.383577518672690e+02, -3.066479806614716e+01,
         2.506628277459239e+00 };
    static const double b[5] = { -5.447609879822406e+01, 1.615858368580409e+02,
        -1.556989798598866e+02, 6.680131188771972e+01, -1.328068155288572e+01 };
    static const double c[6] = { -7.784894002430293e-03, -3.223964580411365e-01,
        -2.400758277161838e+00, -2.549732539343734e+00, 4.374664141464968e+00,
         2.938163982698783e+00 };
    static const double d[4] = { 7.784695709041462e-03, 3.224671290700398e-01,
         2.445134137142996e+00, 3.754408661907416e+00 };
    const double plow = 0.02425;
    if (p < plow) {
        double q = sqrt(-2.0 * log(p));
        return (((((c[0]*q + c[1])*q + c[2])*q + c[3])*q + c[4])*q + c[5]) /
               ((((d[0]*q + d[1])*q + d[2])*q + d[3])*q + 1.0);
    }
    if (p > 1.0 - plow) {
        double q = sqrt(-2.0 * log(1.0 - p));
        return -(((((c[0]*q + c[1])*q + c[2])*q + c[3])*q + c[4])*q + c[5]) /
                ((((d[0]*q + d[1])*q + d[2])*q + d[3])*q + 1.0);
    }
    double q = p - 0.5, r = q * q;
    return (((((a[0]*r + a[1])*r + a[2])*r + a[3])*r + a[4])*r + a[5]) * q /
           (((((b[0]*r + b[1])*r + b[2])*r + b[3])*r + b[4])*r + 1.0);
}

/* Δn as a z, its degrees of freedom counted (node_span_agree(): df =
 * Σ over the channels of nodes − 1). With independent cameras df·Δn² is χ²
 * with df degrees of freedom. p = its LOWER tail, z_Δ = Φ⁻¹(1 − p): + = the
 * cameras agreed more closely than independent cameras would, − = they
 * disagreed more. N(0,1) under independence for every df.
 * df = 45 (10 nodes, 5 channels), Δn = 0,8 → 28,8, p ≈ 0,03, z_Δ ≈ +1,9.
 * Clamped to ±DN_Z_CAP: Δn = 0 would otherwise be infinite. NaN = no Δn. */
#define DN_Z_CAP 5.0
double dn_z(double nsd, int dfi)
{
    if (!isfinite(nsd) || nsd < 0.0 || dfi < 1) return NAN;
    double df = (double)dfi;
    double x  = df * nsd * nsd;
    if (!(x > 0.0)) return DN_Z_CAP;
    if (x > df + 10.0 * sqrt(2.0 * df) + 15.0) return -DN_Z_CAP;
    /* Regularised lower incomplete gamma P(df/2, x/2), power series. */
    double a = 0.5 * df, h = 0.5 * x;
    double t = 1.0, s = 1.0;
    for (int n = 1; n < 400; n++) {
        t *= h / (a + (double)n);
        s += t;
        if (t < 1e-12 * s) break;
    }
    double p = exp(a * log(h) - h - lgamma(a + 1.0)) * s;
    if (!(p > 0.0)) return DN_Z_CAP;
    if (p >= 1.0)   return -DN_Z_CAP;
    double z = -norm_quantile(p);
    if (z >  DN_Z_CAP) z =  DN_Z_CAP;
    if (z < -DN_Z_CAP) z = -DN_Z_CAP;
    return z;
}

/* Z* = √max(0, (γ·Z/σ_z)² + (β·min(0,Mau))² + (ε·Ser)² + (ζ·max(0,Disp))² + (η·max(0,Byt))²
 *              ± (α·z_Δ)² ± (κ·Sync)²),   ± = the sign of z_Δ / Sync
 *
 * γ α β ε ζ η κ are g_status.k_z / k_dn / k_mau / k_ser / k_disp / k_byt /
 * k_sync, each 0..1; 0 drops that channel. Every channel is in σ of its own
 * block (z_Δ: a N(0,1) z, dn_z()), so a 3 weighs the same in any channel and
 * the squares add: one channel at 4 is 4, two at 3 are 4,24.
 * ⛔ Unusual means the cameras saw something TOGETHER. z_Δ > 0 (they agreed)
 * and Sync > 0 (they moved together) raise Z*; z_Δ < 0 (they contradicted)
 * and Sync < 0 (they moved against each other) LOWER it, down to 0:
 * Mau 4 with z_Δ −3 is √(16 − 9) = 2,65; a lone camera glitch at z_Δ −5
 * takes Z* to 0 unless the other channels exceed 5. Mau counts only − (more
 * compressible), Byt only + (more uneven bytes), Disp only + (ones-rate
 * wandered more): the low-entropy side; Z and Ser count either sign. A
 * missing channel (NaN) adds nothing. Z* ≥ 0 — the sign of each channel stays
 * in its own column.
 * ⛔ Nothing here truncates an extreme; only z_Δ stops at DN_Z_CAP.
 * ⚠ In the pass every channel arrives divided by the SAMPLE σ of its block
 * (Z/σ_z, node_span_col(), center_block()), so |value| ≤ (n−1)/√n there. In
 * the scoring every channel — Z/σ_z, Mau, Ser, Disp, Byt and Sync
 * (sync_scale()) — is divided by the MAD span σ and has no such bound. */
double zstar_combine(double zr, double zd, double mau, double ser,
                     double disp, double byt, double sync)
{
    const double w[7] = { zstar_w01(g_status.k_z),   zstar_w01(g_status.k_dn),
                          zstar_w01(g_status.k_mau), zstar_w01(g_status.k_ser),
                          zstar_w01(g_status.k_disp), zstar_w01(g_status.k_byt),
                          zstar_w01(g_status.k_sync) };
    const double v[7] = { zr, zd, mau, ser, disp, byt, sync };
    double s2 = 0.0;
    for (int c = 0; c < 7; c++) {
        if (!(w[c] > 0.0) || !isfinite(v[c])) continue;
        /* Mau (c = 2) counts only −, Disp (c = 4) and Byt (c = 5) only +. */
        if ((c == 2 && v[c] >= 0.0) || ((c == 4 || c == 5) && v[c] <= 0.0)) continue;
        double t = w[c] * v[c];
        /* z_Δ (c = 1) and Sync (c = 6): disagreement subtracts. */
        s2 += ((c == 1 || c == 6) && t < 0.0) ? -t * t : t * t;
    }
    return s2 > 0.0 ? sqrt(s2) : 0.0;
}

/* One item or one scoring pass of a number. dfdn = Δn's degrees of freedom.
 * No σ_z (a block without σ) → 0, never a fallback. */
double zstar_of(double z, double sz, double nsd, int dfdn, double mau,
                double ser, double disp, double byt, double sync)
{
    if (!(sz > 0.0) || !isfinite(z)) return 0.0;
    return zstar_combine(z / sz, dn_z(nsd, dfdn), mau, ser, disp, byt, sync);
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
