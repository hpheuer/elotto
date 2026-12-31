#include <string.h>
#include <errno.h>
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
#include "camera_int.h"

// OV5647 noise source.
// Extraction: non-overlapping frame pairs, diff = f[2k+1] - f[2k] per pixel
// (cancels fixed-pattern noise exactly), LSB of each diff packed into a
// ring buffer AS MEASURED -- a word is 32 pixels. camera_read_words() feeds
// gcp_zscore_raw() in the shared elotto_gcp component, which is where a z is
// defined.
// SHARED between the master and slave repos -- a change here affects both nodes.

static const char *TAG_CAM = "cam";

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
#define IMX219_GAIN_MAX 232u
#define IMX219_BLACK_PX 16.0        /* pedestal 64 DN (10-bit) on the 8-bit px scale */

static uint16_t s_sensor_pid = 0;
bool cam_dark(void) { return CAM_IMX_DARK && s_sensor_pid == CAM_PID_IMX219; }
static const char *s_sensor_name = "?";
static bool     s_packed_raw10 = false;
static uint32_t s_fourcc = 0;       // V4L2 pixel format the driver was set to

/* Raw-byte dump of one frame pair, for GET /camtest?dump= (format forensics).
 * The capture task copies CAM_DUMP_N bytes at s_dump_off from both frames of
 * the next pair it would extract, then raises s_dump_done. */
static uint8_t          *s_dump_a, *s_dump_b;
static uint32_t          s_dump_off;
static volatile bool     s_dump_req, s_dump_done, s_dump_busy;
static volatile bool     s_ctrl_busy;
static SemaphoreHandle_t s_reg_mutex;
/* GET /camtest?bitscan=<s>. The capture task feeds every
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

/* Raised while /camtest benches: the capture task does not arm meanwhile, so
 * the bench prices its loops without a prefetch running over live buffers. */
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
static volatile uint32_t s_qbuf_fails = 0;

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
static portMUX_TYPE  s_ring_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_consumer_active = false;

/* Producer-side reset of the ring tail: wait out an in-flight consumer pop,
 * then atomically drop every queued word under s_ring_mux so read_words()
 * cannot slip in with a stale tail between the check and the reset. */
static void ring_reset_tail(void)
{
    for (;;) {
        portENTER_CRITICAL(&s_ring_mux);
        if (!s_consumer_active) {
            s_ring_tail = s_ring_head;
            portEXIT_CRITICAL(&s_ring_mux);
            return;
        }
        portEXIT_CRITICAL(&s_ring_mux);
        vTaskDelay(1);
    }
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
    if (s_tsens) return;    /* kept across a failed camera_init() */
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
static uint64_t s_win_run_ones = 0, s_win_run_bits = 0;
/* Mini-run ones, as integer sums: σ of the z follows at publish time. */
static uint64_t s_z_sum = 0, s_z_sumsq = 0;
static uint32_t s_z_n = 0;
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

esp_err_t cam_reg_write(uint32_t regaddr, uint32_t value)
{
    if (s_fd < 0) return ESP_ERR_INVALID_STATE;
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

esp_err_t cam_reg_read(uint32_t regaddr, uint32_t *value)
{
    if (s_fd < 0 || !value) return ESP_ERR_INVALID_STATE;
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

uint32_t cam_gain_max(void)
{
    return (s_sensor_pid == CAM_PID_IMX219) ? IMX219_GAIN_MAX : 0x3FFu;
}

static void imx_apply_dark_vts(void)
{
    if (!cam_dark()) return;
    if (s_reg_mutex) xSemaphoreTake(s_reg_mutex, portMAX_DELAY);
    cam_reg_write(0x0104, 1);
    cam_reg_write(0x0160, (IMX_DARK_VTS >> 8) & 0xFF);
    cam_reg_write(0x0161, IMX_DARK_VTS & 0xFF);
    cam_reg_write(0x0104, 0);
    if (s_reg_mutex) xSemaphoreGive(s_reg_mutex);
}

static void cam_verify_regs(const char *when, uint32_t want_e, uint32_t want_g)
{
    uint32_t exposure = 0, gain = 0;
    camera_get_exposure(&exposure, &gain);
    ESP_LOGI(TAG_CAM, "regs[%s] %s exposure=%lu (want %lu) gain=%lu (want %lu)",
             when, s_sensor_name,
             (unsigned long)exposure, (unsigned long)want_e,
             (unsigned long)gain, (unsigned long)want_g);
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
    // The full lag-1..4 autocorrelation (cam_words_stats()) is only needed
    // while a calibration sweep is armed (s_raw.want_runs), where
    // CAL_AUTOC_TOL gates on it; outside sweeps s_wb_raw[] already carries
    // each word's exact ones count, saving ~8-10 ms per pair (needed for
    // IMX_DARK_VTS 1500 on rev 1.3). Per-window acz/bchi/Ser come from gcp.c.
    uint32_t ones = 0, ac1 = 0, ac2 = 0, ac3 = 0, ac4 = 0;
    uint32_t run_ones = (uint32_t)s_run_ones, run_bits = (uint32_t)s_run_bits;
    uint32_t wrun_ones = (uint32_t)s_win_run_ones, wrun_bits = (uint32_t)s_win_run_bits;
    if (s_raw.want_runs) {
        for (uint32_t i = 0; i < n; ) {
            uint32_t r1 = (MINIRUN_BITS - run_bits) / 32u;
            uint32_t r2 = (MINIRUN_BITS - wrun_bits) / 32u;
            uint32_t room = r1 < r2 ? r1 : r2;
            uint32_t m = (n - i < room) ? n - i : room;
            uint32_t c[5];
            cam_words_stats(&s_wb[i], m, c);
            ones += c[0]; ac1 += c[1]; ac2 += c[2]; ac3 += c[3]; ac4 += c[4];
            run_ones  += c[0]; run_bits  += 32u * m;
            wrun_ones += c[0]; wrun_bits += 32u * m;
            i += m;
            if (run_bits >= MINIRUN_BITS) {
                uint64_t o = run_ones;
                s_z_n++; s_z_sum += o; s_z_sumsq += o * o;
                run_ones = 0; run_bits = 0;
            }
            if (wrun_bits >= MINIRUN_BITS) {
                uint64_t o = wrun_ones;
                s_win_z_n++; s_win_z_sum += o; s_win_z_sumsq += o * o;
                wrun_ones = 0; wrun_bits = 0;
            }
        }
        s_autocorr_both1[0] += ac1; s_autocorr_pairs[0] += 31u * (uint64_t)n;
        s_autocorr_both1[1] += ac2; s_autocorr_pairs[1] += 30u * (uint64_t)n;
        s_autocorr_both1[2] += ac3; s_autocorr_pairs[2] += 29u * (uint64_t)n;
        s_autocorr_both1[3] += ac4; s_autocorr_pairs[3] += 28u * (uint64_t)n;
    } else {
        for (uint32_t i = 0; i < n; i++) {
            uint32_t o1 = s_wb_raw[i];
            ones += o1;
            run_ones  += o1; run_bits  += 32u;
            wrun_ones += o1; wrun_bits += 32u;
            if (run_bits >= MINIRUN_BITS) {
                uint64_t o = run_ones;
                s_z_n++; s_z_sum += o; s_z_sumsq += o * o;
                run_ones = 0; run_bits = 0;
            }
            if (wrun_bits >= MINIRUN_BITS) {
                uint64_t o = wrun_ones;
                s_win_z_n++; s_win_z_sum += o; s_win_z_sumsq += o * o;
                wrun_ones = 0; wrun_bits = 0;
            }
        }
    }
    s_bits_extracted += 32u * (uint64_t)n;
    s_ones_count     += ones;
    s_run_ones = run_ones;
    s_run_bits = run_bits;
    s_win_run_ones = wrun_ones;
    s_win_run_bits = wrun_bits;
}

static void win_stats_zero(void)
{
    s_win_z_n = 0; s_win_z_sum = 0; s_win_z_sumsq = 0;
    s_win_run_ones = 0; s_win_run_bits = 0;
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
    s_stats.sigma_samples     = s_z_n > (uint32_t)INT32_MAX ? INT32_MAX : (int)s_z_n;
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
    s_cons_bits = 0; s_cons_us = 0;   // cleared under s_mutex to avoid RV32 64-bit tear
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

/* Hand a frame buffer back to the driver. A refused one is lost to the capture;
 * with none left DQBUF blocks for good, so the refusal is what names the cause. */
static void requeue(struct v4l2_buffer *b)
{
    if (ioctl(s_fd, VIDIOC_QBUF, b) == 0) return;
    uint32_t n = ++s_qbuf_fails;
    if (n <= CAM_BUF_COUNT || n % 256 == 0)     /* never a line per frame */
        ESP_LOGE(TAG_CAM, "QBUF[%lu] refused, errno %d (%lu so far)",
                 (unsigned long)b->index, errno, (unsigned long)n);
}

static void camera_task(void *arg)
{
    // Hold both frames of a pair dequeued at once rather than copying the
    // first aside: a 640 KB PSRAM-to-PSRAM memcpy per pair cost more time
    // than the diff itself. CAM_BUF_COUNT 4 leaves 2 queued to the driver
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
            __sync_synchronize();
            /* Give the driver every buffer first: the point is to measure the
             * sensor, so it must never be waiting on us for somewhere to put a
             * frame. The first frame only starts the clock -- it may have been
             * finished long before the probe began. */
            if (have_first) { requeue(&first); have_first = false; }
            int n = s_probe_req, got = 0, bad = 0;
            int64_t tp0 = 0;
            while (got <= n && bad < 200) {
                struct v4l2_buffer pb = {
                    .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                    .memory = V4L2_MEMORY_MMAP,
                };
                if (ioctl(s_fd, VIDIOC_DQBUF, &pb) != 0) break;
                if (pb.flags & V4L2_BUF_FLAG_DONE) {
                    if (got == 0) tp0 = esp_timer_get_time();
                    got++;
                    bad = 0;
                } else {
                    bad++;
                    vTaskDelay(1);
                }
                requeue(&pb);
            }
            int64_t dtp = esp_timer_get_time() - tp0;
            s_probe_fps = (got > 1 && dtp > 0) ? (double)(got - 1) * 1e6 / (double)dtp : 0.0;
            s_probe_req = 0;
            /* The probe extracted nothing for ~n frame times, which would sit
             * in mbit_s and in the pair accounting as a hole. Start the window
             * again rather than publish a diluted one. */
            stats_reset_locked();
            pair_wait_us = 0;
            __sync_synchronize();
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
            requeue(&buf);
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
        int sp_cur = __atomic_load_n(&s_settle_pairs, __ATOMIC_ACQUIRE);
        if (sp_cur > 0) {
            if (sp_cur == 1) stats_reset_locked();
            /* CAS-decrement only while > 0 so cam_settle_cancel() cannot leave -1. */
            int exp = sp_cur;
            while (exp > 0 && !__atomic_compare_exchange_n(
                       &s_settle_pairs, &exp, exp - 1, false,
                       __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {}
            requeue(&first);
            requeue(&buf);
            have_first = false;
            pair_wait_us = 0;       // a discarded pair times nothing
            s_last_pair_us = 0;
            vTaskDelay(1);
            continue;
        }

        /* Read flush state atomically under s_ring_mux so RVWMO cannot reorder
         * s_flush_pairs ahead of s_flush_discard/s_flush_dropped/s_wp_t0. */
        bool do_discard = false, do_drop = false;
        int64_t wp_t0 = 0;
        portENTER_CRITICAL(&s_ring_mux);
        if (s_flush_pairs > 0) {
            if (s_flush_discard > 0) {
                s_flush_discard--;
                do_discard = true;
            } else if (!s_flush_dropped) {
                do_drop = true;
            }
        }
        wp_t0 = s_wp_t0;
        portEXIT_CRITICAL(&s_ring_mux);

        if (do_discard) {
            requeue(&first);
            requeue(&buf);
            have_first = false;
            pair_wait_us = 0;
            s_last_pair_us = 0;
            continue;
        }

        if (do_drop) {
            ring_reset_tail();
            memset(&s_pack, 0, sizeof(s_pack));
            win_stats_zero();
            portENTER_CRITICAL(&s_ring_mux);
            s_flush_dropped = true;
            portEXIT_CRITICAL(&s_ring_mux);
        }

        if (s_dump_req) {
            s_dump_busy = true;
            __sync_synchronize();
            if (s_dump_req && s_dump_a && s_dump_b &&
                s_frame_size >= CAM_DUMP_N && s_dump_off <= s_frame_size - CAM_DUMP_N) {
                memcpy(s_dump_a, (const uint8_t *)s_bufs[first.index] + s_dump_off, CAM_DUMP_N);
                memcpy(s_dump_b, (const uint8_t *)s_bufs[buf.index]   + s_dump_off, CAM_DUMP_N);
                __sync_synchronize();
                s_dump_req  = false;
                s_dump_done = true;
            }
            __sync_synchronize();
            s_dump_busy = false;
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
            int64_t  dt = (t_first_us + t_ext0) / 2 - wp_t0;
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

        requeue(&first);
        requeue(&buf);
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

        portENTER_CRITICAL(&s_ring_mux);
        if (s_flush_pairs > 0 && s_flush_dropped && --s_flush_pairs == 0)
            s_flush_done = true;
        portEXIT_CRITICAL(&s_ring_mux);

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
    esp_err_t ret;

    /* Do-not-double-init: the boot path calls this once, but a defensive guard
     * costs one branch and stops a second call from leaking the ring/mutex and
     * spawning a second capture task over the same fd. */
    if (s_fd >= 0) return ESP_OK;

    tsens_start();          /* covariate for the offset monitor; NAN if unavailable */
    raw_runs_arm_initial(); /* off at boot; sweep arms it */

    s_mutex = xSemaphoreCreateMutex();
    s_reg_mutex = xSemaphoreCreateMutex();
    if (!s_mutex || !s_reg_mutex) { ret = ESP_ERR_NO_MEM; goto fail; }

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

#if CONFIG_ELOTTO_CAM_XCLK_PIN >= 0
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
    imx_apply_dark_vts();
    if (s_sensor_pid == CAM_PID_OV5647) ov_boot_apply();
    cam_verify_regs("after-write", boot_e, boot_g);

    struct v4l2_requestbuffers req = {
        .count  = CAM_BUF_COUNT,
        .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(s_fd, VIDIOC_REQBUFS, &req) != 0 || req.count < CAM_BUF_COUNT) {
        ESP_LOGE(TAG_CAM, "REQBUFS failed (got %lu, want %d)",
                 (unsigned long)req.count, CAM_BUF_COUNT);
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

    cam_verify_regs("after-streamon", boot_e, boot_g);   // STREAMON may rewrite sensor regs
    {
        uint32_t re = 0, rg = 0;
        camera_get_exposure(&re, &rg);
        if (re != boot_e || rg != boot_g) {
            ESP_LOGW(TAG_CAM, "STREAMON reset exposure/gain (%lu/%lu -> re-applying %lu/%lu)",
                     (unsigned long)re, (unsigned long)rg,
                     (unsigned long)boot_e, (unsigned long)boot_g);
            camera_set_exposure(boot_e, boot_g);
        }
    }
    if (cam_dark()) {
        uint32_t vh = 0, vl = 0;
        cam_reg_read(0x0160, &vh); cam_reg_read(0x0161, &vl);
        if (((vh << 8) | vl) != IMX_DARK_VTS) {
            imx_apply_dark_vts();
            cam_reg_read(0x0160, &vh); cam_reg_read(0x0161, &vl);
        }
        ESP_LOGI(TAG_CAM, "IMX219 dark VTS=%lu (want %lu)",
                 (unsigned long)((vh << 8) | vl), (unsigned long)IMX_DARK_VTS);
    }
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
    if (s_video_inited) { esp_video_deinit(); s_video_inited = false; }
#if CONFIG_ELOTTO_CAM_XCLK_PIN >= 0
    if (s_xclk_handle) { esp_cam_sensor_xclk_free(s_xclk_handle); s_xclk_handle = NULL; }
#endif
    if (s_ring) { heap_caps_free(s_ring); s_ring = NULL; }
    if (s_ring_raw) { heap_caps_free(s_ring_raw); s_ring_raw = NULL; }
    if (s_mutex) { vSemaphoreDelete(s_mutex); s_mutex = NULL; }
    if (s_reg_mutex) { vSemaphoreDelete(s_reg_mutex); s_reg_mutex = NULL; }
    s_frame_size = 0; s_frame_w = 0; s_frame_h = 0; s_fourcc = 0;
    s_packed_raw10 = false; s_sensor_pid = 0; s_sensor_name = "unknown";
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

        /* Atomically snapshot [t, h) and claim s_consumer_active under
         * s_ring_mux so ring_reset_tail() cannot reset the tail behind our
         * back and have our post-copy store rewind it before the flush. */
        portENTER_CRITICAL(&s_ring_mux);
        uint32_t t = s_ring_tail;
        uint32_t h = s_ring_head;
        if (t == h) {                       // a reset landed in the gap
            portEXIT_CRITICAL(&s_ring_mux);
            continue;                       // honour the flush, wait again
        }
        s_consumer_active = true;
        portEXIT_CRITICAL(&s_ring_mux);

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
        portENTER_CRITICAL(&s_ring_mux);
        s_ring_tail = (t + k) % RING_WORDS;
        s_consumer_active = false;
        portEXIT_CRITICAL(&s_ring_mux);

        out += k;
        n   -= k;
        waited = 0;             // the stall limit is per wait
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
    __atomic_store_n(&s_settle_pairs, settle_pairs, __ATOMIC_RELEASE);
}

bool camera_stats_settled(void)
{
    return __atomic_load_n(&s_settle_pairs, __ATOMIC_ACQUIRE) <= 0;
}

bool camera_set_exposure(uint32_t exposure, uint32_t gain)
{
    if (s_fd < 0) return false;
    if (exposure < 1) exposure = 1;
    uint32_t emax = cam_dark() ? (IMX_DARK_VTS - 4u) : 0xFFFFu;
    if (exposure > emax) exposure = emax;
    uint32_t gmax = cam_gain_max();
    if (gain > gmax) gain = gmax;

    if (s_reg_mutex) xSemaphoreTake(s_reg_mutex, portMAX_DELAY);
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
    if (s_reg_mutex) xSemaphoreGive(s_reg_mutex);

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
    if (s_fd < 0) {
        if (exposure) *exposure = 0;
        if (gain)     *gain     = 0;
        return;
    }
    if (s_reg_mutex) xSemaphoreTake(s_reg_mutex, portMAX_DELAY);
    if (s_sensor_pid == CAM_PID_IMX219) {
        uint32_t eh = 0, el = 0, g = 0;
        cam_reg_read(0x015A, &eh); cam_reg_read(0x015B, &el);
        cam_reg_read(0x0157, &g);
        if (s_reg_mutex) xSemaphoreGive(s_reg_mutex);
        if (exposure) *exposure = ((eh & 0xFF) << 8) | (el & 0xFF);
        if (gain)     *gain     = g & 0xFF;
        return;
    }
    uint32_t e0 = 0, e1 = 0, e2 = 0, g0 = 0, g1 = 0;
    cam_reg_read(0x3500, &e0); cam_reg_read(0x3501, &e1); cam_reg_read(0x3502, &e2);
    cam_reg_read(0x350a, &g0); cam_reg_read(0x350b, &g1);
    if (s_reg_mutex) xSemaphoreGive(s_reg_mutex);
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
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_ring_mux);
    s_wp_t0         = now;        /* time zero of the window's slots */
    s_flush_done    = false;
    s_flush_dropped = false;
    s_flush_discard = 1;          /* the first pair after the request */
    s_flush_pairs   = pairs;
    portEXIT_CRITICAL(&s_ring_mux);
}

bool camera_ring_flushed(void)
{
    portENTER_CRITICAL(&s_ring_mux);
    bool done = s_flush_done;
    portEXIT_CRITICAL(&s_ring_mux);
    return done;
}

double camera_fps_probe(int frames, int timeout_ms)
{
    if (!camera_is_ready()) return 0.0;
    if (frames < 2) frames = 2;
    if (frames > 200) frames = 200;
    s_probe_done = false;
    s_probe_fps  = 0.0;
    __sync_synchronize();
    s_probe_req  = frames;
    for (int waited = 0; waited < timeout_ms; waited += 20) {
        if (s_probe_done) {
            __sync_synchronize();
            return s_probe_fps;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    s_probe_req = 0;                 // give up; the task may still finish it
    return 0.0;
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
    /* Live: publish_stats() is not reached once the capture task hangs. */
    out->qbuf_fails = s_qbuf_fails;
}

/* ── What the other files of this component may ask of the capture task ────
 * Its own state stays static in here; see camera_int.h. */
cam_frame_t cam_frame(void)
{
    return (cam_frame_t){ .w = s_frame_w, .h = s_frame_h, .size = s_frame_size,
                          .fourcc = s_fourcc, .buf_len = s_buf_len[0],
                          .packed_raw10 = s_packed_raw10 };
}

bool cam_lock(void)
{
    if (!s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    return true;
}
void cam_unlock(void) { xSemaphoreGive(s_mutex); }

bool cam_ctrl_enter(void)
{
    bool exp = false;
    return __atomic_compare_exchange_n(&s_ctrl_busy, &exp, true, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
void cam_ctrl_leave(void)
{
    __atomic_store_n(&s_ctrl_busy, false, __ATOMIC_RELEASE);
}
bool camera_ctrl_busy(void)
{
    return __atomic_load_n(&s_ctrl_busy, __ATOMIC_ACQUIRE);
}
bool cam_has_autocorr(void)
{
    return s_autocorr_pairs[0] > 0;
}

void cam_settle_cancel(void)      { __atomic_store_n(&s_settle_pairs, 0, __ATOMIC_RELEASE); }
void cam_want_runs(bool on)       { s_raw_runs_on = on; }
void cam_want_pixels(bool on)     { s_px_want = on; }
void cam_autoload_hold(bool on)   { s_al_hold = on; }

/* ⚠ Compare against s_frame_size - CAM_DUMP_N, never off + CAM_DUMP_N: the sum
 * wraps at 32 bits. */
esp_err_t cam_dump_pair(uint32_t *poff, const uint8_t **a, const uint8_t **b)
{
    uint32_t off = *poff;
    if (!s_dump_a) s_dump_a = heap_caps_malloc(CAM_DUMP_N, MALLOC_CAP_SPIRAM);
    if (!s_dump_b) s_dump_b = heap_caps_malloc(CAM_DUMP_N, MALLOC_CAP_SPIRAM);
    if (!s_dump_a || !s_dump_b || s_frame_size < CAM_DUMP_N) return ESP_ERR_NO_MEM;
    const uint32_t off_max = s_frame_size - CAM_DUMP_N;
    if (off == 1) off = s_frame_size / 2 < off_max ? s_frame_size / 2 : off_max;
    if (off > off_max) return ESP_ERR_INVALID_ARG;
    off -= off % 10;
    s_dump_off  = off;
    s_dump_done = false;
    __sync_synchronize();
    s_dump_req  = true;
    for (int i = 0; i < 300 && !s_dump_done; i++) vTaskDelay(pdMS_TO_TICKS(10));
    if (!s_dump_done) {
        s_dump_req = false;
        __sync_synchronize();
        for (int i = 0; i < 50 && s_dump_busy; i++) vTaskDelay(pdMS_TO_TICKS(10));
        return ESP_ERR_TIMEOUT;
    }
    __sync_synchronize();
    *poff = off;
    *a = s_dump_a;
    *b = s_dump_b;
    return ESP_OK;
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
    /* ⚠ The tick is 10 ms: pdMS_TO_TICKS() of less is 0 and waits for nothing. */
    for (int i = 0; i < 1000 && s_bs_busy; i++) vTaskDelay(pdMS_TO_TICKS(10));
    return !s_bs_busy;
}

esp_err_t cam_bitscan_run(uint32_t sec, const cam_bitscan_t **out, double *el_s)
{
    s_bs_on = false;
    __sync_synchronize();
    if (!bs_wait_idle()) return ESP_ERR_TIMEOUT;
    memset(&s_bs, 0, sizeof(s_bs));
    s_bs.nbits = s_packed_raw10 ? 10 : 8;
    __sync_synchronize();
    int64_t t0 = esp_timer_get_time();
    s_bs_on = true;
    vTaskDelay(pdMS_TO_TICKS(sec * 1000u));
    s_bs_on = false;
    __sync_synchronize();
    if (!bs_wait_idle()) return ESP_FAIL;
    __sync_synchronize();
    *el_s = (esp_timer_get_time() - t0) / 1e6;
    *out  = &s_bs;
    return ESP_OK;
}
