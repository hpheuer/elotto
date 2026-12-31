/* POST /expose, GET /camtest and GET /linearity, shared by master and slave. */
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "camera.h"
#include "elotto_ota.h"   /* elotto_chunk() */
#include "camera_int.h"

static const char *TAG_CAM = "cam";

/* Query value as a number: 1 = there and in lo..hi, 0 = not there, -1 = there but
 * not that. Digits only: strtoul() would take "-5" and wrap it. */
static int query_u32(const char *qry, const char *key, uint32_t lo, uint32_t hi, uint32_t *out)
{
    char val[16];
    esp_err_t e = httpd_query_key_value(qry, key, val, sizeof(val));
    if (e == ESP_ERR_NOT_FOUND) return 0;
    if (e != ESP_OK || !val[0] || val[strspn(val, "0123456789")]) return -1;
    unsigned long v = strtoul(val, NULL, 10);
    if (v < lo || v > hi) return -1;
    *out = (uint32_t)v;
    return 1;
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

    if (busy || !cam_ctrl_enter()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"err\":\"measuring -- abort first\"}");
        return ESP_OK;
    }
    if (!camera_is_ready()) {
        cam_ctrl_leave();
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"err\":\"camera not streaming\"}");
        return ESP_OK;
    }

    uint32_t exp_now = 0, gain_now = 0;
    camera_get_exposure(&exp_now, &gain_now);
    uint32_t want_e = exp_now, want_g = gain_now;

    char qry[96] = "", val[16] = "";
    esp_err_t qe = httpd_req_get_url_query_str(req, qry, sizeof(qry));
    bool have_q = qe == ESP_OK;

    if (have_q && (httpd_query_key_value(qry, "rd",  val, sizeof(val)) != ESP_ERR_NOT_FOUND ||
                   httpd_query_key_value(qry, "isp", val, sizeof(val)) != ESP_ERR_NOT_FOUND ||
                   httpd_query_key_value(qry, "reg", val, sizeof(val)) != ESP_ERR_NOT_FOUND ||
                   httpd_query_key_value(qry, "clr", val, sizeof(val)) != ESP_ERR_NOT_FOUND)) {
        esp_err_t rv = ov_boot_handle(req, qry);
        cam_ctrl_leave();
        return rv;
    }

    /* Exposure 0 would stop integration altogether. Require at least one valid
     * exp= or gain= parameter so a typo never silently resets camera stats. */
    int he = have_q ? query_u32(qry, "exp",  1, cam_dark() ? (IMX_DARK_VTS - 4u) : 0xFFFFu, &want_e) : 0;
    int hg = have_q ? query_u32(qry, "gain", 0, 1023, &want_g) : 0;
    if ((!have_q && qe != ESP_ERR_NOT_FOUND) || he < 0 || hg < 0 || (he == 0 && hg == 0)) {
        cam_ctrl_leave();
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req,
            cam_dark()
                ? "{\"ok\":false,\"err\":\"exp= must be 1..1496, gain= 0..1023\"}"
                : "{\"ok\":false,\"err\":\"exp= must be 1..65535, gain= 0..1023\"}");
        return ESP_OK;
    }
    if (want_g > cam_gain_max()) want_g = cam_gain_max();

    bool applied = camera_set_exposure(want_e, want_g);
    camera_stats_reset(CAL_SETTLE_PAIRS);

    uint32_t got_e = 0, got_g = 0;
    camera_get_exposure(&got_e, &got_g);
    cam_ctrl_leave();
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
 */
static esp_err_t cam_dump_send(httpd_req_t *req, uint32_t off)
{
    const uint8_t *a = NULL, *b = NULL;
    const cam_frame_t fr = cam_frame();
    switch (cam_dump_pair(&off, &a, &b)) {
    case ESP_OK: break;
    case ESP_ERR_INVALID_ARG:
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"err\":\"dump offset beyond the frame\"}");
    case ESP_ERR_TIMEOUT:
        httpd_resp_set_status(req, "504 Gateway Timeout");
        return httpd_resp_sendstr(req, "{\"err\":\"no frame pair in 3 s\"}");
    default:
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"err\":\"no buffer\"}");
    }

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

    char fc[5];
    for (int i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)((fr.fourcc >> (8 * i)) & 0xFF);
        fc[i] = (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') ? (char)c : '?';
    }
    fc[4] = '\0';

    char buf[1100];
    int len = snprintf(buf, sizeof(buf),
        "{\"fourcc\":\"%s\",\"w\":%lu,\"h\":%lu,\"size\":%lu,\"packed_raw10\":%s,"
        "\"buf_len\":%lu,\"off\":%lu,\"n\":%d,"
        "\"packed\":{\"mean\":%.1f,\"zero_diff\":%.4f,\"lsb_bias\":%.4f},"
        "\"u16le\":{\"mean\":%.1f,\"zero_diff\":%.4f,\"lsb_bias\":%.4f,\"over_1023\":%.4f},"
        "\"byte_mean_mod5\":[%.1f,%.1f,%.1f,%.1f,%.1f],\"byte_mean_mod2\":[%.1f,%.1f],"
        "\"a\":\"",
        fc,
        (unsigned long)fr.w, (unsigned long)fr.h, (unsigned long)fr.size,
        fr.packed_raw10 ? "true" : "false", (unsigned long)fr.buf_len,
        (unsigned long)off, CAM_DUMP_N,
        p_sum / p_n, (double)p_zero / p_n, (double)p_one / p_n,
        u_sum / u_n, (double)u_zero / u_n, (double)u_one / u_n, (double)u_big / u_n,
        m5[0], m5[1], m5[2], m5[3], m5[4], m2[0], m2[1]);
    if (len < 0) len = 0;
    if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;
    for (int i = 0; i < 80 && len < (int)sizeof(buf) - 12; i++) {
        int n = snprintf(buf + len, sizeof(buf) - (size_t)len, "%02x", a[i]);
        if (n > 0) len = (len + n < (int)sizeof(buf)) ? len + n : (int)sizeof(buf) - 1;
    }
    if (len < (int)sizeof(buf) - 8) {
        int n = snprintf(buf + len, sizeof(buf) - (size_t)len, "\",\"b\":\"");
        if (n > 0) len = (len + n < (int)sizeof(buf)) ? len + n : (int)sizeof(buf) - 1;
    }
    for (int i = 0; i < 80 && len < (int)sizeof(buf) - 4; i++) {
        int n = snprintf(buf + len, sizeof(buf) - (size_t)len, "%02x", b[i]);
        if (n > 0) len = (len + n < (int)sizeof(buf)) ? len + n : (int)sizeof(buf) - 1;
    }
    if (len < (int)sizeof(buf) - 2)
        snprintf(buf + len, sizeof(buf) - (size_t)len, "\"}");
    return httpd_resp_sendstr(req, buf);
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

    const cam_bitscan_t *s = NULL;
    double el_s = 0.0;
    switch (cam_bitscan_run(sec, &s, &el_s)) {
    case ESP_OK: break;
    case ESP_ERR_TIMEOUT:
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "{\"err\":\"capture task not responding\"}");
    default:
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "{\"err\":\"capture task stalled during scan\"}");
    }

    camera_stats_t cs;
    camera_get_stats(&cs);
    uint32_t e = 0, g = 0;
    camera_get_exposure(&e, &g);
    double px = (double)s->pixels;
    double dm = px > 0 ? (double)s->d_sum / px : 0.0;
    double dss = (double)s->d_sumsq - px * dm * dm;
    double dsd = (px > 1 && dss > 0.0) ? sqrt(dss / (px - 1.0)) : 0.0;

    char buf[640];
    int len = snprintf(buf, sizeof(buf),
        "{\"sensor\":\"%s\",\"nbits\":%d,\"exposure\":%lu,\"gain\":%lu,"
        "\"mean_px\":%.3f,\"sec\":%.1f,\"pairs\":%lu,\"pixels\":%llu,"
        "\"zero_diff\":%.5f,\"d_mean\":%.4f,\"d_sd\":%.4f,\"bits\":[",
        camera_sensor_name(), s->nbits, (unsigned long)e, (unsigned long)g,
        cs.mean_pixel_level, el_s, (unsigned long)s->pairs,
        (unsigned long long)s->pixels,
        px > 0 ? (double)s->zeros / px : 0.0, dm, dsd);
    elotto_chunk_buf(req, buf, len, sizeof(buf));

    double n0 = (double)s->words * 32.0;
    double p0 = n0 > 0 ? (double)s->b[0].ones / n0 : 0.0;
    for (int k = 0; k < s->nbits; k++) {
        if (req->user_ctx == ELOTTO_SEND_FAILED) break;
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
        len = snprintf(buf, sizeof(buf),
            "%s{\"k\":%d,\"bias\":%.6f,\"sigma\":%.4f,\"runs_z\":%.2f,"
            "\"ac\":[%.5f,%.5f,%.5f,%.5f],\"ac_z\":[%.2f,%.2f,%.2f,%.2f],"
            "\"r0\":%.5f,\"z0\":%.1f,\"mr_n\":%lu,\"frozen\":%s,\"bits\":%.0f}",
            k ? "," : "", k, p, sig, runs_z, r[0], r[1], r[2], r[3],
            z[0], z[1], z[2], z[3], r0, r0 * sqrt(n), (unsigned long)x->mr_n,
            (x->ones == 0 || (double)x->ones == n) ? "true" : "false", n);
        elotto_chunk_buf(req, buf, len, sizeof(buf));
    }
    elotto_chunk(req, "]}", 2);
    return elotto_chunk_end(req);
}

esp_err_t camera_selftest_handle(void *httpd_req, bool busy)
{
    httpd_req_t *req = (httpd_req_t *)httpd_req;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (busy || !cam_ctrl_enter()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"err\":\"measuring\"}");
        return ESP_OK;
    }

    char qry[48], val[16];
    esp_err_t qe = httpd_req_get_url_query_str(req, qry, sizeof(qry));
    if (qe != ESP_OK && qe != ESP_ERR_NOT_FOUND) {
        cam_ctrl_leave();
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"err\":\"query too long\"}");
    }
    if (qe == ESP_OK) {
        esp_err_t de = httpd_query_key_value(qry, "dump", val, sizeof(val));
        if (de != ESP_ERR_NOT_FOUND) {
            /* Digits only: strtoul() would take "-6" and wrap it. A number past
             * 32 bits saturates and is refused as beyond the frame. */
            if (de != ESP_OK || !val[0] || val[strspn(val, "0123456789")]) {
                cam_ctrl_leave();
                httpd_resp_set_status(req, "400 Bad Request");
                return httpd_resp_sendstr(req, "{\"err\":\"dump: byte offset expected\"}");
            }
            esp_err_t rv = cam_dump_send(req, (uint32_t)strtoul(val, NULL, 10));
            cam_ctrl_leave();
            return rv;
        }
        uint32_t sec = 0;
        int have = query_u32(qry, "bitscan", 1, 120, &sec);
        if (have < 0) {
            cam_ctrl_leave();
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "{\"err\":\"bitscan= must be 1..120 seconds\"}");
        }
        if (have) {
            esp_err_t rv = cam_bitscan_send(req, sec);
            cam_ctrl_leave();
            return rv;
        }
    }

    if (!camera_is_ready()) {
        cam_ctrl_leave();
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"err\":\"camera not streaming\"}");
        return ESP_OK;
    }

    /* The probe FIRST, while this task is only sleeping: it has to see an idle
     * CPU, or it measures the same contention the live loop already reports. */
    double fps_raw = camera_fps_probe(60, 6000);

    cam_selftest_t t;
    char buf[1600];
    /* THE LIVE FRAME SIZE, not a convenient one. See extract.h. */
    const uint32_t frame_size = cam_frame().size;
    cam_autoload_hold(true);             /* no autoload arming during the bench */
    vTaskDelay(pdMS_TO_TICKS(20));       /* let an arm already under way finish */
    bool ran = cam_extract_selftest(&t, frame_size);
    cam_autoload_hold(false);
    cam_ctrl_leave();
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
        /* Cache autoload control registers as found. */
        "\"al_l1_ctrl\":\"%08lx\",\"al_l2_ctrl\":\"%08lx\","
        /* The LSB-only path, live on an IMX219: no zero count, no pixel sum. */
        "\"r10l_equal\":%s,\"r10l_failed_case\":%d,\"r10l_what\":%d,"
        "\"ns10_lsb\":%.3f,\"ms_pair_r10_lsb\":%.1f,"
        /* process_words()' counting kernel, ns per word. */
        "\"ws_equal\":%s,\"ws_bad_n\":%lu,\"ns_ws_ref\":%.2f,\"ns_ws\":%.2f}",
        t.equal ? "true" : "false", t.cases, t.failed_case, (unsigned long)t.words,
        t.ns_read, t.ns_ref, t.ns_fast, t.ns_stats, t.ns_raw,
        t.ns_read * mhz / 1000.0, t.ns_ref * mhz / 1000.0,
        t.ns_fast * mhz / 1000.0, t.ns_stats * mhz / 1000.0,
        t.ns_stats > 0.0f ? t.ns_ref / t.ns_stats : 0.0, (int)mhz,
        (unsigned long)t.bench_bytes, (unsigned long)frame_size,
        /* What the benchmark says one live pair of extraction+statistics should
         * cost. Held next to /diagjson's measured ms_extract, this is the whole
         * comparison the harness exists to make. */
        t.ns_stats * (double)frame_size / 1e6,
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
        t.ns10_ref   * (double)frame_size / 1e6,
        t.ns10_fast  * (double)frame_size / 1e6,
        t.ns10_stats * (double)frame_size / 1e6,
        /* Both frames of one pair read and nothing else: the memory floor. */
        t.ns_read * (double)frame_size / 1e6,
        (unsigned long)t.al_l1_ctrl, (unsigned long)t.al_l2_ctrl,
        t.r10l_equal ? "true" : "false", t.r10l_failed_case, t.r10l_what,
        t.ns10_lsb, t.ns10_lsb * (double)frame_size / 1e6,
        t.ws_equal ? "true" : "false", (unsigned long)t.ws_bad_n, t.ns_ws_ref, t.ns_ws);
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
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

    if (busy || !cam_ctrl_enter()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"err\":\"session running -- it drives the exposure "
            "registers; abort the session first\"}");
        return ESP_OK;
    }
    if (!camera_is_ready()) {
        cam_ctrl_leave();
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"camera not streaming\"}");
        return ESP_OK;
    }

    uint32_t exps[LIN_MAX_STEPS] = {32, 64, 128, 256};
    int      nexp = 4;
    uint32_t settle = LIN_SETTLE_MS_DEF;
    const uint32_t emax = cam_dark() ? (IMX_DARK_VTS - 4u) : 0xFFFFu;

    char qry[128] = "", val[64] = "";
    esp_err_t qe = httpd_req_get_url_query_str(req, qry, sizeof(qry));
    if (qe != ESP_OK && qe != ESP_ERR_NOT_FOUND) {
        cam_ctrl_leave();
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"query too long\"}");
        return ESP_OK;
    }
    if (qe == ESP_OK) {
        esp_err_t ee = httpd_query_key_value(qry, "exp", val, sizeof(val));
        if (ee != ESP_ERR_NOT_FOUND) {
            int  k = 0;
            bool ok = ee == ESP_OK;
            for (const char *p = val; ok; p++) {
                size_t len = strspn(p, "0123456789");
                unsigned long e = strtoul(p, NULL, 10);
                ok = len > 0 && (p[len] == ',' || p[len] == '\0') &&
                     e >= 1 && e <= emax && k < LIN_MAX_STEPS;
                if (!ok) break;
                exps[k++] = (uint32_t)e;
                p += len;
                if (*p == '\0') break;
            }
            if (!ok) {
                cam_ctrl_leave();
                httpd_resp_set_status(req, "400 Bad Request");
                httpd_resp_sendstr(req,
                    "{\"ok\":false,\"err\":\"exp= must be 1..8 comma-separated "
                    "exposure values in range\"}");
                return ESP_OK;
            }
            nexp = k;
        }
        if (query_u32(qry, "settle", LIN_SETTLE_MS_MIN, LIN_SETTLE_MS_MAX, &settle) < 0) {
            cam_ctrl_leave();
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req,
                "{\"ok\":false,\"err\":\"settle= must be 200..5000 ms\"}");
            return ESP_OK;
        }
    }

    uint32_t e0 = 0, g0 = 0;
    camera_get_exposure(&e0, &g0);

    double px[LIN_MAX_STEPS] = {0};
    double rs[LIN_MAX_STEPS] = {0};
    double ac[LIN_MAX_STEPS] = {0};
    bool   applied[LIN_MAX_STEPS] = {false};

    cam_want_pixels(true);    /* the pixel sum, for this run only */
    cam_want_runs(true);      /* arm lag-1..4 autocorr so ac1 is real here */

    for (int i = 0; i < nexp; i++) {
        applied[i] = camera_set_exposure(exps[i], g0);
        camera_stats_reset(CAL_SETTLE_PAIRS);
        int64_t limit = esp_timer_get_time() + CAL_SETTLE_TIMEOUT_MS * 1000LL;
        while (!camera_stats_settled() && esp_timer_get_time() < limit)
            vTaskDelay(pdMS_TO_TICKS(10));
        if (!camera_stats_settled()) cam_settle_cancel();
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
    cam_want_runs(false);
    cam_want_pixels(false);
    camera_stats_reset(CAL_SETTLE_PAIRS);
    cam_ctrl_leave();

    int len = snprintf(buf, sizeof(buf),
        "{\"ok\":true,\"gain\":%lu,\"restored_exposure\":%lu,\"settle_ms\":%lu,"
        "\"steps\":[", (unsigned long)g0, (unsigned long)e0,
        (unsigned long)settle);
    elotto_chunk_buf(req, buf, len, sizeof(buf));

    for (int i = 0; i < nexp; i++) {
        if (req->user_ctx == ELOTTO_SEND_FAILED) break;
        double ratio  = (i > 0 && px[i - 1] > 0.0) ? px[i] / px[i - 1] : 0.0;
        double eratio = (i > 0) ? (double)exps[i] / (double)exps[i - 1] : 0.0;
        len = snprintf(buf, sizeof(buf),
            "%s{\"exposure\":%lu,\"applied\":%s,\"mean_px\":%.3f,"
            "\"px_per_exp\":%.4f,\"ratio\":%.3f,\"exp_ratio\":%.3f,"
            "\"raw_sigma\":%.4f,\"ac1\":%.4f}",
            i ? "," : "", (unsigned long)exps[i],
            applied[i] ? "true" : "false", px[i],
            px[i] / (double)exps[i], ratio, eratio, rs[i], ac[i]);
        elotto_chunk_buf(req, buf, len, sizeof(buf));
    }
    elotto_chunk(req, "]}", 2);

    ESP_LOGI(TAG_CAM, "linearity: %d rungs, exposure restored to %lu/%lu",
             nexp, (unsigned long)e0, (unsigned long)g0);
    return elotto_chunk_end(req);
}
