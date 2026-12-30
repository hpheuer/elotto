# main/ — master firmware

## web*.c, www/ — webserver and pages
- The pages are `www/index.html` and `www/diag.html`; the build turns them into C strings
  (`www/gen_page.py`). `{{RUN_S_MAX}}` is the value of that C macro, `{{>nodes.js}}` the node names, `{{@favicon.svg}}` the tab icon.
  ⚠ Comments must START their line, and JavaScript goes out with its line breaks: no break after
  `return`, none inside a string.
- ⚠ The URI-handler cap answers 404 and is named only in the UART log — the count lives at
  `start_webserver()`; prefer `?all=1` on an existing endpoint over a new handler.
- ⚠ **`max_open_sockets` 12 (lwIP 16 minus the 3 httpd reserves minus 1 for the node link) exists so the UI cannot lock an
  external client out**. With a smaller table one open page fills it, and `lru_purge_enable`
  then evicts each newly accepted, still-silent client before its request is read — `curl` sees a
  successful TCP connect followed by an immediate close, every time, while the page keeps updating.
  That failure looks exactly like a dead HTTP task. **Open a second browser window**: if it
  loads, the board is fine and the caller is being evicted.
- **`GET /diagjson?all=1` is the COLLECTOR**: the whole array's front-end health in one request,
  discovery order, IP per row. 409 while measuring. `cal_*` is what the last SWEEP chose;
  `exposure`/`gain` are LIVE — they differ after a manual `/expose` or an uncertified sweep.
- `POST /expose?exp=<lines>[&gain=<g>]` sets one node's live operating point (trying a setting
  against a live reading; resets camera stats so `mean_px` answers in ~2 s). Not sticky —
  the next sweep overwrites it, correctly. 409 while measuring.
- `tools/tune.html` (repo root) is the live per-node exposure/health board (`/linearity` + last
  sweep), opened on the operator PC; 409 while a session runs. Not served by the master.

## Resources
- **PSRAM is mandatory**: capture buffers, the LSB-ones side ring (`s_ring_raw`), `loop_hist`,
  per-item per-node archives (`s_node_z` and the Mau / Ser / Disp / Byt copies, sized to `NUM_RUNS`),
  the scoring-sum log (`SCORE_SNAP_MAX` 128 snaps, ~34 KB) and the camera-jump board
  (`WSIG_KEEP_N` 100 rows, ~7 KB), and the full table (`FULL_MAX` 250000 rows, ~13 MB of the
  ~22 MB free in a session).
  The word ring `s_ring` (64 KB) is **internal RAM**; `results[]` stays internal too:
  `NUM_RUNS` 2000.
  ⚠ A session with a pass is aborted at its start (`fault`) when the z archive or
  the archive of a weighted channel cannot be had (its weight above 0). The full table is
  optional, see **The full table** below.
- ⚠ **The measurement path reads the ring in BLOCKS** — `camera_read_words()`, 112 words per call
  from `gcp_zscore_raw()`. `camera_read_word()` takes `s_mutex` and fences four times per
  32 bits; read that way, the reader — not PSRAM, not the camera — sets the session rate. Single words are for seeding only.
- ⚠ **Task priority is load-bearing**: any task calling `camera_read_word[s]()` must run **above** the
  extraction task, or the consumer starves ~10× (see `camera.h`; signature: ring `drops` huge with
  `waits == 0`).
- ⚠ **Task CORE is load-bearing too, and it is a separate rule.** Every task in the measuring path
  is created with `xTaskCreatePinnedToCore()`: extraction on `ELOTTO_CAM_TASK_CORE`, consumer and
  web server on `ELOTTO_CAM_CONSUMER_CORE` (both in `camera.h`). Plain `xTaskCreate()` is
  `tskNO_AFFINITY`, and the master creates `elotto_task` fresh on **every** `/start` — unpinned it
  shares a core with `cam_task` in about one session in three and **everything halves**.
  The signature is consumption halving EXACTLY while all other nodes stay normal.
  **One fast session proves nothing here** — it was intermittent. Re-test any new task in this
  path over ~20 session starts.
- ⚠ **`elotto_task`'s stack is load-bearing too**: `ELOTTO_TASK_STACK` 16384 (`sensor.h`). The
  deepest chain is the sweep candidate after a scoring pass — `score_run()` (~4,8 KB of locals) →
  `calibrate_all()` → `camera_calibrate()` → `cal_step()` → a float `ESP_LOGI` — and needs
  ~8,2 KB; it only runs with `?passes=` > 1 once the first post-start sweep is due. An overflow
  trips the FreeRTOS canary: the master panics and reboots (`/status` `reset_reason` `PANIC`).
  `/status` `task_stack_free` is the least free stack this session — read it after adding locals
  or calls anywhere on that chain. `heap_int_*` / `heap_ps_*` (free, minimum, largest block) are
  the leak check: free must not fall from round to round.

## The full table
- **The full table**: every ranked or quarantined row a compaction merges is first copied to PSRAM with its
  R (`FULL_MAX` 250000 rows, ~13 MB; no per-camera values — Δn carries the agreement). Once
  the session is over, `/extremes` (Top-10, any column and direction, and Save's `?n=1000`)
  chooses from the full table plus the rows still in `results[]` — every ranked pass item of the
  session; `held` is that count. Only after the session: one request scans the whole table on
  the HTTP task. Scoring runs are not in it. When fewer than `UNLIM_RUNS_MAX` rows are left the
  session ends, so the table is never incomplete. RAM only, like `results[]`. The selection of a
  finished session is kept, so the page's repeat polls cost no scan. It is allocated at the
  session start in ten pieces; pieces that cannot be had shorten the table (the session then
  ends earlier) and the Log says by how much, none at all turns compaction off: every row stays in `results[]` and the session ends at `NUM_RUNS` 2000.
  Save writes the whole table (`elotto_all<n>_….csv`).
  The counter and round-base semantics after a compaction (`completed`/`runs_completed`,
  `round_base`/`round_item_base`) are subtle and documented at their definitions in `archive.h` and `sensor.h` —
  read them before touching anything that counts or indexes items.

## Scoring and pass
**Phase 0 — scoring.** It starts 2 s after the sweep before it (`SCORE_START_PAUSE_MS`, a visible
break for the operator). Each number 1..N is measured **`?passes=` times** (1..`SCORE_PASSES_MAX` 255, default 20;
0 = continuous, only with `?maxruns=0`), each pass one
`?srun=` window per number in a fresh Fisher–Yates order (never the same number back-to-back).
After each pass the number's ΣR is updated (skill `ranking-channels`); **the pool is the
numbers with the largest ΣR** when the whole scoring ends — in Eurojackpot both pools at once.
⛔ No other pool criterion, no direction: R alone ranks the pool, the compaction and the pass.
⚠ The pick compares the sum **per pass that added to it** — Σ/√n (`score_rank_val()`) — so a
number that lacks a pass is neither favoured nor penalised; with the same n everywhere that is the
order of the sums. The cell, the scoring table's sort and Save keep the bare sum. The scoring table
(`GET /extremes?score=1`, `RunResult` rows in their own buffer, never in `results[]`) is display
only — the pool is picked from the sum in `elotto_task()`. Until a pass has closed a
number's Σ is a dash and the rows stand in number order; the table runs at least 10 rows and down
to the last pool member. **The scoring key is the pass key** — `rank_span()` over the pass.
**Every single scoring measurement** is also ranked on its own R in `scorelog.c` (`SCORELOG_MAX` 150000, 28 B, PSRAM;
full = the smallest R makes room): `GET /extremes?meas=1[&n=1..100][&sort=&dir=]` (the best 100 per column and direction are kept while measuring, out of every measurement, no scan), all of them with `&from=` once the session is over.
⚠ Scoring has no `/loops` block; the scoring span **is** the block. Per-node centre over the
numbers each camera actually answered, then
the same product as the pass. σ is that span's own. Uncentred LSB ranks nodes.
`score_build_keys()` centres the span and publishes its σ; it does not build the key.
ΣR of every number (main and euro each their own record) is kept for every scoring
of the session until the next session start: `SCORE_SNAP_MAX` 128 earliest, PSRAM,
`GET /extremes?sums=1`. A scoring aborted before any pass closed stores nothing; one aborted
after closed passes stores those passes. Abort does not clear it. Save writes it.
⛔ Never repeat a target in place, in any form.

**Phase 2 — the pass.** One Fisher–Yates order over the whole space, each item measured once.
`PairAcc[i][j]` accumulates per-block-centred moments → full Pearson matrix + per-node σ in
`/status` (flagged if |r|·√n > 3). `close_block()` → `record_loop()` stores per-block offsets/σ and
camera health; `drift_add()` regresses the per-block mean on the block index → `drift_slope`,
`drift_t`; |t| > 3 flags real drift.

⛔ No observer gate. ⛔ No single-pass, no pool-confirmation gate — the machinery is deleted, not
disabled. `?unlimited=0` and `POST /pool` answer **400**.
`confirm=1` writes NVS form prefs only.

## Rounds
**Runs per round** `?maxruns=<n>` (default 100) sizes the pool of each round. The `results[]`-full
stop survives as backstop for a compaction that cannot allocate.

- **Pool sizing maximises COMBINATIONS MEASURED, nothing else**; the bonus preference is only the
  tie-break.
- **Results ACCUMULATE** — `results[]` is never cleared between rounds; every statistic runs on the
  union of all rounds.
- **Every round compact at the boundary**: the 1000 items with the **largest R** stay as rows
  (`rank_order()` in `archive.c`). A row with no R is never kept.
  Quarantined rows are not kept as rows — they go to the full table,
  flagged. The rest merges into moments — pass mean/σ/χ²
  stay exact. `n ≤ 1000` is a no-op, so a short session keeps every row. The Top-10
  (`GET /extremes`) chooses from this archive plus the open round while the session runs.
  ⚠ `compacted` non-zero in `/status`: `results[]` holds extremes plus survivors, not a sample —
  never compute a distribution from its rows.
- A truncated round draws a **random subset**; only the last round truncates.
- `/status`: `unlimited` (always true), `runs_cap`, `round`, `round_base`, `round_done`, `round_total`,
  `round_start_ms`. `completed` is session-wide, `total` the CURRENT round — ⚠ a progress bar must
  use `round_done/round_total`. `round_start_ms` stamps when MEASURING began (sweep and scoring
  excluded).
- `/status` publishes `pool_main`/`pool_euro` for the whole running session. ⛔ They are withdrawn
  at the ROUND BOUNDARY and before RUNNING, not at the scoring pass — deliberate (stale numbers
  would stand through the insertion and the opening sweep).
- **Sweeps and blocks.** Sweeps happen only at candidate points, never inside the
  pass block, so the sweep interval can be overrun by at most one pass. Every candidate sits on a centring
  boundary: every scoring PASS is its own centring span (`score_build_keys()` runs per pass), and
  the pass block is its own. No operating point ever moves underneath a mean being subtracted.
  ⚠ **The block length is `?maxruns=`**, so every round holds the same item count and the Z column
  compares. That part is at most `(n−1)/√n` in the block's n; the factors are not.
  (With `?maxruns=0` there is no pass and therefore no block at all.)
