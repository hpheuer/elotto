#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The master's own link. Written by the event handlers in elotto.c only. */
typedef struct {
    /* ── Which side went quiet ─────────────────────────────────────────
     * A drop says a node stopped answering. It does NOT say whether the node
     * went away or the master's own link did.
     *
     * eth_* are LIFETIME, deliberately: the link event that ends a session is
     * often the one that happened before it started, and a per-session counter
     * would have been cleared by then.
     *
     * ⚠ Timestamps are esp_timer uptime, not wall clock — this rig has no RTC
     * and no SNTP. `uptime_ms` travels in every /status precisely so they can
     * be converted: wall = now − (uptime_ms − stamp). */
    bool             eth_up;              // PHY link as of the last ETHERNET_EVENT
    uint32_t         eth_downs;           // DISCONNECTED events since boot
    uint32_t         eth_lost_ips;        // IP_EVENT_ETH_LOST_IP since boot
    int64_t          eth_last_down_ms;    // uptime at the last DISCONNECTED, -1 never
    int64_t          eth_last_up_ms;      // uptime at the last CONNECTED, -1 never
} EthStatus;

extern EthStatus g_eth;
