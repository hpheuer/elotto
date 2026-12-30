#pragma once
#include <stdint.h>
#include <stdbool.h>

/* Node link: the UDP transport that replaces the UART pair.
 *
 * SHARED between the master (elotto) and the slave (elotto_slave, which reaches
 * this through EXTRA_COMPONENT_DIRS=../elotto/components). The wire format lives
 * here and nowhere else — two hand-written parsers that disagree about framing
 * would produce a transport bug that looks exactly like a statistics bug.
 *
 * SEGMENT COUNT BOUNDS: the run length travels on the wire (`M<seg>`)
 * precisely so a node cannot disagree about it, which only holds while both
 * ends accept the same range. The bounds therefore belong to the wire
 * definition, here, and not to one parser each — the master used to carry the
 * upper bound as a bare 200000 in two places and the slave as its own SEG_MAX,
 * three copies that nothing forced to agree.
 *
 * ⚠ A value outside this range is REFUSED by the receiver (V: void), not
 * clamped or substituted; see seg_from_cmd() in the slave. Keep the master's
 * ?run= validation inside it.
 * ⚠ The bounds are compiled into EVERY node: after a change, flash all of them
 * before a session. A node on an older bound answers V: to every window above
 * it, and the array then measures without that node and raises no fault.
 */
#define EL_SEG_MIN      100
#define EL_SEG_MAX  3000000

/* WINDOW CALIBRATION — the one segs↔ms rate of the array: RUN_SEGS_REF
 * segments took RUN_MS_REF ms of real window (slowest node, a 14,7 s window,
 * ≈133,2 segs/ms ≈ 29,8 Mbit/s). The master turns ?run= into a segment count
 * with it, the master's reply wait and every node's time slots derive from it.
 * ⚠ THIS PAIR IS A MEASUREMENT: re-measure it after anything that changes the
 * extraction rate, then flash every node (the slots are cut on each node).
 * ⚠ Do not pool sessions measured against different pairs: same nominal
 * ?run=, different bit count per item. */
#define RUN_SEGS_REF       1958642
#define RUN_MS_REF           14704

/* Nominal window length of nseg segments, in ms, by the pair above. */
static inline uint32_t el_win_ms(int nseg)
{
    uint64_t n = (uint64_t)(nseg > 0 ? nseg : 0);
    return (uint32_t)((n * RUN_MS_REF + RUN_SEGS_REF / 2) / RUN_SEGS_REF);
}

/* TIME SLOTS of one window (`,sl=` on the Z reply): EL_SLOTS slots counted
 * from the receipt of `M`, each el_slot_us(nseg) wide. The width follows from
 * the segment count on the wire by this ONE function, so every node cuts the
 * same slots: the nominal window (el_win_ms()) plus the ~0,2 s a window opens
 * after `M`, over EL_SLOTS, never under EL_SLOT_MIN_MS: a window under ~0,8 s
 * fills only its first slots. ⚠ The minimum must stay above the frame pair cycle
 * (/diagjson ms_pair, 67..71 ms): a slot narrower than one pair has no value,
 * and Sync is then empty for every window.
 * Pairs past the last slot are not counted. */
#define EL_SLOTS            10
#define EL_SLOT_MIN_MS      100
static inline uint32_t el_slot_us(int nseg)
{
    uint32_t ms = (el_win_ms(nseg) + 200u) / EL_SLOTS;
    if (ms < EL_SLOT_MIN_MS) ms = EL_SLOT_MIN_MS;
    return ms * 1000u;
}

/* ",sl=<v>/<v>/…": EL_SLOTS slot z in hundredths (clamped to ±9,99), an empty
 * field for a slot without a value. Appends to buf (NUL-terminated, capacity
 * cap); writes nothing if it does not fit or no slot has a value. */
void el_slots_fmt(char *buf, int cap, const float *z);
/* Reads ",sl=" out of a Z reply into z[EL_SLOTS] (NAN = no value). Returns
 * false, all NAN, when the reply carries none. */
bool el_slots_parse(const char *reply, float *z);

/*
 * FRAME:  "EL1 <seq> <payload>"      (plain ASCII, one command per datagram)
 *
 * The payload is the command/reply text — "M<seg>", "K<ms>,<segs>", "D",
 * "A", "P", "R" and the "Z:<z>[,wsig=][,mn=][,mau=][,ser=][,sl=]" / "D:..." / "OK" / "E:" / "V:"
 * answers. Transport is UDP; the sequence number is the only addition over the
 * old UART framing.
 *
 * WHY A SEQUENCE NUMBER: the UART link was effectively lossless and strictly
 * ordered, so a reply could only belong to the command just sent. UDP offers
 * neither guarantee. A reply that arrives after the master gave up would, in a
 * bare port of the UART code, be read as the answer to the *next* run — silently
 * pairing z_slave from run k with z_master from run k+1. That is a correlation
 * bug dressed as physics, and it is why every datagram carries the sequence
 * number it answers and mismatches are dropped and counted, never used.
 *
 * The master resends under the SAME sequence number, and a slave answers a
 * repeat of a command it has already completed from its one-entry reply cache.
 * So a lost *reply* costs a round trip rather than a second measurement.
 *
 * A lost *command* depends on which one. 'K', 'D' and 'P' are executed on the
 * resend. An 'M' is not: the resend comes after the master's window is over, and
 * a run started then would not be the window its z is combined with. The resend
 * of an 'M' therefore carries EL_RESEND_TAG, and a slave that never saw the
 * original answers EL_VOID_MISSED instead of measuring.
 * ⚠ A slave without this rule ignores the tag and measures late, with no sign
 * of it on the wire: flash every node together.
 */
#define EL_RESEND_TAG            ",r"     /* "M<seg>,r" */
#define EL_VOID_MISSED           "V:command missed"
/* The pre-window ring flush did not settle. The master counts these in a row. */
#define EL_VOID_FLUSH            "V:ring flush timeout"

/* Slaves listen here for commands; the master binds the port below and sends to
 * the broadcast address, so a slave can simply answer the datagram's source. */
#define ELOTTO_LINK_CMD_PORT     5000
#define ELOTTO_LINK_MASTER_PORT  5001

#define ELOTTO_LINK_MAGIC        "EL1"
#define ELOTTO_LINK_MAX          160   /* longest frame: the 'D:' diagnostics reply */

/* Formats "EL1 <seq> <payload>" into buf and returns the length to send. 0 if it
 * does not fit cap, negative on error: send nothing then. A cut frame would lose
 * its last tagged fields, which the receiver reads as "not reported". */
int elotto_link_pack(char *buf, int cap, uint32_t seq, const char *payload);

/* Splits a NUL-terminated received frame in place. On success *payload points
 * into msg (not a copy) and *seq holds the sequence number. Returns false for
 * anything that is not a well-formed, non-empty frame — foreign broadcast
 * traffic on the same segment must be ignored, not misparsed. */
bool elotto_link_parse(char *msg, uint32_t *seq, char **payload);
