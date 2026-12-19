#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "nvs.h"
#include "driver/temperature_sensor.h"
#include "esp_heap_caps.h"
#include "soc/soc.h"
#include "soc/cache_reg.h"
#include "linux/videodev2.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "esp_video_ioctl.h"
#include "esp_cam_sensor_xclk.h"
#include "esp_cam_sensor.h"
#include "esp_http_server.h"
#include "camera.h"
#include "elotto_ota.h"   /* elotto_chunk() */
#include "extract.h"

// OV5647 noise source.
// Extraction: non-overlapping frame pairs, diff = f[2k+1] - f[2k] per pixel
// (cancels fixed-pattern noise exactly), LSB of each diff packed into a
// ring buffer AS MEASURED -- a word is 32 pixels. camera_read_words() feeds
// gcp_zscore_raw() in the shared elotto_gcp component, which is where a z is
// defined.
// SHARED between the master and slave repos -- a change here affects both nodes.

static const char *TAG_CAM = "cam";

/* The loop is short of frames, not of buffers -- see the frame-rate probe. */
#define CAM_BUF_COUNT       4
#define RING_WORDS          16384          // 64 KB of uint32_t words
#define WORDS_PER_MINIRUN   100            // 3200 bits/mini-run, Var(popcount)=800
#define MINIRUN_BITS        (WORDS_PER_MINIRUN * 32)

static int      s_fd = -1;
static bool     s_video_inited = false;   // esp_video_init() succeeded (for fail-path deinit)
static uint32_t s_frame_size = 0;
/* Width and height, kept because the ROW length is what a spatial period in
 * the bit stream aliases against. s_frame_size alone cannot give it. */
static uint32_t s_frame_w = 0, s_frame_h = 0;
/* Bound after camera_init. OV5647 PID 0x5647, IMX219 PID 0x0219. */
#define CAM_PID_OV5647  0x5647
#define CAM_PID_IMX219  0x0219
#define IMX219_GAIN_MAX 232u
#define IMX219_BLACK_PX 16.0        /* pedestal 64 DN (10-bit) on the 8-bit px scale */

/* ── Dark operation  ──────────────────────────────────────────────────
 * An IMX219 node runs in TOTAL DARKNESS: its entropy is the sensor's own
 * readout noise at maximum analog gain, not photon shot noise.
 *
 * What changes against the OV5647 path (exposure ladder), only for the IMX219:
 *  - exposure is FIXED at IMX_DARK_EXPOSURE;
 *  - the sweep measures the entry setting and that one rung as a health check
 *    (autocorr, stuck, bits, dispersion), never a choice -- the rung never
 *    moves, so the settle pause never fires;
 *  - nothing gates on light: DARK, ZDIFF are not gated, and the extractor
 *    computes neither mean_px nor zero_diff (diff_and_extract()).
 * CAM_IMX_DARK 0 puts the IMX219 on the exposure ladder. */
#define CAM_IMX_DARK        1
#define IMX_DARK_EXPOSURE   1600u

static uint16_t s_sensor_pid = 0;
static bool cam_dark(void) { return CAM_IMX_DARK && s_sensor_pid == CAM_PID_IMX219; }
static const char *s_sensor_name = "?";
static bool     s_packed_raw10 = false;
static uint32_t s_fourcc = 0;       // V4L2 pixel format the driver was set to

/* Raw-byte dump of one frame pair, for GET /camtest?dump= (format forensics).
 * The capture task copies CAM_DUMP_N bytes at s_dump_off from both frames of
 * the next pair it would extract, then raises s_dump_done. */
#define CAM_DUMP_N 4000             // multiple of 10: whole RAW10 groups and u16s
static uint8_t          *s_dump_a, *s_dump_b;
static uint32_t          s_dump_off;
static volatile bool     s_dump_req, s_dump_done;
/* GET /camtest?bitscan=<s> (docs/BITSCAN.md). The capture task feeds every
 * pair to the accumulator while s_bs_on; s_bs_busy brackets its call, so the
 * handler can disarm and then wait until the task is out before reading. */
static cam_bitscan_t     s_bs;
static volatile bool     s_bs_on, s_bs_busy;
static uint8_t *s_bufs[CAM_BUF_COUNT];
static uint32_t s_buf_len[CAM_BUF_COUNT];   // mmap length per buffer, for fail-path munmap

/* ── Cache autoload over the frame buffers  ────────────────────────────
 * The L1 DCache and the L2 cache prefetch the following lines of up to four
 * address sections on their own. Never L2 alone.
 * ⚠ Armed PER PAIR, over the two buffers of that pair.
 * Coherence with the CSI DMA: the driver invalidates each finished buffer (M2C)
 * before handing it over, and the sections are exactly the two buffers this task
 * owns until it queues them back. */
#define CAM_AUTOLOAD        1

/* /camtest writes the same registers for its bench and restores them after;
 * the capture task leaves them alone meanwhile. */
static volatile bool s_al_hold;

static const uint32_t s_al_base[2] = { CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG,
                                       CACHE_L2_CACHE_AUTOLOAD_CTRL_REG };

static void cam_autoload_arm(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    if (!CAM_AUTOLOAD || s_al_hold) return;
    for (int l = 0; l < 2; l++) {
        uint32_t ctrl = REG_READ(s_al_base[l]);
        REG_WRITE(s_al_base[l], ctrl & ~1u);             /* ENA off before the sections move */
        REG_WRITE(s_al_base[l] + 4,  (uint32_t)a); REG_WRITE(s_al_base[l] + 8,  n);
        REG_WRITE(s_al_base[l] + 12, (uint32_t)b); REG_WRITE(s_al_base[l] + 16, n);
        /* ENA | ascending | miss+hit trigger | sections 0,1 | gid kept */
        REG_WRITE(s_al_base[l], 1u | (2u << 3) | (1u << 8) | (1u << 9) |
                                (ctrl & (0xFu << 12)));
    }
}

static void cam_autoload_off(void)
{
    for (int l = 0; l < 2; l++)
        REG_WRITE(s_al_base[l], REG_READ(s_al_base[l]) & ~1u);
}
#if CONFIG_ELOTTO_CAM_XCLK_PIN > 0
static esp_cam_sensor_xclk_handle_t s_xclk_handle = NULL;
#endif

static SemaphoreHandle_t s_mutex;
static camera_stats_t    s_stats = { 0 };

// Producer-only running state (camera_task is the sole writer; publish_stats()
// copies a snapshot into s_stats under s_mutex for readers).
/* Word ring in internal RAM, 64 KB. s_ring_raw stays in PSRAM —
 * camera_read_words() does not touch it. */
static uint32_t *s_ring;
// Single-producer (camera_task) / single-consumer (GCP task) ring. head is
// written only by the producer, tail only by the consumer, so no lock is
// needed -- but both must be volatile so neither side caches the other's index.
/* LSB ones for the pixels behind each emitted word.
 *
 * The word and the raw bits that produced it must be consumed as ONE
 * unit, or the two z values describe different windows and cannot be paired.
 * The consumer paces the window by pulling words, so the count has to ride
 * WITH the word rather than being read out of a free-running counter — that
 * one advances with the producer and includes bits the consumer never saw
 * (ring drops).
 *
 * One byte per word: 32 pixels per 32-bit word, so the count is 0..32.
 * ⚠ Same indices as s_ring, written by the same producer under the same
 * head/tail discipline. Never index one without the other. */
static uint8_t *s_ring_raw;

static volatile uint32_t s_ring_head = 0;
static volatile uint32_t s_ring_tail = 0;
static volatile uint32_t s_ring_drops = 0;
static volatile uint32_t s_consumer_waits = 0;
/* Consumed bits and the microseconds spent reading them, summed over the runs
 * since the last stats reset. Written under the mutex by camera_note_consumed(),
 * which the consumer calls once per run. */
static uint64_t s_cons_bits = 0;
static int64_t  s_cons_us   = 0;
static volatile uint32_t s_stalls = 0;

/* ── Ring-tail reset guard ────────────────────────────────────────────────
 * s_ring_tail is owned by the consumer, but two PRODUCER paths reset it to
 * s_ring_head: stats_reset_locked() (calibration) and the pre-window flush.
 * Both run only between measurements, when the consumer is not reading; this
 * flag makes that true mechanically instead of by contract.
 *
 * `s_consumer_active` is set around ONLY the short window that reads the tail,
 * reads the word and bumps the tail. It is deliberately NOT held across the
 * blocking wait-for-data loop: a producer that wanted to reset the tail would
 * otherwise spin on a consumer that is itself waiting on the producer — a
 * deadlock. As scoped, the flag is held for a handful of cycles, so the
 * producer's wait below is bounded to microseconds and can never deadlock.
 *
 * ⚠ It must be raised BEFORE the tail is read, and the tail read exactly ONCE
 * into a local.
 *
 * After raising the flag the emptiness test has to be REPEATED, because a
 * reset may have landed just before it went up; a reset always leaves
 * tail == head, so re-testing catches every one of them. */
static volatile bool s_consumer_active = false;

/* Producer-side reset of the ring tail: wait out an in-flight consumer pop,
 * then drop every queued word. The wait is spin-bounded (see above) and in
 * practice returns immediately, because both call sites run between runs. */
static void ring_reset_tail(void)
{
    while (s_consumer_active) { vTaskDelay(1); }
    __sync_synchronize();
    s_ring_tail = s_ring_head;
}

#define CAM_STALL_TIMEOUT_MS  2000
/* Frame pairs between idle-task yields; see camera_task(). */
#define CAM_YIELD_PAIRS       4
static uint64_t s_bits_extracted = 0, s_ones_count = 0;

/* LSB monitor. Same bits as the emitted stream.
 * See the note on cam_raw_t in extract.h. */
/* ── Die temperature ────────────────────────────────────────────────────────
 * The P4's own die sensor, read once per stats publish and carried per block
 * in /loops.
 *
 * ⚠ It is the P4 DIE, not the sensor. They share an enclosure and track each
 * other, but this is a proxy — do not report it as sensor temperature.
 * ⚠ NAN when the driver did not install; every consumer must handle that rather
 * than printing a plausible 0,0 °C. */
static temperature_sensor_handle_t s_tsens;
static float s_die_temp = NAN;

static void tsens_start(void)
{
    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&cfg, &s_tsens) != ESP_OK) { s_tsens = NULL; return; }
    if (temperature_sensor_enable(s_tsens) != ESP_OK) {
        temperature_sensor_uninstall(s_tsens);
        s_tsens = NULL;
    }
}

static cam_raw_t s_raw;
/* Runs channel on/off, read only at a stats reset. OFF outside a sweep.
 *
 * ⚠ Armed only inside a sweep. Permanently on it costs measurable bit rate.
 * Sweep still resets via stats_reset_locked().
 * ⚠ Read only by stats_reset_locked() for the flag. Do not flip mid-window. */
static volatile bool s_raw_runs_on = false;
/* s_raw is static; want_runs follows s_raw_runs_on at every stats reset. */
static void raw_runs_arm_initial(void) { s_raw.want_runs = s_raw_runs_on; }

/* ⚠ The monitor is not free: under MEASUREMENT load the loop is
 * compute-bound, so its cost comes off the rate.
 *
 * ⛔ Sampling it is not the answer. It runs on every pair: a channel that is
 * scored must cover every bit the LSB one covers, or the two are not the same
 * window.
 *
 * ⚠ Re-measure with ns_raw vs ns_fast in /camtest, and the live cost with
 * ms_extract UNDER LOAD — at idle this loop waits on the sensor and any CPU
 * saving vanishes into DQBUF. */

static uint64_t s_run_ones = 0, s_run_bits = 0;
/* Mini-run ones, as integer sums: σ of the z follows at publish time. */
static uint64_t s_z_sum = 0, s_z_sumsq = 0;
static int      s_z_n = 0;
// Autocorrelation: count positions where bit i AND bit i+L are both 1, so the
// estimator can be mean-centred in publish_stats(). An agreement-rate estimator
// would mix the stream's own bias into r (bias b inflates r by ~4b^2/(1-4b^2))
// and report correlation that isn't there.
static uint64_t s_autocorr_both1[4] = { 0 };
static uint64_t s_autocorr_pairs[4] = { 0 };
static uint64_t s_pixel_sum = 0, s_pixel_n = 0;
static uint64_t s_zero_diffs = 0, s_diff_n = 0;
static int64_t  s_stream_start_us = 0;

/* ── Where a frame pair's wall time actually goes ──────────────────────────
 * Producer-only, published per pair by publish_stats().
 *
 * ⚠ A loop waiting on frames absorbs any CPU saving without changing its rate,
 * and looks exactly like a loop that is compute-bound at a cost the benchmark
 * underestimates — measure ms_extract under load.
 *
 * s_us_cycle is measured pair-completion to pair-completion, so it is the
 * ground truth the three components have to add up to; whatever is left over is
 * the yield and preemption by higher-priority tasks. */
static uint64_t s_us_wait = 0;      // blocked in DQBUF, i.e. waiting for frames
static uint64_t s_us_ext = 0;       // inside diff_and_extract()
static uint64_t s_us_rest = 0;      // publish_stats() + the two QBUFs
static uint64_t s_us_cycle = 0;     // whole pair, boundary to boundary
static uint64_t s_acct_pairs = 0;
static int64_t  s_last_pair_us = 0;

/* ── Frame-rate probe ──────────────────────────────────────────────────────
 * Measure the sensor's cadence with the extraction stopped: every buffer
 * queued, dequeue and requeue, time nothing else. That is the sensor's own
 * rate. The capture task performs it (it owns the fd), triggered by a flag. */
/* ── Ring flush: drop pending words, then wait for fresh frames ────────────
 * Separate from camera_stats_reset() ON PURPOSE: both empty the ring, but the
 * reset ALSO zeroes bias / sigma / autocorr / mean_pixel and restarts the rate
 * clock — which is right before a calibration candidate and wrong before a
 * measurement item, because those accumulators are what /loops publishes as
 * the block's camera health. A flush must not cost it. */
static volatile int    s_flush_pairs = 0;   // fresh pairs still owed
static volatile int    s_flush_discard = 0; // pairs to throw away first 

static volatile bool   s_flush_dropped = false;
static volatile bool   s_flush_done = true;

static volatile int    s_probe_req = 0;      // frames to time, 0 = idle
static volatile bool   s_probe_done = false;
static double          s_probe_fps = 0.0;

static esp_err_t cam_reg_write(uint32_t regaddr, uint32_t value)
{
    esp_cam_sensor_reg_val_t regval = { .regaddr = regaddr, .value = value };
    struct v4l2_ext_control ctrl = {
        .id   = ESP_CAM_SENSOR_IOC_S_REG,
        .p_u8 = (uint8_t *)&regval,
        .size = sizeof(regval),
    };
    struct v4l2_ext_controls ctrls = {
        .ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL,
        .count      = 1,
        .controls   = &ctrl,
    };
    if (ioctl(s_fd, VIDIOC_S_EXT_CTRLS, &ctrls) != 0) {
        ESP_LOGW(TAG_CAM, "reg write 0x%04x=0x%02x failed", (unsigned)regaddr, (unsigned)value);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t cam_reg_read(uint32_t regaddr, uint32_t *value)
{
    esp_cam_sensor_reg_val_t regval = { .regaddr = regaddr, .value = 0 };
    struct v4l2_ext_control ctrl = {
        .id   = ESP_CAM_SENSOR_IOC_G_REG,
        .p_u8 = (uint8_t *)&regval,
        .size = sizeof(regval),
    };
    struct v4l2_ext_controls ctrls = {
        .ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL,
        .count      = 1,
        .controls   = &ctrl,
    };
    if (ioctl(s_fd, VIDIOC_G_EXT_CTRLS, &ctrls) != 0) return ESP_FAIL;
    *value = regval.value;
    return ESP_OK;
}

static void ov_boot_apply(void);

// Read back what the sensor actually holds. Writing these registers is not
// proof they stuck: the driver rewrites the whole format array on S_FMT, and
// some OV5647 revisions latch exposure only via group-hold. Without this, a
// silently ignored exposure/gain setting looks identical to a working one.
static void cam_identify(void)
{
    esp_cam_sensor_id_t id = {0};
    struct v4l2_ext_control ctrl = {
        .id   = ESP_CAM_SENSOR_IOC_G_CHIP_ID,
        .p_u8 = (uint8_t *)&id,
        .size = sizeof(id),
    };
    struct v4l2_ext_controls ctrls = {
        .ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL,
        .count      = 1,
        .controls   = &ctrl,
    };
    if (ioctl(s_fd, VIDIOC_G_EXT_CTRLS, &ctrls) != 0) {
        ESP_LOGW(TAG_CAM, "G_CHIP_ID failed -- assuming OV5647 registers");
        s_sensor_pid  = CAM_PID_OV5647;
        s_sensor_name = "OV5647";
        return;
    }
    s_sensor_pid = id.pid;
    if (id.pid == CAM_PID_IMX219)      s_sensor_name = "IMX219";
    else if (id.pid == CAM_PID_OV5647) s_sensor_name = "OV5647";
    else                               s_sensor_name = "?";
    ESP_LOGI(TAG_CAM, "sensor %s PID=0x%04x", s_sensor_name, (unsigned)id.pid);
}

const char *camera_sensor_name(void) { return s_sensor_name; }
uint16_t    camera_sensor_pid(void)  { return s_sensor_pid; }

static uint32_t cam_gain_max(void)
{
    return (s_sensor_pid == CAM_PID_IMX219) ? IMX219_GAIN_MAX : 0x3FFu;
}

static void cam_verify_regs(const char *when)
{
    uint32_t exposure = 0, gain = 0;
    camera_get_exposure(&exposure, &gain);
    ESP_LOGI(TAG_CAM, "regs[%s] %s exposure=%lu (want %d) gain=%lu (want %d)",
             when, s_sensor_name,
             (unsigned long)exposure, CONFIG_ELOTTO_CAM_REG_EXPOSURE,
             (unsigned long)gain, CONFIG_ELOTTO_CAM_REG_GAIN);
}

/* Welford over the mini-run z of ONE measurement window. Separate from
 * s_z_* above, which is cumulative since the last camera_stats_reset() and so
 * spans whole sweep intervals. Owned by the capture task exactly like s_z_*:
 * written here, read only through publish_stats() under s_mutex.
 * ⚠ Zeroed where the window's first bit is PRODUCED (the flush branch in
 * camera_task), not where a caller asks for it. */
static uint32_t s_win_z_n;
static uint64_t s_win_z_sum, s_win_z_sumsq;

/* Every frame pair of ONE measurement window, with the time it was taken:
 * what camera_win_slots() sorts into time slots. t_us counts from the flush
 * REQUEST (camera_ring_flush()), which every node receives within a
 * millisecond of the others — the array's common zero, no clock sync needed.
 * dev = 2·ones − bits of the pair (variance = bits for fair bits).
 * Written by the capture task (entry first, count second); emptied with the
 * window sigma. 448 pairs cover the longest window at the fastest pair cycle. */
#define WIN_PAIR_MAX 448
typedef struct { uint32_t t_us; int32_t dev; uint32_t bits; } win_pair_t;
static win_pair_t        s_wp[WIN_PAIR_MAX];
static volatile uint32_t s_wp_n;
static volatile int64_t  s_wp_t0;

/* Below this many mini-runs the window sigma is not published: a partial
 * window would otherwise report a wild value that reads like a disturbance.
 * A 0,5 s window (the shortest ?run= allows) still yields ~800. */
#define WIN_SIGMA_MIN_N   200u

/* Words of the current pair, handed on in batches. The extractor
 * emits one word per 32 pixels through a callback; appending it here is a
 * store, and process_words() then runs the ring and the statistics over the
 * batch with every counter in a LOCAL — word by word they were a dozen 64-bit
 * read-modify-writes of globals per 32 bits, about a third of the pair.
 * ⚠ Flushed at the end of EVERY pair (diff_and_extract), so no word outlives
 * its pair: the onset flush and the stats resets act at pair boundaries and
 * find the batch empty. */
#define WORD_BATCH 64
static uint32_t s_wb[WORD_BATCH];
static uint8_t  s_wb_raw[WORD_BATCH];
static uint32_t s_wb_n;

/* Ring push, bias, per-mini-run sigma and lag-1..4 bit autocorrelation across
 * the word stream, for the batch in s_wb. */
static void process_words(void)
{
    const uint32_t n = s_wb_n;
    if (n == 0) return;
    s_wb_n = 0;

    // Publish to the consumer first. Never overwrite an unread slot: dropping
    // fresh bits when the consumer is behind is fine (excess entropy), reusing
    // or clobbering them is not. The tail is re-read before any drop, since
    // the consumer only ever moves it forward; head is published once, after
    // the slots it covers.
    uint32_t head = s_ring_head, tail = s_ring_tail, drops = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t next = (head + 1) % RING_WORDS;
        if (next == tail) {
            tail = s_ring_tail;
            if (next == tail) { drops++; continue; }
        }
        s_ring[head] = s_wb[i];
        /* The LSB ones of the pixels behind this word, from the extractor. */
        if (s_ring_raw) s_ring_raw[head] = s_wb_raw[i];
        head = next;
    }
    __sync_synchronize();
    s_ring_head = head;
    s_ring_drops += drops;

    // Statistics cover every extracted word, including dropped ones: /diag must
    // characterise the source itself, not whichever subset got consumed.
    // The batch is cut where a mini-run closes (every WORDS_PER_MINIRUN words);
    // each piece is counted by cam_words_stats(). Bits are packed MSB-first, so a
    // bit L positions later in the stream sits L positions lower in the word;
    // pairs spanning a word boundary are skipped -- that drops 4 of every 32
    // pairs but keeps the estimator unbiased.
    uint32_t ones = 0, ac1 = 0, ac2 = 0, ac3 = 0, ac4 = 0;
    uint32_t run_ones = (uint32_t)s_run_ones, run_bits = (uint32_t)s_run_bits;
    for (uint32_t i = 0; i < n; ) {
        uint32_t room = (MINIRUN_BITS - run_bits) / 32u;     /* >= 1 */
        uint32_t m = (n - i < room) ? n - i : room;
        uint32_t c[5];
        cam_words_stats(&s_wb[i], m, c);
        ones += c[0]; ac1 += c[1]; ac2 += c[2]; ac3 += c[3]; ac4 += c[4];
        run_ones += c[0];
        run_bits += 32u * m;
        i += m;
        if (run_bits >= MINIRUN_BITS) {
            uint64_t o = run_ones;
            s_z_n++;       s_z_sum += o;     s_z_sumsq += o * o;
            /* Same mini-run, second accumulator, window-scoped. */
            s_win_z_n++;   s_win_z_sum += o; s_win_z_sumsq += o * o;
            run_ones = 0;
            run_bits = 0;
        }
    }
    s_bits_extracted += 32u * (uint64_t)n;
    s_ones_count     += ones;
    s_run_ones = run_ones;
    s_run_bits = run_bits;
    s_autocorr_both1[0] += ac1; s_autocorr_pairs[0] += 31u * (uint64_t)n;
    s_autocorr_both1[1] += ac2; s_autocorr_pairs[1] += 30u * (uint64_t)n;
    s_autocorr_both1[2] += ac3; s_autocorr_pairs[2] += 29u * (uint64_t)n;
    s_autocorr_both1[3] += ac4; s_autocorr_pairs[3] += 28u * (uint64_t)n;
}

static void win_stats_zero(void)
{
    s_win_z_n = 0; s_win_z_sum = 0; s_win_z_sumsq = 0;
    s_wp_n = 0;
}

int camera_win_slots(uint32_t slot_us, float *z, int nslots)
{
    enum { MAXS = 16 };
    if (nslots > MAXS) nslots = MAXS;
    for (int s = 0; s < nslots; s++) z[s] = NAN;
    uint32_t n = s_wp_n;
    __sync_synchronize();
    if (n > WIN_PAIR_MAX) n = WIN_PAIR_MAX;
    if (n < 2 || slot_us == 0 || nslots < 1) return 0;

    /* The window's own bias, so a slot says how it sat against the REST of
     * this window: the node's offset and the window's z both drop out. */
    double D = 0.0, B = 0.0;
    for (uint32_t p = 0; p < n; p++) { D += (double)s_wp[p].dev; B += (double)s_wp[p].bits; }
    if (!(B > 0.0)) return 0;
    double dev[MAXS] = {0}, var[MAXS] = {0}, wb[MAXS] = {0}, ws[MAXS] = {0};
    for (uint32_t p = 0; p < n; p++) {
        /* A pair belongs to the two slots whose centres it lies between, in
         * proportion to its distance from each. */
        double x = (double)s_wp[p].t_us / (double)slot_us - 0.5;
        double fl = floor(x), f = x - fl;
        int    i = (int)fl;
        for (int h = 0; h < 2; h++) {
            int    s = i + h;
            double w = h ? f : 1.0 - f;
            if (s < 0 || s >= nslots || !(w > 0.0)) continue;
            dev[s] += w * (double)s_wp[p].dev;
            var[s] += w * w * (double)s_wp[p].bits;
            wb[s]  += w * (double)s_wp[p].bits;
            ws[s]  += w;
        }
    }
    int got = 0;
    for (int s = 0; s < nslots; s++) {
        if (ws[s] < 1.0 || !(var[s] > 0.0)) continue;   /* less than one pair's worth */
        z[s] = (float)((dev[s] - wb[s] * D / B) / sqrt(var[s]));
        got++;
    }
    return got;
}

// diff = b - a per pixel (mod 256), LSB packed. Non-overlapping: caller never
// reuses a or b as the other side of the next pair.
/* Packer state, owned by the extractor (components/elotto_camera/extract.h).
 * It persists across frame pairs because a pair boundary can land mid-word. */
static cam_pack_t s_pack;

/* Frame pairs the capture task must throw away before a measurement window
 * opens. After an exposure change the driver still holds frames captured under
 * the OLD setting, and the ring still holds words extracted from them, so a
 * window opened immediately would score a blend of two settings. Set by
 * camera_stats_reset(); the capture task counts it down and zeroes the
 * statistics when it reaches 0, so the window starts clean. */
static volatile int s_settle_pairs = 0;
/* /linearity sets it for its run: the IMX219 extractor then adds the pixel sum. */
static volatile bool s_px_want = false;

static void emit_word_cb(uint32_t w, uint32_t ro, void *ctx)
{
    (void)ctx;
    s_wb[s_wb_n] = w;
    s_wb_raw[s_wb_n] = (uint8_t)(ro > 255 ? 255 : ro);   /* cannot exceed 32 */
    if (++s_wb_n == WORD_BATCH) process_words();
}

/* One frame pair. The extraction itself lives in extract.c as two
 * implementations the on-target self-test holds against each other; this picks
 * one and does the frame-level bookkeeping around it. */
static void diff_and_extract(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t zeros = 0, any = 0, psum = 0;
    /* The WORD-WISE path. cam_extract_ref() is still compiled in and is still
     * the definition of correct: GET /camtest runs both over the cases on this
     * silicon and compares the emitted words, the zero count, the stuck verdict
     * and the leftover packer state. Do not switch this line without it. */
    /* ⚠ ALWAYS ON: the LSB stream IS the measurement — the emitted words and
     * the monitored bits are the same bits — and a measurement cannot be
     * sampled: every bit the consumer sees must be counted, or the z is over a
     * window nobody can name.
     * ⚠ The loaded cost is unmeasured. Watch ms_extract and cam_mbit on a
     * SLAVE during a session.
     * ⚠ ms_extract does NOT depend on the exposure — the bulk loop has no
     * data-dependent branch, so a frame costs the same whatever is in it. What
     * DOES move ms_extract is which core this task runs on — see
     * ELOTTO_CAM_TASK_CORE in camera.h. Compare ms_extract only between nodes
     * in the same LOAD state. */
    /* An IMX219 frame is MIPI RAW10, 4 pixels in 5 bytes: the word-wise RAW10
     * path. cam_extract_raw10_ref() is the definition of every IMX stream.
     * mean_px is the high 8 bits, so it shares the OV5647's 0..255 scale. */
    /* An IMX219 runs dark and ungated on light: its extractor computes neither
     * the zero count nor the pixel sum, so mean_px and zero_diff stay 0 — except
     * while /linearity runs (s_px_want), which needs mean_px. */
    uint32_t npix;
    if (s_packed_raw10 && s_sensor_pid == CAM_PID_IMX219 && !s_px_want) {
        cam_extract_raw10_lsb(a, b, n, &s_pack, emit_word_cb, NULL,
                              NULL, &any, NULL, &s_raw);
        process_words();
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_stats.frame_pairs++;
        if (!any) s_stats.stuck_frame_count++;
        xSemaphoreGive(s_mutex);
        return;
    }
    if (s_packed_raw10) {
        cam_extract_raw10_fast(a, b, n, &s_pack, emit_word_cb, NULL,
                               &zeros, &any, &psum, &s_raw);
        npix = n / 5 * 4;
    } else {
        cam_extract_fast(a, b, n, &s_pack, emit_word_cb, NULL, &zeros, &any, &psum,
                         &s_raw);
        npix = n;
    }
    process_words();        /* the pair's last partial batch; see WORD_BATCH */

    s_zero_diffs += zeros;
    s_diff_n += npix;
    s_pixel_sum += psum;
    s_pixel_n   += npix;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_stats.frame_pairs++;
    if (!any) s_stats.stuck_frame_count++;
    xSemaphoreGive(s_mutex);
}

/* σ of the mini-run z = (ones − BITS/2)/sqrt(BITS/4) from the integer sums of
 * `ones`: linear in ones, so sd(z) = sd(ones)/sqrt(BITS/4). n−1. */
static double minirun_sigma(uint32_t n, uint64_t sum, uint64_t sumsq)
{
    if (n < 2) return 0.0;
    double dn = (double)n, mu = (double)sum / dn;
    double ss = (double)sumsq - dn * mu * mu;
    return ss > 0.0 ? sqrt(ss / (dn - 1.0)) / sqrt(MINIRUN_BITS * 0.25) : 0.0;
}

static void publish_stats(void)
{
    double bias  = s_bits_extracted ? (double)s_ones_count / (double)s_bits_extracted : 0.0;
    double sigma = minirun_sigma(s_z_n, s_z_sum, s_z_sumsq);
    double elapsed_s = (esp_timer_get_time() - s_stream_start_us) / 1e6;
    double mbps = (elapsed_s > 0) ? (s_bits_extracted / 1e6) / elapsed_s : 0.0;
    /* ABOVE BLACK on the IMX219: it outputs a pedestal of 64 DN (10-bit), 16
     * on this 8-bit scale. Measured only while /linearity runs (s_px_want);
     * otherwise s_pixel_n is 0 and mean_px reads 0. */
    double mean_px = s_pixel_n ? (double)s_pixel_sum / (double)s_pixel_n : 0.0;
    if (s_sensor_pid == CAM_PID_IMX219 && s_pixel_n) mean_px -= IMX219_BLACK_PX;

    /* Cheap: an SAR read, no bus traffic, once per publish and not per frame. */
    if (s_tsens) {
        float t = 0.0f;
        if (temperature_sensor_get_celsius(s_tsens, &t) == ESP_OK) s_die_temp = t;
    }

    /* Reduce the LSB sums to the same two numbers the LSB stream
     * publishes. The mini-run z is (ones - BITS/2)/sqrt(BITS/4) — linear in
     * `ones` — so sd(z) = sd(ones)/sqrt(BITS/4) and the integer sums are
     * sufficient. Var over the completed mini-runs, n-1. */
    double raw_bias = s_raw.bits ? (double)s_raw.ones / (double)s_raw.bits : 0.0;
    double raw_sigma = 0.0;
    if (s_raw.mr_n > 1) {
        double n  = (double)s_raw.mr_n;
        double mu = (double)s_raw.mr_sum / n;
        double ss = (double)s_raw.mr_sumsq - n * mu * mu;
        if (ss > 0.0)
            raw_sigma = sqrt(ss / (n - 1.0)) / sqrt(CAM_RAW_MINIRUN_BITS * 0.25);
    }

    /* The runs statistic, conditioned on the observed proportion of ones —
     * see raw_runs_z in camera.h for why it is not the textbook 1/2 form.
     *   V    = trans + 1                    (runs from transitions)
     *   E[V] = 2*n*pi*(1-pi) + 1
     *   SD[V]= 2*sqrt(n)*pi*(1-pi)          (pi = 1/2: sqrt(n)/2)
     * Guarded on a real window: with pi at 0 or 1 the SD is zero and there is
     * nothing to standardise. */
    double raw_runs_z = 0.0;
    if (s_raw.want_runs && s_raw.bits > 1 && s_raw.ones > 0 &&
        s_raw.ones < s_raw.bits) {
        double n  = (double)s_raw.bits;
        double pi = (double)s_raw.ones / n;
        double q  = pi * (1.0 - pi);
        double sd = 2.0 * sqrt(n) * q;
        if (sd > 0.0)
            raw_runs_z = ((double)s_raw.trans + 1.0 - (2.0 * n * q + 1.0)) / sd;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_stats.ready             = true;
    s_stats.bits_extracted    = s_bits_extracted;
    s_stats.ones_count        = s_ones_count;
    s_stats.bias              = bias;
    s_stats.sigma             = sigma;
    s_stats.sigma_samples     = s_z_n;
    /* Published as 0/0 until the window has enough mini-runs to mean anything;
     * the reader treats 0 samples as "no value", not as a quiet window. */
    s_stats.win_sigma_samples = (s_win_z_n >= WIN_SIGMA_MIN_N) ? (int)s_win_z_n : 0;
    s_stats.win_sigma         = (s_win_z_n >= WIN_SIGMA_MIN_N)
        ? minirun_sigma(s_win_z_n, s_win_z_sum, s_win_z_sumsq) : 0.0;
    s_stats.mean_pixel_level  = mean_px;
    s_stats.mbit_per_sec      = mbps;
    s_stats.zero_diff_frac    = s_diff_n ? (double)s_zero_diffs / (double)s_diff_n : 0.0;
    s_stats.raw_bias          = raw_bias;
    s_stats.raw_sigma         = raw_sigma;
    s_stats.raw_sigma_samples = s_raw.mr_n;
    s_stats.raw_bits          = s_raw.bits;
    s_stats.raw_trans         = s_raw.trans;
    s_stats.raw_runs_z        = raw_runs_z;
    s_stats.die_temp_c        = s_die_temp;
    s_stats.ring_drops        = s_ring_drops;
    s_stats.consumer_waits    = s_consumer_waits;
    s_stats.consume_mbit_per_sec = (s_cons_us > 0)
        ? (double)s_cons_bits / (double)s_cons_us   /* bit/us == Mbit/s */
        : 0.0;
    s_stats.stalls            = s_stalls;
    double np = (double)(s_acct_pairs ? s_acct_pairs : 1);
    s_stats.ms_pair           = s_us_cycle / np / 1000.0;
    s_stats.ms_wait           = s_us_wait  / np / 1000.0;
    s_stats.ms_extract        = s_us_ext   / np / 1000.0;
    s_stats.ms_rest           = s_us_rest  / np / 1000.0;
    // Pearson r for two Bernoulli(p) variables: (E[xy] - p^2) / (p(1-p))
    double var = bias * (1.0 - bias);
    for (int L = 0; L < 4; L++) {
        s_stats.autocorr_lag[L] = (s_autocorr_pairs[L] && var > 0.0)
            ? (((double)s_autocorr_both1[L] / (double)s_autocorr_pairs[L]) - bias * bias) / var
            : 0.0;
    }
    xSemaphoreGive(s_mutex);
}

/* Zero every accumulator that describes the entropy and restart the rate clock,
 * so camera_get_stats() from here on describes ONLY the window that starts now.
 *
 * The ring is emptied too: it holds words extracted under the previous setting,
 * and a consumer draining them would be measuring the old configuration.
 *
 * Called from the capture task once the settle countdown expires, so it cannot
 * race the producer. The health counters (ring_drops / consumer_waits / stalls)
 * are deliberately NOT reset — other code reads them as lifetime totals. */
static void stats_reset_locked(void)
{
    s_bits_extracted = 0; s_ones_count = 0;
    s_run_ones = 0; s_run_bits = 0;
    s_z_sum = 0; s_z_sumsq = 0; s_z_n = 0;
    /* A sweep or a /expose opens a new window too, so the window-scoped
     * accumulator goes with it. Without this a sweep would leave the
     * previous window's mini-runs standing in front of the next one. */
    win_stats_zero();
    for (int L = 0; L < 4; L++) { s_autocorr_both1[L] = 0; s_autocorr_pairs[L] = 0; }
    s_pixel_sum = 0; s_pixel_n = 0;
    s_zero_diffs = 0; s_diff_n = 0;
    memset(&s_raw, 0, sizeof(s_raw));    // LSB monitor, same window as the rest
    /* Re-arm the runs channel: the memset above cleared the flag with the
     * counters. Arming it HERE and nowhere else is the contract — the channel
     * carries one bit of state across calls, and toggling it inside an open
     * window would make trans/bits describe two different spans. */
    s_raw.want_runs = s_raw_runs_on;
    s_us_wait = 0; s_us_ext = 0; s_us_rest = 0; s_us_cycle = 0;
    s_acct_pairs = 0; s_last_pair_us = 0;
    s_cons_bits = 0; s_cons_us = 0;   // same window as everything else here
    memset(&s_pack, 0, sizeof(s_pack));  // a half-packed pair must not straddle
    ring_reset_tail();                   // drop unread old-setting words
    s_stream_start_us = esp_timer_get_time();

    /* The PUBLISHED snapshot has to be zeroed too, not just the accumulators it
     * is computed from. publish_stats() only refreshes it after a pair has been
     * extracted, so a reader polling in the gap between the reset and the next
     * pair would be served the pre-reset window — and would have no way to tell.
     * Zeroing here makes an unmeasured window look empty, which is what it is.
     *
     * The health counters stay cumulative on purpose: ring_drops, consumer_waits
     * and stalls are read elsewhere as lifetime totals. */
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_stats.frame_pairs       = 0;
    s_stats.stuck_frame_count = 0;
    s_stats.bits_extracted    = 0;
    s_stats.ones_count        = 0;
    s_stats.bias              = 0.0;
    s_stats.sigma             = 0.0;
    s_stats.sigma_samples     = 0;
    s_stats.win_sigma         = 0.0;
    s_stats.win_sigma_samples = 0;
    s_stats.raw_bias          = 0.0;
    s_stats.raw_sigma         = 0.0;
    s_stats.raw_sigma_samples = 0;
    s_stats.raw_bits          = 0;
    s_stats.raw_trans         = 0;
    s_stats.raw_runs_z        = 0.0;
    s_stats.mean_pixel_level  = 0.0;
    s_stats.mbit_per_sec      = 0.0;
    s_stats.consume_mbit_per_sec = 0.0;
    s_stats.zero_diff_frac    = 0.0;
    s_stats.ms_pair = 0.0; s_stats.ms_wait = 0.0;
    s_stats.ms_extract = 0.0; s_stats.ms_rest = 0.0;
    for (int L = 0; L < 4; L++) s_stats.autocorr_lag[L] = 0.0;
    xSemaphoreGive(s_mutex);
}

static void camera_task(void *arg)
{
    // Hold both frames of a pair dequeued at once rather than copying the
    // first aside: a 640 KB PSRAM-to-PSRAM memcpy per pair cost more time
    // than the diff itself. BUFFER_COUNT=4 leaves 2 queued to the driver
    // while we hold 2.
    struct v4l2_buffer first;
    bool have_first = false;
    int  yield_ctr = 0;
    int64_t pair_wait_us = 0;       // DQBUF time for BOTH frames of this pair
    int64_t t_first_us = 0;         // when the pair's first frame was dequeued
    s_stream_start_us = esp_timer_get_time();

    while (1) {
        struct v4l2_buffer buf = {
            .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
            .memory = V4L2_MEMORY_MMAP,
        };
        if (s_probe_req > 0) {
            /* Give the driver every buffer first: the point is to measure the
             * sensor, so it must never be waiting on us for somewhere to put a
             * frame. The first frame only starts the clock -- it may have been
             * finished long before the probe began. */
            if (have_first) { ioctl(s_fd, VIDIOC_QBUF, &first); have_first = false; }
            int n = s_probe_req, got = 0;
            int64_t tp0 = 0;
            while (got <= n) {
                struct v4l2_buffer pb = {
                    .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                    .memory = V4L2_MEMORY_MMAP,
                };
                if (ioctl(s_fd, VIDIOC_DQBUF, &pb) != 0) break;
                if (pb.flags & V4L2_BUF_FLAG_DONE) {
                    if (got == 0) tp0 = esp_timer_get_time();
                    got++;
                }
                ioctl(s_fd, VIDIOC_QBUF, &pb);
            }
            int64_t dtp = esp_timer_get_time() - tp0;
            s_probe_fps = (got > 1 && dtp > 0) ? (double)(got - 1) * 1e6 / (double)dtp : 0.0;
            s_probe_req = 0;
            /* The probe extracted nothing for ~n frame times, which would sit
             * in mbit_s and in the pair accounting as a hole. Start the window
             * again rather than publish a diluted one. */
            stats_reset_locked();
            pair_wait_us = 0;
            s_probe_done = true;
            continue;
        }

        int64_t t_dq = esp_timer_get_time();
        int dq_rc = ioctl(s_fd, VIDIOC_DQBUF, &buf);
        pair_wait_us += esp_timer_get_time() - t_dq;
        if (dq_rc != 0) {
            ESP_LOGW(TAG_CAM, "DQBUF failed");
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (!(buf.flags & V4L2_BUF_FLAG_DONE)) {
            ioctl(s_fd, VIDIOC_QBUF, &buf);
            continue;
        }

        if (!have_first) {
            first = buf;
            have_first = true;
            t_first_us = esp_timer_get_time();
            continue;               // keep this buffer; do not requeue yet
        }

        // Settling after a parameter change: throw the pair away rather than
        // extract from it, then open the window cleanly on the last one.
        if (s_settle_pairs > 0) {
            // Reset FIRST, clear the flag second. camera_stats_settled() is the
            // caller's signal that the window is open, and the caller runs at a
            // higher priority than this task — so a flag cleared before the
            // reset lets it read the previous setting's numbers and call them
            // the new window's.
            if (s_settle_pairs == 1) stats_reset_locked();
            s_settle_pairs--;
            ioctl(s_fd, VIDIOC_QBUF, &first);
            ioctl(s_fd, VIDIOC_QBUF, &buf);
            have_first = false;
            pair_wait_us = 0;       // a discarded pair times nothing
            s_last_pair_us = 0;
            vTaskDelay(1);
            continue;
        }

        /* The first pair after a flush request is not extracted at all
         *: both its frames may predate the request (queued in the
         * driver, or finished while the previous pair was extracted). Its
         * buffers go straight back; the NEXT pair opens the window below. */
        if (s_flush_pairs > 0 && s_flush_discard > 0) {
            s_flush_discard--;
            ioctl(s_fd, VIDIOC_QBUF, &first);
            ioctl(s_fd, VIDIOC_QBUF, &buf);
            have_first = false;
            pair_wait_us = 0;       // a discarded pair times nothing
            s_last_pair_us = 0;
            continue;
        }

        /* Drop everything produced BEFORE this pair, then let this pair and any
         * further owed pairs refill the ring. The packer goes too: it can hold
         * up to 31 bits of the previous pair, which would otherwise be the one
         * pre-window remnant left in an otherwise fresh window. */
        if (s_flush_pairs > 0 && !s_flush_dropped) {
            ring_reset_tail();
            memset(&s_pack, 0, sizeof(s_pack));
            /* The window's first bit starts HERE, so the window sigma does too
             *. This is the only place that knows it: the consumer asks
             * for a flush and then waits, and everything produced before this
             * line belongs to the previous window. */
            win_stats_zero();
            s_flush_dropped = true;
        }

        if (s_dump_req && s_dump_a && s_dump_b &&
            s_frame_size >= CAM_DUMP_N && s_dump_off <= s_frame_size - CAM_DUMP_N) {
            memcpy(s_dump_a, (const uint8_t *)s_bufs[first.index] + s_dump_off, CAM_DUMP_N);
            memcpy(s_dump_b, (const uint8_t *)s_bufs[buf.index]   + s_dump_off, CAM_DUMP_N);
            s_dump_req  = false;
            s_dump_done = true;
        }

        int64_t t_ext0 = esp_timer_get_time();
        uint64_t wp_b0 = s_bits_extracted, wp_o0 = s_ones_count;
        cam_autoload_arm(s_bufs[first.index], s_bufs[buf.index], s_frame_size);
        diff_and_extract(s_bufs[first.index], s_bufs[buf.index], s_frame_size);
        int64_t t_ext1 = esp_timer_get_time();

        /* The pair into the window's time log, stamped midway between the
         * dequeue of its two frames. Same code on every node, so the constant
         * lag between exposure and dequeue cancels across the array. */
        {
            uint32_t wn = s_wp_n;
            int64_t  dt = (t_first_us + t_ext0) / 2 - s_wp_t0;
            if (wn < WIN_PAIR_MAX && dt >= 0 && dt < 0xFFFFFFFFLL) {
                uint32_t nb = (uint32_t)(s_bits_extracted - wp_b0);
                uint32_t no = (uint32_t)(s_ones_count - wp_o0);
                s_wp[wn].t_us = (uint32_t)dt;
                s_wp[wn].dev  = 2 * (int32_t)no - (int32_t)nb;
                s_wp[wn].bits = nb;
                __sync_synchronize();
                s_wp_n = wn + 1;
            }
        }

        publish_stats();

        s_bs_busy = true;
        __sync_synchronize();
        if (s_bs_on)
            cam_bitscan_pair(&s_bs, s_bufs[first.index], s_bufs[buf.index],
                             s_frame_size, s_packed_raw10);
        s_bs_busy = false;
        __sync_synchronize();   // publish the clear before the HTTP core polls it

        ioctl(s_fd, VIDIOC_QBUF, &first);
        ioctl(s_fd, VIDIOC_QBUF, &buf);
        have_first = false;         // next pair starts fresh -- non-overlapping

        /* Book the pair. Committed together and only from the second pair on,
         * so all four accumulators cover exactly the same set of pairs and
         * ms_pair is comparable with ms_wait + ms_extract + ms_rest. The
         * remainder is the yield below plus preemption by anything above this
         * task -- it is not an error term to be explained away, it is the part
         * of the cycle this loop does not own. */
        int64_t t_end = esp_timer_get_time();
        if (s_last_pair_us) {
            s_us_cycle += (uint64_t)(t_end - s_last_pair_us);
            s_us_wait  += (uint64_t)pair_wait_us;
            s_us_ext   += (uint64_t)(t_ext1 - t_ext0);
            s_us_rest  += (uint64_t)(t_end - t_ext1);
            s_acct_pairs++;
        }
        s_last_pair_us = t_end;
        pair_wait_us = 0;

        if (s_flush_pairs > 0 && s_flush_dropped && --s_flush_pairs == 0)
            s_flush_done = true;

        /* ⚠ This loop DOES block on DQBUF at idle — the sensor delivers fewer
         * fps than the datasheet implies, and a loop waiting on frames absorbs
         * a CPU saving without changing its rate.
         * ⚠ Under measurement LOAD the picture inverts: extraction is
         * preempted, so the loop misses frames instead of waiting for them and
         * CPU spent here is not free during a session.
         *
         * Yield every CAM_YIELD_PAIRS pairs: ~200 ms between yields is nowhere
         * near the 5 s task watchdog, every task that matters runs ABOVE this
         * one (elotto_task at 5, the network stack far higher), and only the
         * idle task is below. */
        if (++yield_ctr >= CAM_YIELD_PAIRS) { yield_ctr = 0; vTaskDelay(1); }
    }
}

esp_err_t camera_init(void)
{
#if !CONFIG_ELOTTO_CAM_ENABLE
    ESP_LOGW(TAG_CAM, "disabled (CONFIG_ELOTTO_CAM_ENABLE=n) -- enable and set pins via "
             "idf.py menuconfig -> Elotto Camera (OV5647, Phase 0 entropy bring-up)");
    return ESP_ERR_NOT_SUPPORTED;
#else
    tsens_start();          /* covariate for the offset monitor; NAN if unavailable */
    raw_runs_arm_initial(); /* off at boot; sweep arms it */
    esp_err_t ret;

    /* Do-not-double-init: the boot path calls this once, but a defensive guard
     * costs one branch and stops a second call from leaking the ring/mutex and
     * spawning a second capture task over the same fd. */
    if (s_fd >= 0) return ESP_OK;

    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;

    s_ring = heap_caps_malloc(RING_WORDS * sizeof(uint32_t),
                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    /* 16 KB beside the word ring, PSRAM. If THIS one fails the node still
     * measures — camera_read_word() is unaffected and only the LSB-ones
     * side channel goes away. Never a precondition for a measurement. */
    s_ring_raw = heap_caps_malloc(RING_WORDS, MALLOC_CAP_SPIRAM);
    if (!s_ring) {
        ESP_LOGE(TAG_CAM, "word ring alloc failed (%u bytes, needs internal RAM)",
                 (unsigned)(RING_WORDS * sizeof(uint32_t)));
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }

#if CONFIG_ELOTTO_CAM_XCLK_PIN > 0
    esp_cam_sensor_xclk_config_t xclk_cfg = {
        .esp_clock_router_cfg = {
            .xclk_pin     = CONFIG_ELOTTO_CAM_XCLK_PIN,
            .xclk_freq_hz = CONFIG_ELOTTO_CAM_XCLK_FREQ,
        },
    };
    ret = esp_cam_sensor_xclk_allocate(ESP_CAM_SENSOR_XCLK_ESP_CLOCK_ROUTER, &s_xclk_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_CAM, "xclk allocate failed: %s", esp_err_to_name(ret));
        goto fail;
    }
    ret = esp_cam_sensor_xclk_start(s_xclk_handle, &xclk_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_CAM, "xclk start failed: %s", esp_err_to_name(ret));
        goto fail;
    }
#else
    ESP_LOGI(TAG_CAM, "XCLK pin disabled (-1) -- assuming the camera module supplies its own clock");
#endif

    static const esp_video_init_csi_config_t csi_config = {
        .sccb_config = {
            .init_sccb = true,
            .i2c_config = {
                .port    = CONFIG_ELOTTO_CAM_SCCB_I2C_PORT,
                .scl_pin = CONFIG_ELOTTO_CAM_SCL_PIN,
                .sda_pin = CONFIG_ELOTTO_CAM_SDA_PIN,
            },
            .freq = CONFIG_ELOTTO_CAM_SCCB_I2C_FREQ,
        },
        .reset_pin = CONFIG_ELOTTO_CAM_RESET_PIN,
        .pwdn_pin  = CONFIG_ELOTTO_CAM_PWDN_PIN,
    };
    const esp_video_init_config_t cam_config = { .csi = &csi_config };

    ret = esp_video_init(&cam_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_CAM, "esp_video_init failed: %s", esp_err_to_name(ret));
        goto fail;
    }
    s_video_inited = true;

    s_fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDWR);
    if (s_fd < 0) {
        ESP_LOGE(TAG_CAM, "open %s failed", ESP_VIDEO_MIPI_CSI_DEVICE_NAME);
        ret = ESP_FAIL;
        goto fail;
    }

    // Use the sensor's default/native format (index 0) instead of hardcoding
    // a fourcc+resolution -- keeps this independent of the OV5647 Kconfig
    // format choice (RAW8 800x800 by default).
    struct v4l2_fmtdesc fmtdesc = { .index = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    if (ioctl(s_fd, VIDIOC_ENUM_FMT, &fmtdesc) != 0) {
        ESP_LOGE(TAG_CAM, "ENUM_FMT failed");
        ret = ESP_FAIL;
        goto fail;
    }
    struct v4l2_frmsizeenum frmsize = { .index = 0, .pixel_format = fmtdesc.pixelformat };
    if (ioctl(s_fd, VIDIOC_ENUM_FRAMESIZES, &frmsize) != 0) {
        ESP_LOGE(TAG_CAM, "ENUM_FRAMESIZES failed");
        ret = ESP_FAIL;
        goto fail;
    }

    struct v4l2_format fmt = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .fmt.pix.width       = frmsize.discrete.width,
        .fmt.pix.height      = frmsize.discrete.height,
        .fmt.pix.pixelformat = fmtdesc.pixelformat,
    };
    if (ioctl(s_fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGE(TAG_CAM, "S_FMT failed");
        ret = ESP_FAIL;
        goto fail;
    }
    s_frame_w = fmt.fmt.pix.width;
    s_frame_h = fmt.fmt.pix.height;
    s_fourcc  = fmt.fmt.pix.pixelformat;
    /* The layout follows the FOURCC, not sizeimage. esp_video leaves
     * sizeimage 0 for the IMX219's BG10, and the old w*h fallback made a packed
     * RAW10 frame look like RAW8. */
    uint32_t pf = fmt.fmt.pix.pixelformat;
    s_packed_raw10 = (pf == V4L2_PIX_FMT_SBGGR10 || pf == V4L2_PIX_FMT_SGBRG10 ||
                      pf == V4L2_PIX_FMT_SGRBG10 || pf == V4L2_PIX_FMT_SRGGB10);
    uint32_t need = s_frame_w * s_frame_h;
    if (s_packed_raw10) need = need / 4 * 5;
    s_frame_size = (fmt.fmt.pix.sizeimage >= need) ? fmt.fmt.pix.sizeimage : need;
    ESP_LOGI(TAG_CAM, "format " V4L2_FMT_STR " %ux%u size=%u",
             V4L2_FMT_STR_ARG(fmt.fmt.pix.pixelformat),
             (unsigned)fmt.fmt.pix.width, (unsigned)fmt.fmt.pix.height, (unsigned)s_frame_size);

    cam_identify();

    uint32_t boot_g = (uint32_t)CONFIG_ELOTTO_CAM_REG_GAIN;
    if (boot_g > cam_gain_max()) boot_g = cam_gain_max();
    /* Dark operation boots ON its fixed rung, so the first sweep of a session
     * finds nothing to change and owes no settle pause. */
    uint32_t boot_e = cam_dark() ? IMX_DARK_EXPOSURE
                                 : (uint32_t)CONFIG_ELOTTO_CAM_REG_EXPOSURE;
    if (!camera_set_exposure(boot_e, boot_g))
        ESP_LOGW(TAG_CAM, "boot exposure/gain did not latch");
    if (s_sensor_pid != CAM_PID_IMX219) ov_boot_apply();
    cam_verify_regs("after-write");

    struct v4l2_requestbuffers req = {
        .count  = CAM_BUF_COUNT,
        .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(s_fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG_CAM, "REQBUFS failed");
        ret = ESP_FAIL;
        goto fail;
    }

    for (int i = 0; i < CAM_BUF_COUNT; i++) {
        struct v4l2_buffer buf = {
            .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
            .memory = V4L2_MEMORY_MMAP,
            .index  = i,
        };
        if (ioctl(s_fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG_CAM, "QUERYBUF[%d] failed", i);
            ret = ESP_FAIL;
            goto fail;
        }
        s_bufs[i] = (uint8_t *)mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, buf.m.offset);
        if (s_bufs[i] == MAP_FAILED) {
            ESP_LOGE(TAG_CAM, "mmap[%d] failed", i);
            s_bufs[i] = NULL;
            ret = ESP_FAIL;
            goto fail;
        }
        s_buf_len[i] = buf.length;
        /* Never read past what the driver mapped: a frame size derived from the
         * format must fit the buffer it lives in. */
        if (buf.length < s_frame_size) {
            ESP_LOGE(TAG_CAM, "buffer %d is %lu B, frame needs %lu -- clamped",
                     i, (unsigned long)buf.length, (unsigned long)s_frame_size);
            s_frame_size = s_packed_raw10 ? buf.length / 5 * 5 : buf.length;
        }
        if (ioctl(s_fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG_CAM, "QBUF[%d] failed", i);
            ret = ESP_FAIL;
            goto fail;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG_CAM, "STREAMON failed");
        ret = ESP_FAIL;
        goto fail;
    }

    cam_verify_regs("after-streamon");   // STREAMON rewrites sensor regs; confirm ours survived
    /* PINNED, not floating: the consumer is pinned to the other core. See the
     * factor-of-two note at ELOTTO_CAM_TASK_CORE in camera.h. */
    if (xTaskCreatePinnedToCore(camera_task, "cam_task", 8192, NULL,
                                ELOTTO_CAM_TASK_PRIO, NULL,
                                ELOTTO_CAM_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG_CAM, "capture task create failed");
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    ESP_LOGI(TAG_CAM, "streaming, extraction task started");
    return ESP_OK;

fail:
    /* Unwind in reverse order of acquisition, so a failed bring-up leaves the
     * node clean enough for the boot path to report a camera fault (and for a
     * later retry). Every step is idempotent against a partially-built state. */
    if (s_fd >= 0) {
        int type_off = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(s_fd, VIDIOC_STREAMOFF, &type_off);
        cam_autoload_off();
        for (int i = 0; i < CAM_BUF_COUNT; i++) {
            if (s_bufs[i] && s_bufs[i] != MAP_FAILED)
                munmap(s_bufs[i], s_buf_len[i]);
            s_bufs[i] = NULL;
            s_buf_len[i] = 0;
        }
        close(s_fd);
        s_fd = -1;
    }
    if (s_video_inited) esp_video_deinit();
#if CONFIG_ELOTTO_CAM_XCLK_PIN > 0
    if (s_xclk_handle) esp_cam_sensor_xclk_free(s_xclk_handle);
#endif
    if (s_ring) { heap_caps_free(s_ring); s_ring = NULL; }
    if (s_mutex) { vSemaphoreDelete(s_mutex); s_mutex = NULL; }
    return ret;
#endif
}

bool camera_is_ready(void)
{
    bool ready;
    if (!s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    ready = s_stats.ready;
    xSemaphoreGive(s_mutex);
    return ready;
}

/* The one implementation of the tail protocol: n words, in ring order, plus
 * (if out_raw) the LSB ones count of the very pixels each word came from, so
 * the word and its count stay one unit.
 *
 * Block-wise: the readiness check (a take and give of s_mutex) runs
 * once per call, and the fences once per contiguous run of the ring, not once
 * per word.
 *
 * ⚠ *out_raw is 0 and the return still true when the parallel ring is missing
 * — the node measures, it just has no LSB channel. Callers must treat a
 * missing channel as absent, never as a raw ones count of zero, so the flag
 * says which: camera_raw_stream_ok().
 * ⚠ Do NOT mix the raw and plain readers inside one window. Both advance the
 * same tail; interleaving them silently splits the raw count across two
 * accumulators and the LSB z ends up over a shorter window than the
 * LSB one. */
static bool read_words(uint32_t *out, uint32_t *out_raw, uint32_t n)
{
    if (!s_ring || !camera_is_ready()) return false;

    TickType_t waited = 0;
    const TickType_t limit = pdMS_TO_TICKS(CAM_STALL_TIMEOUT_MS);

    while (n > 0) {
        while (s_ring_tail == s_ring_head) {
            if (waited == 0) s_consumer_waits++;
            if (waited >= limit) {
                s_stalls++;
                return false;   // caller faults the node rather than hanging
            }
            vTaskDelay(1);      // wait for real bits; never invent them
            waited++;
        }

        /* Raised BEFORE the tail is touched, so a producer reset either
         * completes entirely ahead of this (caught by the re-test below) or
         * waits for the bump. See the note on s_consumer_active above. */
        s_consumer_active = true;
        __sync_synchronize();
        /* ONE read of each volatile index, into locals. Both rings are then
         * indexed with the same value, so a word and its LSB count cannot
         * come from different slots. Only the producer moves head, and only
         * forward, so every slot in [t, h) is published. */
        uint32_t t = s_ring_tail;
        uint32_t h = s_ring_head;
        if (t == h) {                       // a reset landed in the gap
            s_consumer_active = false;
            __sync_synchronize();
            continue;                       // honour the flush, wait again
        }

        /* The contiguous stretch from t: up to head, or to the array's end
         * when head has wrapped (the next pass starts at slot 0). */
        uint32_t k = (h > t ? h : RING_WORDS) - t;
        if (k > n) k = n;
        memcpy(out, &s_ring[t], k * sizeof(uint32_t));
        if (out_raw) {
            for (uint32_t i = 0; i < k; i++)
                out_raw[i] = s_ring_raw ? s_ring_raw[t + i] : 0u;
            out_raw += k;
        }
        __sync_synchronize();
        s_ring_tail = (t + k) % RING_WORDS;
        __sync_synchronize();
        s_consumer_active = false;

        out += k;
        n   -= k;
        waited = 0;             // the stall limit is per wait, as it was per word
    }
    return true;
}

bool camera_read_words(uint32_t *out, uint32_t n)
{
    return read_words(out, NULL, n);
}

bool camera_read_word_raw(uint32_t *out, uint32_t *out_raw)
{
    return read_words(out, out_raw, 1);
}

/* Bits/us is Mbit/s exactly (1e6 cancels), so no scaling is needed at either
 * end. The mutex is the same one publish_stats() takes; this runs once per run,
 * so the contention is nil. A run that produced no bits or took no measurable
 * time is dropped rather than divided. */
void camera_note_consumed(uint64_t bits, int64_t us)
{
    if (bits == 0 || us <= 0) return;
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_cons_bits += bits;
    s_cons_us   += us;
    xSemaphoreGive(s_mutex);
}

/* Every reader is read_words() with a count and an optional side array.
 * Forwarders rather than copies of the sequence above, so the tail protocol
 * has one implementation. */
bool camera_read_word(uint32_t *out)
{
    return read_words(out, NULL, 1);
}

bool camera_raw_stream_ok(void) { return s_ring_raw != NULL; }

/* ── Calibration control (exposure sweep) ─────────────────────────────── */

void camera_stats_reset(int settle_pairs)
{
    if (settle_pairs < 1) settle_pairs = 1;
    s_settle_pairs = settle_pairs;       // capture task resets once it hits 0
}

bool camera_stats_settled(void)
{
    return s_settle_pairs == 0;
}

/* OV5647 boot settings, kept in NVS (namespace "cam") and applied ONCE, after
 * S_FMT and before streaming. ⚠ Never live: writing 0x5000 while the sensor
 * streams stalled its MIPI output (frame_pairs froze, stalls stayed 0).
 *  - isp: on-chip pixel processing in 0x5000 (ISP CTRL00). The driver's format
 *    table sets 0xff (all bits); OV_ISP_PROC_BITS clears bit 7 lens shading
 *    (position-dependent gain, then rounding), bits 2/1 black/white
 *    defect-pixel cancel and bit 0 (colour interpolation per the OV5640/OV5645
 *    tables in this driver) → 0x5000 = 0x78. Bit 0 acts on RAW: set, the LSB
 *    carries lag-2/lag-4 autocorrelation (z 2..6) and its bias sits lower.
 *    Bits 6,5,4,3 stay set; bit 5 (RAW gamma) shows no effect on the LSB.
 *    Default OFF. Verify any other mask via POST /expose?reg=0x5000&val=
 *    (NVS, reboot) and /camtest?bitscan= before changing this.
 *  - black level target 0x4009 (10-bit DN, mean_px ≈ target/4) is raised to
 *    OV_BLC_TARGET before the overrides. ⚠ The driver never writes 0x4009; 16
 *    is the reset default. At 16 the dark noise sits at code 0 and is clipped:
 *    LSB bias 0,35–0,46, σ 1,6–2,6, Bayer-periodic autocorrelation. From 32 up
 *    the raw LSB passes every gate.
 *  - regs: up to OV_BOOT_REGS_MAX raw register overrides, written last. */
#define OV_ISP_REG        0x5000
#define OV_ISP_PROC_BITS  0x87u
#define OV_BLC_TARGET_REG 0x4009
#define OV_BLC_TARGET     0x80u
#define OV_BOOT_REGS_MAX  8
#define OV_NVS_NS         "cam"

typedef struct { uint16_t reg; uint8_t val; uint8_t used; } ov_boot_reg_t;

static int           s_ov_isp = -1;       // live state: 1/0, -1 = not an OV5647
static uint8_t       s_ov_boot_isp = 0;   // NVS value the next boot applies
static ov_boot_reg_t s_ov_regs[OV_BOOT_REGS_MAX];

static void ov_boot_load(void)
{
    nvs_handle_t h;
    if (nvs_open(OV_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v;
    if (nvs_get_u8(h, "isp", &v) == ESP_OK) s_ov_boot_isp = v ? 1 : 0;
    size_t len = sizeof(s_ov_regs);
    if (nvs_get_blob(h, "regs", s_ov_regs, &len) != ESP_OK || len != sizeof(s_ov_regs))
        memset(s_ov_regs, 0, sizeof(s_ov_regs));
    nvs_close(h);
}

static esp_err_t ov_boot_save(void)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(OV_NVS_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_set_u8(h, "isp", s_ov_boot_isp);
    if (e == ESP_OK) e = nvs_set_blob(h, "regs", s_ov_regs, sizeof(s_ov_regs));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

static bool ov_reg_set_verify(uint32_t reg, uint32_t v)
{
    cam_reg_write(reg, v);
    uint32_t rb = 0;
    if (cam_reg_read(reg, &rb) != ESP_OK || rb != v) {
        ESP_LOGW(TAG_CAM, "boot reg 0x%04lx did not latch: wrote 0x%02lx, read 0x%02lx",
                 (unsigned long)reg, (unsigned long)v, (unsigned long)rb);
        return false;
    }
    return true;
}

static void ov_boot_apply(void)
{
    ov_boot_load();
    uint32_t v = 0;
    if (cam_reg_read(OV_ISP_REG, &v) == ESP_OK) {
        v = s_ov_boot_isp ? (v | OV_ISP_PROC_BITS) : (v & ~OV_ISP_PROC_BITS);
        if (ov_reg_set_verify(OV_ISP_REG, v)) s_ov_isp = s_ov_boot_isp;
    }
    ESP_LOGI(TAG_CAM, "OV5647 ISP processing %s", s_ov_isp == 1 ? "ON" : "OFF");
    if (!ov_reg_set_verify(OV_BLC_TARGET_REG, OV_BLC_TARGET))
        ESP_LOGW(TAG_CAM, "black level target not set -- dark LSB will be clipped");
    for (int i = 0; i < OV_BOOT_REGS_MAX; i++) {
        if (!s_ov_regs[i].used) continue;
        bool ok = ov_reg_set_verify(s_ov_regs[i].reg, s_ov_regs[i].val);
        ESP_LOGI(TAG_CAM, "boot reg 0x%04x = 0x%02x %s",
                 s_ov_regs[i].reg, s_ov_regs[i].val, ok ? "" : "(DID NOT LATCH)");
    }
}

int camera_get_isp(void)
{
    return s_ov_isp;
}

/* Apply exposure/gain and CONFIRM by read-back. Writing these registers is not
 * proof they stuck — the driver rewrites the format array on S_FMT and some
 * OV5647 revisions latch exposure only via group-hold — and a calibration that
 * silently failed to apply a setting would score the previous one and "choose"
 * it. Returns false if the sensor did not take the value. */
bool camera_set_exposure(uint32_t exposure, uint32_t gain)
{
    if (s_fd < 0) return false;
    if (exposure < 1) exposure = 1;
    if (exposure > 0xFFFF) exposure = 0xFFFF;
    uint32_t gmax = cam_gain_max();
    if (gain > gmax) gain = gmax;

    if (s_sensor_pid == CAM_PID_IMX219) {
        /* Group hold, then coarse integration (16-bit BE) and analog gain. */
        cam_reg_write(0x0104, 1);
        cam_reg_write(0x015A, (exposure >> 8) & 0xFF);
        cam_reg_write(0x015B, exposure & 0xFF);
        cam_reg_write(0x0157, gain & 0xFF);
        cam_reg_write(0x0104, 0);
    } else {
        cam_reg_write(0x3503, 0x03);                       // keep AEC/AGC manual
        cam_reg_write(0x350a, (gain >> 8) & 0x03);
        cam_reg_write(0x350b, gain & 0xFF);
        cam_reg_write(0x3500, (exposure >> 12) & 0x0F);
        cam_reg_write(0x3501, (exposure >> 4) & 0xFF);
        cam_reg_write(0x3502, (exposure << 4) & 0xF0);
    }

    uint32_t re = 0, rg = 0;
    camera_get_exposure(&re, &rg);
    if (re != exposure || rg != gain) {
        ESP_LOGW(TAG_CAM, "exposure/gain did not latch: wrote %lu/%lu, read %lu/%lu",
                 (unsigned long)exposure, (unsigned long)gain,
                 (unsigned long)re, (unsigned long)rg);
        return false;
    }
    return true;
}

void camera_get_exposure(uint32_t *exposure, uint32_t *gain)
{
    if (s_sensor_pid == CAM_PID_IMX219) {
        uint32_t eh = 0, el = 0, g = 0;
        cam_reg_read(0x015A, &eh); cam_reg_read(0x015B, &el);
        cam_reg_read(0x0157, &g);
        if (exposure) *exposure = ((eh & 0xFF) << 8) | (el & 0xFF);
        if (gain)     *gain     = g & 0xFF;
        return;
    }
    uint32_t e0 = 0, e1 = 0, e2 = 0, g0 = 0, g1 = 0;
    cam_reg_read(0x3500, &e0); cam_reg_read(0x3501, &e1); cam_reg_read(0x3502, &e2);
    cam_reg_read(0x350a, &g0); cam_reg_read(0x350b, &g1);
    if (exposure) *exposure = ((e0 & 0x0F) << 12) | ((e1 & 0xFF) << 4) | ((e2 & 0xF0) >> 4);
    if (gain)     *gain     = ((g0 & 0x03) << 8) | (g1 & 0xFF);
}

void camera_get_geometry(uint32_t *w, uint32_t *h)
{
    if (w) *w = s_frame_w;
    if (h) *h = s_frame_h;
}

void camera_ring_flush(int pairs)
{
    if (pairs < 1) pairs = 1;
    s_wp_t0         = esp_timer_get_time();   /* time zero of the window's slots */
    s_flush_done    = false;
    s_flush_dropped = false;
    s_flush_discard = 1;          /* the first pair after the request */
    s_flush_pairs   = pairs;      /* last, so the capture task sees a full request */
}

bool camera_ring_flushed(void) { return s_flush_done; }

double camera_fps_probe(int frames, int timeout_ms)
{
    if (frames < 2) frames = 2;
    if (frames > 200) frames = 200;
    s_probe_done = false;
    s_probe_fps  = 0.0;
    s_probe_req  = frames;
    for (int waited = 0; waited < timeout_ms; waited += 20) {
        if (s_probe_done) return s_probe_fps;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    s_probe_req = 0;                 // give up; the task may still finish it
    return 0.0;
}

/* ── The sweep ─────────────────────────────────────────────────────────────
 *
 * Exposure ladder, in sensor line units (the integer part of regs
 * 0x3500-0x3502). Geometric, spanning BOTH sides of the power-on default (16),
 * so the downward rungs are the control, not padding.
 *
 * Capped at 512 lines: past roughly the frame's own line count the sensor
 * stretches the frame instead of just integrating longer, and frame time is
 * what pays for the bit rate. */
static const uint32_t s_cal_ladder[] = { 4, 8, 16, 32, 64, 128, 256, 512 };
#define CAL_LADDER_N  (sizeof(s_cal_ladder) / sizeof(s_cal_ladder[0]))
/* IMX219: same number of rungs, shifted up. Its 1640x1232 mode runs
 * VTS 1763 lines at 18,9 us per line (33 ms, 30 fps), so exposure up to ~1759
 * lines costs no frame rate. At gain 232 (its maximum) it needs the long end:
 * 4 and 8 lines read black. */
static const uint32_t s_cal_ladder_imx[] = { 16, 32, 64, 128, 256, 512, 1024, 1600 };
_Static_assert(sizeof(s_cal_ladder_imx) == sizeof(s_cal_ladder),
               "both ladders split the sweep budget into the same slices");

/* Hard gates. Quality first; rate is only the tie-break among candidates that
 * pass. */
#define CAL_BIAS_TOL        1e-3
#define CAL_AUTOC_TOL       0.03   /* LSB */
/* A window has to be long enough that the gate tests the SETTING and not the
 * sampling error of the window: SE(bias) = 0.5/sqrt(bits), so 2 Mbit gives
 * 3.5e-4 against a 1e-3 gate — about 3 sigma of headroom — and the 8 Mbit target
 * takes that to 1.8e-4 whenever the slice allows. A candidate too slow to reach
 * the minimum inside its slice is rejected as unmeasurable rather than scored on
 * numbers that cannot support the decision. */
#define CAL_MIN_BITS        2000000ULL
#define CAL_TARGET_BITS     8000000ULL
#define CAL_MIN_MINIRUNS    200
/* Mean-pixel ceiling — PUBLISH ONLY. The constant stays as a reading
 * aid on /calibrate; cal_gate() no longer ORs it. */
#define CAL_MAX_MEAN_PX     100.0
/* ── The DARK end of the ladder ────────────────────────────────────────────
 * The bottom rungs read too few distinct levels: pixel differences come back
 * exactly ZERO, and a zero difference has a deterministic LSB, so those rungs
 * are a partly frozen source.
 *
 * Both gates are cut below the lowest rung that behaves and above the highest
 * that does not, and they are deliberately redundant -- mean_px is the
 * physical quantity, zero_diff is the mechanism, and a rung has to clear both. */
#define CAL_MIN_MEAN_PX       5.0
#define CAL_MAX_ZERO_DIFF     0.125
/* ── What the bias gate is actually protecting ─────────────────────────────
 * A bias b turns into a per-run z offset proportional to sqrt(nseg), so the
 * bar is stated as a z offset and converted with the segment count the
 * session will run (camera_cal_set_z_scale). Two limits keep it honest:
 *
 *  - never TIGHTER than CAL_BIAS_SE_K sigma of the window's OWN sampling
 *    error (SE(bias) = 0,5/sqrt(bits)): a gate below its own noise floor
 *    rejects at random. ⚠ The bias gate is NOISE-LIMITED, not tight: the way
 *    to change that is more bits per rung, not a smaller number here.
 *  - never LOOSER than CAL_BIAS_TOL, so this can only ever tighten the gate.
 *
 * Both limits are reported per step, so a sweep says which one bound it. */
#define CAL_MAX_Z_OFFSET      1.0
#define CAL_BIAS_SE_K         3.0
/* ── Bias selection ────────────────────────────────────────────────────────
 * Selection is on |raw_bias−0,5|, never a gate.
 * ⛔ There is NO absolute bar on the raw bias: it is NON-STATIONARY on the
 * timescale of a session, so an absolute bar certified a healthy node empty.
 * What is stable is its SHAPE across the ladder, so it SELECTS and it does not
 * GATE.
 * The LSB bias bar stays the gate: toothless but bounded, and it cannot blank
 * a node. */
/* Standard errors of the CHALLENGER's own measurement that it must beat the
 * incumbent by before the rung is changed. 3 is the same "outside its own
 * noise" convention CAL_BIAS_SE_K uses.
 * ⚠ Raising this makes the array slower to follow a sensor that is actually
 * drifting, which is the failure mode on the other side. */
#define CAL_KEEP_MARGIN_K     3.0
/* ── The dispersion gate ────────────────────────────────────────────────────
 * ⛔ RELATIVE, not absolute: the raw dispersion moves with the front end's
 * operating point, so only its SHAPE across the ladder is stable, and an
 * absolute bar would blank a healthy node.
 *
 * The bar is CAL_RAW_SIGMA_K times the lowest raw_sigma among the rungs that
 * cleared every other gate — the node's own best front end, this sweep. It
 * travels with the level and, by construction, can never reject the rung it is
 * computed from: certifying-empty is impossible.
 *
 * ⚠ ONE-SIDED. A two-sided |σ−1| bar treats under-dispersed and
 * over-dispersed streams the same. The raw stream is not symmetric: every
 * physical failure — clumped zeros at the dark end, correlated structure at
 * the bright one — inflates it.
 * ⚠ This is the ONLY dispersion gate: there is one stream. */
#define CAL_RAW_SIGMA_K       1.35
/* Frame pairs discarded before a window opens. Up to CAM_BUF_COUNT/2 pairs
 * already captured under the OLD setting can be sitting in the driver's queue,
 * so the discard count has to exceed that and then leave the sensor a few more
 * frames to actually apply the new one -- it is tied to the buffer count rather
 * than written out, because raising one and forgetting the other would let a
 * candidate be scored on its predecessor's frames. */
#define CAL_SETTLE_PAIRS    (CAM_BUF_COUNT / 2 + 2)
/* Between two rungs of the sweep: 4 more pairs on top, as margin for the
 * sensor to apply the new exposure before the rung is scored. The ~1 min
 * drift after a rung change moves the bias, not the dispersion the sweep
 * selects on, and is handled by the settle pause after the sweep. */
#define CAL_STEP_SETTLE_PAIRS (CAL_SETTLE_PAIRS + 4)
#define CAL_SETTLE_TIMEOUT_MS 4000

/* z per unit of bias for the session's run length; 0 = fixed bar. */
static double s_cal_z_scale = 0.0;

void camera_cal_set_z_scale(double z_per_bias)
{
    s_cal_z_scale = (z_per_bias > 0.0) ? z_per_bias : 0.0;
}

/* The LSB bias bar for ONE window. Publish/audit only — cal_gate() no longer
 * fails on it; selection is |raw_bias−0,5|. */
static double cal_bias_bar(uint64_t bits)
{
    if (s_cal_z_scale <= 0.0 || bits == 0) return CAL_BIAS_TOL;
    double bar = CAL_MAX_Z_OFFSET / s_cal_z_scale;
    double se  = 0.5 / sqrt((double)bits);
    if (bar < CAL_BIAS_SE_K * se) bar = CAL_BIAS_SE_K * se;  // never below its own noise
    if (bar > CAL_BIAS_TOL)       bar = CAL_BIAS_TOL;        // never looser than before
    return bar;
}

/* ── The selection key and its noise ──────────────────────────────────────
 * ⛔ The key is the STREAM DISPERSION `raw_sigma`, not the bias. Lower is a
 * better rung. The bias is still measured, published per rung and in `/loops`,
 * and it still gates nothing.
 *
 * cal_key_se() is that key's own standard error. For a sample σ over m
 * mini-runs it is σ/sqrt(2(m−1)) — so the hysteresis margin scales with the
 * measurement, and a longer sweep window makes the rule pickier by itself.
 *
 * ⚠ What this trades away, and how it would show: a rung with a larger bias
 * carries a larger per-block offset for the centring to remove, and if that
 * bias wanders WITHIN a block the residual after centring is larger too. If
 * block σ gets WORSE after this change rather than better, the bias was doing
 * work this reasoning does not credit it with — replay against `/loops`. */
static double cal_key(const camera_cal_step_t *s)
{
    return (s->raw_bits > 0 && s->raw_sigma > 0.0) ? s->raw_sigma : s->sigma;
}

static double cal_key_se(const camera_cal_step_t *s)
{
    double k = cal_key(s);
    int    m = s->minirun_n;
    if (!(k > 0.0) || m < 2) return k > 0.0 ? k : 1.0;   /* unmeasurable: never decisive */
    return k / sqrt(2.0 * (double)(m - 1));
}

static uint32_t cal_gate(const camera_cal_step_t *s)
{
    uint32_t f = 0;
    if (s->bits < CAL_MIN_BITS || s->minirun_n < CAL_MIN_MINIRUNS) f |= CAM_CAL_FAIL_BITS;
    /* ⛔ The bias gates nothing and selects nothing. σ selects;
     * autocorr / dark / zero_diff / stuck / bits reject. cal_bias_bar() and
     * CAL_MAX_MEAN_PX are computed for /calibrate readability only. */
    if (s->autocorr_max >= CAL_AUTOC_TOL)       f |= CAM_CAL_FAIL_AUTOC;
    /* LSB σ is not ~1; RSIG is the dispersion gate, relative to this
     * ladder's own best. */
    if (s->stuck_frames != 0)                   f |= CAM_CAL_FAIL_STUCK;
    /* The dark end. Both, and only when the window actually measured something:
     * a candidate that never got frames already fails BITS, and adding DARK to
     * it would report a pixel level that was never sampled. */
    if (s->bits >= CAL_MIN_BITS) {
        /* Dark operation (IMX219) gates nothing on light. */
        if (!cam_dark()) {
            if (s->mean_pixel_level < CAL_MIN_MEAN_PX) f |= CAM_CAL_FAIL_DARK;
            if (s->zero_diff_frac > CAL_MAX_ZERO_DIFF) f |= CAM_CAL_FAIL_ZDIFF;
        }
    }
    return f;
}

/* Measure one candidate. Returns false only if the sweep was aborted. */
static bool cal_step(camera_cal_step_t *st, uint32_t exposure, uint32_t gain,
                     int64_t deadline_us, bool (*abort_cb)(void))
{
    memset(st, 0, sizeof(*st));
    st->exposure = exposure;
    st->gain     = gain;

    if (!camera_set_exposure(exposure, gain)) {
        st->fail = CAM_CAL_FAIL_APPLY;   // read-back disagreed; score nothing
        return true;
    }

    // Settle and flush BEFORE the window opens, or the score is a blend of two
    // settings: the driver still holds frames captured under the previous one
    // and the ring still holds words extracted from them.
    camera_stats_reset(CAL_STEP_SETTLE_PAIRS);
    int64_t settle_limit = esp_timer_get_time() + CAL_SETTLE_TIMEOUT_MS * 1000LL;
    while (!camera_stats_settled()) {
        if (abort_cb && abort_cb()) return false;
        if (esp_timer_get_time() > settle_limit) {
            // No frames are arriving. Clear the countdown by hand — leaving it
            // armed would make the capture task swallow the NEXT candidate's
            // pairs too, and every later step would score an empty window. Safe
            // here precisely because the capture task is demonstrably not
            // running the countdown down itself.
            s_settle_pairs = 0;
            st->fail = CAM_CAL_FAIL_BITS;
            ESP_LOGW(TAG_CAM, "cal: no frames at exposure=%lu -- candidate skipped",
                     (unsigned long)exposure);
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    camera_stats_t cs;
    for (;;) {
        camera_get_stats(&cs);
        if (cs.bits_extracted >= CAL_TARGET_BITS) break;
        if (esp_timer_get_time() >= deadline_us) break;
        if (abort_cb && abort_cb()) return false;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    camera_get_stats(&cs);

    st->bits             = cs.bits_extracted;
    st->minirun_n        = cs.sigma_samples;
    st->bias             = cs.bias;
    st->sigma            = cs.sigma;
    st->mbit_per_sec     = cs.mbit_per_sec;
    st->mean_pixel_level = cs.mean_pixel_level;
    st->zero_diff_frac   = cs.zero_diff_frac;
    st->raw_bias         = cs.raw_bias;
    st->raw_sigma        = cs.raw_sigma;
    st->raw_runs_z       = cs.raw_runs_z;
    st->raw_bits         = cs.raw_bits;
    st->stuck_frames     = cs.stuck_frame_count;
    double amax = 0.0;
    for (int L = 0; L < 4; L++)
        if (fabs(cs.autocorr_lag[L]) > amax) amax = fabs(cs.autocorr_lag[L]);
    st->autocorr_max = amax;
    st->fail = cal_gate(st);

    /* The bias bar MOVES with the session's run length now, so a logged verdict
     * cannot be checked without it -- and z_off is what the bar is really about:
     * the per-run offset this rung would contribute if it were chosen. */
    ESP_LOGI(TAG_CAM, "cal: exp=%-5lu gain=%-4lu  bias=%.6f (%+.1e, bar %.1e, "
             "z_off %+.2f) sigma=%.4f r=%.4f mean_px=%.2f zero=%.4f %.3f Mbit/s  "
             "%.1f Mbit  %s0x%03x",
             (unsigned long)exposure, (unsigned long)gain,
             st->bias, st->bias - 0.5, cal_bias_bar(st->bits),
             (st->bias - 0.5) * s_cal_z_scale,
             st->sigma, st->autocorr_max,
             st->mean_pixel_level, st->zero_diff_frac, st->mbit_per_sec,
             st->bits / 1e6, st->fail ? "FAIL " : "pass ", (unsigned)st->fail);
    return true;
}

bool camera_calibrate(int budget_ms, bool (*abort_cb)(void), camera_cal_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->chosen = -1;
    out->z_scale = s_cal_z_scale;   // what the bias gate was scaled to, for the record
    if (s_fd < 0 || !camera_is_ready()) return false;

    /* Runs arm ON for the sweep only. Disarmed again on the way out. */
    s_raw_runs_on = true;

    int64_t t0 = esp_timer_get_time();

    // The setting in force at entry: the power-on default on loop 0, the
    // previous loop's choice afterwards. It is both the fallback and the first
    // rung of the sweep (see below).
    uint32_t e0 = 0, g0 = 0;
    camera_get_exposure(&e0, &g0);

    if (budget_ms < 2000) budget_ms = 2000;
    // Steps: the entry setting, then the ladder.
    /* Dark operation measures one rung after the entry setting. */
    static const uint32_t dark_ladder[] = { IMX_DARK_EXPOSURE };
    const uint32_t *ladder = cam_dark() ? dark_ladder
                           : (s_sensor_pid == CAM_PID_IMX219) ? s_cal_ladder_imx : s_cal_ladder;
    int ladder_n = cam_dark() ? 1 : (int)CAL_LADDER_N;
    int planned = 1 + ladder_n;
    if (planned > CAM_CAL_MAX_STEPS) planned = CAM_CAL_MAX_STEPS;
    int64_t slice_us = (int64_t)budget_ms * 1000 / planned;

    int n = 0;
    /* Step 0 re-measures the setting already in force, WITHOUT changing it:
     * two consecutive windows at the same setting must agree within sampling
     * error, and from loop 2 onward this rung measures drift at a FIXED
     * operating point — the only way to tell a genuinely moving optimum from a
     * noisy sweep. */
    if (!cal_step(&out->step[n], e0, g0, t0 + slice_us, abort_cb)) goto aborted;
    n++;

    for (int i = 0; i < ladder_n && n < planned; i++) {
        if (!cal_step(&out->step[n], ladder[i], g0,
                      t0 + (int64_t)(n + 1) * slice_us, abort_cb)) goto aborted;
        n++;
    }

    out->nsteps = n;

    /* ── The RELATIVE LSB dispersion gate ────────────────────────────
     * Runs here and not in cal_gate() because it needs the whole ladder: the
     * bar is CAL_RAW_SIGMA_K times the best raw_sigma among rungs that cleared
     * everything else. See CAL_RAW_SIGMA_K for why it is relative.
     *
     * Two passes: find the reference, then apply. The reference is taken over
     * rungs with fail == 0 at this point, i.e. after every other gate, so a
     * grossly broken rung cannot become the reference and pull the bar up
     * behind itself. If nothing passed there is nothing to reference and the
     * gate does not fire — a node with no certified rung is already reporting
     * that fact, and adding a flag to it would only obscure which gate came
     * first. */
    double rsig_ref = 0.0;
    for (int i = 0; i < n; i++)
        if (!out->step[i].fail && out->step[i].raw_bits > 0 &&
            out->step[i].raw_sigma > 0.0 &&
            (rsig_ref == 0.0 || out->step[i].raw_sigma < rsig_ref))
            rsig_ref = out->step[i].raw_sigma;
    if (rsig_ref > 0.0) {
        double rbar = CAL_RAW_SIGMA_K * rsig_ref;
        for (int i = 0; i < n; i++)
            if (!out->step[i].fail && out->step[i].raw_sigma > rbar)
                out->step[i].fail |= CAM_CAL_FAIL_RSIG;
    }

    /* ── Selection ────────────────────────────────────────────────────────
     * Only rungs with fail == 0 are eligible; among them the LOWEST
     * `raw_sigma` wins. See cal_key() above for why dispersion and not
     * the bias.
     *
     * The incumbent rung is KEPT unless a challenger beats it by
     * CAL_KEEP_MARGIN_K standard errors of the challenger's own measurement,
     * so "decisively better" is measured rather than a fixed fraction. Without
     * it the sweep hops whenever two rungs sit within noise of each other, and
     * a hop is not free: the operating point moves underneath the per-block
     * mean that the drift regression is built from.
     * The incumbent must still PASS every gate — this is hysteresis, not
     * tenure; a rung that starts failing is left at once.
     *
     * ⚠ The incumbent is the rung the camera is on when the sweep STARTS
     * (e0/g0), which after a manual /expose is not what the last sweep chose.
     * Deliberate — the operator's setting is the running program, and /expose
     * already says it is not sticky past the next sweep. It does mean a
     * hand-set rung gets one sweep of protection.
     *
     * ⚠ CAL_RAW_SIGMA_K, the relative dispersion gate applied just above, can
     * no longer reject the rung this picks: the gate's reference IS the
     * ladder's lowest raw_sigma, which is exactly what the key now selects. It
     * still marks the rest of the ladder, so /calibrate keeps saying which
     * rungs were wide. Redundant here, not wrong. */
    int pick = -1;
    for (int i = 0; i < n; i++) {
        if (out->step[i].fail) continue;
        /* Dark operation never chooses: only the fixed rung is eligible, so an
         * entry setting left by /expose or /linearity is replaced, not kept. */
        if (cam_dark() && out->step[i].exposure != IMX_DARK_EXPOSURE) continue;
        if (pick < 0 || cal_key(&out->step[i]) < cal_key(&out->step[pick]))
            pick = i;
    }

    /* Hysteresis. Find the incumbent among the candidates that PASSED, then
     * keep it unless `pick` beats it by more than the challenger's own noise. */
    bool kept = false;
    if (pick >= 0) {
        int inc = -1;
        for (int i = 0; i < n; i++) {
            if (out->step[i].fail) continue;
            if (cam_dark() && out->step[i].exposure != IMX_DARK_EXPOSURE) continue;
            if (out->step[i].exposure == e0 && out->step[i].gain == g0) { inc = i; break; }
        }
        if (inc >= 0 && inc != pick) {
            double margin = CAL_KEEP_MARGIN_K * cal_key_se(&out->step[pick]);
            if (cal_key(&out->step[inc]) - cal_key(&out->step[pick]) <= margin) {
                ESP_LOGI(TAG_CAM, "cal: keeping exposure=%lu (key %.2e) over %lu "
                         "(key %.2e, margin %.2e) -- not decisive",
                         (unsigned long)out->step[inc].exposure, cal_key(&out->step[inc]),
                         (unsigned long)out->step[pick].exposure, cal_key(&out->step[pick]),
                         margin);
                pick = inc;
                kept = true;
            }
        } else if (inc >= 0 && inc == pick) {
            kept = true;
        }
    }

    /* Dark operation stays on its rung even uncertified: the fallback to the
     * entry setting exists to keep a working ladder rung, and here there is
     * no other rung to keep. The failure is reported, not hidden. */
    uint32_t use_e   = (pick >= 0) ? out->step[pick].exposure
                     : cam_dark()  ? IMX_DARK_EXPOSURE : e0;
    uint32_t use_g   = (pick >= 0) ? out->step[pick].gain     : g0;

    bool applied = camera_set_exposure(use_e, use_g);
    if (!applied && pick >= 0) {
        // It latched while being scored and refuses now. Do not run the session
        // on an unverified setting: fall back to the entry one and say so.
        ESP_LOGE(TAG_CAM, "cal: chosen exposure=%lu would not re-apply -- reverting",
                 (unsigned long)use_e);
        camera_set_exposure(e0, g0);
        use_e = e0; use_g = g0;
        pick  = -1;
    }

    out->chosen   = pick;
    out->kept     = kept && (pick >= 0);
    out->ok       = (pick >= 0);
    out->exposure = use_e;
    out->gain     = use_g;

    /* Report the measurements of the setting the camera is ACTUALLY on, whether
     * or not a gate certified it. When nothing passed we revert to the entry
     * setting, and step 0 measured exactly that. `ok` is what says certified or
     * not; these are just what was seen. */
    int rep = (pick >= 0) ? pick : 0;
    if (rep < n && out->step[rep].bits >= CAL_MIN_BITS) {
        out->bias             = out->step[rep].bias;
        out->sigma            = out->step[rep].sigma;
        out->mbit_per_sec     = out->step[rep].mbit_per_sec;
        out->autocorr_max     = out->step[rep].autocorr_max;
        out->mean_pixel_level = out->step[rep].mean_pixel_level;
        out->raw_bias         = out->step[rep].raw_bias;
        out->raw_sigma        = out->step[rep].raw_sigma;
        out->raw_runs_z       = out->step[rep].raw_runs_z;
    }

    s_raw_runs_on = false;   /* measurement does not rank runs */

    /* Open a clean window on the setting the session will actually run, so the
     * per-loop bias/rate in /status and /loops describe THIS loop's operating
     * point and not the last candidate the sweep happened to try. Waiting for it
     * also guarantees the first measured run draws from post-change frames. */
    camera_stats_reset(CAL_SETTLE_PAIRS);
    int64_t settle_limit = esp_timer_get_time() + CAL_SETTLE_TIMEOUT_MS * 1000LL;
    while (!camera_stats_settled() && esp_timer_get_time() < settle_limit) {
        if (abort_cb && abort_cb()) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    out->elapsed_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    ESP_LOGI(TAG_CAM, "cal: %s exposure=%lu gain=%lu (%d/%d passed, %lu ms)",
             out->ok ? "chose" : "NO gated setting -- kept",
             (unsigned long)use_e, (unsigned long)use_g,
             pick >= 0 ? 1 : 0, n, (unsigned long)out->elapsed_ms);
    return out->ok;

aborted:
    s_raw_runs_on = false;  /* measurement does not rank runs */
    out->nsteps = n;
    camera_set_exposure(e0, g0);
    // Re-arm rather than clear: nobody waits for it now, but the ring still holds
    // words extracted at whatever candidate the sweep died on, and the next
    // session must not draw them.
    camera_stats_reset(CAL_SETTLE_PAIRS);
    out->exposure   = e0;
    out->gain       = g0;
    out->elapsed_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    ESP_LOGW(TAG_CAM, "cal: aborted after %d step(s) -- entry setting restored", n);
    return false;
}

void camera_get_stats(camera_stats_t *out)
{
    if (!s_mutex) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_stats;
    xSemaphoreGive(s_mutex);
}

/* ── GET /calibrate payload, shared by master and slave ─────────────────
 *
 * Takes void* rather than httpd_req_t* to keep esp_http_server out of this
 * component's public header — the .c includes it, callers pass their request
 * straight through.
 *
 * Chunked on purpose: 12 steps of ~200 bytes overflows any sane stack buffer,
 * and the whole point of serving it is that the per-candidate rows are the
 * diagnostic. The chosen rung alone cannot show whether bias responded to
 * exposure at all. */
esp_err_t camera_cal_send_json(void *httpd_req, const camera_cal_t *c)
{
    httpd_req_t *req = (httpd_req_t *)httpd_req;
    char buf[480];

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (!c || c->nsteps <= 0) {
        httpd_resp_sendstr(req, "{\"ran\":false,\"steps\":[]}");
        return ESP_OK;
    }

    int len = snprintf(buf, sizeof(buf),
        "{\"ran\":true,\"ok\":%s,\"chosen\":%d,\"exposure\":%lu,\"gain\":%lu,"
        "\"bias\":%.6f,\"sigma\":%.4f,\"mbit_s\":%.3f,"
        "\"raw_bias\":%.6f,\"raw_sigma\":%.4f,\"raw_runs_z\":%.2f,"
        "\"kept\":%s,\"isp\":%d,"
        "\"autocorr\":%.4f,\"mean_px\":%.2f,\"ms\":%lu,\"steps\":[",
        c->ok ? "true" : "false", c->chosen,
        (unsigned long)c->exposure, (unsigned long)c->gain,
        c->bias, c->sigma, c->mbit_per_sec,
        c->raw_bias, c->raw_sigma, c->raw_runs_z,
        c->kept ? "true" : "false", camera_get_isp(),
        c->autocorr_max, c->mean_pixel_level, (unsigned long)c->elapsed_ms);
    elotto_chunk(req, buf, len);

    for (int i = 0; i < c->nsteps && i < CAM_CAL_MAX_STEPS; i++) {
        const camera_cal_step_t *s = &c->step[i];
        len = snprintf(buf, sizeof(buf),
            "%s{\"exposure\":%lu,\"gain\":%lu,\"bits\":%llu,"
            "\"raw_bias\":%.6f,\"raw_sigma\":%.4f,\"raw_runs_z\":%.2f,"
            "\"raw_bits\":%llu,\"key\":%.2e,"
            "\"miniruns\":%d,\"bias\":%.6f,\"sigma\":%.4f,\"mbit_s\":%.3f,"
            "\"autocorr\":%.4f,\"mean_px\":%.2f,\"zero_diff\":%.4f,"
            "\"stuck\":%lu,\"fail\":%lu,\"pass\":%s}",
            i ? "," : "", (unsigned long)s->exposure, (unsigned long)s->gain,
            (unsigned long long)s->bits,
            s->raw_bias, s->raw_sigma, s->raw_runs_z,
            (unsigned long long)s->raw_bits, cal_key(s), s->minirun_n,
            s->bias, s->sigma, s->mbit_per_sec, s->autocorr_max,
            s->mean_pixel_level, s->zero_diff_frac,
            (unsigned long)s->stuck_frames, (unsigned long)s->fail,
            s->fail ? "false" : "true");
        elotto_chunk(req, buf, len);
    }
    elotto_chunk(req, "]}", 2);
    return elotto_chunk_end(req);
}

/* ── POST /expose payload, shared by master and slave ───────────────────
 *
 * See camera.h for why this lives here rather than in either firmware.
 *
 * The statistics are reset after the write, for the same reason the sweep resets
 * them per candidate: `camera_get_stats()` accumulates since the last reset, so
 * without it the mean_px the operator is tuning against would be a blend of the
 * old setting and the new one, converging on the truth over minutes. The whole
 * point of this endpoint is a live reading that responds to a screwdriver. */
esp_err_t camera_expose_handle(void *httpd_req, bool busy)
{
    httpd_req_t *req = (httpd_req_t *)httpd_req;
    char buf[256];

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (busy) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"err\":\"measuring -- abort first\"}");
        return ESP_OK;
    }
    if (!camera_is_ready()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"err\":\"camera not streaming\"}");
        return ESP_OK;
    }

    uint32_t exp_now = 0, gain_now = 0;
    camera_get_exposure(&exp_now, &gain_now);
    uint32_t want_e = exp_now, want_g = gain_now;

    char qry[96] = "", val[16] = "";
    bool have_q = httpd_req_get_url_query_str(req, qry, sizeof(qry)) == ESP_OK;

    /* OV5647 boot settings and register reads: no exposure write, no stats reset.
     *   ?rd=<reg>              read one sensor register (hex or decimal)
     *   ?isp=0|1               store the boot ISP state
     *   ?reg=<reg>&val=<v>     store a boot register override (replaces same reg)
     *   ?clr=1                 drop every stored override
     * Stored settings apply on the next boot (POST /reboot), never live. */
    if (have_q && (httpd_query_key_value(qry, "rd",  val, sizeof(val)) == ESP_OK ||
                   httpd_query_key_value(qry, "isp", val, sizeof(val)) == ESP_OK ||
                   httpd_query_key_value(qry, "reg", val, sizeof(val)) == ESP_OK ||
                   httpd_query_key_value(qry, "clr", val, sizeof(val)) == ESP_OK)) {
        if (s_sensor_pid == CAM_PID_IMX219) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"OV5647 only\"}");
            return ESP_OK;
        }
        if (httpd_query_key_value(qry, "rd", val, sizeof(val)) == ESP_OK) {
            uint32_t reg = strtoul(val, NULL, 0), v = 0;
            bool ok = cam_reg_read(reg, &v) == ESP_OK;
            snprintf(buf, sizeof(buf), "{\"ok\":%s,\"reg\":\"0x%04lx\",\"val\":\"0x%02lx\"}",
                     ok ? "true" : "false", (unsigned long)reg, (unsigned long)v);
            httpd_resp_sendstr(req, buf);
            return ESP_OK;
        }
        ov_boot_load();
        if (httpd_query_key_value(qry, "isp", val, sizeof(val)) == ESP_OK)
            s_ov_boot_isp = (val[0] == '1') ? 1 : 0;
        if (httpd_query_key_value(qry, "clr", val, sizeof(val)) == ESP_OK && val[0] == '1')
            memset(s_ov_regs, 0, sizeof(s_ov_regs));
        if (httpd_query_key_value(qry, "reg", val, sizeof(val)) == ESP_OK) {
            uint16_t reg = (uint16_t)strtoul(val, NULL, 0);
            char v2[16] = "";
            if (httpd_query_key_value(qry, "val", v2, sizeof(v2)) != ESP_OK) {
                httpd_resp_set_status(req, "400 Bad Request");
                httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"reg needs val\"}");
                return ESP_OK;
            }
            int slot = -1;
            for (int i = 0; i < OV_BOOT_REGS_MAX; i++)
                if (s_ov_regs[i].used && s_ov_regs[i].reg == reg) { slot = i; break; }
            for (int i = 0; slot < 0 && i < OV_BOOT_REGS_MAX; i++)
                if (!s_ov_regs[i].used) slot = i;
            if (slot < 0) {
                httpd_resp_set_status(req, "400 Bad Request");
                httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"override table full\"}");
                return ESP_OK;
            }
            s_ov_regs[slot] = (ov_boot_reg_t){ reg, (uint8_t)strtoul(v2, NULL, 0), 1 };
        }
        bool ok = ov_boot_save() == ESP_OK;
        int pos = snprintf(buf, sizeof(buf),
            "{\"ok\":%s,\"isp\":%d,\"boot_isp\":%d,\"boot_regs\":[",
            ok ? "true" : "false", s_ov_isp, s_ov_boot_isp);
        bool first = true;
        for (int i = 0; i < OV_BOOT_REGS_MAX && pos < (int)sizeof(buf) - 24; i++) {
            if (!s_ov_regs[i].used) continue;
            pos += snprintf(buf + pos, sizeof(buf) - pos, "%s\"0x%04x=0x%02x\"",
                            first ? "" : ",", s_ov_regs[i].reg, s_ov_regs[i].val);
            first = false;
        }
        snprintf(buf + pos, sizeof(buf) - pos, "],\"reboot\":true}");
        if (!ok) httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, buf);
        return ESP_OK;
    }

    if (have_q) {
        if (httpd_query_key_value(qry, "exp", val, sizeof(val)) == ESP_OK)
            want_e = (uint32_t)strtoul(val, NULL, 10);
        if (httpd_query_key_value(qry, "gain", val, sizeof(val)) == ESP_OK)
            want_g = (uint32_t)strtoul(val, NULL, 10);
    }

    /* Same limits the Kconfig entries carry: 20-bit exposure, 10-bit gain, and
     * exposure 0 would stop integration altogether. camera_set_exposure() also
     * clamps the gain, but a rejected value should be visible in the reply
     * rather than silently corrected two layers down. */
    if (want_e < 1)       want_e = 1;
    if (want_e > 0xFFFF)  want_e = 0xFFFF;
    if (want_g > cam_gain_max()) want_g = cam_gain_max();

    bool applied = camera_set_exposure(want_e, want_g);
    camera_stats_reset(CAL_SETTLE_PAIRS);

    uint32_t got_e = 0, got_g = 0;
    camera_get_exposure(&got_e, &got_g);
    snprintf(buf, sizeof(buf),
        "{\"ok\":%s,\"exposure\":%lu,\"gain\":%lu,\"asked\":%lu,\"isp\":%d}",
        applied ? "true" : "false",
        (unsigned long)got_e, (unsigned long)got_g, (unsigned long)want_e,
        camera_get_isp());
    if (!applied) httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_sendstr(req, buf);
    ESP_LOGI(TAG_CAM, "expose: set exposure=%lu gain=%lu -> read back %lu/%lu %s",
             (unsigned long)want_e, (unsigned long)want_g,
             (unsigned long)got_e, (unsigned long)got_g,
             applied ? "" : "(DID NOT LATCH)");
    return ESP_OK;
}

/* GET /camtest?dump=<offset> — what the frame buffer actually holds, for a
 * sensor whose byte layout is in question (IMX219 RAW10). Copies
 * CAM_DUMP_N bytes of both frames of one pair and scores them under the two
 * layouts a 10-bit sample can arrive in:
 *   packed — MIPI RAW10, 4 pixels in 5 bytes, byte 4 carries the 2-bit LSBs
 *   u16le  — one sample per little-endian 16-bit word, high byte 0..3
 * For each: mean sample, share of pixel diffs that are exactly 0, and the
 * LSB bias of the diff. The right layout reads like shot noise (few zero
 * diffs, bias ~0,5); the wrong one does not. offset 1 = middle of the frame.
 * An offset whose CAM_DUMP_N bytes do not fit the frame is refused (400).
 * ⚠ Compare against s_frame_size - CAM_DUMP_N, never off + CAM_DUMP_N: the sum
 * wraps at 32 bits. */
static esp_err_t cam_dump_send(httpd_req_t *req, uint32_t off)
{
    if (!s_dump_a) s_dump_a = heap_caps_malloc(CAM_DUMP_N, MALLOC_CAP_SPIRAM);
    if (!s_dump_b) s_dump_b = heap_caps_malloc(CAM_DUMP_N, MALLOC_CAP_SPIRAM);
    if (!s_dump_a || !s_dump_b || s_frame_size < CAM_DUMP_N) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"err\":\"no buffer\"}");
    }
    const uint32_t off_max = s_frame_size - CAM_DUMP_N;
    if (off == 1) off = s_frame_size / 2 < off_max ? s_frame_size / 2 : off_max;
    if (off > off_max) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"err\":\"dump offset beyond the frame\"}");
    }
    off -= off % 10;
    s_dump_off  = off;
    s_dump_done = false;
    s_dump_req  = true;
    for (int i = 0; i < 300 && !s_dump_done; i++) vTaskDelay(pdMS_TO_TICKS(10));
    if (!s_dump_done) {
        s_dump_req = false;
        httpd_resp_set_status(req, "504 Gateway Timeout");
        return httpd_resp_sendstr(req, "{\"err\":\"no frame pair in 3 s\"}");
    }
    const uint8_t *a = s_dump_a, *b = s_dump_b;

    /* packed RAW10 */
    double p_sum = 0; uint32_t p_n = 0, p_zero = 0, p_one = 0;
    for (uint32_t g = 0; g + 5 <= CAM_DUMP_N; g += 5)
        for (int k = 0; k < 4; k++) {
            uint16_t va = ((uint16_t)a[g + k] << 2) | ((a[g + 4] >> (k * 2)) & 3u);
            uint16_t vb = ((uint16_t)b[g + k] << 2) | ((b[g + 4] >> (k * 2)) & 3u);
            uint16_t d = (uint16_t)(vb - va);
            p_sum += va; p_n++;
            if (d == 0) p_zero++;
            p_one += d & 1u;
        }
    /* one sample per little-endian u16 */
    double u_sum = 0; uint32_t u_n = 0, u_zero = 0, u_one = 0, u_big = 0;
    for (uint32_t i = 0; i + 2 <= CAM_DUMP_N; i += 2) {
        uint16_t va = (uint16_t)(a[i] | (a[i + 1] << 8));
        uint16_t vb = (uint16_t)(b[i] | (b[i + 1] << 8));
        uint16_t d = (uint16_t)(vb - va);
        u_sum += va; u_n++;
        if (va > 1023) u_big++;
        if (d == 0) u_zero++;
        u_one += d & 1u;
    }
    /* byte means by position mod 5 and mod 2: packed shows byte 4 apart,
     * u16le shows every odd byte at 0..3 */
    double m5[5] = {0}, m2[2] = {0};
    for (uint32_t i = 0; i < CAM_DUMP_N; i++) { m5[i % 5] += a[i]; m2[i % 2] += a[i]; }
    for (int k = 0; k < 5; k++) m5[k] /= CAM_DUMP_N / 5;
    for (int k = 0; k < 2; k++) m2[k] /= CAM_DUMP_N / 2;

    char buf[1100];
    int len = snprintf(buf, sizeof(buf),
        "{\"fourcc\":\"%c%c%c%c\",\"w\":%lu,\"h\":%lu,\"size\":%lu,\"packed_raw10\":%s,"
        "\"buf_len\":%lu,\"off\":%lu,\"n\":%d,"
        "\"packed\":{\"mean\":%.1f,\"zero_diff\":%.4f,\"lsb_bias\":%.4f},"
        "\"u16le\":{\"mean\":%.1f,\"zero_diff\":%.4f,\"lsb_bias\":%.4f,\"over_1023\":%.4f},"
        "\"byte_mean_mod5\":[%.1f,%.1f,%.1f,%.1f,%.1f],\"byte_mean_mod2\":[%.1f,%.1f],"
        "\"a\":\"",
        (char)(s_fourcc & 0xFF), (char)((s_fourcc >> 8) & 0xFF),
        (char)((s_fourcc >> 16) & 0xFF), (char)((s_fourcc >> 24) & 0xFF),
        (unsigned long)s_frame_w, (unsigned long)s_frame_h, (unsigned long)s_frame_size,
        s_packed_raw10 ? "true" : "false", (unsigned long)s_buf_len[0],
        (unsigned long)off, CAM_DUMP_N,
        p_sum / p_n, (double)p_zero / p_n, (double)p_one / p_n,
        u_sum / u_n, (double)u_zero / u_n, (double)u_one / u_n, (double)u_big / u_n,
        m5[0], m5[1], m5[2], m5[3], m5[4], m2[0], m2[1]);
    for (int i = 0; i < 80 && len < (int)sizeof(buf) - 4; i++)
        len += snprintf(buf + len, sizeof(buf) - len, "%02x", a[i]);
    len += snprintf(buf + len, sizeof(buf) - len, "\",\"b\":\"");
    for (int i = 0; i < 80 && len < (int)sizeof(buf) - 4; i++)
        len += snprintf(buf + len, sizeof(buf) - len, "%02x", b[i]);
    snprintf(buf + len, sizeof(buf) - len, "\"}");
    return httpd_resp_sendstr(req, buf);
}

/* Wait until the capture task is out of cam_bitscan_pair, BOUNDED. An unbounded
 * wait here is what hung the HTTP task — leaving the node answering ping and TCP
 * but dead to every request, needing a power-cycle — when the capture loop did
 * not clear s_bs_busy (a stalled capture task, or the flag's clear not yet seen
 * across cores). ⚠ One cam_bitscan_pair is NOT cheap: on a full RAW10 frame
 * (~2 Mpx) it runs ~1,1 s, which is why a scan only books ~0,8 pairs/s. The
 * timeout must clear a single in-flight call with margin, or a legitimate long
 * call is misread as a hang (2 s did exactly that → spurious 503). 10 s covers
 * it and still bounds a real stall. */
static bool bs_wait_idle(void)
{
    for (int i = 0; i < 2000 && s_bs_busy; i++) vTaskDelay(pdMS_TO_TICKS(5));
    return !s_bs_busy;
}

/* GET /camtest?bitscan=<s> — arm the per-bit monitor for s seconds (1..120) and
 * reduce it per bit k of the frame-pair diff, bit 0 included as the baseline.
 * Same reductions as publish_stats() and the sweep: bias, raw_sigma (3200-bit
 * mini-runs), runs z conditioned on the bias, lag-1..4 Pearson r and its z
 * (r·√pairs), plus r0/z0, the same-pixel correlation with bit 0. d_mean/d_sd
 * are the signed diff in DN. The scan slows the capture task; idle use only. */
static esp_err_t cam_bitscan_send(httpd_req_t *req, uint32_t sec)
{
    if (!camera_is_ready()) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "{\"err\":\"camera not streaming\"}");
    }
    if (sec < 1) sec = 1;
    if (sec > 120) sec = 120;

    s_bs_on = false;
    __sync_synchronize();
    if (!bs_wait_idle()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "{\"err\":\"capture task not responding\"}");
    }
    memset(&s_bs, 0, sizeof(s_bs));
    s_bs.nbits = s_packed_raw10 ? 10 : 8;
    __sync_synchronize();
    int64_t t0 = esp_timer_get_time();
    s_bs_on = true;
    vTaskDelay(pdMS_TO_TICKS(sec * 1000u));
    s_bs_on = false;
    __sync_synchronize();
    if (!bs_wait_idle()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "{\"err\":\"capture task stalled during scan\"}");
    }
    double el_s = (esp_timer_get_time() - t0) / 1e6;

    camera_stats_t cs;
    camera_get_stats(&cs);
    uint32_t e = 0, g = 0;
    camera_get_exposure(&e, &g);
    const cam_bitscan_t *s = &s_bs;
    double px = (double)s->pixels;
    double dm = px > 0 ? (double)s->d_sum / px : 0.0;
    double dsd = px > 1 ? sqrt(((double)s->d_sumsq - px * dm * dm) / (px - 1.0)) : 0.0;

    char buf[640];
    snprintf(buf, sizeof(buf),
        "{\"sensor\":\"%s\",\"nbits\":%d,\"exposure\":%lu,\"gain\":%lu,"
        "\"mean_px\":%.3f,\"sec\":%.1f,\"pairs\":%lu,\"pixels\":%llu,"
        "\"zero_diff\":%.5f,\"d_mean\":%.4f,\"d_sd\":%.4f,\"bits\":[",
        s_sensor_name, s->nbits, (unsigned long)e, (unsigned long)g,
        cs.mean_pixel_level, el_s, (unsigned long)s->pairs,
        (unsigned long long)s->pixels,
        px > 0 ? (double)s->zeros / px : 0.0, dm, dsd);
    httpd_resp_sendstr_chunk(req, buf);

    double n0 = (double)s->words * 32.0;
    double p0 = n0 > 0 ? (double)s->b[0].ones / n0 : 0.0;
    for (int k = 0; k < s->nbits; k++) {
        const cam_bs_bit_t *x = &s->b[k];
        double n = n0, p = n > 0 ? (double)x->ones / n : 0.0, q = p * (1.0 - p);
        double sig = 0.0;
        if (x->mr_n > 1) {
            double m = (double)x->mr_n, mu = (double)x->mr_sum / m;
            double ss = (double)x->mr_sumsq - m * mu * mu;
            if (ss > 0.0) sig = sqrt(ss / (m - 1.0)) / sqrt(CAM_RAW_MINIRUN_BITS * 0.25);
        }
        double runs_z = 0.0, sd = 2.0 * sqrt(n) * q;
        if (sd > 0.0) runs_z = ((double)x->trans + 1.0 - (2.0 * n * q + 1.0)) / sd;
        double r[4], z[4];
        for (int L = 0; L < 4; L++) {
            double np = (double)x->ac_pairs[L];
            r[L] = (np > 0 && q > 0) ? ((double)x->ac_both1[L] / np - p * p) / q : 0.0;
            z[L] = r[L] * sqrt(np);
        }
        double v0 = q * p0 * (1.0 - p0);
        double r0 = (n > 0 && v0 > 0) ? ((double)x->both0 / n - p * p0) / sqrt(v0) : 0.0;
        snprintf(buf, sizeof(buf),
            "%s{\"k\":%d,\"bias\":%.6f,\"sigma\":%.4f,\"runs_z\":%.2f,"
            "\"ac\":[%.5f,%.5f,%.5f,%.5f],\"ac_z\":[%.2f,%.2f,%.2f,%.2f],"
            "\"r0\":%.5f,\"z0\":%.1f,\"mr_n\":%lu,\"frozen\":%s,\"bits\":%.0f}",
            k ? "," : "", k, p, sig, runs_z, r[0], r[1], r[2], r[3],
            z[0], z[1], z[2], z[3], r0, r0 * sqrt(n), (unsigned long)x->mr_n,
            (x->ones == 0 || (double)x->ones == n) ? "true" : "false", n);
        httpd_resp_sendstr_chunk(req, buf);
    }
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, NULL);
}

esp_err_t camera_selftest_handle(void *httpd_req, bool busy)
{
    httpd_req_t *req = (httpd_req_t *)httpd_req;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (busy) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"err\":\"measuring\"}");
        return ESP_OK;
    }

    char qry[48], val[16];
    if (httpd_req_get_url_query_str(req, qry, sizeof(qry)) == ESP_OK) {
        esp_err_t de = httpd_query_key_value(qry, "dump", val, sizeof(val));
        if (de != ESP_ERR_NOT_FOUND) {
            /* Digits only: strtoul() would take "-6" and wrap it. A number past
             * 32 bits saturates and is refused as beyond the frame. */
            if (de != ESP_OK || !val[0] || val[strspn(val, "0123456789")]) {
                httpd_resp_set_status(req, "400 Bad Request");
                return httpd_resp_sendstr(req, "{\"err\":\"dump: byte offset expected\"}");
            }
            return cam_dump_send(req, (uint32_t)strtoul(val, NULL, 10));
        }
        if (httpd_query_key_value(qry, "bitscan", val, sizeof(val)) == ESP_OK)
            return cam_bitscan_send(req, (uint32_t)strtoul(val, NULL, 10));
    }

    /* The probe FIRST, while this task is only sleeping: it has to see an idle
     * CPU, or it measures the same contention the live loop already reports. */
    double fps_raw = camera_fps_probe(60, 6000);

    cam_selftest_t t;
    char buf[1600];
    /* THE LIVE FRAME SIZE, not a convenient one. See extract.h. */
    s_al_hold = true;                    /* the bench owns the autoload registers */
    vTaskDelay(pdMS_TO_TICKS(2));        /* let an arm already under way finish */
    bool ran = cam_extract_selftest(&t, s_frame_size);
    s_al_hold = false;
    if (!ran) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"err\":\"no psram for the test buffers\"}");
        return ESP_OK;
    }
    /* ns_* are nanoseconds per PIXEL; cyc_* the same at the configured CPU
     * clock. */
    double mhz = (double)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    snprintf(buf, sizeof(buf),
        "{\"equal\":%s,\"cases\":%d,\"failed_case\":%d,\"words\":%lu,"
        "\"ns_read\":%.3f,\"ns_ref\":%.3f,\"ns_fast\":%.3f,\"ns_stats\":%.3f,"
        /* ns_raw is the word-wise path WITH the LSB monitor, against
         * ns_fast without it. */
        "\"ns_raw\":%.3f,"
        "\"cyc_read\":%.1f,\"cyc_ref\":%.1f,\"cyc_fast\":%.1f,\"cyc_stats\":%.1f,"
        "\"speedup\":%.2f,\"cpu_mhz\":%d,\"bench_bytes\":%lu,"
        "\"frame_bytes\":%lu,\"ms_pair_ext\":%.1f,"
        "\"fps_raw\":%.2f,\"ms_pair_raw\":%.1f,"
        "\"popcount_ok\":%s,\"popcount_n\":%lu,\"popcount_bad\":\"%08lx\","
        "\"what\":%d,\"bad_at\":%lu,\"ref_w\":\"%08lx\",\"fast_w\":\"%08lx\","
        "\"ref_z\":%lu,\"fast_z\":%lu,"
        /* The RAW10 pair, per BYTE. `equal` above stays the RAW8
         * verdict; an IMX219 node runs these. */
        "\"r10_equal\":%s,\"r10_cases\":%d,\"r10_failed_case\":%d,\"r10_what\":%d,"
        "\"r10_bad_at\":%lu,\"r10_ref_w\":\"%08lx\",\"r10_fast_w\":\"%08lx\","
        "\"ns10_ref\":%.3f,\"ns10_fast\":%.3f,\"ns10_stats\":%.3f,"
        "\"ms_pair_r10_ref\":%.1f,\"ms_pair_r10_fast\":%.1f,\"ms_pair_r10_stats\":%.1f,"
        "\"ms_pair_read\":%.1f,"
        /* Cache autoload experiment: [L2, L1, both]. */
        "\"al_l1_ctrl\":\"%08lx\",\"al_l2_ctrl\":\"%08lx\","
        "\"ns_read_al\":[%.3f,%.3f,%.3f],\"ns10_fast_al\":[%.3f,%.3f,%.3f],"
        "\"ms_pair_r10_fast_al\":[%.1f,%.1f,%.1f],"
        /* The LSB-only path, live on an IMX219: no zero count, no pixel sum. */
        "\"r10l_equal\":%s,\"r10l_failed_case\":%d,\"r10l_what\":%d,"
        "\"ns10_lsb\":%.3f,\"ms_pair_r10_lsb\":%.1f,"
        "\"ns10_lsb_al\":[%.3f,%.3f,%.3f],\"ms_pair_r10_lsb_al\":[%.1f,%.1f,%.1f],"
        /* process_words()' counting kernel, ns per word. */
        "\"ws_equal\":%s,\"ws_bad_n\":%lu,\"ns_ws_ref\":%.2f,\"ns_ws\":%.2f}",
        t.equal ? "true" : "false", t.cases, t.failed_case, (unsigned long)t.words,
        t.ns_read, t.ns_ref, t.ns_fast, t.ns_stats, t.ns_raw,
        t.ns_read * mhz / 1000.0, t.ns_ref * mhz / 1000.0,
        t.ns_fast * mhz / 1000.0, t.ns_stats * mhz / 1000.0,
        t.ns_stats > 0.0f ? t.ns_ref / t.ns_stats : 0.0, (int)mhz,
        (unsigned long)t.bench_bytes, (unsigned long)s_frame_size,
        /* What the benchmark says one live pair of extraction+statistics should
         * cost. Held next to /diagjson's measured ms_extract, this is the whole
         * comparison the harness exists to make. */
        t.ns_stats * (double)s_frame_size / 1e6,
        /* The sensor's own cadence with the CPU idle, and what one PAIR would
         * cost at it. If ms_pair_raw is close to the live ms_pair, the sensor
         * is the wall and no amount of faster extraction moves the bit rate. */
        fps_raw, fps_raw > 0.0 ? 2000.0 / fps_raw : 0.0,
        t.popcount_ok ? "true" : "false", (unsigned long)t.popcount_n,
        (unsigned long)t.popcount_bad,
        t.what, (unsigned long)t.bad_at,
        (unsigned long)t.ref_w, (unsigned long)t.fast_w,
        (unsigned long)t.ref_z, (unsigned long)t.fast_z,
        t.r10_equal ? "true" : "false", t.r10_cases, t.r10_failed_case, t.r10_what,
        (unsigned long)t.r10_bad_at, (unsigned long)t.r10_ref_w,
        (unsigned long)t.r10_fast_w,
        t.ns10_ref, t.ns10_fast, t.ns10_stats,
        t.ns10_ref   * (double)s_frame_size / 1e6,
        t.ns10_fast  * (double)s_frame_size / 1e6,
        t.ns10_stats * (double)s_frame_size / 1e6,
        /* Both frames of one pair read and nothing else: the memory floor. */
        t.ns_read * (double)s_frame_size / 1e6,
        (unsigned long)t.al_l1_ctrl, (unsigned long)t.al_l2_ctrl,
        t.ns_read_al[0], t.ns_read_al[1], t.ns_read_al[2],
        t.ns10_fast_al[0], t.ns10_fast_al[1], t.ns10_fast_al[2],
        t.ns10_fast_al[0] * (double)s_frame_size / 1e6,
        t.ns10_fast_al[1] * (double)s_frame_size / 1e6,
        t.ns10_fast_al[2] * (double)s_frame_size / 1e6,
        t.r10l_equal ? "true" : "false", t.r10l_failed_case, t.r10l_what,
        t.ns10_lsb, t.ns10_lsb * (double)s_frame_size / 1e6,
        t.ns10_lsb_al[0], t.ns10_lsb_al[1], t.ns10_lsb_al[2],
        t.ns10_lsb_al[0] * (double)s_frame_size / 1e6,
        t.ns10_lsb_al[1] * (double)s_frame_size / 1e6,
        t.ns10_lsb_al[2] * (double)s_frame_size / 1e6,
        t.ws_equal ? "true" : "false", (unsigned long)t.ws_bad_n, t.ns_ws_ref, t.ns_ws);
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* ── The per-window log  ──────────────────────────────────────────
 *
 * See camera.h for why this is here rather than on the master. The ring itself
 * is internal RAM, not PSRAM: 512 * 76 B = 39 KB, and it is written from the
 * consumer once per window and read from the HTTP task — both of which would
 * rather not take a PSRAM stall on a path that already owns s_mutex. It is
 * allocated lazily on the first push so a node that never measures never pays
 * for it, and a failed allocation degrades to "no log", never to a crash. */
typedef struct {
    uint32_t t_ms;        /* node uptime when the window was pushed */
    uint32_t tag;         /* caller's label; 0 = no item (a scoring run) */
    uint32_t ses;         /* session ordinal at the push; see new_session */
    float    wsig;        /* per-window sigma */
    int32_t  wn;          /* mini-runs behind wsig; 0 = below WIN_SIGMA_MIN_N */
    float    rsig, rbias; /* LSB sigma/bias, cumulative since the sweep */
    float    sig, bias;   /* likewise cumulative */
    float    px;          /* mean pixel level -- a light leak shows here */
    float    ac1;         /* lag-1 autocorrelation, cumulative since the sweep */
    float    zdiff;       /* zero-diff fraction */
    float    mau;         /* Maurer universal-test z of THIS window, NaN = none */
    float    acz[4];      /* lag-1..4 bit agreement z of THIS window, NaN = none */
    float    bchi;        /* byte χ² z of THIS window, NaN = none */
} cam_winlog_t;

/* The serial statistics handed over for the window about to be pushed, and
 * their session record: the ring forgets a window after CAM_WINLOG_N pushes,
 * this does not. Index 0..3 = lag 1..4, 4 = bchi. */
#define CAM_SER_N 5
static float s_ser_now[CAM_SER_N] = { NAN, NAN, NAN, NAN, NAN };
static struct {
    uint32_t n;                  /* windows that carried a value */
    uint32_t hit[CAM_SER_N];     /* of those, |z| > 3 */
    float    max[CAM_SER_N];     /* the largest |z|, signed */
    uint32_t tag[CAM_SER_N];     /* and the window it came from */
} s_serstat;

void camera_winlog_set_serial(const float acz[4], float bchi)
{
    for (int i = 0; i < 4; i++) s_ser_now[i] = acz[i];
    s_ser_now[4] = bchi;
}

static cam_winlog_t *s_winlog;
static uint32_t      s_winlog_head;    /* next slot to write */
static uint32_t      s_winlog_n;       /* entries held, <= CAM_WINLOG_N */
static uint32_t      s_winlog_dropped; /* entries overwritten since boot */
/* Starts at 1, not 0: an entry pushed before anyone declared a session (a bare
 * /camtest, a manual sweep) is still a real window and must not be tagged with
 * the same value a "no session yet" reader would treat as missing. */
static uint32_t      s_winlog_ses = 1;

void camera_winlog_new_session(void)
{
    /* No lock and no wipe. It is a single 32-bit store that only ever
     * increases, read by pushes on one task and by the HTTP task; the worst a
     * race can do is stamp one window with the previous ordinal, which is
     * exactly as informative at a boundary. */
    s_winlog_ses++;
}

void camera_winlog_reset_record(void)
{
    memset(&s_serstat, 0, sizeof(s_serstat));
}

void camera_winlog_push(uint32_t tag, double mau, const camera_stats_t *cs)
{
    if (!s_mutex || !cs) return;
    if (!s_winlog) {
        /* calloc, not malloc: a partially written ring read by /camlog before
         * the first push completes would serve uninitialised floats as camera
         * statistics-> */
        s_winlog = calloc(CAM_WINLOG_N, sizeof(cam_winlog_t));
        if (!s_winlog) {
            ESP_LOGW(TAG_CAM, "winlog: %d entries would not allocate -- log off",
                     CAM_WINLOG_N);
            return;
        }
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    cam_winlog_t *e = &s_winlog[s_winlog_head];
    e->t_ms  = (uint32_t)(esp_timer_get_time() / 1000);
    e->tag   = tag;
    e->ses   = s_winlog_ses;
    e->wsig  = (float)cs->win_sigma;
    e->wn    = cs->win_sigma_samples;
    e->rsig  = (float)cs->raw_sigma;
    e->rbias = (float)cs->raw_bias;
    e->sig   = (float)cs->sigma;
    e->bias  = (float)cs->bias;
    e->px    = (float)cs->mean_pixel_level;
    e->ac1   = (float)cs->autocorr_lag[0];
    e->zdiff = (float)cs->zero_diff_frac;
    e->mau   = (float)mau;
    bool any = false;
    for (int i = 0; i < CAM_SER_N; i++) {
        float v = s_ser_now[i];
        s_ser_now[i] = NAN;                 /* one window, one use */
        if (i < 4) e->acz[i] = v; else e->bchi = v;
        if (!isfinite((double)v)) continue;
        any = true;
        if (fabsf(v) > 3.0f) s_serstat.hit[i]++;
        if (fabsf(v) > fabsf(s_serstat.max[i])) { s_serstat.max[i] = v; s_serstat.tag[i] = tag; }
    }
    if (any) s_serstat.n++;
    s_winlog_head = (s_winlog_head + 1) % CAM_WINLOG_N;
    if (s_winlog_n < CAM_WINLOG_N) s_winlog_n++;
    else                           s_winlog_dropped++;
    xSemaphoreGive(s_mutex);
}

esp_err_t camera_winlog_send_json(void *httpd_req)
{
    httpd_req_t *req = (httpd_req_t *)httpd_req;
    char buf[512];

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (!s_winlog || !s_mutex || s_winlog_n == 0) {
        snprintf(buf, sizeof(buf),
                 "{\"n\":0,\"dropped\":0,\"cap\":%d,\"ses\":%lu,\"win\":[]}",
                 CAM_WINLOG_N, (unsigned long)s_winlog_ses);
        httpd_resp_sendstr(req, buf);
        return ESP_OK;
    }

    /* Snapshot the indices under the lock, then serialise outside it: chunked
     * sends block on the socket, and holding s_mutex across a TCP write would
     * stall the capture task's publish_stats() for as long as the client takes
     * to read. A push during the send overwrites the oldest entry, which shows
     * up as a `dropped` that moved -- honest, and better than a stalled sensor. */
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint32_t n = s_winlog_n, head = s_winlog_head, drop = s_winlog_dropped;
    typeof(s_serstat) ss = s_serstat;
    xSemaphoreGive(s_mutex);

    int len = snprintf(buf, sizeof(buf),
        "{\"n\":%lu,\"dropped\":%lu,\"cap\":%d,\"ses\":%lu,"
        "\"rec\":{\"n\":%lu,\"hit\":[%lu,%lu,%lu,%lu,%lu],"
        "\"max\":[%.2f,%.2f,%.2f,%.2f,%.2f],\"tag\":[%lu,%lu,%lu,%lu,%lu]},\"win\":[",
        (unsigned long)n, (unsigned long)drop, CAM_WINLOG_N,
        (unsigned long)s_winlog_ses, (unsigned long)ss.n,
        (unsigned long)ss.hit[0], (unsigned long)ss.hit[1], (unsigned long)ss.hit[2],
        (unsigned long)ss.hit[3], (unsigned long)ss.hit[4],
        (double)ss.max[0], (double)ss.max[1], (double)ss.max[2],
        (double)ss.max[3], (double)ss.max[4],
        (unsigned long)ss.tag[0], (unsigned long)ss.tag[1], (unsigned long)ss.tag[2],
        (unsigned long)ss.tag[3], (unsigned long)ss.tag[4]);
    elotto_chunk(req, buf, len);

    /* Oldest first: head is the next slot to write, so the oldest of n entries
     * sits n back from it. */
    uint32_t start = (head + CAM_WINLOG_N - n) % CAM_WINLOG_N;
    for (uint32_t i = 0; i < n; i++) {
        cam_winlog_t e;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        e = s_winlog[(start + i) % CAM_WINLOG_N];
        xSemaphoreGive(s_mutex);
        /* `wlo`: wsig more than 3 SE BELOW 1, SE = 1/√(2(wn−1)). Negative
         * serial correlation shrinks the mini-run spread, and nothing else in
         * the project looks downward — soft-down and the sweep gate are
         * one-sided. A flag to read, never an exclusion. */
        int wlo = (e.wn > 1) &&
                  (double)e.wsig < 1.0 - 3.0 / sqrt(2.0 * (double)(e.wn - 1));
        char mau[16];
        if (isfinite((double)e.mau)) snprintf(mau, sizeof(mau), "%.3f", (double)e.mau);
        else                         snprintf(mau, sizeof(mau), "null");
        /* acz[4] and bchi, each null when the window carried none. */
        char ser[80];
        int  sp = 0;
        for (int k = 0; k < CAM_SER_N; k++) {
            float v = k < 4 ? e.acz[k] : e.bchi;
            if (v > 9999.0f) v = 9999.0f;          /* keeps `ser` inside its buffer */
            if (v < -9999.0f) v = -9999.0f;
            const char *pre = k == 0 ? "\"acz\":[" : k == 4 ? "],\"bchi\":" : ",";
            if (isfinite((double)v)) sp += snprintf(ser + sp, sizeof(ser) - sp, "%s%.2f", pre, (double)v);
            else                     sp += snprintf(ser + sp, sizeof(ser) - sp, "%snull", pre);
        }
        len = snprintf(buf, sizeof(buf),
            "%s{\"ses\":%lu,\"t_ms\":%lu,\"tag\":%lu,\"wsig\":%.4f,\"wn\":%ld,"
            "\"wlo\":%d,\"mau\":%s,%s,"
            "\"rsig\":%.4f,\"rbias\":%.6f,\"sig\":%.4f,\"bias\":%.6f,"
            "\"px\":%.2f,\"ac1\":%.4f,\"zdiff\":%.4f}",
            i ? "," : "", (unsigned long)e.ses,
            (unsigned long)e.t_ms, (unsigned long)e.tag,
            (double)e.wsig, (long)e.wn, wlo,
            mau, ser,
            (double)e.rsig, (double)e.rbias,
            (double)e.sig, (double)e.bias, (double)e.px, (double)e.ac1,
            (double)e.zdiff);
        elotto_chunk(req, buf, len);
    }
    elotto_chunk(req, "]}", 2);
    return elotto_chunk_end(req);
}

/* ── GET /linearity — mean_px across an exposure ladder ───────────
 *
 * Four exposures, mean_px at each. In the dark, light leaking in makes mean_px
 * grow with the exposure; the RATIO between consecutive rungs shows it where
 * a single /expose reading cannot.
 *
 * ⚠ CAL_SETTLE_PAIRS is not enough here. That constant only guarantees the
 * ring holds no frames from the previous setting; mean_pixel_level is a
 * running mean and needs actual frames behind it before it means anything, so
 * each rung waits for the settle AND then integrates for `settle` ms. */
#define LIN_MAX_STEPS     8
#define LIN_SETTLE_MS_DEF 1200
#define LIN_SETTLE_MS_MIN 200
#define LIN_SETTLE_MS_MAX 5000

esp_err_t camera_linearity_handle(void *httpd_req, bool busy)
{
    httpd_req_t *req = (httpd_req_t *)httpd_req;
    char buf[320];

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (busy) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"err\":\"session running -- it drives the exposure "
            "registers; abort the session first\"}");
        return ESP_OK;
    }
    if (!camera_is_ready()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"camera not streaming\"}");
        return ESP_OK;
    }

    uint32_t exps[LIN_MAX_STEPS] = {32, 64, 128, 256};
    int      nexp = 4;
    int      settle = LIN_SETTLE_MS_DEF;

    char qry[128] = "", val[64] = "";
    if (httpd_req_get_url_query_str(req, qry, sizeof(qry)) == ESP_OK) {
        if (httpd_query_key_value(qry, "exp", val, sizeof(val)) == ESP_OK) {
            int k = 0;
            for (char *tok = strtok(val, ","); tok && k < LIN_MAX_STEPS;
                 tok = strtok(NULL, ",")) {
                uint32_t e = (uint32_t)strtoul(tok, NULL, 10);
                if (e >= 1 && e <= 0xFFFF) exps[k++] = e;
            }
            /* An ?exp= that parsed to nothing usable is a typo, not a request
             * for the defaults: answering with the default ladder would report
             * a test the caller did not ask for under their own parameter. */
            if (k == 0) {
                httpd_resp_set_status(req, "400 Bad Request");
                httpd_resp_sendstr(req,
                    "{\"ok\":false,\"err\":\"exp= must be 1..8 comma-separated "
                    "exposure values in 1..65535\"}");
                return ESP_OK;
            }
            nexp = k;
        }
        if (httpd_query_key_value(qry, "settle", val, sizeof(val)) == ESP_OK) {
            int m = atoi(val);
            if (m >= LIN_SETTLE_MS_MIN && m <= LIN_SETTLE_MS_MAX) settle = m;
        }
    }

    uint32_t e0 = 0, g0 = 0;
    camera_get_exposure(&e0, &g0);

    double px[LIN_MAX_STEPS] = {0};
    double rs[LIN_MAX_STEPS] = {0};
    double ac[LIN_MAX_STEPS] = {0};
    bool   applied[LIN_MAX_STEPS] = {false};

    s_px_want = true;          /* the pixel sum, for this run only */

    for (int i = 0; i < nexp; i++) {
        /* Gain is carried, never laddered -- same rule the sweep follows:
         * CONFIG_ELOTTO_CAM_REG_GAIN is the board's operating point, and a test
         * that quietly moved it would answer about a different instrument. */
        applied[i] = camera_set_exposure(exps[i], g0);
        camera_stats_reset(CAL_SETTLE_PAIRS);
        int64_t limit = esp_timer_get_time() + CAL_SETTLE_TIMEOUT_MS * 1000LL;
        while (!camera_stats_settled() && esp_timer_get_time() < limit)
            vTaskDelay(pdMS_TO_TICKS(10));
        vTaskDelay(pdMS_TO_TICKS(settle));

        camera_stats_t cs;
        camera_get_stats(&cs);
        px[i] = cs.mean_pixel_level;
        rs[i] = cs.raw_sigma;
        ac[i] = cs.autocorr_lag[0];
    }

    /* Restore BEFORE replying, not after: the reply can block on the socket for
     * an unbounded time and the sensor must not sit on the last rung meanwhile. */
    camera_set_exposure(e0, g0);
    s_px_want = false;
    camera_stats_reset(CAL_SETTLE_PAIRS);

    int len = snprintf(buf, sizeof(buf),
        "{\"ok\":true,\"gain\":%lu,\"restored_exposure\":%lu,\"settle_ms\":%d,"
        "\"steps\":[", (unsigned long)g0, (unsigned long)e0, settle);
    elotto_chunk(req, buf, len);

    for (int i = 0; i < nexp; i++) {
        /* ratio is against the PREVIOUS rung, and only when the exposure
         * actually doubled-ish -- the caller may pass any ladder. Signal that
         * integrates (a leak, dark current) gives ratio ~= exp[i]/exp[i-1];
         * px_per_exp is the scale-free form. */
        double ratio  = (i > 0 && px[i - 1] > 0.0) ? px[i] / px[i - 1] : 0.0;
        double eratio = (i > 0) ? (double)exps[i] / (double)exps[i - 1] : 0.0;
        len = snprintf(buf, sizeof(buf),
            "%s{\"exposure\":%lu,\"applied\":%s,\"mean_px\":%.3f,"
            "\"px_per_exp\":%.4f,\"ratio\":%.3f,\"exp_ratio\":%.3f,"
            "\"raw_sigma\":%.4f,\"ac1\":%.4f}",
            i ? "," : "", (unsigned long)exps[i],
            applied[i] ? "true" : "false", px[i],
            px[i] / (double)exps[i], ratio, eratio, rs[i], ac[i]);
        elotto_chunk(req, buf, len);
    }
    elotto_chunk(req, "]}", 2);
    elotto_chunk(req, NULL, 0);

    ESP_LOGI(TAG_CAM, "linearity: %d rungs, exposure restored to %lu/%lu",
             nexp, (unsigned long)e0, (unsigned long)g0);
    return ESP_OK;
}
