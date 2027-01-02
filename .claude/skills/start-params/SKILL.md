---
name: start-params
description: Every /start key, its range and default, the 400 refusals, the measuring-time and gap rules, ?fix= (fixed numbers), ?maxruns=0 (scoring-only) and ?passes=0 (continuous). Read before touching the /start parser or choosing session parameters.
---

# /start — keys, ranges, refusals

`/start` is a **whitelist**: an unknown key answers **400**. Deleted keys (`loops`, `runs`, `rank`, `focus`, `went`, `wruns`,
`baseline`, `calint`, `unlimited=0`, `wpre`, `kdn`) keep a specific 400. Allowed: `mode`, `run`, `srun`, `gap`, `gappct`,
`lam`, `kmau`, `kser`, `kdisp`, `kbyt`, `ksync`, `kz`, `fix`, `maxruns`, `passes`, `mpasses`, `confirm`, `cal`, `unlimited`, `fakepool` (TEST: `1` skips the scoring and draws a random pool). An empty key (`?=x`), a value over
`START_VAL_MAX` 31 characters and a query string over 255 characters each answer **400** as well, so do `nan`/`inf`, a `%00` and any `mode`, `confirm`, `fakepool` other than exactly `0` or `1`
— a truncated value or query must never read as "key absent" and resolve to the default.
- ⚠ **A refused /start changes nothing**: parameters are parsed into locals and committed to
  `g_cfg` only after every one validates, so a 400 leaves the finished session's `/status` —
  the R weights above all — describing that session. A 500 (task create failed) restores
  the snapshot, including `state`; `prefs_save()` runs only after the task exists. 100 % of the progress bar is the
  full combination space. `NUM_RUNS` 2000 is the hard cap on `results[]`.
- ⚠ **A combination space larger than `NUM_RUNS` aborts** rather than compacting mid-round.
  Eurojackpot's 7920 and 6-of-49's 5005 are both over it; the pool is sized down to `?maxruns=`.
  Compaction keeps at most 1000 rows (the ranked extremes) and the next round is appended after
  them, so `?maxruns=` is capped at `UNLIM_RUNS_MAX` 1000 = `NUM_RUNS` − 1000 and a round is never
  truncated.

## Measuring time — one per phase
`?run=<s>` is the pass (per item), `?srun=<s>` the number scoring (per number; omitted = `?run=`); each **0,2–90 s**, `run` default
5; out of range answers **400**, no fallback. Each phase triggers its own segment count
(`run_segs` / `srun_segs` in `/status`). The 90 s ceiling is `RUN_S_MAX`; the wire allows `EL_SEG_MAX` 15000000 divided by the measured
rate (`EL_SEG_MAX / (RUN_SEGS_REF/RUN_MS_REF)` ≈ 96 s), not a camera limit; the rate is measured to 14,7 s.
`?gap=<s>` if present must be 0–2 s, else **400**, and applies to both phases. `?gappct=<p>` (whole
percent 0–100, else **400**) sets each phase's gap to p % of its own window, capped at 2 s; both
keys at once answer **400**. Neither → `GAP_AUTO_PCT` 40 % of each phase's own window
(`gap_s` / `sgap_s`, capped at 2 s), no floor. The live re-ranking (every `LIVE_RANK_MS` 5 s in a pass) runs inside the gap;
one longer than the gap lengthens it. A gap of 0 is legal — the flush on `M`, not the gap, separates items.
The start form sends `?gappct=` (field **Gap (%)**, starts at `GAP_PCT_FORM_DEFAULT` 5).
The sweep's mini-runs use the pass window; in a `?maxruns=0` session the scoring window.
- ⚠ z is normalised by √segments, so a number's scoring z and an item's z are comparable in unit;
  the scoring sums and the pass blocks are never mixed anyway.
- Channel weights `kz` `kmau` `kser` `kdisp` `kbyt` `ksync` 0..1, default 1, all 0 → **400**, only `ksync` above 0 with a window under 0,5 s → **400**; `lam` 0..1, default 0,5.
- `?cal=` 0..`CAL_BUDGET_MAX_MS` (0 = no sweep), `?maxruns=` **0 or 1..1000** (`UNLIM_RUNS_MAX`); out of range **400**, no fallback.
- **`?maxruns=0` is scoring-only**: no combination pass, the session just scores numbers round after round,
  until Abort or the 72 h limit — `results[]`, blocks and compaction are
  bypassed entirely (no pass → none of their counters move; drift and the pairwise matrix run on the scoring windows), no pool is picked (`pool_n_main/euro`
  stay 0), and the Top-10 comes from the sorted scoring table.
- ⚠ **`?passes=0` is the continuous-scoring flag and is legal ONLY with `?maxruns=0`** (else **400**): one never-ending
  scoring, one pass per round, sums **accumulate without reset** (one snap per pool, refreshed),
  whereas `?passes≥1` with `?maxruns=0` re-scores from scratch each round.
- **`?mpasses=` (Measuring passes, 1..255, default 1; `0` = continuous, only with `?maxruns=` ≥ 1, else 400)**:
  how many times every combination of each round's pool is measured in fresh Fisher–Yates orders (never
  back-to-back across passes). Requires at least 2 combinations per round whenever `?mpasses=` ≠ 1 (else
  400: never repeat a single target in place). Each pass closes its own block (`/loops` ring of newest
  1024, soft-down check carried over until > half of live nodes reach 20 windows or judged at round end
  with ≥ 2 ready nodes, compaction after the check or a sweep between passes) with a sweep candidate
  between passes.
  When `?mpasses=` ≠ 1, `ΣR` is also accumulated per combination (`GET /extremes?combos=1`, quarantined
  passes rolled back, `dropped` counts rounds past the 50000 cap). With `?mpasses=0`, the first round's
  pool is measured pass after pass until Abort or session limit.
- Segment count follows from `RUN_SEGS_REF`/`RUN_MS_REF` in `elotto_link.h` (the nodes' time slots and the master's reply wait derive from the same pair; after a change flash every node), so nominal `?run=` matches the real
  `focus_win_ms` (short windows run a touch long by the fixed per-window onset overhead). ⚠ The
  per-node rate still varies, so `focus_win_ms` is set by the **slowest** node.

## Fixed numbers
- **Fixed numbers** `?fix=x` (form "Fixed numbers", 0 = off, remembered): the x main numbers
  with the largest ΣR are in **every** combination of the pass; the other nm−x come from
  the next-best numbers, sized like any pool (main space C(p−x, nm−x) · C(q,2) ≤ `?maxruns=`, the
  free part may grow to every remaining number). 6 of 49: x = 3..6, Eurojackpot: x = 2..5; the
  bonus pool is sized as always. Needs `?maxruns=` ≥ 10, else **400**; a value outside the mode's
  range **400**. `/status` `pool_fix`; `pool_main` lists the fixed numbers first.
  ⚠ x = nm is ONE main combination: 6 of 49 x = 6 measures a single item per round. It has its R and is
  ranked, but its block has no σ (needs 4 items) and no soft-down check, and `?mpasses=` must be 1.
