#pragma once
/* The parameters of POST /start: the whitelist, the ranges, the defaults and
 * what is derived from them. No HTTP and no published state in here: the host tests
 * run this file as it is. */
#include <stddef.h>
#include "sensor.h"

/* One validated start request, every omitted key at its default. */
typedef struct {
    ElottoMode mode;
    int        runs_cap;
    int        passes;
    int        mpasses;
    int        run_ms;
    int        srun_ms;     /* <0 = omitted, scoring uses run_ms */
    int        gap_ms;      /* <0 = omitted, derive per phase after the walk */
    int        gap_pct;     /* <0 = omitted; ?gappct=, per phase after the walk */
    int        sgap_ms;     /* the scoring's gap, derived */
    int        segments, ssegments;   /* segment counts of the two windows, derived */
    int        cal_ms;
    bool       fake_pool;
    double     lam, k_mau, k_ser, k_disp, k_byt, k_sync, k_z;
    int        fix;
    bool       from_form;
} StartReq;

/* Parses a query string ("" = all defaults). false = refused, the reason for
 * the 400 is in err. */
bool start_params_parse(const char *qry, StartReq *r, char *err, size_t cap);
