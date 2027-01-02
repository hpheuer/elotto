---
name: node-health
description: Soft-down (trip and clear thresholds), quarantine, stalled cameras, dropped or rebooted nodes, reset_reason, VOID runs and the pass-level health figures. Read before touching that code, changing a threshold, or explaining why a node was tripped, dropped or rebooted.
---

# Node health

The standing rules are in the root `CLAUDE.md` (**Pass-level health and node health**).

Read `pass_mean`/`pass_sigma`/`pass_chi2`, `drift_t` and the pairwise matrix before any table.
LSB σ is **not** 1  — judge the measured number, do not expect the unit-sigma null.
**The software publishes the numbers and draws no verdict from them**; `PAIR_FLAG_T`/`DRIFT_FLAG_T`
are display hints on `/diag` and gate nothing.

**Soft-down** (`nodes[].soft_down`) takes a node out of the combine after a check with
σ > `NODE_SOFT_TRIP_K` (1,5) × the median of all nodes' σ in the same windows (its own included). `soft_judge()` (`softdown.c`) runs at two places:
the close of a pass block, and the end of a scoring pass (`softdown_check_score()`).
⚠ A node is judged only with at least two nodes and `NODE_SOFT_MIN_N` 20 items in a pass block, or
`NODE_SOFT_SCORE_N` 40 scoring windows: every pass over the main numbers, while the 12 bonus numbers
carry over until 40 are together. It runs once most live nodes have 40; a node short of it keeps its windows for the next check, a sweep drops them all. A scoring trip acts from the next window on; what is already in ΣR
stays, nothing is quarantined, and it has no `/loops` row; the Log line (`Scoring pass <n>: …`) and soft-down origin (`trip_record_score()`) are recorded once at the trip, not at every check that finds it still loud. 
**Pass check** (`softdown_close_block()`): a block is one measuring pass. The check runs once more than half of the live
nodes have 20 windows; until then the windows carry over into the next pass (`?mpasses=` ≠ 1 with fewer than 20
combinations), and after it the windows of all nodes start afresh. At the last pass of a round, and when the next pass
needs a compaction first, nothing can carry over: then the nodes that have 20 windows are judged if there are at least
two (or the only live one), otherwise the windows are dropped unjudged. A sweep drops them too.
The block σ in `/loops` needs 4 items, a node's 2. The session's pairwise matrix, σ and drift do not depend on the round (`main/CLAUDE.md` **Session diagnostics**). Sticky; clears after `NODE_SOFT_CLEAR_BLOCKS` (4) consecutive clean checks of either kind, under the
peer-referenced bar (`clear_sig`, published per block in `/loops`). It never reboots
anything. The next sweep after the block close (between two measuring passes, at the round boundary, after a
scoring pass or before the pass) is what recalibrates it — soft-down itself does not call the ladder.
- **σ is the only trip criterion.** |mean| is a flag (`mflag` in `/loops`), never an exclusion.
  The session mean and σ per channel against 0 and 1 are `ref_check()`: skill `ranking-channels`.
  ⚠ Replay a threshold change against `/loops` before believing it.
- `NODE_SOFT_MIN_COMBINE` is **1** — a solo combine is possible; `k` is kept per item.
- **Quarantine**: a block a tripping node could have contaminated is excluded from ranking
  (`skip_rank=1`) but stays in `results[]`. Fires on every trip at a block close, but only when that node was in the
  block's combine. If the check covers several short passes, all of their blocks are quarantined, and the combination
  sums (`?mpasses=` ≠ 1) go back to their state before them. Its rows stay out of every table and statistic; compaction copies them to the
  full table, and Save's `elotto_all<n>_…` writes them with `Quarantined` = 1 (`excl` in
  `/extremes?full=1`).
- A soft-down arm still records its per-node z (`s_node_z`).

`qbuf_fails` > 0 (`/diagjson` `cam`, slave `/diag`): the driver refused a frame buffer; the lost buffers end in a stall.
**A |Mau| of 1000 or more on one node (`MAU_MAX`) aborts the session**: corrupt memory on that node, `fault` and the Log
name it, that window is void. Reboot the node, it does not recover on its own.

**A node whose camera stalls is REPORTED, DROPPED and REBOOTED** — nothing to fall back to by
design. It replies `E:<reason>`; the master names it in `fault`, drops it, bumps `nodes[].reboots`,
sends `R`; it rejoins the *next* session by discovery. The session aborts (`src_stalled`) only if
the drop would leave fewer than two nodes. ⚠ **The master never reboots itself** — that would
destroy `/loops` and the operator's results. It faults, reports, aborts.
`/status` `reset_reason` (and the Log's first line, "Boot - reset reason …") names why the master
last booted: `PANIC`/`*_WDT`/`CPU_LOCKUP` = it crashed, `SW` = OTA or restart, `POWERON`/`BROWNOUT`
= power. The backtrace goes to UART only; a crashed master's last windows survive in the slaves'
`/camlog` rings.

A run that dies part-way produces **no z at all** (`gcp_zscore_raw()` returns false) — archived with
`k=0` (VOID), never ranked, never normalised short.

**Lost to the link** — no reply even after the resend (`net_lost`), or only the resend reached the node
(`net_missed`): both count in the node's `lost`, both are named in the Log (at most one line per
minute), and three such windows in a row drop the node until the next session. A window in which fewer
than half of the active nodes (ok, not soft-down) entered the combine is VOID (`window_min_k()`).
