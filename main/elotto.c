/* Boot: NVS, Ethernet, webserver, camera. */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_eth.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "sensor.h"
#include "archive.h"
#include "focus.h"
#include "nodes.h"
#include "camera.h"
#include "elotto_ota.h"
#include "web.h"
#include "scorelog.h"
#include "eth.h"

/* -1, not 0: 0 is a legitimate uptime and would read as "the link dropped at
 * boot" on a board whose link has been up the whole time. */
EthStatus g_eth = { .eth_last_down_ms = -1, .eth_last_up_ms = -1 };

static const char *TAG = "ELOTTO";

#define ETH_MDC_GPIO      31
#define ETH_MDIO_GPIO     52
#define ETH_PHY_RST_GPIO  51
#define ETH_PHY_ADDR       1
#define ETH_GOT_IP_BIT    BIT0

static EventGroupHandle_t eth_event_group;

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        xEventGroupSetBits(eth_event_group, ETH_GOT_IP_BIT);
    } else if (id == IP_EVENT_ETH_LOST_IP) {
        /* The lease went, the cable did not. Counted separately from a PHY
         * drop because it points somewhere else entirely: a DHCP server that
         * restarted, i.e. the router, not this board and not the wire. */
        g_eth.eth_lost_ips++;
        ESP_LOGW(TAG, "eth: lost IP (%lu so far)",
                 (unsigned long)g_eth.eth_lost_ips);
    }
}

/* ── Ethernet link log ────────────────────────────────────────────────
 * Counts the master's own Ethernet link up/down events, so a node drop can be
 * told apart from the master losing its own link.
 *
 * Lifetime counters on purpose — see sensor.h. Cheap enough to keep always:
 * two events and four fields, no polling. */
static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (id == ETHERNET_EVENT_CONNECTED) {
        g_eth.eth_up          = true;
        g_eth.eth_last_up_ms  = now_ms;
        ESP_LOGI(TAG, "eth: link up at %lld ms", (long long)now_ms);
    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        g_eth.eth_up            = false;
        g_eth.eth_last_down_ms  = now_ms;
        g_eth.eth_downs++;
        ESP_LOGW(TAG, "eth: link DOWN at %lld ms (%lu since boot)",
                 (long long)now_ms, (unsigned long)g_eth.eth_downs);
    }
}

/* ── Ethernet ─────────────────────────────────────────────────────── */
static void ethernet_init(void)
{
    esp_netif_config_t ncfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&ncfg);

    eth_mac_config_t        mac_cfg  = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_cfg.smi_gpio.mdc_num   = ETH_MDC_GPIO;
    emac_cfg.smi_gpio.mdio_num  = ETH_MDIO_GPIO;
    emac_cfg.interface          = EMAC_DATA_INTERFACE_RMII;
    emac_cfg.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr           = ETH_PHY_ADDR;
    phy_cfg.reset_gpio_num     = ETH_PHY_RST_GPIO;
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_cfg);

    esp_eth_config_t  eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t  eth_hdl = NULL;
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_cfg, &eth_hdl));
    esp_netif_attach(netif, esp_eth_new_netif_glue(eth_hdl));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_ETH_GOT_IP, on_ip_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_ETH_LOST_IP, on_ip_event, NULL, NULL));
    /* Registered BEFORE esp_eth_start(), or the first link-up is missed and
     * eth_up stays false on a board whose link never actually bounced. */
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL, NULL));
    esp_eth_start(eth_hdl);
}

/* ── Webserver Task ───────────────────────────────────────────────── */
static void webserver_task(void *arg)
{
    EventBits_t bits = xEventGroupWaitBits(eth_event_group, ETH_GOT_IP_BIT,
                                           pdFALSE, pdTRUE, pdMS_TO_TICKS(30000));
    if (bits & ETH_GOT_IP_BIT) {
        start_webserver();
        /* The probe needs an IP, so it follows the webserver rather than
         * preceding it: mark-valid must not wait on a peer that may be offline. */
        slave_probe();
    } else {
        ESP_LOGE(TAG, "No Ethernet after 30s");
    }
    vTaskDelete(NULL);
}

/* ── app_main ─────────────────────────────────────────────────────── */
void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    evlog("Boot - reset reason %s", reset_reason_name());

    /* Before anything that can itself crash: counts boots that never reached a
     * healthy uptime and falls back to the factory updater. This is the only
     * escape from a *validated* image that crash-loops — rollback is disarmed
     * once an image is marked valid, so the bootloader would relaunch it
     * forever and the reset button would not help. */
    elotto_ota_boot_check();

    /* Before any HTTP reader: the mutex between compaction and the archive
     * readers. Eager so a heap failure is a loud startup error, not a silent
     * return to unlocked behaviour (see results_archive_init). */
    results_archive_init();
    scorelog_init();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    eth_event_group = xEventGroupCreate();
    ethernet_init();
    /* Off the extraction core too: it is priority 5, so wherever it lands it
     * outranks cam_task, and a floating web server would put the /status and
     * /focus polling on top of the measurement at unpredictable moments. */
    xTaskCreatePinnedToCore(webserver_task, "ws_task", 8192, NULL, 5, NULL,
                            ELOTTO_CAM_CONSUMER_CORE);

    // Camera bring-up. Non-fatal HERE on purpose: Ethernet, the webserver and
    // OTA must come up regardless, or a node with a dead camera could not be
    // diagnosed, rebooted or reflashed over the wire. But it is the only source
    // there is, so a session that finds no camera faults immediately — see
    // camera_source_begin() in sensor.c.
    esp_err_t cam_ret = camera_init();
    if (cam_ret != ESP_OK) {
        ESP_LOGE(TAG, "camera_init: %s -- THIS NODE CANNOT MEASURE",
                 esp_err_to_name(cam_ret));
    }

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        ESP_LOGI(TAG, "Heap: %lu", (unsigned long)esp_get_free_heap_size());
    }
}
