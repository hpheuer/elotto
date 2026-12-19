/* ── The node names, in ONE place ──────────────────────────────────────────
 * Address -> the name the operator uses when walking to a physical box.
 *
 * ⚠ NEVER name a node from its index in /status nodes[]. That array is in
 * DISCOVERY ORDER (whichever slave answered the boot broadcast first) and it
 * reorders between sessions. The addresses are static DHCP leases keyed on
 * MAC, so the address IS the identity; the position is not.
 *
 * ⚠ Both pages include this file. Two copies drift, and a page that
 * disagrees with /diag about which box is slave0 is worse than no name at all.
 * Add a node here and both pages learn it; an address that is not listed shows
 * as "unnamed" rather than being guessed at from a position. */
var NODE_NAMES={'192.168.178.100':'master','192.168.178.103':'slave0',
'192.168.178.145':'slave1','192.168.178.155':'slave2',
'192.168.178.83':'slave3','192.168.178.172':'slave4',
'192.168.178.166':'slave5','192.168.178.173':'slave6','192.168.178.32':'slave7',
'192.168.178.181':'slave8'};
