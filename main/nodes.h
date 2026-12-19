/* ── The node array: UDP transport, discovery, and per-node health ──────
 *
 * Everything about talking to the other boards lives behind this header —
 * the broadcast link, discovery, the round-boundary calibration handshake, the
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

// Broadcast for slaves and rebuild the node table. Called at every session
// start: there is no IP table and no configured node count, so a node that
// missed the last session rejoins simply by answering this one.
void nodes_discover(void);

// Discovery, for the UI's probe button. Same thing under the name elotto.c uses.
void slave_probe(void);

// True once at least one slave is participating. sensor.c checks this before
// waiting on a reply round, so a solo master never pays a timeout.
bool nodes_have_slaves(void);

// Slaves in the table (NOT counting the master). Slave index i is published as
// g_status.nodes[i + 1].
int  nodes_slave_count(void);

/* ── A measurement round ───────────────────────────────────────────── */

// Broadcast 'M' so every node measures the same window as the local run.
void slave_trigger(int nseg);

// Wait for replies to the command in flight. `critical` marks a round whose
// loss counts (lost, net_lost, miss streak, drop); a non-critical round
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
