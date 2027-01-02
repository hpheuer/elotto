#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "start_params.h"

/* Longest value any /start parameter can legally carry. The walker refuses a
 * longer raw span, so the decoded buffer below cannot overflow: `%xx` only
 * ever shrinks. A truncated value must never read as "key absent". */
#define START_VAL_MAX 31

/* Where a refusal puts its reason. */
typedef struct { char *buf; size_t cap; } StartErr;

/* Always false, so a check can return it. */
static bool start_refuse(StartErr *e, const char *msg)
{
    snprintf(e->buf, e->cap, "%s", msg);
    return false;
}

static bool parse_int_all(const char *s, int *out)
{
    if (!s || !*s) return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0') return false;
    if (v < (long)INT32_MIN || v > (long)INT32_MAX) return false;
    *out = (int)v;
    return true;
}

/* strtod() also takes "nan" and "inf"; neither is a parameter value, and a NaN
 * passes a `v < lo || v > hi` range check. */
static bool parse_double_all(const char *s, double *out)
{
    if (!s || !*s) return false;
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s || *end != '\0' || !isfinite(v)) return false;
    *out = v;
    return true;
}

/* Exactly "0" or "1". */
static bool parse_bit_all(const char *s, bool *out)
{
    if (!s || (s[0] != '0' && s[0] != '1') || s[1] != '\0') return false;
    *out = (s[0] == '1');
    return true;
}

static bool start_key_eq(const char *k, size_t n, const char *lit)
{
    return strlen(lit) == n && memcmp(k, lit, n) == 0;
}

/* Parse callbacks: false = refused, the reason is in *e. */
static bool start_parse_mode(const char *val, StartReq *r, StartErr *e)
{
    bool six;
    if (!parse_bit_all(val, &six)) {
        start_refuse(e, "mode= must be 0 (Eurojackpot) or 1 (6 of 49)");
        return false;
    }
    r->mode = six ? MODE_LOTTO_649 : MODE_EUROJACKPOT;
    return true;
}
static bool start_parse_run(const char *val, StartReq *r, StartErr *e)
{
    double rs;
    if (!parse_double_all(val, &rs) || !(rs >= RUN_S_MIN && rs <= RUN_S_MAX)) {
        start_refuse(e, "run= must be between " EL_STR(RUN_S_MIN) " and "
                     EL_STR(RUN_S_MAX) " seconds");
        return false;
    }
    r->run_ms = (int)(rs * 1000.0 + 0.5);
    return true;
}
static bool start_parse_srun(const char *val, StartReq *r, StartErr *e)
{
    double rs;
    if (!parse_double_all(val, &rs) || !(rs >= RUN_S_MIN && rs <= RUN_S_MAX)) {
        start_refuse(e, "srun= must be between " EL_STR(RUN_S_MIN) " and "
                     EL_STR(RUN_S_MAX) " seconds");
        return false;
    }
    r->srun_ms = (int)(rs * 1000.0 + 0.5);
    return true;
}
static bool start_parse_gap(const char *val, StartReq *r, StartErr *e)
{
    double gs;
    if (!parse_double_all(val, &gs) || !(gs >= GAP_S_MIN && gs <= GAP_S_MAX)) {
        start_refuse(e, "gap= must be between " EL_STR(GAP_S_MIN) " and "
                     EL_STR(GAP_S_MAX) " seconds");
        return false;
    }
    r->gap_ms = (int)(gs * 1000.0 + 0.5);
    return true;
}
static bool start_parse_gappct(const char *val, StartReq *r, StartErr *e)
{
    int p;
    if (!parse_int_all(val, &p) || p < 0 || p > GAP_PCT_MAX) {
        start_refuse(e, "gappct= must be a whole percent between 0 and "
                     EL_STR(GAP_PCT_MAX));
        return false;
    }
    r->gap_pct = p;
    return true;
}
static bool start_parse_w01(const char *val, double *dst, StartErr *e,
                           const char *name)
{
    double p;
    char msg[96];
    if (!parse_double_all(val, &p) || p < 0.0 || p > 1.0) {
        snprintf(msg, sizeof(msg),
                 "%s= is a channel weight of R and must be 0..1 (0 = off)", name);
        start_refuse(e, msg);
        return false;
    }
    *dst = p;
    return true;
}
static bool start_parse_lam(const char *val, StartReq *r, StartErr *e)
{
    if (!parse_double_all(val, &r->lam) || !(r->lam >= 0.0 && r->lam <= 1.0))
        return start_refuse(e, "lam= is the weight of node agreement in R and must "
                            "be 0..1 (0 = strength of each node only, 1 = agreement only)");
    return true;
}
static bool start_parse_kmau(const char *val, StartReq *r, StartErr *e)
{ return start_parse_w01(val, &r->k_mau, e, "kmau"); }
static bool start_parse_kser(const char *val, StartReq *r, StartErr *e)
{ return start_parse_w01(val, &r->k_ser, e, "kser"); }
static bool start_parse_kdisp(const char *val, StartReq *r, StartErr *e)
{ return start_parse_w01(val, &r->k_disp, e, "kdisp"); }
static bool start_parse_kbyt(const char *val, StartReq *r, StartErr *e)
{ return start_parse_w01(val, &r->k_byt, e, "kbyt"); }
static bool start_parse_ksync(const char *val, StartReq *r, StartErr *e)
{ return start_parse_w01(val, &r->k_sync, e, "ksync"); }
static bool start_parse_kz(const char *val, StartReq *r, StartErr *e)
{ return start_parse_w01(val, &r->k_z, e, "kz"); }
/* The mode-dependent range (6 of 49: 3..6, Eurojackpot: 2..5) is checked
 * after the walk, once mode= is known. */
static bool start_parse_fix(const char *val, StartReq *r, StartErr *e)
{
    int m;
    if (!parse_int_all(val, &m) || m < 0 || m > 6) {
        start_refuse(e, "fix= must be 0 (off), " EL_STR(FIX_MIN_49)
                     "..6 for 6 of 49 or " EL_STR(FIX_MIN_50) "..5 for Eurojackpot");
        return false;
    }
    r->fix = m;
    return true;
}
static bool start_parse_maxruns(const char *val, StartReq *r, StartErr *e)
{
    int m;
    /* 0 = scoring-only: no combination pass, number scoring until Abort or
     * SESSION_MAX_MS. Otherwise
     * the per-round run cap. */
    if (!parse_int_all(val, &m) ||
        (m != 0 && (m < UNLIM_RUNS_MIN || m > UNLIM_RUNS_MAX))) {
        start_refuse(e, "maxruns= must be 0 (scoring only) or between "
                     EL_STR(UNLIM_RUNS_MIN) " and " EL_STR(UNLIM_RUNS_MAX));
        return false;
    }
    r->runs_cap = m;
    return true;
}
static bool start_parse_passes(const char *val, StartReq *r, StartErr *e)
{
    int m;
    /* 0 = one continuous scoring (sums accumulate until the session ends). Only legal with
     * maxruns=0 — the maxruns/passes combination is checked after the whole
     * query has parsed. */
    if (!parse_int_all(val, &m) ||
        (m != 0 && (m < SCORE_PASSES_MIN || m > SCORE_PASSES_MAX))) {
        start_refuse(e, "passes= must be 0 (continuous, maxruns=0 only) or between "
                     EL_STR(SCORE_PASSES_MIN) " and " EL_STR(SCORE_PASSES_MAX));
        return false;
    }
    r->passes = m;
    return true;
}
static bool start_parse_mpasses(const char *val, StartReq *r, StartErr *e)
{
    int m;
    /* 0 = continuous measuring of the first round's pool (only legal with
     * maxruns >= 1, checked after the whole query has parsed). */
    if (!parse_int_all(val, &m) ||
        (m != 0 && (m < MEAS_PASSES_MIN || m > MEAS_PASSES_MAX))) {
        start_refuse(e, "mpasses= must be 0 (continuous, maxruns>0 only) or between "
                     EL_STR(MEAS_PASSES_MIN) " and " EL_STR(MEAS_PASSES_MAX));
        return false;
    }
    r->mpasses = m;
    return true;
}
static bool start_parse_confirm(const char *val, StartReq *r, StartErr *e)
{
    if (!parse_bit_all(val, &r->from_form)) {
        start_refuse(e, "confirm= must be 0 or 1");
        return false;
    }
    return true;
}
/* TEST ONLY: skip the scoring and draw the pool at random, to reach the
 * item pass at once. The pool means nothing in such a session. */
static bool start_parse_fakepool(const char *val, StartReq *r, StartErr *e)
{
    if (!parse_bit_all(val, &r->fake_pool)) {
        start_refuse(e, "fakepool= must be 0 or 1");
        return false;
    }
    return true;
}
static bool start_parse_cal(const char *val, StartReq *r, StartErr *e)
{
    int c;
    if (!parse_int_all(val, &c) || c < 0 || c > CAL_BUDGET_MAX_MS) {
        start_refuse(e, "cal= must be 0.." EL_STR(CAL_BUDGET_MAX_MS)
                     " ms (0 = no sweep)");
        return false;
    }
    r->cal_ms = c;
    return true;
}
static bool start_parse_unlimited(const char *val, StartReq *r, StartErr *e)
{
    (void)r;
    if (strcmp(val, "0") == 0) {
        start_refuse(e,
            "unlimited=0 no longer exists -- sessions are rounds until Abort");
        return false;
    }
    if (strcmp(val, "1") != 0) {
        start_refuse(e,
            "unlimited= must be 1 (sessions are rounds until Abort); omit it");
        return false;
    }
    return true;
}

static int start_hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Query-string decode into out[cap]. Raw n is already ≤ START_VAL_MAX.
 * false = the value holds a %00, which would end the string early and hide
 * whatever follows it from the parser. */
static bool start_decode(const char *s, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '+') c = ' ';
        else if (c == '%' && i + 2 < n) {
            int hi = start_hex(s[i + 1]), lo = start_hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                c = (unsigned char)((hi << 4) | lo);
                i += 2;
            }
        }
        if (c == '\0') return false;
        out[o++] = (char)c;
    }
    out[o] = '\0';
    return true;
}

#define START_GONE_V3 \
    "v3: loops/runs/rank/focus no longer exist -- rounds until " \
    "Abort, always unattended. Cap a round with maxruns=<n>"

/* One table: gone keys and live parsers. A key not in it is unknown → 400.
 * Adding a live key without a parse callback is a compile error (NULL parse
 * with NULL gone is rejected in the walker). */
typedef struct {
    const char *key;
    const char *gone;   /* non-NULL → 400 this message */
    bool (*parse)(const char *val, StartReq *r, StartErr *e);
} StartKey;

static const StartKey start_keys[] = {
    { "loops",     START_GONE_V3, NULL },
    { "runs",      START_GONE_V3, NULL },
    { "rank",      START_GONE_V3, NULL },
    { "focus",     START_GONE_V3, NULL },
    { "went",
      "went= no longer exists -- ranking is R "
      "(lam=, kz=, kmau=, kser=, kdisp=, kbyt=, ksync=)", NULL },
    { "wruns",
      "wruns= no longer exists -- ranking is R "
      "(lam=, kz=, kmau=, kser=, kdisp=, kbyt=, ksync=)", NULL },
    { "wpre",
      "wpre= no longer exists -- R combines the channels kz=, kmau=, "
      "kser=, kdisp=, kbyt= and ksync= (each 0..1, 0 = that channel off)", NULL },
    { "baseline",
      "baseline= no longer exists -- the baseline phase was deleted; "
      "R is taken against chance itself", NULL },
    { "calint",
      "calint= no longer exists -- sweeps run on the dynamic interval "
      "(15 min to 2 h) at the end of a scoring pass, before the pass "
      "and at the round boundary; cal=0 turns the sweep off", NULL },
    { "mode",      NULL, start_parse_mode },
    { "run",       NULL, start_parse_run },
    { "srun",      NULL, start_parse_srun },
    { "gap",       NULL, start_parse_gap },
    { "gappct",    NULL, start_parse_gappct },
    { "score",
      "score= no longer exists -- the pool is always the numbers with the "
      "largest sum of R", NULL },
    { "kdn",
      "kdn= no longer exists -- node agreement is part of every channel, "
      "weighed by lam= (0..1)", NULL },
    { "lam",       NULL, start_parse_lam },
    { "kmau",      NULL, start_parse_kmau },
    { "kser",      NULL, start_parse_kser },
    { "kdisp",     NULL, start_parse_kdisp },
    { "kbyt",      NULL, start_parse_kbyt },
    { "ksync",     NULL, start_parse_ksync },
    { "kz",        NULL, start_parse_kz },
    { "fix",       NULL, start_parse_fix },
    { "maxruns",   NULL, start_parse_maxruns },
    { "passes",    NULL, start_parse_passes },
    { "mpasses",   NULL, start_parse_mpasses },
    { "confirm",   NULL, start_parse_confirm },
    { "cal",       NULL, start_parse_cal },
    { "unlimited", NULL, start_parse_unlimited },
    { "fakepool",  NULL, start_parse_fakepool },
};
_Static_assert(sizeof(start_keys) / sizeof(start_keys[0]) <= 32,
               "start_parse_query seen-bitmask is uint32_t");

/* One walk. First occurrence wins (same as httpd_query_key_value).
 * false = refused. */
static bool start_parse_query(StartErr *e, const char *qry, StartReq *r)
{
    uint32_t seen = 0;
    for (const char *p = qry; *p; ) {
        while (*p == '&') p++;
        if (!*p) break;
        const char *eq = p;
        while (*eq && *eq != '=' && *eq != '&') eq++;
        size_t kn = (size_t)(eq - p);
        /* `?=x` is *p == '='. Refusing it is the only way the loop terminates:
         * kn ≥ 1 past this branch, so p strictly grows. */
        if (kn == 0) {
            start_refuse(e, "empty start parameter name");
            return false;
        }
        const char *vs = NULL;
        size_t vn = 0;
        if (*eq == '=') {
            vs = eq + 1;
            eq = vs;
            while (*eq && *eq != '&') eq++;
            vn = (size_t)(eq - vs);
            if (vn > START_VAL_MAX) {
                char msg[96];
                snprintf(msg, sizeof(msg),
                         "%.*s= value too long (max " EL_STR(START_VAL_MAX)
                         " characters)", (int)kn, p);
                start_refuse(e, msg);
                return false;
            }
        }
        const StartKey *spec = NULL;
        size_t idx = 0;
        for (size_t i = 0; i < sizeof(start_keys) / sizeof(start_keys[0]); i++) {
            if (start_key_eq(p, kn, start_keys[i].key)) {
                spec = &start_keys[i];
                idx = i;
                break;
            }
        }
        if (!spec) {
            char msg[96];
            snprintf(msg, sizeof(msg), "unknown start parameter: %.*s",
                     (int)kn, p);
            start_refuse(e, msg);
            return false;
        }
        if (spec->gone) {
            start_refuse(e, spec->gone);
            return false;
        }
        if (!spec->parse) {
            start_refuse(e, "internal: live start key has no parser");
            return false;
        }
        if ((seen & (1u << idx)) == 0) {
            seen |= (1u << idx);
            char val[START_VAL_MAX + 1] = "";
            if (vs && vn && !start_decode(vs, vn, val, sizeof(val))) {
                start_refuse(e, "%00 is not allowed in a start parameter");
                return false;
            }
            if (!spec->parse(val, r, e))
                return false;
        }
        p = (*eq == '&') ? eq + 1 : eq;
    }
    return true;
}

/* A phase's gap as `pct` % of its window, clamped to GAP_S_MIN..GAP_S_MAX. */
static int start_pct_gap_ms(int win_ms, int pct)
{
    int g = (int)(win_ms * (pct / 100.0) + 0.5);
    if (g < (int)(GAP_S_MIN * 1000)) g = (int)(GAP_S_MIN * 1000);
    if (g > (int)(GAP_S_MAX * 1000)) g = (int)(GAP_S_MAX * 1000);
    return g;
}

bool start_params_parse(const char *qry, StartReq *r, char *err, size_t cap)
{
    if (!r) return false;
    if (!qry) qry = "";
    char dummy[1] = "";
    StartErr e = { (err && cap) ? err : dummy, (err && cap) ? cap : sizeof(dummy) };
    e.buf[0] = '\0';
    *r = (StartReq){
        .mode      = MODE_EUROJACKPOT,
        .runs_cap  = UNLIM_RUNS_DEFAULT,
        .passes    = SCORE_PASSES_DEFAULT,
        .mpasses   = MEAS_PASSES_DEFAULT,
        .run_ms    = RUN_S_DEFAULT * 1000,
        .srun_ms   = -1,
        .gap_ms    = -1,
        .gap_pct   = -1,
        .cal_ms    = CAL_BUDGET_DEFAULT_MS,
        .lam       = RANK_LAM_DEFAULT,
        .k_mau     = RANK_W_DEFAULT,
        .k_ser     = RANK_W_DEFAULT,
        .k_disp    = RANK_W_DEFAULT,
        .k_byt     = RANK_W_DEFAULT,
        .k_sync    = RANK_W_DEFAULT,
        .k_z       = RANK_W_DEFAULT,
        .fix       = 0,
        .from_form = false,
    };

    if (!start_parse_query(&e, qry, r)) return false;

    /* passes=0 is the continuous-scoring flag and means nothing without a
     * pass to skip: it requires maxruns=0. */
    if (r->passes == 0 && r->runs_cap != 0)
        return start_refuse(&e,
            "passes=0 (continuous scoring) needs maxruns=0; otherwise "
            "passes must be " EL_STR(SCORE_PASSES_MIN) ".."
            EL_STR(SCORE_PASSES_MAX));

    /* mpasses=0 measures the picked pool continuously: needs a pass (maxruns >= 1). */
    if (r->mpasses == 0 && r->runs_cap == 0)
        return start_refuse(&e,
            "mpasses=0 (continuous measuring) needs maxruns >= 1");

    if (!(r->k_z > 0.0 || r->k_mau > 0.0 || r->k_ser > 0.0 || r->k_disp > 0.0 ||
          r->k_byt > 0.0 || r->k_sync > 0.0))
        return start_refuse(&e, "every channel weight is 0 -- nothing would be ranked");

    /* fix= needs a pass (maxruns >= 1) and the mode's range. */
    if (r->fix != 0) {
        bool eu = (r->mode == MODE_EUROJACKPOT);
        if (r->runs_cap == 0)
            return start_refuse(&e,
                "fix= needs a combination pass; maxruns=0 has none");
        if (eu && (r->fix < FIX_MIN_50 || r->fix > 5))
            return start_refuse(&e,
                "fix= for Eurojackpot must be 0 or " EL_STR(FIX_MIN_50) "..5");
        if (!eu && (r->fix < FIX_MIN_49 || r->fix > 6))
            return start_refuse(&e,
                "fix= for 6 of 49 must be 0 or " EL_STR(FIX_MIN_49) "..6");
    }

    /* Never repeat a single combination back-to-back in place: mpasses != 1
     * requires the pool to hold at least 2 combinations. Smallest >1 space is
     * C(nm+1-fix, nm-fix) = nm-fix+1 (when fix < nm), or C(3,2) = 3 for Euro
     * bonus. 6-of-49 with fix=6 always yields 1 combination. */
    if (r->runs_cap > 0 && r->mpasses != 1) {
        bool eu = (r->mode == MODE_EUROJACKPOT);
        int  nm = eu ? 5 : 6;
        int  min_two = (r->fix < nm) ? (nm - r->fix + 1) : 0;
        if (eu && (min_two == 0 || 3 < min_two)) min_two = 3;
        if (min_two == 0 || r->runs_cap < min_two)
            return start_refuse(&e,
                "mpasses != 1 needs at least 2 combinations per round "
                "(never repeat a single target in place)");
    }

    /* One gap rule per start: seconds for both phases, or a percent of
     * each phase's own window. */
    if (r->gap_ms >= 0 && r->gap_pct >= 0)
        return start_refuse(&e, "give gap= (seconds) or gappct= (percent), not both");

    /* ?srun= omitted → the scoring measures as long as the pass.
     * ?gap= present → both phases; ?gappct= → that percent of each
     * phase's own window; neither → GAP_AUTO_PCT of it. */
    if (r->srun_ms < 0) r->srun_ms = r->run_ms;
    /* Sync alone in a window that has none: no R, no pool. */
    if (!(r->k_z > 0.0 || r->k_mau > 0.0 || r->k_ser > 0.0 || r->k_disp > 0.0 ||
          r->k_byt > 0.0) &&
        (r->srun_ms < SYNC_MIN_MS || (r->runs_cap != 0 && r->run_ms < SYNC_MIN_MS)))
        return start_refuse(&e, "Sync is the only channel with a weight and has no value "
                                "in a window under " EL_STR(SYNC_MIN_MS) " ms");
    r->sgap_ms = r->gap_ms;
    if (r->gap_ms < 0) {
        int pct = r->gap_pct >= 0 ? r->gap_pct : GAP_AUTO_PCT;
        r->gap_ms = start_pct_gap_ms(r->run_ms, pct);
        r->sgap_ms = start_pct_gap_ms(r->srun_ms, pct);
    }
    r->segments  = segs_from_run_ms(r->run_ms);
    r->ssegments = segs_from_run_ms(r->srun_ms);
    return true;
}
