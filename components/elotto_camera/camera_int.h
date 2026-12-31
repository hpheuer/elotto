#pragma once
/* Between the files of this component; nothing in here is for the firmwares.
 * The capture task's state is static in camera.c, the functions below are the
 * only way to it, and none of them is on the per-pair path. */
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"
#include "extract.h"

/* The loop is short of frames, not of buffers -- see the frame-rate probe. */
#define CAM_BUF_COUNT       4
#define CAM_PID_OV5647  0x5647
#define CAM_PID_IMX219  0x0219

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
/* Shortened frame length (VTS, regs 0x0160/0x0161) from the driver's 1763
 * (30 fps, ~30.2 Mbit/s) to 1500 (~35.3 fps, ~35.3 Mbit/s live on both
 * rev 1.3 and rev 3.2). Exposure must stay <= VTS - 4. */
#define IMX_DARK_VTS        1500u
#define IMX_DARK_EXPOSURE   1496u
_Static_assert(IMX_DARK_EXPOSURE + 4u <= IMX_DARK_VTS,
               "IMX219 exposure must stay <= VTS - 4");

#define CAM_DUMP_N 4000             // multiple of 10: whole RAW10 groups and u16s

/* Frame pairs discarded before a window opens. Up to CAM_BUF_COUNT/2 pairs
 * already captured under the OLD setting can be sitting in the driver's queue,
 * so the discard count has to exceed that and then leave the sensor a few more
 * frames to actually apply the new one -- it is tied to the buffer count rather
 * than written out, because raising one and forgetting the other would let a
 * candidate be scored on its predecessor's frames. */
#define CAL_SETTLE_PAIRS    (CAM_BUF_COUNT / 2 + 2)
#define CAL_SETTLE_TIMEOUT_MS 4000

/* ── camera.c ── */
bool      cam_dark(void);
uint32_t  cam_gain_max(void);
esp_err_t cam_reg_write(uint32_t regaddr, uint32_t value);
esp_err_t cam_reg_read(uint32_t regaddr, uint32_t *value);

typedef struct {
    uint32_t w, h, size;      /* size = bytes the extractor reads per frame */
    uint32_t fourcc;          /* V4L2 pixel format the driver was set to */
    uint32_t buf_len;         /* mapped length of buffer 0 */
    bool     packed_raw10;
} cam_frame_t;
cam_frame_t cam_frame(void);

/* The lock the published statistics use. false = no camera, nothing is held. */
bool cam_lock(void);
void cam_unlock(void);
/* Exclusive control latch for HTTP sensor operations (/expose, /linearity, /camtest). */
bool cam_ctrl_enter(void);
void cam_ctrl_leave(void);
/* True when autocorr_lag[] has samples since the last stats reset (armed). */
bool cam_has_autocorr(void);

/* Drop a settle countdown that no frame will run down (no frames arriving). */
void cam_settle_cancel(void);
/* The runs channel of the LSB monitor, from the next statistics reset on. */
void cam_want_runs(bool on);
/* The pixel sum behind mean_px on an IMX219. */
void cam_want_pixels(bool on);
/* true = the capture task does not arm the cache autoload. */
void cam_autoload_hold(bool on);

/* CAM_DUMP_N bytes of both frames of the next pair, from *off (1 = middle of the
 * frame; comes back rounded down to a multiple of 10). ESP_ERR_INVALID_ARG = beyond the
 * frame, ESP_ERR_TIMEOUT = no pair in 3 s, ESP_ERR_NO_MEM = no buffer. */
esp_err_t cam_dump_pair(uint32_t *off, const uint8_t **a, const uint8_t **b);
/* Run the per-bit monitor for sec seconds. ESP_ERR_TIMEOUT = the capture task did
 * not answer before it, ESP_FAIL = not after it. */
esp_err_t cam_bitscan_run(uint32_t sec, const cam_bitscan_t **out, double *el_s);

/* ── ov5647_boot.c ── */
void      ov_boot_apply(void);
esp_err_t ov_boot_handle(httpd_req_t *req, const char *qry);
