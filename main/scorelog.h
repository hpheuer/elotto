#pragma once
/* Every single measurement of the number scoring, with its own R (scorelog.c).
 * Its own ranking: scoring windows never enter results[] or the pass tables. */
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include "sensor.h"

#define SCORELOG_NONE INT16_MIN
typedef struct {
    float    key;                              /* R of this measurement, NaN = none */
    float    z;
    int16_t  disp, nsd, ser, mau, byt, sync;   /* hundredths, SCORELOG_NONE = none */
    uint16_t round, pass;
    uint8_t  num, euro, k;                     /* the number, 1 = bonus number, nodes */
} ScoreMeas;

static inline int16_t scorelog_c(double v)
{
    if (!isfinite(v)) return SCORELOG_NONE;
    if (v >  327.0) v =  327.0;
    if (v < -327.0) v = -327.0;
    return (int16_t)lround(v * 100.0);
}
static inline float scorelog_v(int16_t c)
{
    return c == SCORELOG_NONE ? NAN : (float)c / 100.0f;
}

#define SCORELOG_MAX 150000   /* 28 B each, PSRAM */
#define SCORELOG_TOP 100      /* rows of each ranking kept for the live table */

void scorelog_init(void);                      /* app_main, before the web server */
void scorelog_session_begin(void);
void scorelog_add(const ScoreMeas *m);         /* sensor task */
/* Readers (HTTP). *total = measurements ranked this session, *held = in the log.
 * scorelog_top: the best of ALL of them on column `ch` (ScoreSum), smallest first when `low`. */
int  scorelog_top(ScoreMeas *out, int max, int ch, bool low, int *total, int *held);
void scorelog_counts(int *total, int *held);
int  scorelog_rows(int from, ScoreMeas *out, int max);   /* log order, not ranked */
