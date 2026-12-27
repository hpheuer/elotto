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
static ScoreMeas *s_log[CHUNKS];
#define ROW(i) (s_log[(i) / CHUNK][(i) % CHUNK])
static int        s_cap, s_n, s_total;
static bool       s_heap;
static ScoreMeas  *s_top;              /* SCORELOG_TOP, largest R first */
static int        s_top_n;
static SemaphoreHandle_t s_mutex;

void scorelog_init(void)
{
    if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) printf("scorelog: mutex creation failed; no scoring log\n");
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
    s_n = s_total = s_top_n = s_cap = 0;
    s_heap = false;
    if (!s_top) s_top = heap_caps_malloc(SCORELOG_TOP * sizeof(ScoreMeas), MALLOC_CAP_SPIRAM);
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
    if (s_top && (s_top_n < SCORELOG_TOP || m->key > s_top[s_top_n - 1].key)) {
        int p = s_top_n < SCORELOG_TOP ? s_top_n++ : s_top_n - 1;
        for (; p > 0 && s_top[p - 1].key < m->key; p--) s_top[p] = s_top[p - 1];
        s_top[p] = *m;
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

int scorelog_top(ScoreMeas *out, int max, int *total, int *held)
{
    *total = *held = 0;
    if (!s_mutex) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int n = s_top_n < max ? s_top_n : max;
    if (n > 0) memcpy(out, s_top, (size_t)n * sizeof(*out));
    *total = s_total;
    *held  = s_n;
    xSemaphoreGive(s_mutex);
    return n;
}

int scorelog_rows(int from, ScoreMeas *out, int max)
{
    if (!s_mutex || from < 0) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int n = 0;
    while (n < max && from + n < s_n) { out[n] = ROW(from + n); n++; }
    xSemaphoreGive(s_mutex);
    return n;
}
