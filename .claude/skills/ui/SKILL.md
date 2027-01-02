---
name: ui
description: The master's web page and its readouts - parameter line, stat cards, Top-10 /extremes, Save files, camera-sigma jump board, soft-down origins, the Runs per round preview (rate model in sensor.h), start-form memory. Read before editing the page in main/www/, changing the rate model, or interpreting its tables.
---

# UI — what bites

What the page shows is in `main/www/index.html`; this keeps what bites. The cross-file rules
(⛔ jump board is a suspicion list, ⚠ /extremes poll and click limits, start-form memory changes no
API default) are in the root `CLAUDE.md` under **UI**.

- The **parameter line** is built from `/status`, not the form — a curl-started run and a reloaded
  page both label themselves. ⚠ Its measured "per run" reads high early — `elapsed_ms` also
  contains the opening sweep.
- **Stat cards: the split is load-bearing** — top row round-relative in every figure, bottom row
  session-relative; the scoring has its own round-relative row.
- **Top-10** — `GET /extremes?sort=key|z|disp|nsd|ser|mau|byt|sync&dir=high|low`, `?n=1..1000` (default 10):
  the held rows best on that column and direction, chosen on the master. ⚠ **Held rows** are the
  compaction archive (the 1000 largest R) plus the open round, so while the session runs
  another column's extremes are those of that archive, not of the session; after the session the
  set is every ranked pass item (the full table). Without `?sort=` the set is the largest R.
  ⚠ `/status` `top` is not this list: it holds only the `TOP_N` 5 rows with the largest R, and the page
  shows them until the first `/extremes` reply.
  `dir=` without `sort=`, an unknown value and a truncated value or query (> 95
  characters) answer **400**. A row without a value in the sorted column is not listed. The sort
  never changes the compaction archive or the pool.
- **Combination sums card** (`?mpasses=` ≠ 1 only) — `GET /extremes?combos=1&n=10&sort=score|sum|z|max&dir=high|low`:
  top 10 combinations accumulated across Measuring passes (`ΣR/√n`, `ΣR`, `ΣZ/√n`, `max R`), voids and
  quarantined passes excluded. `sort=` with `from=` answers **400**; `from=` answers **409** while running.
- **Number scoring card** — `GET /extremes?meas=1&sort=&dir=`, same names as the Top-10: the best of
  every scoring measurement of the session, also while it runs. `sort=` with `from=` answers **400**.
- **Save** downloads one ZIP, `elotto_<date>_<time>.zip`, with up to five files in a folder of the same name (CSV for a German Excel: `;`, decimal comma, BOM):
  the pass items, `elotto_sums_…` (`/extremes?sums=1`, every number's ΣR for every
  scoring still in RAM), `elotto_params_….txt` (the parameters that ran, both windows, the formula
  with its weights) , `elotto_scoremeas<n>_….csv` (`/extremes?meas=1`, every single scoring measurement ranked on R; the best 100 while running),
  `elotto_combos<n>_….csv` (`/extremes?combos=1`, only when `mpasses` ≠ 1: combination sums ranked by `ΣR/√n`; best 100 while running, all paged via `from=` once over)
  and `elotto_jumps_….csv` (`/extremes?jumps=1`, the whole jump board). The pass
  items once the session is over: `elotto_all<n>_…`, every ranked pass item plus the quarantined ones, from
  `/extremes?full=1&from=<i>` in pages of 2000 index slots (`span`, `next`); if it
  cannot be had the held extremes are written instead. While the session runs `full=1` answers
  **409** and the file is `elotto_top…` from `/extremes?n=1000` (`crit`/`dir` in the reply and the
  file name). A failed sums fetch skips that file; a failed jumps fetch falls back to the ten
  `/status` rows.
  ⚠ The ZIP is built in the page and downloads only when every file has loaded; if the pass items
  cannot be had at all, it holds the other files and the page says so.
  Progress and outcome stand in `saveLine` under the button (`saveProg()`), not in `msg`, which the
  `/status` poll rewrites. The button is locked until the Save ends.
  ⚠ In **scoring-only mode** (`maxruns=0`) the first file is built client-side from the sums — the
  numbers ranked by the selected criterion (`elotto_scored_<crit>_<dir>_…`).
  ⚠ `Passes` is the passes closed into the sum, continuous scoring included; after an abort
  mid-pass `Round` is one more.
- **Chance** (both rankings on R, last column of Save's CSVs): how many of all measurements reach
  at least this R when the cameras are independent. Simulated in the page (`chance()`), its formula is a
  copy of `rank_q_null()`/`rank_window()`: ⚠ change both together. Sync counts as N(0,1); at 0,5 s windows
  its right tail is fatter, 0,4 % over 3σ instead of 0,13 %.
- **Camera-sigma jump board**: the largest changes in a node's own camera noise from its previous
  measurement to this one, session-wide (`WSIG_KEEP_N` 100 rows, PSRAM; `/status` `wsig` carries
  the first ten). Only a node that was in that item's combine enters it; every node's jump still
  feeds `wsig_sd`.
  The card's headers sort: ×σ ▾ is the board's own order (`/status`), any other order takes its ten from
  the 100 rows held. ⚠ So "smallest jump" is the smallest of the 100 largest.
  ⚠ One row per NODE: two nodes on the same item is a shared cause, one node alone is that camera.
  ⚠ Read the **×σ** column, not the raw jump: it scales against `wsig_sd`, the session's own
  measured jump noise. There is deliberately **no minimum jump** — a quiet session shows ten rows
  at 2..3 σ.
  ⚠ Scoring windows enter it too, named `scoring <X>/<round> pass <pass>` — X is the window's place in that pass's Fisher–Yates order (1 = the first window after the sweep or pass before it); not an item identity. Continuous scoring (`?maxruns=0&passes=0`) is one pass per round, so it reads `scoring <X> pass <round>`. Save's jumps CSV has `Round` as its own column and the item without it (`5`, `scoring 7 pass 2`): German Excel turns `5/3` into a date.
- **Soft-down origins** (pass blocks and initial scoring trips): when a pass block or scoring check trips a node, the three measurements of that check whose z
  sat furthest from the check mean, captured at the trip because compaction or later passes overwrite the rows. Time is `now − (uptime_ms − t_ms)` — no RTC.
  ⚠ A trip belongs to a BLOCK or SCORING CHECK, not to a measurement — σ is the spread over that round's
  `?maxruns=` items or those `≥ 40` scoring windows. This names what carried the spread, not what "caused" it.
  ⚠ The ×σ column is measured against that check's own spread, not the null: near 3 is
  ordinary. Read the SHAPE — one item far out is an excursion, three close together mean the
  check was simply wide.
  ⚠ For pass blocks, `block` is 1-based like `/loops` (`results[].block` is 0-based); for scoring trips, `block` is `0` and `round`/`spass`/`euro` name the scoring check (`euro` is scalar `0|1` on the trip object vs an array on `items[]`, and `items[].round` is the measurement's own round — which can differ from the trip's `round` when bonus-pass windows carry over across a round boundary). Pass blocks and scoring trips keep separate 6-slot quotas (`TRIPX_PASS_MAX`, `TRIPX_SCORE_MAX`).
- The **Runs per round** field previews pool size and round length from the rate model in
  `sensor.h`: `cycle_ms ≈ 224·segments/rate + CYCLE_FIXED_MS + gap_ms`; the page takes
  `CYCLE_FIXED_MS` and the rate from the header at build time;
  a value outside `UNLIM_RUNS_MIN`..`UNLIM_RUNS_MAX` is previewed at the limit. The live ETA uses
  measured pace. ⚠ It prints the length **split into scoring and pass** and warns about nothing
   — the field moves only the pass, which at 20 scoring passes is under 1 % of a Eurojackpot
  round.
- **The start form remembers its last values** (NVS, survives reboot and OTA); only the web UI
  sends `confirm=1`. A curl start that omits `lam` or a channel weight runs at the default (0,5 / 1)
  and does not overwrite the stored form weights; one without `gappct` leaves the stored
  Gap (%) alone. Mode is not remembered — it is which button was
  pressed.

## Current-item display
A "Now:" card shows the number being scored or the combination being measured, in large type.
The session is always unattended.
- The card updates ~70 ms **before** the bits start ⛔.
- `GET /focus` (~60 B) polled at 10 Hz, separate from the 2,5 KB `/status`; `seq` is monotonic per
  window, so the UI counts *missed* windows — a skipped window names the wrong numbers.
- `POST /pause?on=1|0` holds **between** runs only; state stays `running`, paused time is excluded
  from `elapsed_ms`.
- ⚠ `?focus=` answers **400**.
