/* The single measurements of the number scoring: one row per window, ranked on
 * the R of that window alone. RAM only, dropped at the next session start.
 * Full: the row with the smallest R makes room, so what is held is always the
 * best SCORELOG_MAX; from then on the rows form a min-heap instead of standing
 * in measuring order. */
#include <string.h>
#include "scorelog.h"
#include "focus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"

#define CHUNK  25000
#define CHUNKS (SCORELOG_MAX / CHUNK)
_Static_assert(SCORELOG_MAX % CHUNK == 0, "SCORELOG_MAX must be a multiple of CHUNK");
static ScoreMeas *s_log[CHUNKS];
#define ROW(i) (s_log[(i) / CHUNK][(i) % CHUNK])
static int        s_cap, s_n, s_total;
static bool       s_heap;
/* One ranking of SCORELOG_TOP rows per column and direction ([ch][1] = smallest
 * first), kept while measuring so that no request scans the log. */
static ScoreMeas  *s_top;
static int        s_top_n[SCORE_SUM_N][2];
#define TOP(ch, low) (s_top + ((ch) * 2 + (low)) * SCORELOG_TOP)
static SemaphoreHandle_t s_mutex;

void scorelog_init(void)
{
    if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) printf("scorelog: mutex creation failed; no scoring log\n");
}

static float col(const ScoreMeas *m, int ch)
{
    switch (ch) {
    case SUM_KEY:  return m->key;
    case SUM_Z:    return m->z;
    case SUM_DISP: return scorelog_v(m->disp);
    case SUM_NSD:  return scorelog_v(m->nsd);
    case SUM_SER:  return scorelog_v(m->ser);
    case SUM_MAU:  return scorelog_v(m->mau);
    case SUM_BYT:  return scorelog_v(m->byt);
    case SUM_SYNC: return scorelog_v(m->sync);
    }
    return NAN;
}

/* A row without a value in the column is not in its rankings. */
static void top_add(const ScoreMeas *m, int ch, int low)
{
    float v = col(m, ch), sg = low ? -1.0f : 1.0f;
    if (!isfinite(v)) return;
    ScoreMeas *T = TOP(ch, low);
    int *n = &s_top_n[ch][low];
    if (*n == SCORELOG_TOP && sg * v <= sg * col(&T[*n - 1], ch)) return;
    int p = *n < SCORELOG_TOP ? (*n)++ : *n - 1;
    for (; p > 0 && sg * col(&T[p - 1], ch) < sg * v; p--) T[p] = T[p - 1];
    T[p] = *m;
}

static void sift_down(int i)
{
    for (;;) {
        int c = 2 * i + 1;
        if (c >= s_n) return;
        if (c + 1 < s_n && ROW(c + 1).key < ROW(c).key) c++;
        if (ROW(i).key <= ROW(c).key) return;
        ScoreMeas t = ROW(i); ROW(i) = ROW(c); ROW(c) = t;
        i = c;
    }
}

void scorelog_session_begin(void)
{
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_n = s_total = s_cap = 0;
    memset(s_top_n, 0, sizeof(s_top_n));
    s_heap = false;
    if (!s_top) s_top = heap_caps_malloc(SCORE_SUM_N * 2 * SCORELOG_TOP * sizeof(ScoreMeas),
                                         MALLOC_CAP_SPIRAM);
    for (int c = 0; c < CHUNKS; c++) {
        if (!s_log[c]) s_log[c] = heap_caps_malloc((size_t)CHUNK * sizeof(ScoreMeas), MALLOC_CAP_SPIRAM);
        if (!s_log[c]) break;
        s_cap += CHUNK;
    }
    int cap = s_cap;
    xSemaphoreGive(s_mutex);
    if (cap < SCORELOG_MAX)
        evlog("Scoring log: room for %d of %d measurements only", cap, SCORELOG_MAX);
}

void scorelog_add(const ScoreMeas *m)
{
    if (!s_mutex || !isfinite(m->key)) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_total++;
    for (int ch = 0; s_top && ch < SCORE_SUM_N; ch++) {
        top_add(m, ch, 0);
        top_add(m, ch, 1);
    }
    if (s_n < s_cap) {
        ROW(s_n) = *m;
        s_n++;
    } else if (s_n > 0) {
        if (!s_heap) {
            for (int i = s_n / 2 - 1; i >= 0; i--) sift_down(i);
            s_heap = true;
        }
        if (m->key > ROW(0).key) { ROW(0) = *m; sift_down(0); }
    }
    xSemaphoreGive(s_mutex);
}

int scorelog_top(ScoreMeas *out, int max, int ch, bool low, int *total, int *held)
{
    if (total) *total = 0;
    if (held)  *held  = 0;
    if (!s_mutex || !out || max <= 0 || ch < 0 || ch >= SCORE_SUM_N) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int n = s_top_n[ch][low] < max ? s_top_n[ch][low] : max;
    if (n > 0) memcpy(out, TOP(ch, low), (size_t)n * sizeof(*out));
    if (total) *total = s_total;
    if (held)  *held  = s_n;
    xSemaphoreGive(s_mutex);
    return n;
}

void scorelog_counts(int *total, int *held)
{
    if (total) *total = 0;
    if (held)  *held  = 0;
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (total) *total = s_total;
    if (held)  *held  = s_n;
    xSemaphoreGive(s_mutex);
}

int scorelog_rows(int from, ScoreMeas *out, int max)
{
    if (!s_mutex || !out || max <= 0 || from < 0) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int n = 0;
    while (n < max && from + n < s_n) { out[n] = ROW(from + n); n++; }
    xSemaphoreGive(s_mutex);
    return n;
}
