#pragma once
/* The statistics (stats.c): how each function computes is documented there. */
#include <stdint.h>
#include <stdbool.h>
#include "sensor.h"

#define AGREE_COLS 5         /* Z, Mau, Ser, Disp, Byt */

double sample_sigma(int n, double sum, double sumsq);
double window_sync(float sl[][EL_SLOTS], node_mask_t mask);
float  disp_u(float wsig, float pieces);
void   rank_window(float u[AGREE_COLS][MAX_NODES], node_mask_t mask, double sync,
                   RunResult *r);
