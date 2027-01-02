/* ── The node array: UDP transport, discovery, and per-node health ──────
 *
 * Everything about talking to the other boards lives behind this header —
 * the broadcast link, discovery, the calibration handshake, the
 * drop/reboot policy, and the diagnostics poll. sensor.c keeps the GCP
 * statistics and calls in here when it needs the array to do something.
 *
 * The transport itself is deliberately NOT abstracted away: a command leaves as
 * ONE broadcast datagram so every node starts within microseconds of the
 * others. See elotto_link.h for
 * the framing and why every frame carries the sequence number it answers.
 */
#pragma once

#include <stdbool.h>
#include "elotto_link.h"
#include "sensor.h"

// Per-node health, published so a node that quietly degraded is visible rather
// than merely averaged in. `ok` is session-scoped participation: a node whose
// camera failed is dropped from the combine and stays dropped for the rest of
// the session — it is rebooted, and rejoins by discovery at the next one.
typedef struct {
    char     ip[16];        // discovered by broadcast; "" for the master
    bool     ok;            // still contributing to the combined z
    uint8_t  cam_fault;     // this node's camera stopped delivering bits. It was
                            // dropped and rebooted; the flag stays set for the
                            // rest of the session so the UI can say WHICH node
                            // failed rather than only that the array shrank
    uint8_t  flush_streak;  // windows in a row voided because the ring flush timed
                            // out; NODE_FLUSH_LIMIT of them = camera fault
    uint32_t reboots;       // times the master power-cycled this node's firmware
                            // over the session. Repeated reboots mean the camera
                            // is not coming back and the hardware needs a look
    double   sigma;         // per-run σ over the session (ideal 1.0)
    double   z_mean;        // online mean of this node's raw per-run z
    uint32_t z_n;           // runs behind z_mean (for SE = 1/√n)
    /* Session mean and σ of this node's values as R takes them, per channel
     * (Z, Mau, Ser, Disp, Byt): 0 and 1 under chance. ref_check(). */
    float    ref_mean[5], ref_sd[5];
    uint32_t ref_n;         // windows behind them
    uint8_t  ref_bad;       // bit c = channel c is off the reference (REF_*)
    uint32_t lost;          // windows this node lost to the link: no reply in
                            // time, or the command never reached it
    uint8_t  soft_down;     // 1 = excluded from combine after a block σ excursion
                            // (quality collapse, not a hard camera stall). Cleared
                            // when a later block is clean. Never reboots.
    float    cam_mbit;      // PRODUCTION rate at the last per-loop 'D' query --
                            // what extraction wrote into the ring, discarded
                            // surplus included. Not device performance.
    float    cam_cons_mbit; // CONSUMPTION rate: bits a measurement actually read,
                            // per second SPENT READING (gaps excluded). This is
                            // the number that compares nodes. 0 = the node did
                            // not report it or no run has completed yet -- never "reads nothing".
    uint32_t cam_stalls;
    // What this node's camera calibration chose at the last sweep (round
    // boundary). Nodes land on DIFFERENT settings and that is correct —
    // the cameras are physically different units — which is exactly why the
    // setting has to be published per node rather than as one session number.
    uint32_t cam_exp;       // 0 = this node has not calibrated (yet, or at all)
    uint16_t cam_gain;
    uint8_t  cam_cal_ok;    // 1 = a candidate passed every gate; 0 = the node
                            // kept its previous setting because none did
    float    cam_bias;      // bias of the window that chose it
    /* LSB health from the last 'D' query. 0 = this node did not
     * report it, which is NOT the same as a raw bias of zero. */
    float    cam_raw_bias;
    float    cam_raw_sigma;
    /* The LIVE operating point from that same 'D' query. ⚠ Not cam_exp: that is
     * what the last SWEEP chose, and the two differ after a manual
     * POST /expose or a sweep that certified nothing. */
    uint32_t cam_exp_now;
    uint16_t cam_gain_now;
    /* The bias/sigma pair from the same 'D' query, i.e. this node's own /diag
     * values. The wire always carried them; they were parsed and dropped
     * until the collector needed them. Same bits as cam_raw_*. */
    float    cam_bias_now;
    float    cam_sigma_now;
    /* The camera sigma of the LAST MEASUREMENT WINDOW on this node,
     * from ,wsig= on the 'Z' reply — not from the 'D' query the two fields
     * above come from.
     * ⚠ cam_sigma_now spans everything since the last sweep, up to three
     * blocks on this rig, and therefore cannot localise anything. This one
     * covers exactly the bits one item was scored from, which is what makes a
     * per-item jump meaningful.
     * ⚠ NAN = the node did not report one, NOT a quiet window. */
    float    cam_wsig_now;
    int      cam_wsig_n_now;    // mini-runs behind it, ,mn=; 0 = not reported
    /* The same window's Maurer universal-test z, ,mau= on the 'Z' reply.
     * NAN = not reported. */
    float    cam_mau_now;
    /* The same window's serial z, ,ser= on the 'Z' reply: the Stouffer z of
     * its lag-1..4 bit agreement, signed. NAN = not reported. */
    float    cam_ser_now;
    /* The same window's byte-frequency z, ,byt= on the 'Z' reply. NAN = not
     * reported. */
    float    cam_byt_now;
    /* Mean raw pixel level from that same 'D' query (,px=). The one covariate
     * that separates a light leak from a sensor change.
     * ⚠ 0 = not measured or not reported, not a dark frame. */
    float    cam_mean_px;
    float    die_temp_c;    // this node's P4 die temperature; NAN = not reported
    float    cam_cal_mbit;  // rate of that same window
    /* First 8 bytes of the node's app elf sha256, hex — the same 16 characters
     * /status publishes as fw_sha, so the two are directly comparable. From the
     * node's 'D' reply.
     * Empty for the master (its own identity comes from esp_app_get_description)
     * and for a node whose firmware predates the field. /diagjson?all=1 shows
     * it per node because "all nodes run the same code" is a policy, not a
     * fact. */
    char     fw_sha[17];
    /* ",cam=" in the node's 'D' reply: "IMX219" / "OV5647". Empty = not
     * reported (a slave image without the field). The master fills its own
     * row from camera_sensor_name(). */
    char     cam_sensor[8];
} NodeStatus;

/* Written by nodes.c, and by the session task for what it measures itself: the
 * master's row nodes[0], a node's block σ, its soft-down, its own flush timeouts. Both run on
 * elotto_task. ⚠ eth_* in g_eth are lifetime, everything here is per session. */
typedef struct {
    /* Runs voided because the pre-window ring flush did not finish in
     * ONSET_SETTLE_MS, on the master or a slave; no other void counts. Published in /status: a silent
     * safeguard that fires is indistinguishable from one that never had to. */
    uint32_t         flush_timeouts;   /* per SESSION -- cleared at session start */
    bool             slave_connected;     // at least one slave answered discovery
    int              node_count;          // nodes discovered, master included (>= 1)
    int              node_ok;             // of those, still contributing
    NodeStatus       nodes[MAX_NODES];    // [0] = master
    // UDP transport health. The rule it implements: "UDP loss must be
    // handled explicitly, not assumed away"). Per session.
    uint32_t         net_retries;         // commands resent because no reply came
    uint32_t         net_lost;            // triggers with no reply even after the
                                          // resend — the gate wants 0
    uint32_t         net_missed;          // node runs voided because the node got
                                          // only the resend of the 'M'
    uint32_t         net_stale;           // replies dropped for a mismatched
                                          // sequence number, i.e. answers that
                                          // arrived after we stopped waiting.
                                          // Silently accepting one would pair
                                          // z_slave of run k with z_master of
                                          // run k+1 — correlation dressed as
                                          // physics, so they are counted, not used

    /* Stamped by the FIRST node drop of a session and then left alone: the
     * first one is the diagnostic, the rest are its consequences. Per session. */
    int64_t          drop_uptime_ms;      // uptime at that drop, -1 = none yet
    bool             drop_eth_up;         // master's own link at that moment
    uint32_t         drop_eth_downs;      // eth_downs as of that moment, so a
                                          // link bounce that already healed is
                                          // still visible after the fact
    int              drop_node;           // node index that went first, -1 none
    int              cal_interval_ms;     // current dynamic interval 
    int              cal_due_ms;          // until the next sweep is due, 0 = due
                                          // (refreshed at every candidate point)
    int              cal_ms;              // what the last sweep actually cost,
                                          // master + ack wait —
                                          // the sweep-cost gate is a measured number
    volatile int64_t cal_start_us;        // when the sweep in flight began, 0 when
                                          // none is. Published as cal_elapsed_ms so
                                          // the UI can show a live bar: a silent
                                          // sweep pause at session start or a
                                          // candidate point (plus 60 s settle if
                                          // exposure moved) reads as a crash
                                          // otherwise. cal_ms is only written when
                                          // the sweep ENDS, so it cannot drive
                                          // progress while one runs
    volatile int64_t settle_end_us;       // the post-sweep settle pause ends here,
                                          // 0 when none is running.
                                          // Published as settle_left_ms
} ArrayStatus;

extern ArrayStatus g_net;

/* Reply window for one measurement round. Public rather than private because
 * sensor.c waits on the round itself, right after its own local run.
 *
 * DERIVED FROM THE RUN LENGTH, not a constant.
 *
 * The nominal window by the array's calibration (el_win_ms(), elotto_link.h)
 * times three, plus a fixed second.
 *
 * Deliberately generous: a dead node is detected a few rounds later than it
 * could be — there is no deadline on a session, and the cost of a false drop is
 * a whole arm of data measured at √(k−1) without anyone noticing. */
#define LINK_MEAS_MS_FOR(nseg)  ((int)el_win_ms(nseg) * 3 + 1000)

/* ── Session lifecycle ─────────────────────────────────────────────── */

void nodes_session_begin(void);   /* clears the per-session counters */
// Broadcast for slaves and rebuild the node table. Called at every session
// start: there is no IP table and no configured node count, so a node that
// missed the last session rejoins simply by answering this one.
void nodes_discover(void);

// Discovery outside a session: at boot and for the UI's probe button. Does
// nothing while one runs.
void slave_probe(void);

// True once at least one slave is participating. sensor.c checks this before
// waiting on a reply round, so a solo master never pays a timeout.
bool nodes_have_slaves(void);

// Slaves in the table (NOT counting the master). Slave index i is published as
// g_net.nodes[i + 1].
int  nodes_slave_count(void);

/* ── A measurement round ───────────────────────────────────────────── */

// Broadcast 'M' so every node measures the same window as the local run.
void slave_trigger(int nseg);

// Wait for replies to the command in flight. `critical` marks a round whose
// loss counts (lost, net_lost, net_missed, miss streak, drop); a non-critical round
// touches none of them. Returns how many nodes answered.
int  nodes_collect(int timeout_ms, bool critical);

/* This slave's z for the round just collected. Returns false if it did not
 * answer or replied 'E:' (in which case the camera-fault policy has already
 * run and the node is dropped). The z travels through the out-parameter rather
 * than a struct the caller reaches into, so the per-slave table stays private. */
/* Wire: Z:<z>[,wsig=<σ>][,mau=<z>][,ser=<z>][,byt=<z>]. z is the window binomial;
 * wsig the camera's per-mini-run σ over the same window, mau the Maurer
 * universal-test z and ser the serial z of the same bits. All three tagged,
 * left on the node (cam_wsig_now / cam_mau_now / cam_ser_now). */
bool node_take_z(int k, double *out_z);

/* This slave's time-slot z of the window just collected (`,sl=`), into
 * out[EL_SLOTS], NAN = no value. False, all NAN, if it sent none. */
bool node_slots(int k, float *out);

/* ── Baseline, calibration, diagnostics ────────────────────────────── */


// Broadcast 'K' and sweep the master's own ladder in parallel, then collect
// each node's chosen setting. Nodes land on different exposures on purpose.
// Returns true if a sweep actually ran, false if it was skipped (budget 0, no
// nodes, or the dynamic interval has not run out yet).
// If any node's exposure changed, blocks CAL_SETTLE_AFTER_MS more before
// returning — the settle pause. `why` names the trigger in the event log.
bool calibrate_all(const char *why);

// Forget when the last sweep happened, so the next calibrate_all() sweeps
// unconditionally. Called at session start: a new session must never inherit
// the age of the previous one's calibration.
void calibrate_forget(void);

// A soft-down trip: the interval falls back to CAL_DYN_MIN_MS.
void calibrate_shorten(const char *why);

// Per-node camera health via 'D'. Between loops only, never between an 'M' and
// its 'Z:'. A missing answer is diagnostics-only and never drops a node.
void slaves_diag(void);

/* ── Faults ────────────────────────────────────────────────────────── */

// Abort the round in flight on every node.
void slave_abort(void);

// Restart slave `k` (0-based slave index, not a node index).
void slave_reboot(int k);

/* Report, drop and reboot the node whose camera stopped. `node` is a NODE
 * index — 0 is the master, which is reported and dropped but never rebooted,
 * because a restart would destroy the /loops history the operator needs. The
 * session aborts only if the drop would leave fewer than two nodes. */
void node_camera_failed(int node, const char *why);

/* Outcome of one window's ring flush on a node (0 = master). One timeout only
 * voids that window; NODE_FLUSH_LIMIT in a row mean the camera is dead between
 * the windows, where no mid-run stall can be seen, and take the fault path. */
void node_flush_result(int node, bool flushed);
