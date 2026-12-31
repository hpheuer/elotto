#pragma once
#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

/* Shared network-update endpoint and boot-safety logic.
 *
 * SHARED between the factory updater (ota_firmware/), the master (elotto) and
 * the slave — one implementation of the code that decides whether a node
 * can still be reached. Three copies of this would be three chances to get a
 * recovery path subtly wrong on one node only.
 *
 * Typical wiring in app_main():
 *
 *     elotto_ota_boot_check();            // FIRST, before networking
 *     ... bring up Ethernet ...
 *     elotto_ota_wait_net(events, GOT_IP_BIT);
 *     ... start httpd ...
 *     elotto_ota_register(server, is_busy);
 *     elotto_ota_mark_valid();            // only once the server answers
 */

/* Return true to refuse an incoming update — e.g. a measurement is running and
 * flashing would destroy it. Pass NULL to always accept. */
typedef bool (*elotto_ota_busy_fn)(void);

/* Counts boot attempts that never reached a healthy uptime and falls back to
 * the factory updater after BOOT_ATTEMPT_LIMIT of them.
 *
 * ⚠ The count published as `fw_boot_attempts` in /otainfo is ATTEMPTS, not
 * failures: every boot from a slot increments it and only HEALTHY_UPTIME_MS of
 * uptime clears it. A node reads 1 for its first 30 seconds after any flash.
 * Poll it later than that, or it always looks like something went wrong.
 *
 * This is the only escape from a validated image that crash-loops: rollback is
 * disarmed the moment an image is marked valid, so the bootloader would happily
 * re-launch it forever. Must run before anything that can itself crash.
 * No-op when running from the factory partition. */
void elotto_ota_boot_check(void);

/* Blocks until `ip_bit` is set in `events`, i.e. the node has an IP.
 *
 * An image still in PENDING_VERIFY gets NET_TIMEOUT_MS, then the node restarts
 * and the bootloader rolls back: nothing else would trigger that restart.
 * Any other image waits without limit. ⛔ Never restart a validated one here:
 * a missing network would walk it through the boot counter into factory.
 * ⚠ A network that is down right after an update rolls a good image back. */
void elotto_ota_wait_net(EventGroupHandle_t events, EventBits_t ip_bit);

/* Marks the running image valid and cancels rollback.
 *
 * The criterion is deliberately "can I still be updated?", NOT "is the app
 * correct?" — call it only once the network is up and the HTTP server is
 * answering. An image that validates is then by construction remotely
 * updatable however broken the rest of it is, and anything else stays
 * recoverable over the wire. No-op when not in PENDING_VERIFY. */
void elotto_ota_mark_valid(void);

/* Registers POST /update, /boot, /reboot, /poison and GET /otainfo on an
 * existing server. Needs 5 free URI handler slots. */
esp_err_t elotto_ota_register(httpd_handle_t server, elotto_ota_busy_fn busy);

/* JSON key/value fragment describing the running image — no surrounding braces,
 * no leading or trailing comma — for embedding in an existing status document.
 * Returns the number of characters written. */
int elotto_ota_status_json(char *buf, int cap);

/* True when this image is running from an OTA slot rather than factory. */
bool elotto_ota_running_from_slot(void);

/* CSRF guard for state-changing endpoints (POST /update, /boot, /reboot,
 * /poison, and every other state-changing handler in the firmwares).
 *
 * A browser cross-origin POST is a "simple request": CORS blocks the attacker
 * from READING the response, but the request itself is sent and executes. So a
 * page on any site could POST /abort to this node. The guard: when an Origin
 * header is present, its host must equal the request's own Host header
 * (same-origin). A request with no Origin header (curl, scripts, same-machine
 * tools) passes — the operator's whole update workflow runs over curl.
 * Returns true to allow the request. */
bool elotto_httpd_same_origin(httpd_req_t *req);

/* The same guard for the sensor endpoints (/expose, /linearity, /camtest),
 * which are also used across nodes: the master's /diag page posts /expose to
 * the slaves, and tools/tune.html runs from a file. Besides the same origin it
 * allows a page served from a numeric address in this node's /24, and on GET
 * the "null" origin of a local file. On GET it also reads the Referer, because
 * an <img> sends no Origin.
 * ⚠ A foreign page that suppresses its Referer still gets a GET through:
 * browsers then send nothing that tells it from curl. */
bool elotto_httpd_lan_origin(httpd_req_t *req);

/* True from the start of an accepted /update until it fails or the node
 * reboots into the new image. The slave's link task must not measure then. */
bool elotto_ota_updating(void);

/* Chunked sending that stops at the first error: after a failed send every
 * further chunk would block send_wait_timeout on its own and hold the httpd
 * task, /abort with it, for minutes. The error is latched in req->user_ctx,
 * which httpd sets afresh for every request (no handler here uses it).
 * End a response with `return elotto_chunk_end(req);` — ESP_FAIL makes httpd
 * close the socket. */
#define ELOTTO_SEND_FAILED ((void *)1)
static inline esp_err_t elotto_chunk(httpd_req_t *req, const char *buf, ssize_t len)
{
    if (req->user_ctx == ELOTTO_SEND_FAILED) return ESP_FAIL;
    esp_err_t err = httpd_resp_send_chunk(req, buf, len);
    if (err != ESP_OK) req->user_ctx = ELOTTO_SEND_FAILED;
    return err;
}
/* The same for text formatted into buf[cap] by ONE snprintf, whose return value
 * is the length it WOULD have written: sent as it is, a cut text would carry
 * whatever follows the buffer in memory. ⚠ A zero-length chunk is the END of the
 * response, so none is ever sent from here. */
static inline esp_err_t elotto_chunk_buf(httpd_req_t *req, const char *buf, int len, size_t cap)
{
    if (len <= 0) return ESP_OK;
    if ((size_t)len >= cap) len = (int)cap - 1;
    return elotto_chunk(req, buf, len);
}
static inline esp_err_t elotto_chunk_end(httpd_req_t *req)
{
    return elotto_chunk(req, NULL, 0) == ESP_OK ? ESP_OK : ESP_FAIL;
}
