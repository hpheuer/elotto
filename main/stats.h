#pragma once
/* The statistics (stats.c): how each function computes is documented there. */
#include <stdint.h>
#include <stdbool.h>
#include "sensor.h"

#define SPAN_ROBUST_MAX 64   /* scoring spans hold ≤ 50 numbers */
#define AGREE_COLS 5         /* Z, Mau, Ser, Disp, Byt */

double sample_sigma(int n, double sum, double sumsq);
double robust_sigma(double *v, int n, double sum, double sumsq);   /* sorts v */
void   node_span_col(const float *vals, const int *idx, const node_mask_t *mask,
                     int n, double *out, bool robust);
void   node_span_agree(const float *const cols[AGREE_COLS], const int *idx,
                       const node_mask_t *mask, int n,
                       double *out, int *df_out);
double window_sync(float sl[][EL_SLOTS], node_mask_t mask);
void   sync_scale(double *v, int n);
double dn_z(double nsd, int dfi);
double zstar_combine(double zr, double zd, double mau, double ser,
                     double disp, double byt, double sync);
double zstar_of(double z, double sz, double nsd, int dfdn, double mau,
                double ser, double disp, double byt, double sync);
