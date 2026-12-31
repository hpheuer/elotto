/* The webserver: socket and handler table, the origin guards and the small
 * commands. Pages: web_page.c, JSON: web_json.c, /start: web_start.c. */
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "sensor.h"
#include "nodes.h"      // slave_probe(), for the UI's node-discovery button
#include "camera.h"
#include "elotto_ota.h"
#include "web.h"

static const char *TAG = "WEB";

/* CSRF guard for every state-changing handler of the master. The shared check
 * lives in elotto_ota; this wrapper turns a refusal into the 403 the handler
 * already returns, so each call site stays a single line. */
static bool refuse_origin(httpd_req_t *req)
{
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "cross-origin request refused");
    return false;
}
bool origin_ok(httpd_req_t *req)
{
    return elotto_httpd_same_origin(req) || refuse_origin(req);
}
/* The sensor endpoints, also called across nodes: see elotto_ota.h. */
bool lan_ok(httpd_req_t *req)
{
    return elotto_httpd_lan_origin(req) || refuse_origin(req);
}

/* ── /pause POST ?on=1|0 ──────────────────────────────────────────────
 * Not abort: the state stays `running`, nothing is published, and the
 * permutation index and Σz accumulation continue where they left off. The flag
 * is only *read* between runs (pause_gate() in sensor.c), so the run in flight
 * always finishes and is kept.
 *
 * Device-side, like the loop itself: closing the browser does not resume it. */
static esp_err_t pause_handler(httpd_req_t *req)
{
    if (!origin_ok(req)) return ESP_OK;
    /* A pause is only meaningful while a session can actually hold between runs.
     * Accepting one in idle would leave `paused` set into the NEXT session,
     * which then blocks at its first pause_gate() — a silent outage on a multi-
     * hour run. Same 409 contract as /pool and /update. */
    if (g_ctl.state != ELOTTO_RUNNING) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "no session running to pause");
        return ESP_OK;
    }
    /* No query pauses. Any other query than on=0 or on=1 is refused: a cut or
     * mistyped "continue" must not pause. */
    bool on = true;
    char qry[32] = "", val[4] = "";
    esp_err_t qe = httpd_req_get_url_query_str(req, qry, sizeof(qry));
    if (qe != ESP_ERR_NOT_FOUND) {
        if (qe != ESP_OK ||
            httpd_query_key_value(qry, "on", val, sizeof(val)) != ESP_OK ||
            (strcmp(val, "0") != 0 && strcmp(val, "1") != 0)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req, "on= must be 0 or 1");
            return ESP_OK;
        }
        on = (val[0] == '1');
    }
    g_ctl.paused = on;
    /* Re-check in case elotto_task finished concurrently and already left RUNNING. */
    if (g_ctl.state != ELOTTO_RUNNING) {
        g_ctl.paused = false;
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "session already ended");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, on ? "paused" : "running");
    return ESP_OK;
}

/* ── /abort POST ──────────────────────────────────────────────────── */
static esp_err_t abort_handler(httpd_req_t *req)
{
    if (!origin_ok(req)) return ESP_OK;
    g_ctl.abort_requested = true;
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}

/* POST /probe — re-run slave discovery.
 *
 * Discovery is otherwise a one-shot broadcast at boot, so a slave that was
 * rebooting at that moment never appears until the next session starts. That
 * is exactly what happens after flashing all nodes together, and it makes
 * the health page report a node as absent when it is fine.
 *
 * Refused while a session runs: nodes_discover() rebuilds the whole node table,
 * and doing that mid-session would renumber the array underneath a measurement
 * in flight. */
static esp_err_t probe_handler(httpd_req_t *req)
{
    if (!origin_ok(req)) return ESP_OK;
    if (g_ctl.state == ELOTTO_RUNNING) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "cannot re-scan while a session is running");
        return ESP_OK;
    }
    slave_probe();
    char msg[64];
    snprintf(msg, sizeof(msg), "ok: %d node(s)", g_net.node_count);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, msg);
    return ESP_OK;
}

static esp_err_t pool_handler(httpd_req_t *req)
{
    if (!origin_ok(req)) return ESP_OK;
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_sendstr(req,
        "pool confirmation is gone -- sessions are rounds until Abort");
    return ESP_OK;
}

/* POST /expose?exp=<lines>[&gain=<g>] — set THIS node's operating point by hand.
 *
 * The logic is in the camera component so every node answers identically; see
 * camera.h. Refused while a session runs: `session_running()` is the same
 * predicate /update uses, and re-tuning the sensor mid-session would change the
 * instrument under a Σz that is already accumulating.
 *
 * ⚠ Not sticky. The next calibration sweep re-derives the setting and overwrites
 * whatever was set here — which is correct (the sweep is the thing that decides
 * an operating point on evidence), but it means this is a tool for trying a
 * setting against a live mean_px, not a way to pin a node to a rung. */
static esp_err_t expose_handler(httpd_req_t *req)
{
    if (!lan_ok(req)) return ESP_OK;
    return camera_expose_handle(req, g_ctl.state == ELOTTO_RUNNING);
}

/* GET /camtest -- the extraction self-test. Proves on THIS silicon that the
 * word-wise extractor emits the same bits as the byte-wise reference, and
 * prices both against the bare PSRAM read. Refused while a session measures:
 * it competes with the extraction task for the same core. */
static esp_err_t camtest_handler(httpd_req_t *req)
{
    if (!lan_ok(req)) return ESP_OK;
    return camera_selftest_handle(req, g_ctl.state == ELOTTO_RUNNING);
}

/* GET /camlog — this node's own per-window camera log. Deliberately NOT
 * refused while running: the whole reason it exists is that by the time a
 * session ends, compaction has thrown away the rows that would have said what
 * the camera was doing. Pull it mid-session, per node — this endpoint serves
 * the MASTER's ring only, and each slave serves its own at the same path. */
static esp_err_t camlog_handler(httpd_req_t *req)
{
    return camera_winlog_send_json(req);
}

/* GET /linearity — mean_px across an exposure ladder, in one request.
 * Drives the exposure registers, so it is refused for the whole session. */
static esp_err_t linearity_handler(httpd_req_t *req)
{
    if (!lan_ok(req)) return ESP_OK;
    return camera_linearity_handle(req, g_ctl.state == ELOTTO_RUNNING);
}

/* ── Webserver ────────────────────────────────────────────────────── */
/* An update must never destroy a measurement: flashing mid-session silently
 * discards however many hours it had accumulated. /update answers 409 while
 * this returns true. The USB path had no such guard — only discipline and a
 * note in CLAUDE.md to check /status first. */
static bool session_running(void) { return g_ctl.state == ELOTTO_RUNNING; }

void start_webserver(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    /* 17 here + 5 registered by elotto_ota = 22 against a cap of 25. Registration
     * past the cap fails: the endpoint answers 404 and the UART log names it.
     * Raise the cap when adding one. */
    cfg.max_uri_handlers  = 25;   /* 17 here + 5 from elotto_ota = 22 */
    cfg.stack_size        = 8192;
    cfg.recv_wait_timeout = 20;   /* /update streams a ~700 KB body */
    cfg.send_wait_timeout = 20;
    cfg.lru_purge_enable  = true;
    /* ⚠ The UI must not be able to lock an external client out of the master.
     * Of CONFIG_LWIP_MAX_SOCKETS 16, httpd keeps 3 for itself and ONE belongs
     * to the node link, which opens at the first discovery: without it the
     * master finds no slave. That leaves 12. One open page holds several
     * keep-alive connections (Chrome allows 6 per origin and two windows share
     * that pool), which would fill a small socket table. `lru_purge_enable`
     * then evicts the least recently used session, and a just-accepted client
     * that has not sent its request yet is always the victim — a successful
     * TCP connect followed by an immediate close. That matters because pulling
     * `/camlog` mid-session is the documented procedure. */
    cfg.max_open_sockets  = 12;
    /* Pin httpd off the extraction core (ELOTTO_CAM_TASK_CORE): at prio 5 it
     * outranks cam_task (prio 4) and would preempt extraction on polls. */
    cfg.core_id           = ELOTTO_CAM_CONSUMER_CORE;
    httpd_handle_t srv = NULL;
    ESP_ERROR_CHECK(httpd_start(&srv, &cfg));
    static const httpd_uri_t uris[] = {
        {"/",       HTTP_GET,  root_handler,   NULL},
        {"/status", HTTP_GET,  status_handler, NULL},
        {"/start",  HTTP_POST, start_handler,  NULL},
        {"/abort",  HTTP_POST, abort_handler,  NULL},
        {"/diag",     HTTP_GET, diag_handler,     NULL},
        {"/diagjson", HTTP_GET, diagjson_handler, NULL},
        {"/loops",  HTTP_GET,  loops_handler,  NULL},
        {"/extremes", HTTP_GET, extremes_handler, NULL},
        {"/focus",  HTTP_GET,  focus_handler,  NULL},
        {"/pause",  HTTP_POST, pause_handler,  NULL},
        {"/calibrate", HTTP_GET, calibrate_handler, NULL},
        {"/pool", HTTP_POST, pool_handler, NULL},
        {"/probe", HTTP_POST, probe_handler, NULL},
        {"/expose", HTTP_POST, expose_handler, NULL},
        {"/camtest", HTTP_GET, camtest_handler, NULL},
        {"/camlog", HTTP_GET, camlog_handler, NULL},
        {"/linearity", HTTP_GET, linearity_handler, NULL},
    };
    for (int i = 0; i < (int)(sizeof(uris) / sizeof(uris[0])); i++) {
        esp_err_t err = httpd_register_uri_handler(srv, &uris[i]);
        if (err != ESP_OK)
            ESP_LOGE(TAG, "register %s: %s", uris[i].uri, esp_err_to_name(err));
    }

    /* /update, /boot, /reboot, /poison, /otainfo — the same shared code the
     * factory updater runs. Only disarm rollback if OTA actually registered. */
    if (elotto_ota_register(srv, session_running) == ESP_OK) {
        elotto_ota_mark_valid();
    } else {
        ESP_LOGE(TAG, "OTA register failed — leaving image unvalidated for rollback");
    }

    ESP_LOGI(TAG, "Webserver running");
}
