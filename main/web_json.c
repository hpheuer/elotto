/* Every JSON answer of the master: /status /loops /extremes /calibrate /focus
 * /diagjson. Reads only; the rows of results[] come through archive.h. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "esp_heap_caps.h" /* heap figures in /status */
#include "esp_system.h"   /* esp_reset_reason() */
#include "esp_app_desc.h"   /* the running image's version/sha for /status and /diagjson */
#include "sensor.h"
#include "pool.h"
#include "archive.h"
#include "diag.h"
#include "focus.h"
#include "nodes.h"
#include "camera.h"
#include "elotto_ota.h"
#include "web.h"
#include "scorelog.h"
#include "eth.h"

static const char *TAG = "WEB";

/* Serialize one RunResult as a JSON object; returns chars written. */
/* `round` travels with every published row because `index` alone does not
 * identify an item: it is the position within ITS round, and
 * a later round re-uses the same numbers. The identity is (round, index) — see
 * the **Rounds** block in sensor.h. The UI prints round because every
 * session is rounds; index alone does not identify an item. */
/* One row as JSON — an item of the pass or a number of the scoring, the
 * same shape for both so the page renders them with one table. `key` is passed
 * in (rank_key()); NaN → null. `tail` adds
 * fields (the scoring's `sum`/`passes`), "" for none. nums/euro carry their
 * non-zero entries: 6 or 5+2 for an item, the one number for a scoring row. */
/* Column names on the wire (/extremes?sort=). */
static const char *const SCORE_SUM_NAME[SCORE_SUM_N] = { "key", "z", "disp", "nsd", "ser", "mau", "byt", "sync" };

static inline double fin0(double v) { return isfinite(v) ? v : 0.0; }

/* Copy a string replacing JSON-breaking characters so emitted strings never
 * corrupt /status or /diagjson. */
static void json_safe_str(char *dst, size_t cap, const char *src)
{
    if (!cap) return;
    size_t i = 0;
    for (; src && src[i] && i < cap - 1; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c < 0x20 || c == '"' || c == '\\') ? ' ' : (char)c;
    }
    dst[i] = '\0';
}

static int emit_row(char *buf, int cap, const RunResult *r, double key,
                    const char *tail)
{
    /* `key` travels per row so the UI never has to recompute it.
     * `nsd` is the node-agreement figure, JSON null below two nodes — "nan"
     * is not JSON, and 0 would be a lie. */
    char nsd[16];
    if (isfinite((double)r->node_sd))
        snprintf(nsd, sizeof(nsd), "%.3f", (double)r->node_sd);
    else
        snprintf(nsd, sizeof(nsd), "null");
    /* `ser`: the cameras' combined serial z, null = none. */
    char ser[16];
    if (isfinite((double)run_ser(r)))
        snprintf(ser, sizeof(ser), "%.2f", (double)run_ser(r));
    else
        snprintf(ser, sizeof(ser), "null");
    /* `byt`: the cameras' combined byte-frequency z, null = none. */
    char byt[16];
    if (isfinite((double)run_byt(r)))
        snprintf(byt, sizeof(byt), "%.2f", (double)run_byt(r));
    else
        snprintf(byt, sizeof(byt), "null");
    /* `mau`: combined window Maurer z, null = none. */
    char mau[16];
    if (isfinite((double)r->mau))
        snprintf(mau, sizeof(mau), "%.2f", (double)r->mau);
    else
        snprintf(mau, sizeof(mau), "null");
    /* `disp`: the cameras' combined window dispersion, null = none. */
    char disp[16];
    if (isfinite((double)r->disp))
        snprintf(disp, sizeof(disp), "%.2f", (double)r->disp);
    else
        snprintf(disp, sizeof(disp), "null");
    /* `sync`: the cameras' synchrony inside the window, null = none. */
    char syn[16];
    if (isfinite((double)run_sync(r)))
        snprintf(syn, sizeof(syn), "%.2f", (double)run_sync(r));
    else
        snprintf(syn, sizeof(syn), "null");
    char ks[16];
    if (isfinite(key)) snprintf(ks, sizeof(ks), "%.6f", key);
    else               snprintf(ks, sizeof(ks), "null");
    char nums[40], eu[16];
    int  pn = 0, pe = 0;
    nums[0] = eu[0] = '\0';
    for (int m = 0; m < 6; m++)
        if (r->nums[m])
            pn += snprintf(nums + pn, sizeof(nums) - pn, "%s%d", pn ? "," : "", r->nums[m]);
    for (int m = 0; m < 2; m++)
        if (r->euro[m])
            pe += snprintf(eu + pe, sizeof(eu) - pe, "%s%d", pe ? "," : "", r->euro[m]);

    return snprintf(buf, cap,
        "{\"run\":%d,\"round\":%d,\"z\":%.4f,"
        "\"disp\":%s,\"key\":%s,\"k\":%d,\"nsd\":%s,\"ser\":%s,\"mau\":%s,\"byt\":%s,\"sync\":%s,"
        "\"nums\":[%s],\"euro\":[%s]%s}",
        r->index, (int)r->round, fin0((double)r->z_score),
        disp, ks, (int)r->k, nsd, ser, mau, byt, syn, nums, eu, tail ? tail : "");
}

static int emit_run(char *buf, int cap, const RunResult *r, bool euro)
{
    (void)euro;   /* the row's own nums/euro say which game it is */
    return emit_row(buf, cap, r, rank_key(r), "");
}

/* ── Clamped JSON-buffer append ──────────────────────────────────────────
 * snprintf returns the length it WOULD have written, not the length it did.
 * Feeding that back into `buf + pos` with `sizeof(buf) - pos` underflows the
 * size once `pos` reaches the cap and writes past the buffer — the bug class
 * elotto_chunk_buf() already fixes for the streamed handlers. These two helpers apply
 * the same clamp to the JSON handlers that accumulate into a fixed buffer. */

/* Remaining room in a fixed buffer, but never less than 1, so a producer that
 * NUL-terminates within the given size is always safe. */
static int buf_room(int pos, size_t cap)
{
    if (pos < 0 || (size_t)pos >= cap - 1) return 1;
    return (int)(cap - (size_t)pos);
}

/* Add a snprintf-style returned length into *pos, clamped so *pos never
 * exceeds cap-1. A call that reports "would have written" more than the room
 * saturates instead of overrunning. */
static int buf_advance(size_t cap, int *pos, int n)
{
    if (!pos || n <= 0) return pos ? *pos : 0;
    if (*pos < 0) *pos = 0;
    if ((size_t)*pos + (size_t)n > cap - 1) *pos = (int)(cap - 1);
    else *pos += n;
    return *pos;
}

/* vsnprintf into a fixed buffer at *pos, clamped to cap-1. Never writes past
 * the buffer; on truncation the append is silently dropped (the alternative —
 * half a JSON value — is worse), and the document simply ends short. */
static int buf_append(char *buf, size_t cap, int *pos, const char *fmt, ...)
{
    int room = buf_room(*pos, cap);
    if (room <= 1) return *pos;   /* no room: drop the write entirely */
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, (size_t)room, fmt, ap);
    va_end(ap);
    return buf_advance(cap, pos, n);
}

/* /status goes out in chunks, so its buffer bounds one part, never the whole
 * document: before every part (a pool entry, a node, a pair, a row, a trip, …)
 * the buffer is sent and restarted once less than STATUS_PART_MAX is left.
 * Every part except the head is below that; the head is first and has the
 * whole buffer. `pos` at cap−1 means a part was cut — that JSON is broken.
 * After a failed send *err holds the error and nothing more is sent: every
 * further chunk would block send_wait_timeout on its own, holding the httpd
 * task (and /abort with it) for minutes. */
#define STATUS_PART_MAX 1024
static void status_spill(httpd_req_t *req, char *buf, size_t cap, int *pos,
                         esp_err_t *err)
{
    if (*pos >= (int)cap - 1)
        ESP_LOGE(TAG, "/status: a part overran the %u-byte buffer, the JSON is cut",
                 (unsigned)cap);
    if ((size_t)*pos + STATUS_PART_MAX < cap) return;
    if (*err == ESP_OK) *err = elotto_chunk_buf(req, buf, *pos, cap);
    *pos = 0;
}

/* ── /status JSON ─────────────────────────────────────────────────── */
/* ⚠ JSON HAS NO NaN. "%.2f" of a NAN emits the bare token `nan`, which is not
 * valid JSON and makes the WHOLE document unparseable — and /status is what the
 * entire UI runs on, so one absent temperature took the page down flat. `null`
 * is the right encoding for "this node did not report it"; a 0,0 would be
 * plausible and would get regressed on. Every float that can be NAN goes out
 * through this rule, here and in /loops. */
/* Why this boot happened. A panic or watchdog here means the PREVIOUS run
 * crashed; the backtrace went to UART only. */
const char *reset_reason_name(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "POWERON";
    case ESP_RST_EXT:       return "EXT";
    case ESP_RST_SW:        return "SW";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB";
    case ESP_RST_JTAG:      return "JTAG";
    case ESP_RST_EFUSE:     return "EFUSE";
    case ESP_RST_PWR_GLITCH:return "PWR_GLITCH";
    case ESP_RST_CPU_LOCKUP:return "CPU_LOCKUP";
    default:                return "UNKNOWN";
    }
}

esp_err_t status_handler(httpd_req_t *req)
{
    /* The master's own camera, for the fields nodes[0] cannot get from
     * slaves_diag() — see the note at the node loop below. */
    camera_stats_t st_cam; camera_get_stats(&st_cam);
    // One part at a time (status_spill()): the head, then nodes, pairs,
    // top[], trips and the jump board, sent in chunks. /extremes is a separate
    // stream: it is pulled only while the results table is on screen.
    static char buf[8192];
    int  pos = 0;
    esp_err_t err = ESP_OK;   /* the first failed send; see status_spill() */
    /* Before the first chunk: headers cannot follow the body. */
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    const char *state_str =
        g_ctl.state == ELOTTO_RUNNING ? "running" :
        g_ctl.state == ELOTTO_DONE    ? "done"    :
        g_ctl.state == ELOTTO_ABORTED ? "aborted" : "idle";
    const char *mode_str =
        g_cfg.mode == MODE_EUROJACKPOT ? "euro" : "649";

    const char *phase_str =
        g_ctl.phase == PHASE_SCORING      ? "scoring"     :
        g_ctl.phase == PHASE_CALIBRATE    ? "calibrating" :
                                               "measuring";
    PoolStatus pool;
    pool_copy(&pool);
    char fault_safe[sizeof(g_ctl.fault)];
    json_safe_str(fault_safe, sizeof(fault_safe), g_ctl.fault);
    const int64_t now_us    = esp_timer_get_time();
    const int64_t cal_s_us  = g_net.cal_start_us;
    const int64_t set_e_us  = g_net.settle_end_us;
    const int     cal_el_ms = (cal_s_us > 0 && now_us >= cal_s_us)
                            ? (int)((now_us - cal_s_us) / 1000) : 0;
    const int     set_lf_ms = (set_e_us > now_us)
                            ? (int)((set_e_us - now_us) / 1000) : 0;
    const int     it_done   = g_run.items_done;
    const int     rb_item   = g_run.round_item_base;
    const int     rd_done   = it_done > rb_item ? it_done - rb_item : 0;

    pos = buf_append(buf, sizeof(buf), &pos,
        "{\"state\":\"%s\",\"mode\":\"%s\",\"phase\":\"%s\","
        "\"slave\":%s,"
        "\"src\":\"camera\",\"cam_sensor\":\"%s\",\"src_stalled\":%s,\"fault\":\"%s\","
        "\"comparisons\":%d,"
        "\"pass_mean\":%.4f,\"pass_sigma\":%.4f,\"pass_chi2\":%.4f,"
        "\"pass_stouffer\":%.4f,\"pass_n_valid\":%d,\"pass_n_void\":%d,"
        "\"pass_n_excl\":%d,"
        "\"v_eff\":%.4f,\"flush_timeouts\":%lu,"
        /* λ and the channel weights of R this session ran on (rank_window()). */
        "\"lam\":%.3f,\"k_mau\":%.3f,\"k_ser\":%.3f,\"k_disp\":%.3f,\"k_byt\":%.3f,\"k_sync\":%.3f,"
        "\"k_z\":%.3f,\"pool_fix\":%d,"
        "\"loop_sigma\":%.4f,"
        "\"pair_r\":%.4f,\"pair_n\":%d,"
        "\"pair_i\":%d,\"pair_j\":%d,\"pair_count\":%d,"
        "\"nodes_total\":%d,\"nodes_ok\":%d,"
        "\"net_retries\":%lu,\"net_lost\":%lu,\"net_missed\":%lu,\"net_stale\":%lu,"
        /* Which side went quiet. uptime_ms is what makes the stamps
         * readable: there is no RTC, so wall time of an event is
         * now - (uptime_ms - stamp), computed by whoever polls. */
        "\"uptime_ms\":%lld,\"reset_reason\":\"%s\","
        /* Heap, internal and PSRAM: free now, lowest free since boot, largest
         * free block. A leak shows as free/min falling across sessions. */
        "\"heap_int_free\":%u,\"heap_int_min\":%u,\"heap_int_big\":%u,"
        "\"heap_ps_free\":%u,\"heap_ps_min\":%u,\"heap_ps_big\":%u,"
        "\"task_stack\":%u,\"task_stack_free\":%lu,"
        "\"eth_up\":%s,\"eth_downs\":%lu,\"eth_lost_ips\":%lu,"
        "\"eth_last_down_ms\":%lld,\"eth_last_up_ms\":%lld,"
        "\"drop_node\":%d,\"drop_uptime_ms\":%lld,"
        "\"drop_eth_up\":%s,\"drop_eth_downs\":%lu,"
        "\"paused\":%s,\"paused_ms\":%lld,"
        "\"focus_win_ms\":%.1f,\"focus_gap_ms\":%.1f,"
        "\"run_s\":%.2f,\"gap_s\":%.2f,\"run_segs\":%d,"
        "\"srun_s\":%.2f,\"sgap_s\":%.2f,\"srun_segs\":%d,"
        "\"win_score\":%lu,\"win_pass\":%lu,"
        "\"cal_budget_ms\":%d,\"cal_ms\":%d,\"cal_elapsed_ms\":%d,"
        "\"cal_did_sweep\":%d,\"settle_left_ms\":%d,\"ev_seq\":%lu,"
        "\"cal_interval_ms\":%d,\"cal_due_ms\":%d,"
        "\"pool_used_n\":%d,\"pool_used_round\":%d,"
        "\"loops_done\":%d,\"drift_spans\":%d,\"drift_slope\":%.5f,\"drift_t\":%.2f,"
        "\"off_first\":%.4f,\"off_last\":%.4f,"
        "\"sigma_lo\":%.4f,\"sigma_hi\":%.4f,"
        "\"scoring_done\":%d,\"scoring_total\":%d,"
        "\"scoring_pass\":%d,\"scoring_passes\":%d,\"scoring_euro\":%d,\"scoring_start_ms\":%lu,"
        "\"meas_pass\":%d,\"meas_passes\":%d,"
        "\"score_sig_z\":%.4f,"
        "\"score_span_n\":%d,"
        "\"completed\":%d,\"total\":%d,\"elapsed_ms\":%lld,\"compacted\":%d,"
        "\"unlimited\":%s,\"runs_cap\":%d,\"round\":%d,"
        "\"round_base\":%d,\"round_done\":%d,\"round_total\":%d,"
        "\"round_start_ms\":%lu,"
        "\"pool_need_main\":%d,\"pool_need_euro\":%d,",
        state_str, mode_str, phase_str,
        g_net.slave_connected ? "true" : "false",
        camera_sensor_name(),
        g_ctl.noise_stalled ? "true" : "false", fault_safe,
        g_arch.comparisons,
        fin0(g_arch.pass_mean), fin0(g_arch.pass_sigma), fin0(g_arch.pass_chi2),
        fin0(g_arch.pass_stouffer), g_arch.pass_n_valid, g_arch.pass_n_void,
        g_arch.pass_n_excl,
        fin0(g_diag.v_eff), (unsigned long)g_net.flush_timeouts,
        g_cfg.lam, g_cfg.k_mau, g_cfg.k_ser, g_cfg.k_disp, g_cfg.k_byt,
        g_cfg.k_sync, g_cfg.k_z, g_cfg.pool_fix,
        fin0(g_blocks.loop_sigma),
        fin0(g_diag.pair_r_max), g_diag.pair_n,
        g_diag.pair_r_i, g_diag.pair_r_j, g_diag.pair_count,
        g_net.node_count, g_net.node_ok,
        (unsigned long)g_net.net_retries, (unsigned long)g_net.net_lost,
        (unsigned long)g_net.net_missed, (unsigned long)g_net.net_stale,
        (long long)(now_us / 1000), reset_reason_name(),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
        (unsigned)ELOTTO_TASK_STACK, (unsigned long)g_run.stack_free_min,
        g_eth.eth_up ? "true" : "false",
        (unsigned long)g_eth.eth_downs,
        (unsigned long)g_eth.eth_lost_ips,
        (long long)g_eth.eth_last_down_ms,
        (long long)g_eth.eth_last_up_ms,
        g_net.drop_node, (long long)g_net.drop_uptime_ms,
        g_net.drop_eth_up ? "true" : "false",
        (unsigned long)g_net.drop_eth_downs,
        g_ctl.paused ? "true" : "false", (long long)g_focus.paused_ms,
        fin0(g_focus.focus_win_ms), fin0(g_focus.focus_gap_ms),
        g_cfg.run_target_ms / 1000.0, g_cfg.gap_ms / 1000.0,
        g_cfg.run_segments,
        g_cfg.score_target_ms / 1000.0, g_cfg.score_gap_ms / 1000.0,
        g_cfg.score_segments,
        (unsigned long)g_run.win_n_score, (unsigned long)g_run.win_n_pass,
        g_cfg.cal_budget_ms, g_net.cal_ms, cal_el_ms,
        g_run.cal_did_sweep ? 1 : 0, set_lf_ms,
        (unsigned long)evlog_seq(),
        g_net.cal_interval_ms, g_net.cal_due_ms,
        pool.pool_used_n, pool.pool_used_round,
        g_blocks.loops_done, g_diag.drift_spans,
        fin0(g_diag.drift_slope), fin0(g_diag.drift_t),
        fin0(g_diag.off_first), fin0(g_diag.off_last),
        fin0(g_blocks.sigma_lo), fin0(g_blocks.sigma_hi),
        g_run.scoring_done, g_run.scoring_total,
        g_run.scoring_pass, g_cfg.scoring_passes, g_run.scoring_euro,
        (unsigned long)g_run.scoring_start_ms,
        g_run.meas_pass, g_cfg.meas_passes,
        fin0(pool.score_sig_z), pool.score_span_n,
        it_done, g_run.runs_total,
        (long long)g_run.elapsed_ms, g_arch.compacted,
        g_cfg.unlimited ? "true" : "false", g_cfg.runs_cap,
        g_run.round, g_run.round_base, rd_done,
        g_run.round_total,
        (unsigned long)g_run.round_start_ms,
        pool.pool_need_main, pool.pool_need_euro);

    if (g_ctl.state == ELOTTO_RUNNING && pool.pool_n_main > 0) {
        buf_append(buf, sizeof(buf), &pos, "\"pool_main\":[");
        for (int i = 0; i < pool.pool_n_main; i++) {
            status_spill(req, buf, sizeof(buf), &pos, &err);
            buf_append(buf, sizeof(buf), &pos, "%s{\"n\":%d,\"z\":%.2f}",
                       i ? "," : "", pool.pool_main[i],
                       (double)pool.pool_main_z[i]);
        }
        buf_append(buf, sizeof(buf), &pos, "],\"pool_euro\":[");
        for (int i = 0; i < pool.pool_n_euro; i++) {
            status_spill(req, buf, sizeof(buf), &pos, &err);
            buf_append(buf, sizeof(buf), &pos, "%s{\"n\":%d,\"z\":%.2f}",
                       i ? "," : "", pool.pool_euro[i],
                       (double)pool.pool_euro_z[i]);
        }
        buf_append(buf, sizeof(buf), &pos, "],");
    }

    /* Firmware identity: version, build time, elf sha256, running slot, OTA
     * state. Without it an update that answered "ok" cannot be distinguished
     * from one that silently rolled back. */
    status_spill(req, buf, sizeof(buf), &pos, &err);
    pos = buf_advance(sizeof(buf), &pos,
                      elotto_ota_status_json(buf + pos, buf_room(pos, sizeof(buf))));
    buf_append(buf, sizeof(buf), &pos, ",");

    /* Per-node health. A node that quietly degraded —
     * lost its camera, started missing replies, or drifted off σ = 1 — has to be
     * visible individually; the combined z averages exactly that away.
     * Index 0 is the master. One source exists, so a node either produced
     * camera bits or it faulted and says so.
     */
    buf_append(buf, sizeof(buf), &pos, "\"nodes\":[");
    const int ncnt = g_net.node_count < MAX_NODES ? g_net.node_count : MAX_NODES;
    for (int i = 0; i < ncnt; i++) {
        status_spill(req, buf, sizeof(buf), &pos, &err);
        const NodeStatus *N = &g_net.nodes[i];
        double dt = i ? (double)N->die_temp_c : (double)st_cam.die_temp_c;
        char dt_txt[16], cs_safe[16];
        if (isfinite(dt)) snprintf(dt_txt, sizeof(dt_txt), "%.2f", dt);
        else              snprintf(dt_txt, sizeof(dt_txt), "null");
        json_safe_str(cs_safe, sizeof(cs_safe), i ? N->cam_sensor : camera_sensor_name());
        buf_append(buf, sizeof(buf), &pos,
            "%s{\"id\":%d,\"ip\":\"%s\",\"ok\":%s,\"soft_down\":%s,"
            "\"z\":%.4f,\"z_n\":%lu,\"sigma\":%.4f,"
            "\"lost\":%lu,\"cam_mbit\":%.3f,\"cam_cons_mbit\":%.3f,\"cam_stalls\":%lu,"
            "\"cam_fault\":%d,\"reboots\":%lu,\"die_temp\":%s,"
            "\"cam_exp\":%lu,\"cam_gain\":%d,\"cam_cal\":%d,"
            "\"cam_bias\":%.6f,\"cam_cal_mbit\":%.3f,\"cam_rsig\":%.4f,"
            "\"ref_n\":%lu,\"ref_bad\":%d,"
            "\"ref\":[[%.3f,%.3f],[%.3f,%.3f],[%.3f,%.3f],[%.3f,%.3f],[%.3f,%.3f]],"
            "\"cam_sensor\":\"%s\"}",
            i ? "," : "", i, i ? N->ip : "self", N->ok ? "true" : "false",
            N->soft_down ? "true" : "false",
            fin0(N->z_mean), (unsigned long)N->z_n, fin0(N->sigma),
            (unsigned long)N->lost, fin0(N->cam_mbit), fin0(N->cam_cons_mbit),
            (unsigned long)N->cam_stalls,
            (int)N->cam_fault, (unsigned long)N->reboots, dt_txt,
            (unsigned long)N->cam_exp, (int)N->cam_gain,
            (int)N->cam_cal_ok, fin0(N->cam_bias), fin0(N->cam_cal_mbit),
            fin0(i ? (double)N->cam_raw_sigma : st_cam.raw_sigma),
            (unsigned long)N->ref_n, (int)N->ref_bad,
            fin0(N->ref_mean[0]), fin0(N->ref_sd[0]), fin0(N->ref_mean[1]), fin0(N->ref_sd[1]),
            fin0(N->ref_mean[2]), fin0(N->ref_sd[2]), fin0(N->ref_mean[3]), fin0(N->ref_sd[3]),
            fin0(N->ref_mean[4]), fin0(N->ref_sd[4]),
            cs_safe);
    }
    buf_append(buf, sizeof(buf), &pos, "],");

    buf_append(buf, sizeof(buf), &pos, "\"pairs\":[");
    bool first_pair = true;
    for (int i = 0; i < ncnt; i++)
        for (int j = i + 1; j < ncnt; j++) {
            status_spill(req, buf, sizeof(buf), &pos, &err);
            buf_append(buf, sizeof(buf), &pos,
                "%s{\"i\":%d,\"j\":%d,\"r\":%.4f}",
                first_pair ? "" : ",", i, j, fin0(g_diag.pair_r[i][j]));
            first_pair = false;
        }
    buf_append(buf, sizeof(buf), &pos, "],");

    // Largest R, fallback until /extremes lands.
    bool euro = (g_cfg.mode == MODE_EUROJACKPOT);

    buf_append(buf, sizeof(buf), &pos, "\"top\":[");
    int tshow = g_arch.result_count;
    if (tshow < 0) tshow = 0;
    if (tshow > TOP_N) tshow = TOP_N;
    for (int i = 0; i < tshow; i++) {
        status_spill(req, buf, sizeof(buf), &pos, &err);
        if (i) buf_append(buf, sizeof(buf), &pos, ",");
        pos = buf_advance(sizeof(buf), &pos,
                          emit_run(buf + pos, buf_room(pos, sizeof(buf)),
                                   &g_arch.top[i], euro));
    }
    buf_append(buf, sizeof(buf), &pos, "],");
    buf_append(buf, sizeof(buf), &pos, "\"trips\":[");
    /* Snapshot under archive_lock() via trip_hist_copy(), matching wsig_board_copy(). */
    static TripRec thist[TRIPX_MAX];   /* httpd serialises handlers */
    int tn = trip_hist_copy(thist, TRIPX_MAX);
    for (int i = 0; i < tn; i++) {
        status_spill(req, buf, sizeof(buf), &pos, &err);
        const TripRec *t = &thist[i];
        buf_append(buf, sizeof(buf), &pos,
            "%s{\"block\":%d,\"round\":%d,\"spass\":%d,\"euro\":%d,\"node\":%d,\"sigma\":%.3f,\"mean\":%.3f,"
            "\"t_ms\":%lld,\"items\":[",
            i ? "," : "", (int)t->block, (int)t->round, (int)t->spass, (int)t->euro,
            (int)t->node, fin0(t->sigma), fin0(t->mean),
            (long long)t->t_ms);
        for (int k = 0; k < t->n && k < TRIPX_TOP_N; k++) {
            const TripItem *e = &t->it[k];
            buf_append(buf, sizeof(buf), &pos,
                "%s{\"round\":%d,\"index\":%d,\"spass\":%d,\"z\":%.3f,\"dev\":%.2f,\"nums\":[",
                k ? "," : "", (int)e->round, (int)e->index, (int)e->spass, fin0(e->z), fin0(e->dev));
            bool g1 = true;
            for (int m = 0; m < 6; m++) {
                if (!e->nums[m]) continue;
                buf_append(buf, sizeof(buf), &pos, "%s%d", g1 ? "" : ",", (int)e->nums[m]);
                g1 = false;
            }
            buf_append(buf, sizeof(buf), &pos, "],\"euro\":[");
            bool g2 = true;
            for (int m = 0; m < 2; m++) {
                if (!e->euro[m]) continue;
                buf_append(buf, sizeof(buf), &pos, "%s%d", g2 ? "" : ",", (int)e->euro[m]);
                g2 = false;
            }
            buf_append(buf, sizeof(buf), &pos, "]}");
        }
        buf_append(buf, sizeof(buf), &pos, "]}");
    }
    buf_append(buf, sizeof(buf), &pos, "],");
    buf_append(buf, sizeof(buf), &pos,
        "\"wsig_sd\":%.4f,\"wsig_sd_n\":%d,\"wsig\":[",
        fin0(g_arch.wsig_sd), g_arch.wsig_sd_n);
    /* Snapshot top WSIG_TOP_N rows under archive_lock() via wsig_board_copy(). */
    WsigEvent wtop[WSIG_TOP_N];
    int wn = wsig_board_copy(wtop, WSIG_TOP_N);
    for (int i = 0; i < wn; i++) {
        status_spill(req, buf, sizeof(buf), &pos, &err);
        const WsigEvent *e = &wtop[i];
        buf_append(buf, sizeof(buf), &pos,
            "%s{\"round\":%d,\"index\":%d,\"spass\":%d,\"spos\":%d,\"node\":%d,"
            "\"prev\":%.4f,\"jump\":%.4f,\"t_ms\":%lld,",
            i ? "," : "", (int)e->round, (int)e->index, (int)e->spass, (int)e->spos, (int)e->node,
            fin0(e->prev), fin0(e->jump), (long long)e->t_ms);
        /* R of the measurement; null = not ranked. */
        if (isfinite(e->key)) buf_append(buf, sizeof(buf), &pos, "\"key\":%.4f,\"nums\":[", (double)e->key);
        else                  buf_append(buf, sizeof(buf), &pos, "\"key\":null,\"nums\":[");
        bool f1 = true;
        for (int m = 0; m < 6; m++) {
            if (!e->nums[m]) continue;
            buf_append(buf, sizeof(buf), &pos, "%s%d", f1 ? "" : ",", (int)e->nums[m]);
            f1 = false;
        }
        buf_append(buf, sizeof(buf), &pos, "],\"euro\":[");
        bool f2 = true;
        for (int m = 0; m < 2; m++) {
            if (!e->euro[m]) continue;
            buf_append(buf, sizeof(buf), &pos, "%s%d", f2 ? "" : ",", (int)e->euro[m]);
            f2 = false;
        }
        buf_append(buf, sizeof(buf), &pos, "]}");
    }
    buf_append(buf, sizeof(buf), &pos, "]}");

    status_spill(req, buf, sizeof(buf), &pos, &err);
    if (err == ESP_OK) err = elotto_chunk_buf(req, buf, pos, sizeof(buf));
    if (err == ESP_OK) err = elotto_chunk(req, NULL, 0);
    /* ESP_FAIL makes httpd close the socket instead of keeping a half-sent
     * response alive. */
    return err == ESP_OK ? ESP_OK : ESP_FAIL;
}

/* ── /loops GET – per-block health table ─
 * One row per closed block (one measuring pass) with the raw per-run offsets and σ per node, plus camera
 * health at that moment. Chunked — the table outgrows any sane single buffer.
 * `raw_m` is the master's own per-run mean of the block, i.e. its raw offset. drift_* are the session's (diag_close_span()). */
/* GET /loops?ev=1 — the event log instead of the blocks. On an existing
 * handler because the URI-handler cap fails silently. Streamed, oldest first;
 * the page asks only when /status `ev_seq` moved, so it costs nothing at 1 Hz. */
static esp_err_t evlog_send(httpd_req_t *req)
{
    /* PSRAM. httpd serialises handlers, so one shared buffer. */
    static EvEntry *ev;
    if (!ev) ev = heap_caps_malloc(EVLOG_N * sizeof(EvEntry), MALLOC_CAP_SPIRAM);
    int n = ev ? evlog_copy(ev, EVLOG_N) : 0;
    char buf[EVLOG_TXT + 64];
    int len = snprintf(buf, sizeof(buf), "{\"ev_seq\":%lu,\"ev\":[",
                       (unsigned long)evlog_seq());
    elotto_chunk_buf(req, buf, len, sizeof(buf));
    for (int i = 0; i < n; i++) {
        if (req->user_ctx == ELOTTO_SEND_FAILED) break;
        for (char *c = ev[i].txt; *c; c++)          /* JSON-safe: no escapes needed */
            if (*c == '"' || *c == '\\' || (unsigned char)*c < 0x20) *c = '\'';
        len = snprintf(buf, sizeof(buf), "%s{\"seq\":%lu,\"t_ms\":%lld,\"txt\":\"%s\"}",
                       i ? "," : "", (unsigned long)ev[i].seq,
                       (long long)ev[i].t_ms, ev[i].txt);
        elotto_chunk_buf(req, buf, len, sizeof(buf));
    }
    elotto_chunk(req, "]}", 2);
    return elotto_chunk_end(req);
}

esp_err_t loops_handler(httpd_req_t *req)
{
    char buf[384];
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char qry[32], val[8];
    if (httpd_req_get_url_query_str(req, qry, sizeof(qry)) == ESP_OK &&
        httpd_query_key_value(qry, "ev", val, sizeof(val)) == ESP_OK && strcmp(val, "1") == 0)
        return evlog_send(req);

    int total = g_blocks.loop_hist ? __atomic_load_n(&g_blocks.loop_hist_n, __ATOMIC_ACQUIRE) : 0;
    int n = total < LOOP_HIST ? total : LOOP_HIST;
    int first = total - n;
    int len = snprintf(buf, sizeof(buf),
        "{\"loops_done\":%d,\"stored\":%d,\"cap\":%d,"
        "\"drift_slope\":%.5f,\"drift_t\":%.2f,"
        "\"sigma_lo\":%.4f,\"sigma_hi\":%.4f,\"loops\":[",
        g_blocks.loops_done, n, LOOP_HIST,
        fin0(g_diag.drift_slope), fin0(g_diag.drift_t),
        fin0(g_blocks.sigma_lo), fin0(g_blocks.sigma_hi));
    elotto_chunk_buf(req, buf, len, sizeof(buf));

    bool emitted = false;
    for (int i = 0; i < n; i++) {
        if (req->user_ctx == ELOTTO_SEND_FAILED) break;
        int seq = first + i;
        LoopStat row;
        if (!loop_hist_copy(seq, &row)) continue;
        const LoopStat *L = &row;
        int nn = L->nodes ? L->nodes : 1;
        if (nn > MAX_NODES) nn = MAX_NODES;
        len = snprintf(buf, sizeof(buf),
            "%s{\"loop\":%d,\"t_s\":%lu,\"raw_m\":%.4f,"
            "\"mean\":%.4f,\"sigma\":%.4f,"
            "\"cal_ms\":%lu,"
            "\"win_ms\":%.1f,\"gap_ms\":%.1f,\"clear_sig\":%.3f,\"quar\":%d,"
            "\"nodes\":%d,\"n\":[",
            emitted ? "," : "", seq + 1, (unsigned long)L->t_s,
            fin0(L->mean_n[0]), fin0(L->mean), fin0(L->sigma), (unsigned long)L->cal_ms,
            fin0(L->win_ms), fin0(L->gap_ms), fin0(L->clear_sig), (int)L->quarantined, nn);
        emitted = true;
        elotto_chunk_buf(req, buf, len, sizeof(buf));
        for (int k = 0; k < nn; k++) {
            if (req->user_ctx == ELOTTO_SEND_FAILED) break;
            char lt_txt[16];
            if (isfinite(L->die_temp[k]))
                snprintf(lt_txt, sizeof(lt_txt), "%.2f", (double)L->die_temp[k]);
            else
                snprintf(lt_txt, sizeof(lt_txt), "null");
            len = snprintf(buf, sizeof(buf),
                "%s{\"mean\":%.4f,\"sigma\":%.4f,\"cam_mbit\":%.3f,\"cam_stalls\":%lu,"
                "\"cam_exp\":%lu,\"cam_gain\":%d,\"cam_cal\":%d,"
                "\"cam_bias\":%.6f,\"cam_sig\":%.4f,\"cam_rsig\":%.4f,\"cam_px\":%.2f,"
                "\"soft\":%d,\"trip\":%d,\"mflag\":%d,\"die_temp\":%s}",
                k ? "," : "", fin0(L->mean_n[k]), fin0(L->sig_n[k]), fin0(L->cam_mbit[k]),
                (unsigned long)L->cam_stalls[k], (unsigned long)L->cam_exp[k],
                (int)L->cam_gain[k], (int)L->cam_cal_ok[k],
                fin0(L->cam_bias[k]), fin0(L->cam_sig[k]), fin0(L->cam_rsig[k]), fin0(L->cam_px[k]),
                (L->soft_mask >> k) & 1, (L->trip_mask >> k) & 1,
                (L->mean_mask >> k) & 1, lt_txt);
            elotto_chunk_buf(req, buf, len, sizeof(buf));
        }
        elotto_chunk(req, "]}", 2);
    }
    elotto_chunk(req, "]}", 2);
    return elotto_chunk_end(req);
}

/* ── /extremes GET — the best ranked items on a column ──────────────────
 * Same row shape as top/low (emit_run), so the page reuses renderRunTable.
 * Streamed and on its OWN fetch, not folded into /status: this is pulled only
 * while the results table is on screen. Live: results_extremes() ranks every
 * row held on each call. ?sort=key|z|disp|nsd|ser|mau|byt|sync&dir=high|low picks the
 * column (the Top-10 sends the header the operator clicked); without ?sort= it
 * is largest R, the compaction rule (Save). `held` = rows that carry
 * a value in that column. The scratch lives in PSRAM; on a shortfall it
 * answers an empty set rather than a fault. */
#define EXTREMES_MAX 10   /* the Top-10: the master picks the ten, so the
                             page's 5 s poll serialises ten rows */
/* ?n=1..PASS_KEEP_EXTREME widens the set for the page's CSV save; out of range
 * answers 400.
 * ?sums=1 is the scoring-sum archive (every number, every scoring still in
 * RAM), not a new URI — the handler cap fails silently. */
static esp_err_t extremes_sums(httpd_req_t *req)
{
    int nsnap = score_snap_count();
    int drop  = score_snap_dropped();
    char sb[512];
    int sl = snprintf(sb, sizeof(sb),
        "{\"n\":%d,\"dropped\":%d,"
        "\"snaps\":[",
        nsnap, drop);
    elotto_chunk_buf(req, sb, sl, sizeof(sb));
    for (int i = 0; i < nsnap; i++) {
        if (req->user_ctx == ELOTTO_SEND_FAILED) break;
        ScoreSnap S;
        if (!score_snap_copy(i, &S)) break;
        if (i) elotto_chunk(req, ",", 1);
        int mv = S.nnum;
        if (mv > 50) mv = 50;
        sl = snprintf(sb, sizeof(sb),
                      "{\"round\":%u,\"euro\":%u,\"passes\":%u,\"rows\":[",
                      (unsigned)S.round, (unsigned)S.euro, (unsigned)S.passes);
        elotto_chunk_buf(req, sb, sl, sizeof(sb));
        for (int k = 1; k <= mv; k++) {
            if (req->user_ctx == ELOTTO_SEND_FAILED) break;
            if (k > 1) elotto_chunk(req, ",", 1);
            /* ΣR and the passes that added to it; null/0 = nothing added. */
            if (S.cnt[k] == 0)
                sl = snprintf(sb, sizeof(sb), "{\"n\":%d,\"sum\":null,\"k\":0}", k);
            else
                sl = snprintf(sb, sizeof(sb), "{\"n\":%d,\"sum\":%.4f,\"k\":%u}", k,
                              fin0((double)S.sum[k]), (unsigned)S.cnt[k]);
            elotto_chunk_buf(req, sb, sl, sizeof(sb));
        }
        elotto_chunk(req, "]}", 2);
    }
    elotto_chunk(req, "]}", 2);
    return elotto_chunk_end(req);
}

/* ?jumps=1 is the whole camera-jump board (WSIG_KEEP_N rows, biggest |jump|
 * first) with each measurement's own values, for Save. /status keeps the
 * first WSIG_TOP_N for the card. null = none. Copied under the
 * archive lock, then streamed from the copy. */
static void jnum(char *o, size_t n, const char *fmt, float v)
{
    if (isfinite(v)) snprintf(o, n, fmt, (double)v);
    else             snprintf(o, n, "null");
}

static esp_err_t extremes_jumps(httpd_req_t *req)
{
    static WsigEvent *jb;   /* httpd serialises handlers */
    if (!jb) jb = heap_caps_malloc((size_t)WSIG_KEEP_N * sizeof(WsigEvent),
                                   MALLOC_CAP_SPIRAM);
    int n = jb ? wsig_board_copy(jb, WSIG_KEEP_N) : 0;
    char sb[384];
    int sl = snprintf(sb, sizeof(sb), "{\"n\":%d,\"wsig_sd\":%.4f,\"jumps\":[",
                      n, g_arch.wsig_sd);
    elotto_chunk_buf(req, sb, sl, sizeof(sb));
    for (int i = 0; i < n; i++) {
        if (req->user_ctx == ELOTTO_SEND_FAILED) break;
        const WsigEvent *e = &jb[i];
        char z[16], dsp[16], nsd[16], ser[16], mau[16], byt[16], key[16];
        jnum(z,   sizeof(z),   "%.4f", e->k ? e->z : NAN);
        jnum(dsp, sizeof(dsp), "%.2f", e->disp);
        jnum(nsd, sizeof(nsd), "%.3f", e->nsd);
        jnum(ser, sizeof(ser), "%.2f", e->ser);
        jnum(mau, sizeof(mau), "%.2f", e->mau);
        jnum(byt, sizeof(byt), "%.2f", e->byt);
        jnum(key, sizeof(key), "%.6f", e->key);
        char nums[32] = "", euro[12] = "";
        int np = 0, ep = 0;
        for (int m = 0; m < 6; m++)
            if (e->nums[m]) np += snprintf(nums + np, sizeof(nums) - np, "%s%d",
                                           np ? "," : "", (int)e->nums[m]);
        for (int m = 0; m < 2; m++)
            if (e->euro[m]) ep += snprintf(euro + ep, sizeof(euro) - ep, "%s%d",
                                           ep ? "," : "", (int)e->euro[m]);
        sl = snprintf(sb, sizeof(sb),
            "%s{\"round\":%d,\"index\":%d,\"spass\":%d,\"spos\":%d,\"node\":%d,"
            "\"prev\":%.4f,\"now\":%.4f,\"jump\":%.4f,\"t_ms\":%lld,"
            "\"nums\":[%s],\"euro\":[%s],\"k\":%d,"
            "\"key\":%s,\"z\":%s,\"disp\":%s,\"nsd\":%s,"
            "\"ser\":%s,\"mau\":%s,\"byt\":%s}",
            i ? "," : "", (int)e->round, (int)e->index, (int)e->spass, (int)e->spos, (int)e->node,
            (double)e->prev, (double)e->now, (double)e->jump, (long long)e->t_ms,
            nums, euro, (int)e->k, key, z, dsp, nsd, ser, mau, byt);
        elotto_chunk_buf(req, sb, sl, sizeof(sb));
    }
    elotto_chunk(req, "]}", 2);
    return elotto_chunk_end(req);
}

/* ?full=1[&from=<i>]: every ranked pass item of the finished session, in
 * pages of FULL_PAGE index slots (item row shape, unsorted). `span` is the
 * index space, `next` where the following page starts; the page is done when
 * next == span. Paged so Save can show progress and no single reply holds the
 * HTTP task for the whole table. 409 while a session runs. */
#define FULL_PAGE 2000
static esp_err_t extremes_full(httpd_req_t *req, int from)
{
    if (g_ctl.state == ELOTTO_RUNNING) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "session running - the full table is served once it is over");
        return ESP_OK;
    }
    int span = results_full_span();
    if (from > span) from = span;
    int next = from + FULL_PAGE;
    if (next > span) next = span;
    /* Rows are collected and sent a buffer at a time, not one chunk each: a
     * page is ~100 socket writes instead of ~4000. httpd serialises handlers,
     * so one static buffer. A row is under FULL_ROW_MAX characters. */
    #define FULL_ROW_MAX 448
    static char pg[4096];
    int pos = snprintf(pg, sizeof(pg), "{\"span\":%d,\"from\":%d,\"next\":%d,\"rows\":[",
                       span, from, next);
    /* Read FULL_BATCH rows under one lock, then format and send them. */
    #define FULL_BATCH 64
    static RunResult rb[FULL_BATCH];
    static double    kb[FULL_BATCH];
    bool first = true;
    for (int i = from; i < next; ) {
        if (req->user_ctx == ELOTTO_SEND_FAILED) break;
        int n = results_full_rows(i, next, rb, kb, FULL_BATCH, &i);
        for (int j = 0; j < n; j++) {
            if (req->user_ctx == ELOTTO_SEND_FAILED) break;
            /* Room for a comma, a row and the closing "]}" with its NUL. */
            if (pos > (int)sizeof(pg) - FULL_ROW_MAX - 3) {
                elotto_chunk(req, pg, pos);
                pos = 0;
            }
            if (!first) pg[pos++] = ',';
            /* `excl`: a quarantined row — in no ranking and no statistic. */
            char tail[32];
            snprintf(tail, sizeof(tail), ",\"block\":%d%s", (int)rb[j].block + 1,
                     rb[j].skip_rank ? ",\"excl\":1" : "");
            int rl = emit_row(pg + pos, FULL_ROW_MAX, &rb[j], kb[j], tail);
            if (rl < 0) rl = 0;
            if (rl >= FULL_ROW_MAX) rl = FULL_ROW_MAX - 1;
            pos += rl;
            first = false;
        }
    }
    #undef FULL_BATCH
    #undef FULL_ROW_MAX
    pos += snprintf(pg + pos, sizeof(pg) - (size_t)pos, "]}");
    elotto_chunk(req, pg, pos);
    return elotto_chunk_end(req);
}

static const char *const COMBO_SORT_NAME[COMBO_SORT_N] = { "score", "sum", "z", "max" };

static int emit_combo_row(char *buf, int cap, const ComboSum *c)
{
    char sr[16], sc[16], sz[16], zs[16], mr[16];
    if (c->n > 0) {
        double inv = 1.0 / sqrt((double)c->n);
        jnum(sr, sizeof(sr), "%.4f", c->sum_r);
        jnum(sc, sizeof(sc), "%.4f", (float)((double)c->sum_r * inv));
        jnum(sz, sizeof(sz), "%.4f", c->sum_z);
        jnum(zs, sizeof(zs), "%.4f", (float)((double)c->sum_z * inv));
        jnum(mr, sizeof(mr), "%.4f", c->max_r);
    } else {
        strcpy(sr, "null"); strcpy(sc, "null"); strcpy(sz, "null");
        strcpy(zs, "null"); strcpy(mr, "null");
    }
    char nums[40] = "", eu[16] = "";
    int pn = 0, pe = 0;
    for (int m = 0; m < 6; m++)
        if (c->nums[m]) pn += snprintf(nums + pn, sizeof(nums) - (size_t)pn, "%s%d", pn ? "," : "", c->nums[m]);
    for (int m = 0; m < 2; m++)
        if (c->euro[m]) pe += snprintf(eu + pe, sizeof(eu) - (size_t)pe, "%s%d", pe ? "," : "", c->euro[m]);
    return snprintf(buf, (size_t)cap,
        "{\"round\":%u,\"run\":%u,\"n\":%u,\"passes\":%u,"
        "\"sum\":%s,\"score\":%s,\"sum_z\":%s,\"z\":%s,\"max\":%s,"
        "\"nums\":[%s],\"euro\":[%s]}",
        (unsigned)c->round, (unsigned)c->index, (unsigned)c->n, (unsigned)c->passes,
        sr, sc, sz, zs, mr, nums, eu);
}

/* ?combos=1[&n=1..100][&sort=score|sum|z|max&dir=high|low] — top combinations
 * accumulated across Measuring passes. ?combos=1&from=<i> — every stored
 * combination in pages of FULL_PAGE, for Save (409 while running). */
static esp_err_t extremes_combos(httpd_req_t *req, int want, int from, int sort_by, bool low)
{
    static ComboSum cb[COMBOSUM_TOP];   /* httpd serialises handlers */
    static char     pg[4096];
    bool page = from >= 0;
    if (page && g_ctl.state == ELOTTO_RUNNING) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "session running - the full combination sums are served once it is over");
        return ESP_OK;
    }
    int pos = 0;
    int dropped = combo_sum_dropped();
    bool first = true;
    #define COMBO_ROW_MAX 288
    if (page) {
        int span = combo_sum_count();
        if (from > span) from = span;
        int next = from + FULL_PAGE < span ? from + FULL_PAGE : span;
        pos = snprintf(pg, sizeof(pg), "{\"span\":%d,\"from\":%d,\"next\":%d,\"dropped\":%d,\"rows\":[",
                       span, from, next, dropped);
        for (int i = from; i < next; ) {
            if (req->user_ctx == ELOTTO_SEND_FAILED) break;
            int n = combo_sum_rows(i, next, cb, 64, &i);
            for (int j = 0; j < n; j++) {
                if (req->user_ctx == ELOTTO_SEND_FAILED) break;
                if (pos > (int)sizeof(pg) - COMBO_ROW_MAX - 3) {
                    elotto_chunk(req, pg, pos);
                    pos = 0;
                }
                if (!first) pg[pos++] = ',';
                int rl = emit_combo_row(pg + pos, COMBO_ROW_MAX, &cb[j]);
                if (rl < 0) rl = 0;
                pos += rl < COMBO_ROW_MAX ? rl : COMBO_ROW_MAX - 1;
                first = false;
            }
        }
    } else {
        int total = 0, held = 0;
        if (sort_by < 0 || sort_by >= COMBO_SORT_N) sort_by = COMBO_SORT_SCORE;
        int n = combo_sum_top(cb, want, sort_by, low, &total, &held);
        pos = snprintf(pg, sizeof(pg),
                       "{\"total\":%d,\"held\":%d,\"dropped\":%d,\"sort\":\"%s\",\"dir\":\"%s\",\"rows\":[",
                       total, held, dropped, COMBO_SORT_NAME[sort_by], low ? "low" : "high");
        for (int j = 0; j < n; j++) {
            if (req->user_ctx == ELOTTO_SEND_FAILED) break;
            if (pos > (int)sizeof(pg) - COMBO_ROW_MAX - 3) {
                elotto_chunk(req, pg, pos);
                pos = 0;
            }
            if (!first) pg[pos++] = ',';
            int rl = emit_combo_row(pg + pos, COMBO_ROW_MAX, &cb[j]);
            if (rl < 0) rl = 0;
            pos += rl < COMBO_ROW_MAX ? rl : COMBO_ROW_MAX - 1;
            first = false;
        }
    }
    #undef COMBO_ROW_MAX
    pos += snprintf(pg + pos, sizeof(pg) - (size_t)pos, "]}");
    elotto_chunk(req, pg, pos);
    return elotto_chunk_end(req);
}

/* ?meas=1: the single measurements of the number scoring, ranked on their own R
 * or on ?sort=&dir= — the best `n` (≤ SCORELOG_TOP) of all of them, at any time. ?meas=1&from=<i>:
 * every one held, in pages of FULL_PAGE in log order (unsorted), for Save; 409
 * while a session runs. `total` counts every ranked measurement, `held` those
 * still in the log (the best SCORELOG_MAX). */
static esp_err_t extremes_meas(httpd_req_t *req, int want, int from, int ch, bool low)
{
    static ScoreMeas mb[SCORELOG_TOP];   /* httpd serialises handlers */
    static char      pg[4096];
    int total = 0, held = 0;
    bool page = from >= 0;
    if (page && g_ctl.state == ELOTTO_RUNNING) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "session running - the scoring log is served once it is over");
        return ESP_OK;
    }
    int n = 0;
    if (page) scorelog_counts(&total, &held);
    else      n = scorelog_top(mb, want, ch, low, &total, &held);
    int next = 0;
    if (page) {
        if (from > held) from = held;
        next = from + FULL_PAGE < held ? from + FULL_PAGE : held;
    }
    int pos = snprintf(pg, sizeof(pg), "{\"total\":%d,\"held\":%d,\"next\":%d,\"rows\":[",
                       total, held, next);
    bool first = true;
    for (int at = page ? from : 0; ; at += n) {
        if (req->user_ctx == ELOTTO_SEND_FAILED) break;
        if (page) {
            int m = next - at < SCORELOG_TOP ? next - at : SCORELOG_TOP;
            n = m > 0 ? scorelog_rows(at, mb, m) : 0;
        }
        for (int i = 0; i < n; i++) {
            if (req->user_ctx == ELOTTO_SEND_FAILED) break;
            const ScoreMeas *s = &mb[i];
            #define MEAS_ROW_MAX 256
            if (pos > (int)sizeof(pg) - MEAS_ROW_MAX - 3) {
                elotto_chunk(req, pg, pos);
                pos = 0;
            }
            char c[6][12];
            const int16_t v[6] = { s->disp, s->nsd, s->ser, s->mau, s->byt, s->sync };
            for (int q = 0; q < 6; q++) jnum(c[q], sizeof(c[q]), "%.2f", scorelog_v(v[q]));
            char z[16], ks[16];
            jnum(z, sizeof(z), "%.4f", s->z);
            jnum(ks, sizeof(ks), "%.6f", s->key);
            int rl = snprintf(pg + pos, MEAS_ROW_MAX,
                "%s{\"round\":%u,\"pass\":%u,\"num\":%u,\"euro\":%u,\"k\":%u,\"key\":%s,"
                "\"z\":%s,\"disp\":%s,\"nsd\":%s,\"ser\":%s,\"mau\":%s,\"byt\":%s,\"sync\":%s}",
                first ? "" : ",", s->round, s->pass, s->num, s->euro, s->k, ks,
                z, c[0], c[1], c[2], c[3], c[4], c[5]);
            if (rl < 0) rl = 0;
            pos += rl < MEAS_ROW_MAX ? rl : MEAS_ROW_MAX - 1;
            #undef MEAS_ROW_MAX
            first = false;
        }
        if (!page || n == 0) break;
    }
    pos += snprintf(pg + pos, sizeof(pg) - (size_t)pos, "]}");
    elotto_chunk(req, pg, pos);
    return elotto_chunk_end(req);
}

esp_err_t extremes_handler(httpd_req_t *req)
{
    static RunResult *ex;   /* httpd serialises handlers, so one shared buffer */
    if (!ex)
        ex = heap_caps_malloc((size_t)PASS_KEEP_EXTREME * sizeof(RunResult),
                              MALLOC_CAP_SPIRAM);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    /* ?score=1: the scoring table — every number of this round's scoring, one
     * row each, in the item row shape (emit_row) plus `sum`, the running
     * Σ that picks the pool, and `passes` behind it. A query flag, not a new
     * handler: the URI-handler cap fails silently. */
    /* ⚠ A truncated query or value must never read as "key absent" and fall
     * back to a default set — same rule as /start. Too long answers 400. */
    char q[96], v[8];
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen >= sizeof(q)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "query too long");
        return ESP_OK;
    }
    bool have_q = qlen > 0 && httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK;
    /* 1 = present (in v), 0 = absent, -1 = value too long. */
    #define QPARAM(key) (!have_q ? 0 : ({ esp_err_t e_ = httpd_query_key_value(q, key, v, sizeof(v)); \
                          e_ == ESP_OK ? 1 : e_ == ESP_ERR_HTTPD_RESULT_TRUNC ? -1 : 0; }))
    int qs = QPARAM("sums");
    if (qs < 0) goto bad;
    if (qs > 0) { if (strcmp(v, "1") != 0) goto bad; return extremes_sums(req); }
    int qj = QPARAM("jumps");
    if (qj < 0) goto bad;
    if (qj > 0) { if (strcmp(v, "1") != 0) goto bad; return extremes_jumps(req); }
    int qf = QPARAM("full");
    if (qf < 0) goto bad;
    if (qf > 0) {
        if (strcmp(v, "1") != 0) goto bad;
        long fv = 0;
        int  qfr = QPARAM("from");
        if (qfr < 0) goto bad;
        if (qfr > 0) {
            char *end;
            fv = strtol(v, &end, 10);
            if (end == v || *end || fv < 0 || fv > FULL_MAX + NUM_RUNS) goto bad;
        }
        return extremes_full(req, (int)fv);
    }
    int qco = QPARAM("combos");
    if (qco < 0) goto bad;
    if (qco > 0) {
        if (strcmp(v, "1") != 0) goto bad;
        int want_c = EXTREMES_MAX;
        int qnc = QPARAM("n");
        if (qnc < 0) goto bad;
        if (qnc > 0) {
            char *end;
            long nv = strtol(v, &end, 10);
            if (end == v || *end || nv < 1 || nv > COMBOSUM_TOP) goto bad;
            want_c = (int)nv;
        }
        int cs = -1;
        bool clow = false;
        int qcs = QPARAM("sort");
        if (qcs < 0) goto bad;
        if (qcs > 0) {
            for (int c = 0; c < COMBO_SORT_N; c++)
                if (strcmp(v, COMBO_SORT_NAME[c]) == 0) cs = c;
            if (cs < 0) goto bad;
        }
        int qcd = QPARAM("dir");
        if (qcd < 0 || (qcd > 0 && qcs == 0)) goto bad;
        if (qcd > 0) {
            if (strcmp(v, "low") == 0)       clow = true;
            else if (strcmp(v, "high") != 0) goto bad;
        }
        int from_c = -1;
        int qfr = QPARAM("from");
        if (qfr < 0 || (qfr > 0 && qcs > 0)) goto bad;
        if (qfr > 0) {
            char *end;
            long fv = strtol(v, &end, 10);
            if (end == v || *end || fv < 0 || fv > COMBOSUM_MAX) goto bad;
            from_c = (int)fv;
        }
        return extremes_combos(req, want_c, from_c, cs < 0 ? COMBO_SORT_SCORE : cs, clow);
    }
    int  want = EXTREMES_MAX;
    int  qn = QPARAM("n");
    if (qn < 0) goto bad;
    if (qn > 0) {
        char *end;
        long nv = strtol(v, &end, 10);
        if (end == v || *end || nv < 1 || nv > PASS_KEEP_EXTREME) goto bad;
        want = (int)nv;
    }
    int  sort_ch  = -1;
    bool sort_low = false;
    int  qso = QPARAM("sort");
    if (qso < 0) goto bad;
    if (qso > 0) {
        for (int c = 0; c < SCORE_SUM_N; c++)
            if (strcmp(v, SCORE_SUM_NAME[c]) == 0) sort_ch = c;
        if (sort_ch < 0) goto bad;
    }
    int qd = QPARAM("dir");
    if (qd < 0 || (qd > 0 && qso == 0)) goto bad;
    if (qd > 0) {
        if (strcmp(v, "low") == 0)        sort_low = true;
        else if (strcmp(v, "high") != 0)  goto bad;
    }
    int  qm = QPARAM("meas");
    if (qm < 0) goto bad;
    if (qm > 0) {
        if (strcmp(v, "1") != 0) goto bad;
        int  from = -1;
        int  qfr  = QPARAM("from");
        if (qfr < 0 || (qfr > 0 && qso > 0)) goto bad;   /* the pages are unsorted */
        if (qfr > 0) {
            char *end;
            long fv = strtol(v, &end, 10);
            if (end == v || *end || fv < 0 || fv > SCORELOG_MAX) goto bad;
            from = (int)fv;
        }
        return extremes_meas(req, want < SCORELOG_TOP ? want : SCORELOG_TOP, from,
                             sort_ch < 0 ? SUM_KEY : sort_ch, sort_low);
    }
    int qsc = QPARAM("score");
    if (qsc < 0) goto bad;
    #undef QPARAM
    if (qsc > 0) {
        if (strcmp(v, "1") != 0) goto bad;
        int nr = g_pool.score_rows_n;
        ScoreItem row;
        const ScoreItem *s = &row;
        char sb[448];
        int sl = snprintf(sb, sizeof(sb), "{\"pass\":%d,\"extremes\":[", g_run.scoring_pass);
        elotto_chunk_buf(req, sb, sl, sizeof(sb));
        int sent = 0;      /* "n" follows the rows: a new round may empty the table meanwhile */
        for (int i = 0; i < nr && score_row_copy(i, &row); i++) {
            if (req->user_ctx == ELOTTO_SEND_FAILED) break;
            if (s->r.k == 0 && s->passes == 0) continue;   /* not measured yet */
            char tail[96];
            snprintf(tail, sizeof(tail), ",\"sum\":%.4f,\"sum_n\":%d,\"passes\":%d",
                     fin0((double)s->sum), (int)s->sum_n, (int)s->passes);
            if (sent++) elotto_chunk(req, ",", 1);
            sl = emit_row(sb, sizeof(sb), &s->r, rank_key(&s->r), tail);
            elotto_chunk_buf(req, sb, sl, sizeof(sb));
        }
        sl = snprintf(sb, sizeof(sb), "],\"n\":%d}", sent);
        elotto_chunk_buf(req, sb, sl, sizeof(sb));
        return elotto_chunk_end(req);
    }

    if (!ex) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "extremes buffer unavailable");
        return ESP_OK;
    }

    /* crit/dir: what chose and ordered the set, as results_extremes()
     * resolved it. */
    int  held = 0, sc = SUM_KEY;
    bool low = false;
    int  n = results_extremes(ex, want, sort_ch, sort_low, &held, &sc, &low);
    bool euro = (g_cfg.mode == MODE_EUROJACKPOT);

    char buf[448];
    int len = snprintf(buf, sizeof(buf),
                       "{\"n\":%d,\"held\":%d,\"crit\":\"%s\",\"dir\":\"%s\",\"extremes\":[",
                       n, held, SCORE_SUM_NAME[sc], low ? "low" : "high");
    elotto_chunk_buf(req, buf, len, sizeof(buf));
    for (int i = 0; i < n; i++) {
        if (req->user_ctx == ELOTTO_SEND_FAILED) break;
        if (i) elotto_chunk(req, ",", 1);
        len = emit_run(buf, sizeof(buf), &ex[i], euro);
        elotto_chunk_buf(req, buf, len, sizeof(buf));
    }
    elotto_chunk(req, "]}", 2);
    return elotto_chunk_end(req);

bad:
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "n=1.." EL_STR(PASS_KEEP_EXTREME)
                       ", sort=key|z|disp|nsd|ser|mau|byt|sync, dir=high|low (with sort=), sums=1, jumps=1, score=1, meas=1[&sort=&dir= | &from=], combos=1[&n=1..100&sort=score|sum|z|max&dir= | &from=], full=1[&from=]");
    return ESP_OK;
}

/* ── /calibrate GET – the master's last camera sweep ──
 * The WHOLE per-candidate table, not just the winner. σ selects; the bias
 * is published and gates nothing (cal_gate() in calibrate.c). Each row carries the gate bitmask it failed, so a sweep
 * that certified nothing says which property was missing instead of only "no".
 *
 * Read-only: the sweep runs inside a session (calibrate_all()), so this reports the
 * real code path rather than a separate manual one that could quietly diverge
 * from it. ⚠ `?runs=` / `?loops=` / `?baseline=` answer 400. Start a session,
 * let the opening sweep run, then read this endpoint.
 *
 * Step 0 is always the setting that was in force when the sweep began. Against
 * the same exposure appearing later in the ladder it is the camera_stats_reset()
 * proof the gate asks for — two windows at the same setting must agree within
 * sampling error — and from block 2 on it measures drift at a fixed operating
 * point, which is what tells a genuinely moving optimum from a noisy sweep. */
esp_err_t calibrate_handler(httpd_req_t *req)
{
    /* Body lives in the camera component now: the slaves serve the same path,
     * and a per-node optical fault is diagnosed by comparing ladders, which is
     * only meaningful if every node emits the same shape. */
    return camera_cal_send_json(req, elotto_last_calibration());
}

/* ── /focus GET – the current target ─────────────────────────────────
 * Deliberately NOT part of /status. That response is ~2.5 KB and polled at
 * 1 Hz: too fat and too slow for the HTML card. This one is ~60 bytes at 10 Hz.
 * `seq` is monotonic per window so a missed poll is visible; `on` is 0 in the
 * inter-run gap. */
esp_err_t focus_handler(httpd_req_t *req)
{
    FocusState f;
    focus_copy(&f);

    int64_t el_ms = 0;
    if (f.active && f.on_us > 0) {
        el_ms = (esp_timer_get_time() - f.on_us) / 1000;
        if (el_ms < 0) el_ms = 0;
    }
    int tgt_ms = (f.kind == FOCUS_NUMBER) ? g_cfg.score_target_ms : g_cfg.run_target_ms;

    char buf[192];
    int  pos = 0;
    buf_append(buf, sizeof(buf), &pos,
        "{\"seq\":%lu,\"on\":%d,\"p\":%d,\"k\":%d,\"el\":%lld,\"ms\":%d,\"n\":[",
        (unsigned long)f.seq, f.active ? 1 : 0, g_ctl.paused ? 1 : 0, f.kind,
        (long long)el_ms, tgt_ms);
    for (int i = 0; i < f.n && i < 6; i++)
        buf_append(buf, sizeof(buf), &pos, "%s%d", i ? "," : "", f.nums[i]);
    buf_append(buf, sizeof(buf), &pos, "],\"e\":[");
    for (int i = 0; i < f.ne && i < 2; i++)
        buf_append(buf, sizeof(buf), &pos, "%s%d", i ? "," : "", f.euro[i]);
    buf_append(buf, sizeof(buf), &pos, "]}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* GET /diagjson — this node's own camera statistics, machine-readable.
 *
 * /diag is the human-facing page that renders all nodes; this is the raw
 * source behind the master's row, and each slave serves the same shape at its
 * own /diag. */
/* GET /diagjson[?all=1]
 *
 * Without `all` this is the master's own camera.
 *
 * `?all=1` is the COLLECTOR: it fires the 'D' query at every discovered node
 * and returns one object with the whole array's front-end health, so a session
 * post-mortem is one request instead of one per node plus a note of which IP
 * was which. The per-node block carries `raw_bias`/`raw_sigma` alongside
 * bias/sigma  — same bits.
 *
 * ⚠ 409 while a session is measuring. slaves_diag() is only safe between
 * loops: firing 'D' between an 'M' and its 'Z:' would collide with the reply
 * the measurement is waiting for.
 * ⚠ A node that answers no `,raw=` reports 0/0 — that is ABSENT, not a raw
 * bias of zero.
 * ⚠ This deliberately does NOT run /camtest: it is heavy and already a
 * master-only single call. */
esp_err_t diagjson_handler(httpd_req_t *req)
{
    /* The collector adds ~380 B per node on top of the ~700 B cam block;
     * eight nodes measure ~3,3 KB, MAX_NODES 9 ~3,7 KB. */
    static char buf[6144];
    int pos = 0;

    char q[48], v[8];
    bool all = (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
                httpd_query_key_value(q, "all", v, sizeof(v)) == ESP_OK &&
                strcmp(v, "1") == 0);
    if (all) {
        if (g_ctl.state == ELOTTO_RUNNING) {
            httpd_resp_set_status(req, "409 Conflict");
            httpd_resp_set_type(req, "text/plain");
            httpd_resp_sendstr(req, "a session is measuring -- abort it first");
            return ESP_OK;
        }
        slaves_diag();
    }

    camera_stats_t cam;
    camera_get_stats(&cam);
    uint32_t exp_now = 0, gain_now = 0;
    camera_get_exposure(&exp_now, &gain_now);
    char dt_txt[16];
    jnum(dt_txt, sizeof(dt_txt), "%.2f", cam.die_temp_c);

    buf_append(buf, sizeof(buf), &pos,
        "{"
        "\"src\":\"camera-only\","
        "\"cam\":{"
        "\"ready\":%s,\"frame_pairs\":%llu,\"bits\":%llu,\"stuck_frames\":%lu,"
        "\"bias\":%.6f,\"sigma\":%.4f,\"sigma_n\":%d,"
        "\"autocorr\":[%.4f,%.4f,%.4f,%.4f],"
        "\"mean_pixel\":%.2f,\"mbit_s\":%.3f,\"consume_mbit_s\":%.3f,"
        "\"zero_diff\":%.4f,"
        /* Same bits as bias/sigma above. See cam_raw_t in extract.h. */
        "\"raw_bias\":%.6f,\"raw_sigma\":%.4f,\"raw_sigma_n\":%d,"
        "\"raw_runs_z\":%.2f,"
        /* P4 DIE temperature, not the sensor's. null = no driver. */
        "\"die_temp\":%s,"
        "\"drops\":%lu,\"waits\":%lu,\"stalls\":%lu,\"qbuf_fails\":%lu,"
        /* Where one frame pair's wall time goes. ms_wait is DQBUF, i.e. the
         * loop waiting for the sensor; if that dominates, the extraction code
         * is not what limits the bit rate. */
        "\"ms_pair\":%.2f,\"ms_wait\":%.2f,\"ms_extract\":%.2f,\"ms_rest\":%.2f,"
        "\"exposure\":%lu,\"gain\":%lu"
        "}",
        cam.ready ? "true" : "false",
        (unsigned long long)cam.frame_pairs, (unsigned long long)cam.bits_extracted,
        (unsigned long)cam.stuck_frame_count,
        cam.bias, cam.sigma, cam.sigma_samples,
        cam.autocorr_lag[0], cam.autocorr_lag[1], cam.autocorr_lag[2], cam.autocorr_lag[3],
        cam.mean_pixel_level, cam.mbit_per_sec, cam.consume_mbit_per_sec,
        cam.zero_diff_frac,
        cam.raw_bias, cam.raw_sigma, cam.raw_sigma_samples, cam.raw_runs_z,
        dt_txt,
        (unsigned long)cam.ring_drops, (unsigned long)cam.consumer_waits,
        (unsigned long)cam.stalls, (unsigned long)cam.qbuf_fails,
        cam.ms_pair, cam.ms_wait, cam.ms_extract, cam.ms_rest,
        (unsigned long)exp_now, (unsigned long)gain_now);

    if (all) {
        /* The master's own image id, the same 16 characters its /status calls
         * fw_sha. "All nodes run the same
         * code" is a policy, not a fact — this view has to make it checkable. */
        char master_sha[17] = {0};
        const esp_app_desc_t *fwd = esp_app_get_description();
        for (int i = 0; i < 8; i++)
            snprintf(master_sha + i * 2, 3, "%02x", fwd->app_elf_sha256[i]);

        /* Discovery order, and the IP
         * rides with each block so nothing is ever mapped by position.
         * ⚠ Row 0 is the MASTER and slaves_diag() does not fill it: it queries
         * the slaves over UDP and the master has no one to ask. Its row is
         * filled here from its own live camera, so the array is uniform and the
         * nodes are actually comparable — which is the whole point of a
         * collector. An unfilled row 0 read as a dead master. */
        buf_append(buf, sizeof(buf), &pos, ",\"nodes\":[");
        const int ncnt = g_net.node_count < MAX_NODES ? g_net.node_count : MAX_NODES;
        for (int i = 0; i < ncnt; i++) {
            const NodeStatus *N = &g_net.nodes[i];
            bool     me = (i == 0);
            double   mb   = me ? cam.mbit_per_sec : N->cam_mbit;
            double   cmb  = me ? cam.consume_mbit_per_sec : (double)N->cam_cons_mbit;
            uint32_t stl  = me ? cam.stalls       : N->cam_stalls;
            double   rb   = me ? cam.raw_bias     : N->cam_raw_bias;
            double   rs   = me ? cam.raw_sigma    : N->cam_raw_sigma;
            double   bi   = me ? cam.bias         : N->cam_bias_now;
            double   sg   = me ? cam.sigma        : N->cam_sigma_now;
            uint32_t enow = me ? exp_now          : N->cam_exp_now;
            uint32_t gnow = me ? gain_now         : N->cam_gain_now;
            double   ct   = me ? (double)cam.die_temp_c : (double)N->die_temp_c;
            char ct_txt[16], cs_safe[16];
            if (isfinite(ct)) snprintf(ct_txt, sizeof(ct_txt), "%.2f", ct);
            else              snprintf(ct_txt, sizeof(ct_txt), "null");
            json_safe_str(cs_safe, sizeof(cs_safe),
                          me ? camera_sensor_name() : (N->cam_sensor[0] ? N->cam_sensor : "?"));
            buf_append(buf, sizeof(buf), &pos,
                "%s{\"ip\":\"%s\",\"ok\":%s,\"mbit_s\":%.3f,\"consume_mbit_s\":%.3f,"
                "\"stalls\":%lu,"
                "\"cam_sensor\":\"%s\","
                "\"exposure\":%lu,\"gain\":%lu,"
                "\"cal_exp\":%lu,\"cal_ok\":%d,\"cal_bias\":%.6f,"
                "\"raw_bias\":%.6f,\"raw_sigma\":%.4f,"
                "\"bias\":%.6f,\"sigma\":%.4f,"
                "\"die_temp\":%s,"
                "\"soft_down\":%s,\"lost\":%lu,\"reboots\":%lu,\"fw_sha\":\"%s\"}",
                i ? "," : "", me ? "master" : N->ip,
                N->ok ? "true" : "false", fin0(mb), fin0(cmb), (unsigned long)stl,
                cs_safe,
                (unsigned long)enow, (unsigned long)gnow,
                (unsigned long)N->cam_exp, (int)N->cam_cal_ok, fin0(N->cam_bias),
                fin0(rb), fin0(rs), fin0(bi), fin0(sg), ct_txt,
                N->soft_down ? "true" : "false", (unsigned long)N->lost,
                (unsigned long)N->reboots,
                me ? master_sha : (N->fw_sha[0] ? N->fw_sha : "?"));
        }
        buf_append(buf, sizeof(buf), &pos,
            "],\"node_count\":%d,\"collected\":true", ncnt);
    }
    buf_append(buf, sizeof(buf), &pos, "}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}
