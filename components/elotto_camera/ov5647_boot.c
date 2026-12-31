/* OV5647 boot registers, kept in NVS. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "nvs.h"
#include "esp_http_server.h"
#include "camera.h"
#include "camera_int.h"

static const char *TAG_CAM = "cam";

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

void ov_boot_apply(void)
{
    ov_boot_load();
    uint32_t v = 0;
    if (cam_reg_read(OV_ISP_REG, &v) == ESP_OK) {
        v = s_ov_boot_isp ? (v | OV_ISP_PROC_BITS) : (v & ~OV_ISP_PROC_BITS);
        if (ov_reg_set_verify(OV_ISP_REG, v)) s_ov_isp = s_ov_boot_isp;
    }
    ESP_LOGI(TAG_CAM, "OV5647 ISP processing %s",
             s_ov_isp == 1 ? "ON" : s_ov_isp == 0 ? "OFF" : "UNKNOWN");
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

/* Strict non-negative hex/dec integer parser within [0, hi]. */
static bool parse_hex_u32(const char *s, uint32_t hi, uint32_t *out)
{
    if (!s || !s[0] || s[0] == '+' || s[0] == '-' || s[0] == ' ' || s[0] == '\t')
        return false;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if (end == s || *end != '\0' || v > hi) return false;
    *out = (uint32_t)v;
    return true;
}

/* The register half of POST /expose, see camera_expose_handle(). */
esp_err_t ov_boot_handle(httpd_req_t *req, const char *qry)
{
    char buf[256], val[16] = "";
    if (camera_sensor_pid() != CAM_PID_OV5647) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"OV5647 only\"}");
        return ESP_OK;
    }
    esp_err_t re = httpd_query_key_value(qry, "rd", val, sizeof(val));
    if (re != ESP_ERR_NOT_FOUND) {
        uint32_t reg = 0, v = 0;
        if (re != ESP_OK || !parse_hex_u32(val, 0xFFFFu, &reg)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"rd must be 0..0xffff\"}");
            return ESP_OK;
        }
        bool ok = cam_reg_read(reg, &v) == ESP_OK;
        snprintf(buf, sizeof(buf), "{\"ok\":%s,\"reg\":\"0x%04lx\",\"val\":\"0x%02lx\"}",
                 ok ? "true" : "false", (unsigned long)reg, (unsigned long)v);
        httpd_resp_sendstr(req, buf);
        return ESP_OK;
    }
    ov_boot_load();
    esp_err_t ie = httpd_query_key_value(qry, "isp", val, sizeof(val));
    if (ie != ESP_ERR_NOT_FOUND) {
        if (ie != ESP_OK || (strcmp(val, "0") != 0 && strcmp(val, "1") != 0)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"isp must be 0 or 1\"}");
            return ESP_OK;
        }
        s_ov_boot_isp = (val[0] == '1') ? 1 : 0;
    }
    esp_err_t ce = httpd_query_key_value(qry, "clr", val, sizeof(val));
    if (ce != ESP_ERR_NOT_FOUND) {
        if (ce != ESP_OK || (strcmp(val, "0") != 0 && strcmp(val, "1") != 0)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"clr must be 0 or 1\"}");
            return ESP_OK;
        }
        if (val[0] == '1') memset(s_ov_regs, 0, sizeof(s_ov_regs));
    }
    esp_err_t ge = httpd_query_key_value(qry, "reg", val, sizeof(val));
    if (ge != ESP_ERR_NOT_FOUND) {
        uint32_t reg32 = 0, rv32 = 0;
        char v2[16] = "";
        if (ge != ESP_OK || !parse_hex_u32(val, 0xFFFFu, &reg32)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"reg must be 0..0xffff\"}");
            return ESP_OK;
        }
        if (httpd_query_key_value(qry, "val", v2, sizeof(v2)) != ESP_OK ||
            !parse_hex_u32(v2, 0xFFu, &rv32)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"reg needs val in 0..0xff\"}");
            return ESP_OK;
        }
        uint16_t reg = (uint16_t)reg32;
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
        s_ov_regs[slot] = (ov_boot_reg_t){ reg, (uint8_t)rv32, 1 };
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
