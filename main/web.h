#pragma once
/* The master's webserver, split by what it answers. */
#include "esp_http_server.h"

/* web.c */
void start_webserver(void);
/* CSRF guards; false = the 403 is already sent. */
bool origin_ok(httpd_req_t *req);
bool lan_ok(httpd_req_t *req);

/* web_page.c */
esp_err_t root_handler(httpd_req_t *req);
esp_err_t diag_handler(httpd_req_t *req);

/* web_start.c */
esp_err_t start_handler(httpd_req_t *req);
/* The stored form values as a trailing script of the page. */
void prefs_send(httpd_req_t *req);

/* web_json.c */
const char *reset_reason_name(void);
esp_err_t status_handler(httpd_req_t *req);
esp_err_t loops_handler(httpd_req_t *req);
esp_err_t extremes_handler(httpd_req_t *req);
esp_err_t calibrate_handler(httpd_req_t *req);
esp_err_t focus_handler(httpd_req_t *req);
esp_err_t diagjson_handler(httpd_req_t *req);
