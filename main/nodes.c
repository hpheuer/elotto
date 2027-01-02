/* ── The node array — see nodes.h for what this module is ───────────────
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <sys/lock.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

#include "sensor.h"
#include "nodes.h"
#include "focus.h"
#include "camera.h"
#include "gcp.h"
#include "elotto_link.h"
#include "eth.h"

ArrayStatus g_net = { .drop_uptime_ms = -1, .drop_node = -1 };

/* Defined below, beside the miss rule it belongs to; the camera-fault path
 * further down is the other caller. */
static void note_first_drop(int node);

/* Camera failure policy — report and reboot, never substitute.
 * A node whose camera stops delivering is:
 *   1. named in g_ctl.fault, where the operator can actually see it,
 *   2. dropped from the combine, and
 *   3. rebooted — the camera is brought up in app_main, so a restart is the one
 *      recovery available to software, and a node that comes back rejoins the
 *      next session by discovery.
 *
 * Dropping suffices while enough nodes remain: with >= 2 nodes left (or 1 when
 * the master runs alone), the rest carry on over √k. Dropping below that floor
 * (< 2 left in a multi-node session, or 0 solo) aborts the session rather than
 * continuing with a single degraded arm. */
/* Copy a network-sourced string sanitised for JSON embedding ("fault", "cam_sensor"). */
static void sanitize_text(char *dst, size_t cap, const char *src)
{
    if (!cap) return;
    size_t i = 0;
    for (; src && src[i] && i < cap - 1; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c < 0x20 || c == '"' || c == '\\') ? ' ' : (char)c;
    }
    dst[i] = '\0';
}

/* Parse a finite float from a tagged UDP field ending at ',' or NUL. */
static bool parse_tag_float(const char *s, float *out)
{
    if (!s || !*s) return false;
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s || (*end != '\0' && *end != ',')) return false;
    float f = (float)v;
    if (!isfinite(f)) return false;
    *out = f;
    return true;
}

void node_camera_failed(int node, const char *why)
{
    if (node < 0 || node >= g_net.node_count) return;
    bool first = !g_net.nodes[node].cam_fault;
    g_net.nodes[node].cam_fault = 1;

    if (g_net.nodes[node].ok) {
        g_net.nodes[node].ok = false;
        g_net.node_ok--;
    }
    char clean_why[64];
    sanitize_text(clean_why, sizeof(clean_why), why ? why : "unknown");
    const char *name = node ? g_net.nodes[node].ip : "master";
    printf("node %d (%s): CAMERA FAULT (%s) -- dropped, %d node(s) left\n",
           node, name, clean_why, g_net.node_ok);

    // First failure wins the message: the operator needs the node that went
    // first, not whichever happened to fail last.
    if (first && !g_ctl.fault[0])
        snprintf(g_ctl.fault, sizeof(g_ctl.fault),
                 "camera fault on %.15s (%.32s) - %s", name, clean_why,
                 node > 0 ? "node dropped and rebooted" : "master dropped (not rebooted)");

    if (node > 0) {
        g_net.nodes[node].reboots++;
        slave_reboot(node - 1);
    }
    note_first_drop(node);

    int floor_n = (g_net.node_count >= 2) ? 2 : 1;
    if (g_net.node_ok < floor_n) {
        g_ctl.noise_stalled   = true;
        g_ctl.abort_requested = true;
        snprintf(g_ctl.fault, sizeof(g_ctl.fault),
                 "camera fault on %.15s (%.24s) - only %d node(s) left, session aborted",
                 name, clean_why, g_net.node_ok);
    }
}

void node_flush_result(int node, bool flushed)
{
    if (node < 0 || node >= g_net.node_count) return;
    NodeStatus *N = &g_net.nodes[node];
    if (!N->ok) return;                    /* already out: one fault, one reboot */
    if (flushed) { N->flush_streak = 0; return; }
    if (++N->flush_streak < NODE_FLUSH_LIMIT) return;
    N->flush_streak = 0;
    node_camera_failed(node, "no frames between windows");
}

/* ── Slave link — UDP broadcast ───────────────────────────────────────
 *
 * Commands: 'P' discovery, 'M<seg>' measure, 'K<ms>,<segs>' calibrate,
 * 'D' diagnostics, 'A' abort, 'R' reboot. Replies 'OK' / 'Z:' / 'D:' / 'E:' /
 * 'V:'. Loss is handled explicitly, never assumed away. See
 * elotto_link.h for why every frame carries the sequence number it answers.
 * ─────────────────────────────────────────────────────────────────── */
#define LINK_PROBE_TRIES   4      // discovery broadcasts before declaring solo
#define LINK_PROBE_MS    600
#define LINK_MEAS_MS    4000      // leftover floor; live wait is LINK_MEAS_MS_FOR(nseg)
#define LINK_DIAG_MS    1500

/* Slack added on top of a phase's own expected duration before its ack wait
 * gives up — settle time, flush and scheduling jitter, none of which scales
 * with the phase. Used by the calibration wait, so a
 * node that is merely slow is not mistaken for a missing one in either. */
#define LINK_ACK_SLACK_MS 15000

// Windows in a row a node may lose to the link (no reply, or only the resend of
// the 'M' reached it) before it leaves the session.
#define NODE_MISS_LIMIT 3
#define LINK_LOG_MS     60000     // at most one Log line about lost windows per minute

/* All slaves reply at once while the master is still measuring; the socket's
 * receive mailbox must hold every reply, or the surplus is dropped and each
 * window pays a full LINK_MEAS_MS_FOR timeout before the resend. */
_Static_assert(CONFIG_LWIP_UDP_RECVMBOX_SIZE >= 2 * MAX_SLAVES,
               "UDP receive mailbox too small for one reply per slave plus a resend's duplicates");

/* Stamp the first drop of the session with the master's OWN link state.
 * Called from both drop paths (missed replies here, camera fault above), and
 * only the first one lands: what a diagnosis needs is the state at the moment
 * the array started falling apart, not the moment the last node left.
 *
 * Reading g_eth.eth_up rather than polling the PHY is deliberate -- the
 * event handler in elotto.c already holds the authoritative value, and a drop
 * is decided from the measurement task, which must not block on MDIO. */
static void note_first_drop(int node)
{
    if (g_net.drop_uptime_ms >= 0) return;
    g_net.drop_uptime_ms = esp_timer_get_time() / 1000;
    g_net.drop_eth_up    = g_eth.eth_up;
    g_net.drop_eth_downs = g_eth.eth_downs;
    g_net.drop_node      = node;
    printf("drop forensics: node %d at uptime %lld ms, master eth %s, "
           "%lu link down(s) since boot\n",
           node, (long long)g_net.drop_uptime_ms,
           g_net.drop_eth_up ? "UP" : "DOWN",
           (unsigned long)g_net.drop_eth_downs);
}

static bool     s_slave_ok = false;   // at least one slave is participating
static int      s_sock     = -1;
static uint32_t s_seq;
static struct sockaddr_in s_bcast;
static struct { uint32_t seq; char cmd[24]; } s_pending;

/* Per-slave link state. g_net.nodes[k+1] is the published view of s_link[k];
 * this holds what only the transport needs. */
typedef struct {
    struct sockaddr_in addr;
    bool   replied;                    // answered the command in flight
    int    miss_streak;                // consecutive commands lost (link_account())
    double z;                          // its z for the current run
    char   reply[ELOTTO_LINK_MAX];
} SlaveLink;

static SlaveLink s_link[MAX_SLAVES];

/* Held for a whole discovery and a whole 'D' poll: the first discovery after
 * boot runs while the web server already takes a /start, a /probe or a
 * /diagjson?all=1, and all of them share the socket, s_pending and s_link. The
 * rest of the link is the session task's alone (HTTP answers 409 meanwhile). */
static _lock_t s_link_lock;
static int       s_nslaves;

static bool link_open(void)
{
    if (s_sock >= 0) return true;
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock < 0) { printf("link: socket() failed\n"); return false; }

    int on = 1;
    setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
    struct sockaddr_in me = {
        .sin_family      = AF_INET,
        .sin_port        = htons(ELOTTO_LINK_MASTER_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(s_sock, (struct sockaddr *)&me, sizeof(me)) < 0) {
        printf("link: bind(%d) failed\n", ELOTTO_LINK_MASTER_PORT);
        close(s_sock);
        s_sock = -1;
        return false;
    }
    s_bcast.sin_family      = AF_INET;
    s_bcast.sin_port        = htons(ELOTTO_LINK_CMD_PORT);
    s_bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    // Seeded from hardware TRNG, not fast_rng() (which is still constant at boot):
    // after a master reboot a slave must not mistake a fresh command for a repeat
    // of one it already answered and serve a cached reply instead of measuring.
    s_seq = esp_random();
    return true;
}

/* Discard whatever is queued. Called when a session starts: the OK to the abort
 * that ended the previous session must not be waiting when this one begins. The
 * sequence check would drop it anyway — draining keeps net_stale meaningful as a
 * live indicator rather than a tally of last session's leftovers. */
static void link_drain(void)
{
    if (s_sock < 0) return;
    char buf[ELOTTO_LINK_MAX];
    struct sockaddr_in from;
    socklen_t fl;
    for (;;) {
        fl = sizeof(from);
        if (recvfrom(s_sock, buf, sizeof(buf) - 1, MSG_DONTWAIT,
                     (struct sockaddr *)&from, &fl) <= 0) return;
    }
}

static void link_send(uint32_t seq, const char *cmd)
{
    char msg[ELOTTO_LINK_MAX];
    int  n = elotto_link_pack(msg, sizeof(msg), seq, cmd);
    if (n <= 0)
        printf("link: command '%c' does not fit a frame, not sent\n", cmd[0]);
    else
        sendto(s_sock, msg, n, 0, (struct sockaddr *)&s_bcast, sizeof(s_bcast));
}

/* Arm the socket's receive timeout for what is left of `deadline`. Returns false
 * when too little remains to wait on, so the caller stops instead of receiving.
 *
 * The 1 ms floor is load-bearing, not tidiness. lwIP converts SO_RCVTIMEO to
 * whole milliseconds — ((tv_usec + 500) / 1000) — and a resulting 0 means "no
 * timeout": sys_arch_mbox_fetch() documents zero as "wait infinitely". So a
 * window with under 500 µs left silently turns a bounded wait into a permanent
 * one. */
static bool link_arm_timeout(int64_t deadline)
{
    int64_t left = deadline - esp_timer_get_time();
    if (left < 1000) return false;
    /* Cap each recvfrom() slice to 200 ms so /abort is observed promptly even
     * during long ?run=90 or ?cal=120000 waits. */
    if (left > 200000) left = 200000;
    struct timeval tv = { .tv_sec  = (time_t)(left / 1000000),
                          .tv_usec = (suseconds_t)(left % 1000000) };
    setsockopt(s_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return true;
}

/* Which slave a datagram came from. Identity is the source address: replies are
 * unicast, so this is exact and needs no node id on the wire. */
static int link_node_of(const struct sockaddr_in *from)
{
    for (int k = 0; k < s_nslaves; k++)
        if (s_link[k].addr.sin_addr.s_addr == from->sin_addr.s_addr) return k;
    return -1;
}

/* Receive one reply to `seq` before `deadline`, from any known slave. Returns
 * the slave index, or -1 on timeout. A frame carrying a different sequence
 * number is a late answer to a command already given up on — counted and
 * dropped, never attributed to the run in flight. */
static int link_recv_any(uint32_t seq, char *out, int cap, int64_t deadline, bool check_abort)
{
    for (;;) {
        if (check_abort && g_ctl.abort_requested) return -1;
        if (!link_arm_timeout(deadline)) return -1;

        char buf[ELOTTO_LINK_MAX];
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(s_sock, buf, sizeof(buf) - 1, 0,
                         (struct sockaddr *)&from, &fl);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            printf("link: recvfrom error %d\n", errno);
            vTaskDelay(1);
            return -1;
        }
        if (n == 0) continue;
        buf[n] = '\0';

        uint32_t rseq;
        char    *payload;
        if (!elotto_link_parse(buf, &rseq, &payload)) continue;   // foreign traffic
        int k = link_node_of(&from);
        if (k < 0) continue;              // answered, but not a node of this session
        if (rseq != seq) {
            if (check_abort) g_net.net_stale++;
            continue;
        }
        snprintf(out, cap, "%s", payload);
        return k;
    }
}

/* Send a command to every node at once. The caller measures locally in parallel
 * and collects with nodes_collect(), so the trigger still goes out *before* the
 * master's own run starts — and one datagram starts all of them. */
static void nodes_send(const char *cmd)
{
    s_pending.seq = ++s_seq;
    snprintf(s_pending.cmd, sizeof(s_pending.cmd), "%s", cmd);
    for (int k = 0; k < s_nslaves; k++) s_link[k].replied = false;
    link_send(s_pending.seq, s_pending.cmd);
}

/* Books what the link lost of the command just collected, per node: no reply, or
 * only the resend of the 'M' arrived (EL_VOID_MISSED). Both cost the node this
 * window and the array the full reply wait, so both count toward
 * NODE_MISS_LIMIT; a node that reaches it leaves the session. Every other reply
 * ends its streak.
 * The Log names the nodes by the last part of their address, at most once per
 * LINK_LOG_MS with the number of losses not shown; a drop is always logged. */
static int64_t s_loss_log_us;             /* last line, 0 = none this session */
static int     s_loss_quiet;              /* node losses since it, not logged */
static void link_account(void)
{
    char who[64] = "";
    int  pos = 0, missed = 0, silent = 0;
    for (int k = 0; k < s_nslaves; k++) {
        NodeStatus *N = &g_net.nodes[k + 1];
        if (!N->ok) continue;
        bool miss = s_link[k].replied && strcmp(s_link[k].reply, EL_VOID_MISSED) == 0;
        if (s_link[k].replied && !miss) { s_link[k].miss_streak = 0; continue; }
        N->lost++;
        if (miss) { missed++; g_net.net_missed++; }
        else      { silent++; g_net.net_lost++; }
        const char *tail = strrchr(N->ip, '.');
        int w = snprintf(who + pos, sizeof(who) - pos, " %s", tail ? tail : N->ip);
        if (w > 0 && pos + w < (int)sizeof(who)) pos += w;
        if (++s_link[k].miss_streak < NODE_MISS_LIMIT) continue;
        N->ok = false;
        g_net.node_ok--;
        note_first_drop(k + 1);
        evlog("Node %s left the session: %d windows in a row lost to the link, %d node(s) left",
              N->ip, NODE_MISS_LIMIT, g_net.node_ok);
        int floor_n = (g_net.node_count >= 2) ? 2 : 1;
        if (g_net.node_ok < floor_n && !g_ctl.abort_requested) {
            g_ctl.abort_requested = true;
            snprintf(g_ctl.fault, sizeof(g_ctl.fault),
                     "link lost to %s - only %d node(s) left, session aborted",
                     N->ip, g_net.node_ok);
        }
    }
    if (missed + silent == 0) return;
    int64_t now = esp_timer_get_time();
    if (s_loss_log_us && now - s_loss_log_us < LINK_LOG_MS * 1000LL) {
        s_loss_quiet += missed + silent;
        return;
    }
    evlog("Link: %d missed the command, %d no reply:%s (+%d since the last line)",
          missed, silent, who, s_loss_quiet);
    s_loss_log_us = now;
    s_loss_quiet  = 0;
}

/* Gather replies from every node still marked ok. Returns how many answered.
 *
 * The resend is a broadcast, which sounds wasteful but is not: a node
 * that already answered this sequence number replies from its cache without
 * measuring again, so only the node that actually missed it pays anything.
 * An 'M' is resent with EL_RESEND_TAG: a node that missed the original voids its
 * run instead of measuring a later window (see elotto_link.h).
 *
 * A node that stays silent, or says that it missed the command, is dropped FOR
 * THIS RUN; link_account() keeps the count and decides when it leaves. */
int nodes_collect(int timeout_ms, bool critical)
{
    int want = 0;
    for (int k = 0; k < s_nslaves; k++)
        if (g_net.nodes[k + 1].ok) want++;
    if (want == 0) return 0;

    int got = 0;
    for (int attempt = 0; attempt < 2 && got < want; attempt++) {
        if (critical && g_ctl.abort_requested) break;
        if (attempt) {
            g_net.net_retries++;
            char cmd[sizeof(s_pending.cmd) + sizeof(EL_RESEND_TAG)];
            snprintf(cmd, sizeof(cmd), "%s%s", s_pending.cmd,
                     s_pending.cmd[0] == 'M' ? EL_RESEND_TAG : "");
            link_send(s_pending.seq, cmd);
        }
        int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
        while (got < want) {
            char payload[ELOTTO_LINK_MAX];
            int k = link_recv_any(s_pending.seq, payload, sizeof(payload), deadline, critical);
            if (k < 0) break;                                  // deadline or abort
            if (s_link[k].replied || !g_net.nodes[k + 1].ok) continue;  // duplicate
            s_link[k].replied = true;
            snprintf(s_link[k].reply, sizeof(s_link[k].reply), "%s", payload);
            got++;
        }
    }

    /* A non-critical round ('D' diagnostics) or an aborted collect neither
     * counts a loss nor moves the miss streak. */
    if (!critical || g_ctl.abort_requested) return got;
    link_account();
    s_slave_ok = (g_net.node_ok > (g_net.nodes[0].ok ? 1 : 0));
    return got;
}

/* The counters are per session: a timeout or a drop of the previous one must not
 * be attributed to this one. */
void nodes_session_begin(void)
{
    g_net.slave_connected = false;
    g_net.flush_timeouts  = 0;
    g_net.cal_ms          = 0;
    g_net.net_retries = g_net.net_lost = g_net.net_missed = g_net.net_stale = 0;
    s_loss_log_us = 0;
    s_loss_quiet  = 0;
    g_net.drop_uptime_ms  = -1;
    g_net.drop_node       = -1;
    g_net.drop_eth_up     = false;
    g_net.drop_eth_downs  = 0;
}

/* Discovery by broadcast: no static IP table to maintain, and a node on a
 * dynamic DHCP lease joins exactly like one on a static one. Every probe round
 * is a single datagram; several rounds because one can be lost, and every
 * distinct responder is a node. */
static void discover_locked(void)
{
    s_nslaves            = 0;
    g_net.node_count  = 1;                 // the master itself
    g_net.node_ok     = 1;
    memset(s_link, 0, sizeof(s_link));
    memset(g_net.nodes, 0, sizeof(g_net.nodes));
    g_net.nodes[0].ok = true;
    /* memset gives 0, and 0,0 °C is a plausible temperature that would be
     * regressed on as if it were real. NAN is the only value that means
     * "this node reported none". */
    for (int i = 0; i < MAX_NODES; i++)
        g_net.nodes[i].die_temp_c = NAN;

    if (!link_open()) { g_net.slave_connected = s_slave_ok = false; return; }
    link_drain();

    for (int round = 0; round < LINK_PROBE_TRIES && s_nslaves < MAX_SLAVES; round++) {
        s_pending.seq = ++s_seq;
        snprintf(s_pending.cmd, sizeof(s_pending.cmd), "P");
        link_send(s_pending.seq, s_pending.cmd);

        // Collect for the WHOLE window rather than stopping at the first answer:
        // at n>1 the other nodes are exactly the ones that would be missed.
        int64_t deadline = esp_timer_get_time() + (int64_t)LINK_PROBE_MS * 1000;
        for (;;) {
            if (!link_arm_timeout(deadline)) break;

            char buf[ELOTTO_LINK_MAX];
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            int n = recvfrom(s_sock, buf, sizeof(buf) - 1, 0,
                             (struct sockaddr *)&from, &fl);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
                printf("link: discover recvfrom error %d\n", errno);
                break;
            }
            if (n == 0) continue;
            buf[n] = '\0';

            uint32_t rseq;
            char    *payload;
            if (!elotto_link_parse(buf, &rseq, &payload)) continue;
            if (rseq != s_pending.seq) continue;
            if (link_node_of(&from) >= 0) continue;          // already known
            /* "E:<reason>" = a node that cannot measure (no camera bound at
             * boot). It stays out of the session entirely: no slot, no K/M, no
             * drop/reboot. Logged once per discovery, on the first round. */
            if (payload[0] == 'E') {
                if (round == 0) {
                    char ip[16];
                    inet_ntoa_r(from.sin_addr, ip, sizeof(ip));
                    const char *why = payload[1] == ':' ? payload + 2 : payload;
                    printf("node %s ignored: %s\n", ip, payload);
                    evlog("Node %s ignored (%s)", ip, why);
                }
                continue;
            }
            if (payload[0] != 'O') continue;
            if (s_nslaves >= MAX_SLAVES) break;

            int k = s_nslaves++;
            s_link[k].addr = from;
            int idx = k + 1;
            inet_ntoa_r(from.sin_addr, g_net.nodes[idx].ip,
                        sizeof(g_net.nodes[idx].ip));
            g_net.nodes[idx].ok = true;
            /* "OK,cam=IMX219|OV5647[,t=<degC>]": which chip the node bound
             * and its initial P4 die temperature. */
            const char *cm = strstr(payload, ",cam=");
            if (cm) {
                char raw[sizeof(g_net.nodes[idx].cam_sensor)];
                size_t L = strcspn(cm + 5, ", ");
                if (L >= sizeof(raw)) L = sizeof(raw) - 1;
                memcpy(raw, cm + 5, L);
                raw[L] = '\0';
                sanitize_text(g_net.nodes[idx].cam_sensor,
                              sizeof(g_net.nodes[idx].cam_sensor), raw);
            }
            const char *tp = strstr(payload, ",t=");
            if (tp) {
                float t;
                if (sscanf(tp + 3, "%f", &t) == 1 && isfinite(t))
                    g_net.nodes[idx].die_temp_c = t;
            }
            g_net.node_count++;
            g_net.node_ok++;
        }
    }

    s_slave_ok = (s_nslaves > 0);
    g_net.slave_connected = s_slave_ok;
    printf("Nodes: %d (master", g_net.node_count);
    for (int k = 0; k < s_nslaves; k++) printf(" + %s", g_net.nodes[k + 1].ip);
    printf(")\n");
}

void nodes_discover(void)
{
    _lock_acquire(&s_link_lock);
    discover_locked();
    _lock_release(&s_link_lock);
}

/* ⚠ The state is read under the lock: the boot probe may have waited for the
 * discovery of a session, and must not rebuild the node table under it. */
void slave_probe(void)
{
    _lock_acquire(&s_link_lock);
    if (g_ctl.state != ELOTTO_RUNNING) discover_locked();
    _lock_release(&s_link_lock);
}

/* ── Camera calibration of the whole array ────────────────────────────────────
 *
 * One broadcast starts every node's sweep at once, the master runs its own in
 * parallel, then waits for every ack. Not pausable: one 'K' sets every slave
 * running autonomously, so a master-side hold would desynchronise them rather
 * than pause them. */
/* "K<budget_ms>,<segments>". The segment count travels for the same reason it
 * travels on 'M': the bias gate is scaled by it (camera_cal_set_z_scale),
 * so a slave that guessed would apply a different gate to the same camera and
 * nothing would look wrong. A slave that cannot parse the second field falls back
 * to the fixed bar and says so on its own console -- tolerable ONLY
 * because this field decides a rung, never a combine, and because the two
 * firmwares are flashed together by policy. Do not copy the pattern to a field
 * that feeds a z. */
static void slave_calibrate_start(int budget_ms, int segments)
{
    if (!s_slave_ok) return;
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "K%d,%d", budget_ms, segments);
    nodes_send(cmd);
}

/* Exposure each node was running on when the sweep STARTED, 0 = unknown (no
 * reply, or a slave image older than the `,e0=` field). Compared against the
 * chosen exposure to decide whether the settle pause is owed. Taken
 * from the node itself rather than from the previous sweep's cam_exp, because
 * discovery zeroes nodes[] at every session start. */
static uint32_t s_cal_e0[MAX_NODES];

/* Record what one node reported: "OK:<exp>,<gain>,<bias>,<mbit_s>,<G|U>[,e0=<exp>]".
 * The tag is the fifth field. It says whether the node actually adopted a
 * GATED setting or fell back to its previous one. `,e0=` is the exposure in
 * force when the sweep began, tagged so an older master ignores it. */
static void node_take_cal(int k)
{
    NodeStatus *N = &g_net.nodes[k + 1];
    N->cam_exp = 0;
    N->cam_cal_ok = 0;
    s_cal_e0[k + 1] = 0;
    if (!s_link[k].replied) return;
    const char *resp = s_link[k].reply;
    if (resp[0] != 'O' || resp[1] != 'K' || resp[2] != ':') return;

    unsigned long e = 0, g = 0;
    float bias = 0.0f, mb = 0.0f;
    char tag = 0;
    if (sscanf(resp + 3, "%lu,%lu,%f,%f,%c", &e, &g, &bias, &mb, &tag) < 4) return;
    const char *e0s = strstr(resp, ",e0=");
    if (e0s) s_cal_e0[k + 1] = (uint32_t)strtoul(e0s + 4, NULL, 10);
    const char *tp = strstr(resp, ",t=");
    if (tp) {
        float t;
        if (sscanf(tp + 3, "%f", &t) == 1 && isfinite(t)) N->die_temp_c = t;
    }
    N->cam_exp      = (uint32_t)e;
    N->cam_gain     = (uint16_t)g;
    N->cam_bias     = isfinite(bias) ? bias : 0.0f;
    N->cam_cal_mbit = isfinite(mb)   ? mb   : 0.0f;
    N->cam_cal_ok   = (tag == 'G') ? 1 : 0;
    printf("node %d (%s): cal exposure=%lu gain=%lu bias=%.6f %.2f Mbit/s %s\n",
           k + 1, N->ip, e, g, bias, mb,
           N->cam_cal_ok ? "" : "(no gated setting -- kept previous)");
}

/* Wait for every node's ack. The timeout is derived from the budget the nodes
 * were given plus the settle-and-flush overhead the sweep pays on top of it, so
 * a slower node is not mistaken for a missing one. A node that really does not
 * answer is handled by the existing rule — dropped after NODE_MISS_LIMIT, the
 * session continues over √(k−1). */
static void slave_calibrate_wait(int budget_ms)
{
    if (!s_slave_ok) return;
    nodes_collect(budget_ms + LINK_ACK_SLACK_MS, true);
    for (int k = 0; k < s_nslaves; k++) node_take_cal(k);
}

/* The master's own sweep, kept in PSRAM: the table is ~1.2 KB and internal RAM
 * is already full with results[] (adding it as .bss fails the LINK, not the
 * run). Allocated once and never freed, so GET /calibrate can still serve the
 * last sweep long after the session that produced it finished. */
static camera_cal_t *s_cal;

const camera_cal_t *elotto_last_calibration(void)
{
    return (s_cal && s_cal->nsteps > 0) ? s_cal : NULL;
}

static bool cal_abort_cb(void) { return g_ctl.abort_requested; }

/* The sweep's mini-run length: the pass window, or the scoring window in a
 * scoring-only session (maxruns=0), whose pass window measures nothing. */
static int sweep_segments(void)
{
    if (g_cfg.runs_cap == 0 && g_cfg.score_segments > 0)
        return g_cfg.score_segments;
    return g_cfg.run_segments;
}

static void calibrate_master(int budget_ms)
{
    NodeStatus *N = &g_net.nodes[0];
    N->cam_exp = 0;
    N->cam_cal_ok = 0;
    if (!s_cal)
        s_cal = heap_caps_calloc(1, sizeof(camera_cal_t), MALLOC_CAP_SPIRAM);
    if (!s_cal) { printf("cal: no PSRAM for the sweep table -- skipped\n"); return; }

    camera_cal_set_z_scale(gcp_z_per_bias(sweep_segments()));
    bool ok = camera_calibrate(budget_ms, cal_abort_cb, s_cal);
    /* Step 0 re-measures the setting in force at entry without changing it. */
    s_cal_e0[0]     = s_cal->nsteps > 0 ? s_cal->step[0].exposure : 0;
    N->cam_exp      = s_cal->exposure;
    N->cam_gain     = (uint16_t)s_cal->gain;
    N->cam_bias     = (float)s_cal->bias;
    N->cam_cal_mbit = (float)s_cal->mbit_per_sec;
    N->cam_cal_ok   = ok ? 1 : 0;
    printf("master: cal exposure=%lu gain=%lu %s (%lu ms, %d steps)\n",
           (unsigned long)s_cal->exposure, (unsigned long)s_cal->gain,
           ok ? "" : "(no gated setting -- kept previous)",
           (unsigned long)s_cal->elapsed_ms, s_cal->nsteps);
}

/* When the last sweep finished. 0 = none this session, which forces the first
 * loop to calibrate however short the interval is. */
static int64_t s_cal_last_us;

void calibrate_forget(void)
{
    s_cal_last_us = 0;
    g_net.cal_interval_ms = CAL_DYN_MIN_MS;
    g_net.cal_due_ms      = 0;
}

void calibrate_shorten(const char *why)
{
    if (g_net.cal_interval_ms == CAL_DYN_MIN_MS) return;
    g_net.cal_interval_ms = CAL_DYN_MIN_MS;
    evlog("Sweep interval back to %d min (%s)", CAL_DYN_MIN_MS / 60000, why);
}

/* One calibration phase: broadcast, sweep locally in parallel, wait for acks.
 * Skipped when the budget is 0 — that is the matched no-calibration control —
 * and when nothing is left to calibrate.
 *
 * Also skipped until the dynamic interval since the last sweep has run out:
 * every caller is a candidate point, and most candidates pass. 15 min after the
 * session start, doubling on every ok sweep up to 2 h.
 *
 * ⚠ camera_calibrate() resets the camera statistics, so `mbit_s`/`bias` in
 * /status and /loops are "since the last sweep" — on a skipped loop they now
 * span several loops rather than one. */
/* The settle pause after a sweep that moved any node's exposure: the whole array
 * waits, nothing measured and nothing discarded. The time is session wall time
 * like the sweep itself, not a pause (elapsed_ms keeps running).
 * CAL_SETTLE_AFTER_MS lives in sensor.h. */

static const char *node_label(int i)
{
    return i == 0 ? "master" : g_net.nodes[i].ip;
}

bool calibrate_all(const char *why)
{
    if (g_ctl.abort_requested) return false;
    if (g_cfg.cal_budget_ms <= 0) return false;
    if (g_net.node_ok == 0) return false;

    if (g_net.cal_interval_ms < CAL_DYN_MIN_MS) g_net.cal_interval_ms = CAL_DYN_MIN_MS;
    if (s_cal_last_us) {
        int64_t age_ms = (esp_timer_get_time() - s_cal_last_us) / 1000;
        if (age_ms < g_net.cal_interval_ms) {
            /* Not logged: most candidate points skip, and the event ring holds 48. */
            g_net.cal_due_ms = (int)(g_net.cal_interval_ms - age_ms);
            return false;
        }
    }
    g_net.cal_due_ms = 0;

    g_ctl.phase = PHASE_CALIBRATE;
    evlog("Sweep started (%s), budget %.1f s", why, g_cfg.cal_budget_ms / 1000.0);
    memset(s_cal_e0, 0, sizeof(s_cal_e0));
    int64_t t0 = esp_timer_get_time();
    g_net.cal_start_us = t0;          // publishes the live bar; cleared below
    slave_calibrate_start(g_cfg.cal_budget_ms, sweep_segments());  // trigger first, then measure
    if (g_net.nodes[0].ok) calibrate_master(g_cfg.cal_budget_ms);
    if (!g_ctl.abort_requested) slave_calibrate_wait(g_cfg.cal_budget_ms);
    g_net.cal_ms = (int)((esp_timer_get_time() - t0) / 1000);
    g_net.cal_start_us = 0;           // no sweep in flight
    focus_break_gap();                // sweep/settle dark time is not an inter-run gap
    // Timed from the END of the sweep: the interval is dark time between
    // sweeps, and charging it from the start would make a slow sweep shorten
    // the gap to the next one.
    s_cal_last_us = esp_timer_get_time();
    printf("calibration: %d ms for %d node(s)\n", g_net.cal_ms, g_net.node_ok);
    if (g_ctl.abort_requested) { evlog("Sweep aborted"); return true; }

    /* Which nodes moved. A node that did not answer (cam_exp 0) is not a
     * change — it has no new rung to settle on. An unknown entry exposure
     * (e0 0: a slave image without `,e0=`) counts as a change: waiting a
     * minute too often is cheap, measuring on a drifting sensor is not. */
    char moved[EVLOG_TXT] = "";
    int  mpos = 0, n_moved = 0;
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        uint32_t now_e = g_net.nodes[i].cam_exp;
        if (!g_net.nodes[i].ok || now_e == 0) continue;
        if (s_cal_e0[i] == now_e) continue;
        n_moved++;
        int w = (s_cal_e0[i] == 0)
            ? snprintf(moved + mpos, sizeof(moved) - mpos, "%s%s ?->%lu",
                       mpos ? ", " : "", node_label(i), (unsigned long)now_e)
            : snprintf(moved + mpos, sizeof(moved) - mpos, "%s%s %lu->%lu",
                       mpos ? ", " : "", node_label(i),
                       (unsigned long)s_cal_e0[i], (unsigned long)now_e);
        if (w > 0 && mpos + w < (int)sizeof(moved)) mpos += w;
    }
    /* A node whose sweep certified nothing keeps measuring — nothing gates on
     * it — but the operator must see it: in dark operation that is a light
     * leak or a failing sensor. */
    char unc[EVLOG_TXT] = "";
    int  upos = 0;
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (!g_net.nodes[i].ok || g_net.nodes[i].cam_cal_ok) continue;
        int w = snprintf(unc + upos, sizeof(unc) - upos, "%s%s",
                         upos ? ", " : "", node_label(i));
        if (w > 0 && upos + w < (int)sizeof(unc)) upos += w;
    }
    if (upos) evlog("Sweep: NO certified setting on %s - see its /calibrate", unc);

    /* Next interval: an ok sweep — every node certified, nothing
     * moved — doubles it, anything else puts it back to the minimum. */
    if (n_moved == 0 && upos == 0) {
        int nx = g_net.cal_interval_ms * 2;
        g_net.cal_interval_ms = nx > CAL_DYN_MAX_MS ? CAL_DYN_MAX_MS : nx;
    } else {
        g_net.cal_interval_ms = CAL_DYN_MIN_MS;
    }
    g_net.cal_due_ms = g_net.cal_interval_ms;

    if (n_moved == 0) {
        evlog("Sweep done in %.1f s - every node kept its exposure, no settle; next in %d min",
              g_net.cal_ms / 1000.0, g_net.cal_interval_ms / 60000);
        return true;
    }
    evlog("Sweep done in %.1f s - exposure changed: %s; next in %d min",
          g_net.cal_ms / 1000.0, moved, g_net.cal_interval_ms / 60000);

    evlog("Settling %d s - whole array waits, nothing measured", CAL_SETTLE_AFTER_MS / 1000);
    int64_t end = esp_timer_get_time() + (int64_t)CAL_SETTLE_AFTER_MS * 1000;
    g_net.settle_end_us = end;
    while (esp_timer_get_time() < end && !g_ctl.abort_requested)
        vTaskDelay(pdMS_TO_TICKS(100));
    g_net.settle_end_us = 0;
    evlog(g_ctl.abort_requested ? "Settle aborted" : "Settle done - measuring resumes");
    return true;
}

void slave_trigger(int nseg)
{
    /* These hold ONE window. A node that does not answer this one, or voids it,
     * must read as "no value", not as its previous window again. */
    for (int i = 0; i < MAX_NODES; i++) {
        NodeStatus *N = &g_net.nodes[i];
        N->cam_wsig_now = N->cam_mau_now = N->cam_ser_now = N->cam_byt_now = NAN;
        N->cam_wsig_n_now = 0;
    }
    if (!s_slave_ok) return;
    char cmd[16];
    snprintf(cmd, sizeof(cmd), "M%d", nseg);
    nodes_send(cmd);
}

/* Restart a node whose camera failed. Fire and forget, twice: the node reboots
 * on receipt so there is no reply to wait for, and a single dropped datagram
 * would leave a dead instrument sitting on the switch answering discovery.
 *
 * Rebooting is the only recovery software has here — the camera is brought up
 * in app_main — and it is safe by construction: the node comes back running the
 * recovery-validated image and rejoins the next session through discovery. It
 * is NOT re-added to the running session; this session already lost it. */
void slave_reboot(int k)
{
    if (k < 0 || k >= s_nslaves || s_sock < 0) return;
    char msg[ELOTTO_LINK_MAX];
    int  n = elotto_link_pack(msg, sizeof(msg), ++s_seq, "R");
    if (n <= 0) return;
    for (int i = 0; i < 2; i++)
        sendto(s_sock, msg, n, 0, (struct sockaddr *)&s_link[k].addr,
               sizeof(s_link[k].addr));
    printf("node %d (%s): reboot sent\n", k + 1, g_net.nodes[k + 1].ip);
}

void slave_abort(void)
{
    if (!s_slave_ok) return;
    // Fire and forget, twice: nothing waits for the answer (the caller is on its
    // way out), and a single dropped datagram would otherwise leave a node
    // grinding through a run whose result no one will read.
    nodes_send("A");
    link_send(s_pending.seq, s_pending.cmd);
}

/* The number behind "Z:", up to the end or the first tag. false = none, cut off
 * or not finite: one NaN would stay in every running sum of the session. */
static bool z_parse(const char *s, double *z)
{
    char *end;
    *z = strtod(s, &end);
    return end != s && (*end == '\0' || *end == ',') && isfinite(*z);
}

/* Parse one node's reply into s_link[k].z. Returns false if the node did not
 * contribute a usable value this run.
 *
 *   "Z:<float>[,wsig=][,mn=][,mau=][,ser=][,byt=]"  the run completed on camera bits
 *   "E:<reason>" the camera stopped delivering — the node is faulted and
 *                rebooted, not silently omitted
 *
 * ⚠ Trailing fields optional and TAGGED: Z:<z>[,wsig=][,mn=][,mau=][,ser=][,byt=]. */
bool node_slots(int k, float *out)
{
    bool z = k >= 0 && k < s_nslaves && s_link[k].replied && s_link[k].reply[0] == 'Z';
    return el_slots_parse(z ? s_link[k].reply : NULL, out);
}

bool node_take_z(int k, double *out_z)
{
    if (k < 0 || k >= s_nslaves) return false;
    if (!s_link[k].replied) return false;
    const char *resp = s_link[k].reply;

    /* ⚠ 'V:' is a VOID, not a fault: the node withheld this run's z on purpose
     * (its pre-window ring flush did not settle, or it never got the 'M' and
     * only saw the resend) and is otherwise healthy. It
     * must not go down the 'E:' path, which reboots the node -- escalating a
     * transient to a reboot would cost an arm for the rest of the session, and
     * the whole point of voiding one run is that it costs only that run. Only
     * flush timeouts in a row escalate (node_flush_result()). */
    if (resp[0] == 'V' && resp[1] == ':') {
        printf("node %d (%s): run voided -- %s" "\n", k + 1,
               g_net.nodes[k + 1].ip, resp + 2);
        /* A missed command is booked in link_account(); the other reasons have
         * no counter. */
        if (strcmp(resp, EL_VOID_FLUSH) == 0) {
            g_net.flush_timeouts++;
            node_flush_result(k + 1, false);
        }
        return false;
    }
    if (resp[0] == 'E' && resp[1] == ':') {
        node_camera_failed(k + 1, resp + 2);
        return false;
    }
    if (resp[0] != 'Z' || resp[1] != ':') return false;
    node_flush_result(k + 1, true);        /* it measured, readable or not */
    double z;
    if (!z_parse(resp + 2, &z)) {          /* the node is absent from this window */
        printf("node %d (%s): unreadable z in \"%.40s\"\n", k + 1, g_net.nodes[k + 1].ip, resp);
        return false;
    }
    s_link[k].z = z;
    if (out_z) *out_z = z;

    /*,wsig= — the node's camera sigma over THIS window. Stored on the
     * node rather than returned, so the already-seven-argument signature of
     * this function does not grow an eighth: measure_window() reads it right
     * after nodes_collect(), before anything else can trigger another run.
     * NAN means the node did not report one, which is not the same as a quiet
     * window. */
    g_net.nodes[k + 1].cam_wsig_now = NAN;
    const char *wsg = strstr(resp, ",wsig=");
    if (wsg) {
        float v = 0.0f;
        if (parse_tag_float(wsg + 6, &v) && v > 0.0f) g_net.nodes[k + 1].cam_wsig_now = v;
    }
    /* ,mn= — the 3200-bit mini-runs behind that sigma (Disp scales by it). */
    g_net.nodes[k + 1].cam_wsig_n_now = 0;
    const char *mns = strstr(resp, ",mn=");
    if (mns) {
        char *end = NULL;
        long v = strtol(mns + 4, &end, 10);
        if (end != mns + 4 && (*end == '\0' || *end == ',') && v > 0 && v < 10000000)
            g_net.nodes[k + 1].cam_wsig_n_now = (int)v;
    }
    /* ,mau= — the node's Maurer universal-test z of this window. */
    g_net.nodes[k + 1].cam_mau_now = NAN;
    const char *mus = strstr(resp, ",mau=");
    if (mus) {
        float v = 0.0f;
        if (parse_tag_float(mus + 5, &v)) g_net.nodes[k + 1].cam_mau_now = v;
    }
    /* ,ser= — the serial z of this window. */
    g_net.nodes[k + 1].cam_ser_now = NAN;
    const char *srs = strstr(resp, ",ser=");
    if (srs) {
        float v = 0.0f;
        if (parse_tag_float(srs + 5, &v)) g_net.nodes[k + 1].cam_ser_now = v;
    }
    /* ,byt= — the byte-frequency z of this window. */
    g_net.nodes[k + 1].cam_byt_now = NAN;
    const char *bys = strstr(resp, ",byt=");
    if (bys) {
        float v = 0.0f;
        if (parse_tag_float(bys + 5, &v)) g_net.nodes[k + 1].cam_byt_now = v;
    }

    return true;
}

static void diag_locked(void)
{
    if (!s_slave_ok) return;
    link_drain();
    nodes_send("D");
    nodes_collect(LINK_DIAG_MS, false);
    for (int k = 0; k < s_nslaves; k++) {
        NodeStatus *N = &g_net.nodes[k + 1];
        N->cam_mbit = 0.0f;
        N->cam_cons_mbit = 0.0f;
        N->cam_bias_now = 0.0f;
        N->cam_sigma_now = 0.0f;
        N->cam_raw_bias = 0.0f;
        N->cam_raw_sigma = 0.0f;
        N->cam_mean_px = 0.0f;
        N->cam_exp_now = 0;
        N->cam_gain_now = 0;
        N->die_temp_c = NAN;
        if (!s_link[k].replied) continue;
        const char *resp = s_link[k].reply;
        if (resp[0] != 'D' || resp[1] != ':') continue;
        // "D:<ready>,<bias>,<sigma>,<mbit_s>,<stalls>,<stuck>,<C|T>"
        int   ready = 0;
        float bias = 0, sigma = 0, mb = 0;
        unsigned long st = 0, stuck = 0;
        if (sscanf(resp + 2, "%d,%f,%f,%f,%lu,%lu",
                   &ready, &bias, &sigma, &mb, &st, &stuck) < 5) continue;
        N->cam_mbit      = isfinite(mb) ? mb : 0.0f;
        N->cam_stalls    = (uint32_t)st;
        const char *cons = strstr(resp, ",cons=");
        if (cons) {
            float cv = 0.0f;
            if (parse_tag_float(cons + 6, &cv)) N->cam_cons_mbit = cv;
        }
        N->cam_bias_now  = isfinite(bias)  ? bias  : 0.0f;
        N->cam_sigma_now = isfinite(sigma) ? sigma : 0.0f;
        const char *fw = strstr(resp, ",fw=");
        if (fw && strspn(fw + 4, "0123456789abcdef") == 16) {
            memcpy(N->fw_sha, fw + 4, 16);
            N->fw_sha[16] = '\0';
        }
        const char *rw = strstr(resp, ",raw=");
        if (rw) {
            float rb = 0, rs = 0;
            if (sscanf(rw + 5, "%f,%f", &rb, &rs) == 2 && isfinite(rb) && isfinite(rs)) {
                N->cam_raw_bias = rb; N->cam_raw_sigma = rs;
            }
        }
        const char *tp = strstr(resp, ",t=");
        if (tp) {
            float t = 0;
            if (sscanf(tp + 3, "%f", &t) == 1 && isfinite(t)) N->die_temp_c = t;
        }
        const char *px = strstr(resp, ",px=");
        if (px) {
            float mp = 0;
            if (sscanf(px + 4, "%f", &mp) == 1 && isfinite(mp)) N->cam_mean_px = mp;
        }
        const char *ex = strstr(resp, ",exp=");
        if (ex) {
            unsigned long e = 0, g = 0;
            if (sscanf(ex + 5, "%lu,%lu", &e, &g) == 2) {
                N->cam_exp_now = (uint32_t)e; N->cam_gain_now = (uint16_t)g;
            }
        }
    }
}

void slaves_diag(void)
{
    _lock_acquire(&s_link_lock);
    diag_locked();
    _lock_release(&s_link_lock);
}

/* Accessors, so the transport's state stays inside the transport. */
bool nodes_have_slaves(void) { return s_slave_ok; }
int  nodes_slave_count(void) { return s_nslaves; }
