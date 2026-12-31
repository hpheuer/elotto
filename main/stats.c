/* The statistics: sigma, Sync, and R with every column of one window.
 * Pure functions of their arguments; only rank_window() reads the session's
 * weights (g_cfg.k_*). No locks, no I/O. tools/hosttest checks this file on
 * the PC against independent references: run it after every change here. */
#include <math.h>
#include "stats.h"

/* Sample σ (n − 1) of n values from their sum and sum of squares; 0 when
 * n < 2 or the variance is not positive. */
double sample_sigma(int n, double sum, double sumsq)
{
    if (n < 2) return 0.0;
    double pss = sumsq - sum * sum / (double)n;
    return pss > 0.0 ? sqrt(pss / (double)(n - 1)) : 0.0;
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
        if (fabs(f) <= 1e-11 * (1.0 + fabs(c)) || hi - lo <= 1e-15 * (1.0 + fabs(s))) break;
        double sn = s - f / K2;
        if (!(sn > lo && sn < hi) || fabs(sn - s) <= 1e-14 * (1.0 + fabs(s)))
            sn = 0.5 * (lo + hi);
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
 * ⚠ The null assumes unit-variance slot z: the array check of the nodes
 * (ref_check(), diag.c) does not see a slot scale off 1. */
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
static double rank_w01(double w)
{
    if (!(w > 0.0) || !isfinite(w)) return 0.0;
    return w > 1.0 ? 1.0 : w;
}

/* The window σ of a node (,wsig=, 1 under chance) as a N(0,1) z.
 * A sample variance s² over `pieces` mini-runs follows χ²_{df}/df with
 * df = pieces − 1; Wilson–Hilferty maps it to near-exact N(0,1) for any df.
 * 5595 pieces (0,6 s): wsig 1,0095 is +1,00. */
float disp_u(float wsig, float pieces)
{
    if (!(pieces > 1.0f) || !isfinite(pieces) || !(wsig >= 0.0f) || !isfinite(wsig)) return NAN;
    double inv9df = 2.0 / (9.0 * (double)(pieces - 1.0f));
    double r = (double)wsig * (double)wsig;
    return (float)((cbrt(r) - (1.0 - inv9df)) / sqrt(inv9df));
}

/* Barndorff-Nielsen saddlepoint r* for two-sided Q = (1−lam)·Σu² + lam·(Σu)²
 * over k independent N(0,1) nodes. The matrix (1−lam)I + lam·11ᵀ has exact
 * eigenvalues a1 = 1 + (k−1)·lam (mult 1) and a2 = 1 − lam (mult k−1), so
 * K(s) = −½[ln(1 − 2·a1·s) + (k−1)·ln(1 − 2·a2·s)]. Strictly monotone,
 * unbounded, mean ≈ 0, σ ≈ 1, skew ≈ 0 across all k and lam. */
static double q_two_rstar(double Q, int k, float lam)
{
    if (k < 1 || !isfinite(Q)) return NAN;
    double l  = (double)lam;
    double a1 = 1.0 + (double)(k - 1) * l;
    double a2 = 1.0 - l;
    double m2 = (double)(k - 1);
    double k1 = a1 + m2 * a2;
    double k2 = 2.0 * (a1 * a1 + m2 * a2 * a2);
    double k3 = 8.0 * (a1 * a1 * a1 + m2 * a2 * a2 * a2);
    double sd = sqrt(k2);
    /* Near the mean r* is 0/0: its limit is (Q − κ₁)/σ + κ₃/(6·κ₂·σ) = +γ₁/6. */
    double centre = (Q - k1) / sd + k3 / (6.0 * k2 * sd);
    if (fabs(Q - k1) < 1e-6 * sd) return centre;
    if (Q < 1e-9) Q = 1e-9;
    double amax = a1 > a2 ? a1 : a2;
    double hi = 0.5 / amax;
    double lo = -1.0;
    for (int it = 0; it < 200; it++) {
        double K1 = a1 / (1.0 - 2.0 * a1 * lo) +
                    (m2 > 0.0 ? m2 * a2 / (1.0 - 2.0 * a2 * lo) : 0.0);
        if (K1 < Q) break;
        lo *= 2.0;
    }
    double s = 0.0, K = 0.0, K2 = 0.0;
    for (int it = 0; it < 120; it++) {
        double d1 = 1.0 - 2.0 * a1 * s;
        K  = -0.5 * log(d1);
        double K1 = a1 / d1;
        K2 = 2.0 * a1 * a1 / (d1 * d1);
        if (m2 > 0.0) {
            double d2 = 1.0 - 2.0 * a2 * s;
            K  += -0.5 * m2 * log(d2);
            K1 += m2 * a2 / d2;
            K2 += 2.0 * m2 * a2 * a2 / (d2 * d2);
        }
        double f = K1 - Q;
        if (f > 0.0) hi = s; else lo = s;
        if (fabs(f) <= 1e-11 * (1.0 + Q) || hi - lo <= 1e-15 * (1.0 + fabs(s))) break;
        double sn = s - f / K2;
        if (!(sn > lo && sn < hi) || fabs(sn - s) <= 1e-14 * (1.0 + fabs(s)))
            sn = 0.5 * (lo + hi);
        s = sn;
    }
    double w2 = 2.0 * (s * Q - K);
    double w  = copysign(sqrt(w2 > 0.0 ? w2 : 0.0), s);
    double u  = s * sqrt(K2);
    if (fabs(w) < 1e-4 || !(u / w > 0.0)) return centre;
    return w + log(u / w) / w;
}

/* Moment-matched Gamma Wilson–Hilferty normalisation of one-sided Q >= 0
 * (a = max(0, u)) using the exact mean and sd from rank_q_null(). Removes
 * the strong right skew so channels and varying k compare on one N(0,1) scale. */
static double q_one_wh(double Q, float mean, float sd)
{
    double mu = (double)mean, s = (double)sd;
    if (!(mu > 0.0) || !(s > 0.0) || !isfinite(Q)) return NAN;
    double inv9a = (s * s) / (9.0 * mu * mu);
    double x = (Q > 0.0 ? Q : 0.0) / mu;
    return (cbrt(x) - (1.0 - inv9a)) / sqrt(inv9a);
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

/* R and every column of ONE window, from that window alone: no other
 * measurement, no block, round or pass enters.
 *
 *   u   = a node's value of a channel, N(0,1) under chance (WindowMeas.u)
 *   Q   = (1−λ)·Σa² + λ·(Σa)² over the k combined nodes, per channel
 *   q   = N(0,1) transform of Q under chance: exact saddlepoint r* (q_two_rstar)
 *         for two-sided channels (Z, Disp), moment-matched Gamma Wilson–Hilferty
 *         (q_one_wh) for one-sided channels (Mau, Ser, Byt)
 *   R   = (Σ_c w_c·q_c + w_sync·Sync) / √(Σ w²) over the channels present
 *
 * Σa² is how unusual the nodes are one by one, (Σa)² grows only when they
 * deviate the SAME way; λ = g_cfg.lam weighs agreement.
 * ⛔ Mau counts only − (more compressible, bias-conditioned), Ser only +
 * (non-cancelling χ²₄ of lags 1..4), Byt only + (uneven bytes); Z and Disp
 * count either sign (bursty over-dispersion and overly regular under-dispersion
 * both reduce entropy).
 * R is signed and never clamped: 0 is an ordinary item, there is no tie group.
 * NaN where no weighted channel has a value.
 *
 * Columns Mau, Ser, Disp, Byt: Σu/√k. Sync: `sync` as it is.
 * Δn, the node agreement pooled over the five channels:
 *   Δn² = Σ_c Σ_i (u_ic − ū_c)² / df,  df = Σ_c (k_c − 1);
 * ≈ 1 for independent nodes, null σ ≈ 1/√(2·45) ≈ 0,105 at ten of them.
 * NaN = no node reported the channel (Δn: fewer than two).
 * ⚠ The reference is chance itself. A camera with a constant offset or a σ
 * off 1 in a channel would rank its windows by it: ref_check() reports one. */
void rank_window(float u[AGREE_COLS][MAX_NODES], node_mask_t mask, double sync,
                 RunResult *r)
{
    static const int side[AGREE_COLS] = { 0, -1, 1, 0, 1 };
    const double w[AGREE_COLS] = { rank_w01(g_cfg.k_z),    rank_w01(g_cfg.k_mau),
                                   rank_w01(g_cfg.k_ser),  rank_w01(g_cfg.k_disp),
                                   rank_w01(g_cfg.k_byt) };
    const double wy = rank_w01(g_cfg.k_sync);
    const float  lam = (float)rank_w01(g_cfg.lam);
    /* Scale weights by their max so even tiny positive weights (e.g. 1e-25)
     * never underflow w*w to 0. */
    double wmax = wy;
    for (int c = 0; c < AGREE_COLS; c++) if (w[c] > wmax) wmax = w[c];
    double col[AGREE_COLS], q = 0.0, w2 = 0.0, dev = 0.0;
    int    df = 0;
    for (int c = 0; c < AGREE_COLS; c++) {
        double s = 0.0, ss = 0.0;       /* both sides: column and Δn */
        double s1 = 0.0, s2 = 0.0;      /* the side that counts in R */
        int    k = 0;
        for (int i = 0; i < MAX_NODES; i++) {
            float vf = u[c][i];
            if (!(mask & (1u << i)) || !isfinite(vf)) continue;
            double v = (double)vf;
            k++;
            s += v; ss += v * v;
            if (side[c] && v * (double)side[c] <= 0.0) continue;
            s1 += v; s2 += v * v;
        }
        col[c] = k ? s / sqrt((double)k) : NAN;
        if (!k) continue;
        double d = ss - s * s / (double)k;
        if (d > 0.0) dev += d;
        df += k - 1;
        if (!(w[c] > 0.0) || !(wmax > 0.0)) continue;
        double Q = (1.0 - (double)lam) * s2 + (double)lam * s1 * s1;
        double qc;
        if (side[c] == 0) {
            qc = q_two_rstar(Q, k, lam);
        } else {
            float mean, sd;
            rank_q_null(k, lam, true, &mean, &sd);
            qc = q_one_wh(Q, mean, sd);
        }
        if (isfinite(qc)) {
            double ws = w[c] / wmax;
            q  += ws * qc;
            w2 += ws * ws;
        }
    }
    if (!mask) sync = NAN;
    if (wy > 0.0 && wmax > 0.0 && isfinite(sync)) {
        double ws = wy / wmax;
        q  += ws * sync;
        w2 += ws * ws;
    }
    r->key     = w2 > 0.0 ? (float)(q / sqrt(w2)) : NAN;
    r->node_sd = df > 0 ? (float)sqrt(dev > 0.0 ? dev / (double)df : 0.0) : NAN;
    r->mau     = (float)col[1];
    r->disp    = (float)col[3];
    run_ser_set(r, col[2]);
    run_byt_set(r, col[4]);
    run_sync_set(r, sync);
}
