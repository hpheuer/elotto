/* The two pages, GET / and GET /diag. Their source is main/www/; the build turns
 * it into the C strings included here (main/www/gen_page.py). */
#include "esp_http_server.h"
#include "gcp.h"           /* GCP_SEGMENT_BITS, for the round-length model */
#include "sensor.h"
#include "diag.h"
#include "elotto_ota.h"
#include "web.h"

static const char HTML[] =
#include "page_index.inc"
;

static const char DIAG_HTML[] =
#include "page_diag.inc"
;

/* ── GET / ────────────────────────────────────────────────────────── */
esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    elotto_chunk(req, HTML, HTTPD_RESP_USE_STRLEN);
    prefs_send(req);
    return elotto_chunk_end(req);
}

/* GET /diag — the four-camera health page.
 *
 * One row per node, live. The browser fetches each node directly (every node
 * serves its own stats with an Access-Control-Allow-Origin header) rather than
 * having the master proxy them: the master's UDP 'D' command is only safe
 * between runs, so a proxy could not refresh during a session; and a node that
 * has crashed should show as unreachable on its own row instead of silently
 * reporting a stale value the master cached.
 *
 * Deliberately narrow: the parameters that are tuned (exposure, gain), the ones
 * the calibration gates test (bias, sigma, autocorr, mean_px), throughput, and
 * stall count. The rest of the diagnostics is one click away at /diagjson. */
esp_err_t diag_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, DIAG_HTML, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}
