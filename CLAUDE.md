# elotto – ESP32-P4 Project

**Rules live here.** Historical decisions and their justifications were deliberately removed:
this is an active research project — do not restore the old evidence log or re-import history from
git/GitHub, and do not treat superseded history as current rules. Work from the current code and
these rules; re-measure what you need.
**Keep docs terse and current.** Write only what something **is** and how to read it — no dated
“why”, no measured anecdotes, no change history. When a rule or number is superseded, **delete** it,
don’t annotate it. Git is the only archive.
**Module-local traps live as comments at the code site** —
this file keeps only what bites across files or from the operator's side.

Two markers, and only two:
**⚠** a trap that bites the next time you touch this ·
**⛔** decided, do not re-open.

## Purpose
Rank lottery **numbers** (scoring → pool) and **combinations** (the pass) from camera readout noise.
One key, the same function for both — Z\*, defined under **The ranking channels**. Scoring
**selects** the pool on that key; the pass **ranks** items on the same key.

**How the cameras stay usable.** One OV5647 **or** IMX219 per node — `esp_video` binds whichever chip
answers; `/status` `cam_sensor` names it. Frame-pair LSB — z is the camera bits. ⚠ **Never write an
OV5647's registers while the sensor streams** — it stalls the MIPI output without tripping `stalls`.
Formats, on-chip processing, buffer layout: `components/elotto_camera/CLAUDE.md`.
⚠ An IMX219 measures no `px` and no `zero_diff` (both read 0) and nothing gates on light — the
enclosures are dark by decision; only `/linearity` measures `px`.

## Concept
Ten-node ESP32-P4 array (`MAX_NODES` 10; per-node masks are `node_mask_t` = `uint16_t`, so 16 is the type ceiling). The master scores lottery numbers via GCP methodology; up to nine slaves
measure the same window in parallel, triggered by one UDP broadcast (port 5000). Slaves are
discovered by broadcast at every session start — no IP table, no node count configured. Combined
z = **Σ z_node / √k** over the k nodes that answered *that* run, so a missing reply costs that
run's gain, not the session.

**Entropy source** (user decision): **every node runs in total DARKNESS** and its entropy is the
sensor's own readout noise — pixel transistor thermal and trap noise, column/ADC chain — at maximum
analog gain. ⚠ A dark OV5647 needs RAW10: on RAW8 its readout noise spans too few steps and the LSB
is biased and over-dispersed. One camera per node, never shared.
Non-overlapping frame pairs, diff = f[2k+1]−f[2k] per pixel (cancels FPN exactly), LSB packed.
⛔ LSB bits as measured, the dark IMX219 and the OV5647 included — the higher diff bits are biased or sign-dominated (`GET /camtest?bitscan=<s>`). Fisher–Yates uses an xorshift32 seeded from the camera; it never enters a z.

**The ×√n gain is NOT established** — it assumes node independence. Judge a session on per-block
combined σ **and** the full pairwise matrix, never on `pair_r` alone: **σ, not correlation, is
where this array fails** (measured: σ 1,378 with every pairwise |r| ≤ 0,024).

Modes: Eurojackpot (5 of 50 + 2 of 12, 7920 combinations) and 6 of 49 (5005).
`?mode=` is `0` for Eurojackpot (the default) and `1` for 6 of 49; anything else answers **400**.

---

## v3 — rounds until Abort or 72 h
**This file is the contract, as rounds.** A round scores every number, keeps as many of
the best as fit `?maxruns=` (default 100), measures that space once in a Fisher–Yates order,
then scores again. Ends on **Abort**, after `SESSION_MAX_MS` 72 h of session time (pauses
excluded), or when the full table is full — the last two end as `done` with the reason in
`/status` `fault` and in the Log, the open block centred like an abort. Inside a round each combination is measured exactly once;
across rounds a combination can recur — identity is **(round, index)**.

- **No loops, no Runs cap, no ranking modes.** `/start` is a **whitelist** (unknown key → **400**,
  out-of-range value → **400**, no fallback), and ⚠ a refused /start changes nothing. Every key, range
  and default — `?run=`/`?srun=` 0,2–22 s, `?gap=`, `?maxruns=` 0 or 10..400 (`?maxruns=0` =
  scoring-only), `?passes=0` (continuous, only with `?maxruns=0`), `?cal=`: skill `start-params`.
  `NUM_RUNS` 1400 caps `results[]`; a round is sized to `?maxruns=` and never truncated.
- **`results[]` is in MEASUREMENT order** (`.index` = combination id, `.block` stamped), so the
  prefix is always complete: aborts need no compaction. ⚠ RAM only — a master reboot or the
  next session start ends it; Save (see UI) writes it out while it is still in RAM.
- **Blocks are the statistics unit, and ONE BLOCK IS ONE ROUND**. The round boundary is the
  only block boundary: the pass parks there → `/loops` row, drift point, pairwise close, block
  centring, then a sweep candidate before the next round scores (when a sweep runs: **Camera
  calibration**). `?calint=` answers **400**.
  ⚠ **A sweep is not a block boundary**, and no operating point ever moves underneath a mean being
  subtracted (`main/CLAUDE.md` **Rounds**).
- Pause stops the clock; Abort publishes the measured prefix.

### Phases and rounds
How each works in full — the pool pick, Σ Z\* records, pool sizing, compaction, `/status` round fields:
`main/CLAUDE.md` **Scoring and pass**, **Rounds**, **The full table**. Read it before touching
`sensor.c`, `pool.c` or `archive.c`, or interpreting those figures.

- **Phase 0 — scoring.** Each number is measured `?passes=` times (default 20), one `?srun=` window
  per number and pass in a fresh Fisher–Yates order. The **pool** is the numbers with the largest
  Σ Z\*, compared per pass that added to it (Σ/√n), sized to the most combinations that fit `?maxruns=`.
  ⛔ No other pool criterion, no direction: Z\* alone ranks the pool, the compaction and the pass.
  ⛔ Never repeat a target in place, in any form.
- **Phase 2 — the pass.** One Fisher–Yates order over the whole space, each item measured once.
  ⛔ No observer gate. ⛔ No single-pass, no pool-confirmation gate — the machinery is deleted, not
  disabled.
- **Results accumulate** across rounds; every statistic runs on the union of all rounds. At each
  round boundary the 1000 items with the largest Z\* stay as rows, the rest merges into exact moments
  and the full table. ⚠ `compacted` non-zero in `/status`: `results[]` holds extremes plus survivors,
  not a sample — never compute a distribution from its rows.
- ⚠ `/status` `completed` is session-wide, `total` the CURRENT round: a progress bar must use
  `round_done/round_total`.
- **Fixed numbers** `?fix=`: skill `start-params`. **Runs per round** preview: skill `ui`.

---

## The ranking channels
One ranking key, `zstar_of()` in `stats.c`, used by the scoring pass and by `rank_key()`:

Z\* = √max(0, (γ·Z/σ_z)² + (ζ·max(0,Disp))² + (ε·Ser)² + (β·min(0,Mau))² + (η·max(0,Byt))² ± (α·z_Δ)² ± (κ·Sync)²),  ± = the sign of z_Δ / Sync

γ α β ε ζ η κ are `?kz=` `?kdn=` `?kmau=` `?kser=` `?kdisp=` `?kbyt=` `?ksync=`, each 0..1; 0 leaves
that channel out; default γ = 1, the rest 0, so Z\* = |Z/σ_z|. Every channel is in σ of its own block;
z_Δ is the node agreement Δn as a z, ±5 at most. **Z\* ≥ 0**; a missing channel adds nothing.
Definitions of the columns and of σ_z, the scoring sum, scales and their bounds, worked examples, wire tags:
skill `ranking-channels` — read it before touching the key, a column or a scale, or interpreting a table.

⛔ **Unusual means the cameras saw something TOGETHER.** z_Δ > 0 (they agreed) and Sync > 0 (they
moved together) raise Z\*; z_Δ < 0 and Sync < 0 subtract their square and lower it, down to 0. Mau, Disp
and Byt count only their low-entropy side; Z and Ser count either sign.
⛔ **Nothing truncates an extreme item** — no cap, no clip; only z_Δ stops at 5.
⚠ Z is divided by the σ of **that item's block**, frozen at close; there is **no** session-wide σ, and a
key with no block σ is 0, never a fallback.
⚠ Uncentred z ranks NODES, not items — a live table is meaningless before the first block closes.

## Stored z is RAW; ranking is block-centred
- **`z_score` is the raw combined Stouffer z and is never rewritten.** It stays beside `z_ctr` in
  `results[]` for the session.
- **`z_ctr` is what every statistic and ranking runs on.** At block close `center_block()` subtracts
  each node's block mean, divides each node by ITS OWN σ over that block and recombines
  (`have_mask`, k unchanged) — every node carries the same weight and the combine has unit variance
  whichever nodes answered; (z − mean)/σ of 1,0 1,0 1,0 −2,0 over four nodes is +0,50. ⚠ A node
  with fewer than three values in that block (scoring: that pass) has no σ and stays out of the
  recombine; with no σ at all the combine is centred only, with no mean either it is the raw one. Single
  accessor `rank_z()`. An open block is
  centred provisionally from `PASS_OPEN_MIN_N` 4 items on; below that `z_ctr` is the raw value.

⚠ **Centring removes any real effect CONSTANT across a whole block.** Pre-registration decision:
what remains visible is an effect varying **between items inside a block**.

### UI
Page details (parameter line, stat cards, Top-10, Save files, jump board, soft-down origins,
start-form memory): skill `ui`.
- ⚠ `/extremes` ranks every held row on the master's HTTP task, which shares the consumer core:
  poll it no faster than every **5 s**, a header click at most once per second.
- ⛔ **The camera-sigma jump board is a SUSPICION list, not a ranking** — the top row is the
  measurement whose z deserves the LEAST trust. It excludes nothing.
- ⚠ **The start form's memory changes no API default**: only a start with `confirm=1` writes it (NVS),
  and an omitted parameter still resolves to the compiled-in value.

---

## ⛔ A session is a closed unit
Everything is judged **inside one session**: its blocks, its pairwise matrix, its tables. Sessions
are never compared, pooled or merged. Save writes the files of the session still in RAM; a reboot
or the next start drops them. Parameters, firmware and instrument may change freely between
sessions; what must hold is that they do not change **within** one.

---

## Pass-level health and node health
Read `pass_mean`/`pass_sigma`/`pass_chi2`, `drift_t` and the pairwise matrix before any table.
LSB σ is **not** 1 — judge the measured number, do not expect the unit-sigma null.
**The software publishes the numbers and draws no verdict from them.**
Thresholds, clearing, quarantine, reset reasons: skill `node-health` — read it before touching that
code or explaining a tripped, dropped or rebooted node.
- **Soft-down** takes a node whose block σ is too loud against its peers out of the combine; it
  returns after four clean blocks. **σ is the only trip criterion**, never |mean|.
- **Quarantined** blocks stay in `results[]` but out of every ranking and statistic.
- **A node whose camera stalls is REPORTED, DROPPED and REBOOTED**; it rejoins the *next* session.
  ⚠ **The master never reboots itself** — that would destroy `/loops` and the operator's results.
- A run that dies part-way produces **no z at all** — archived VOID (`k=0`), never ranked, never
  normalised short.

---

## Windows
The "Now:" card, `/focus` and `/pause`: skill `ui`. The session is always unattended.
- **Every window starts on fresh bits** (`onset_settle()`, all nodes flush in parallel on `M`;
  the first pair after `M` is discarded unextracted).
  ⚠ A flush that does not finish **voids the run** (`flush_timeouts`); `NODE_FLUSH_LIMIT` 3 in a row on one
  node are a camera fault: dropped and rebooted like a stall, the master only dropped.

---

## Camera calibration (per BLOCK)
At session start and at candidate points between blocks, on an interval of 15 min … 2 h, the master
broadcasts `K<budget_ms>,<segs>` and every node sweeps its exposure ladder, keeping the rung with the
**lowest `raw_sigma` among candidates that clear the gates**; the incumbent stays unless a challenger
beats it by 3 SE. Schedule, budget, keep margin, `/calibrate` and the `cam_*` readout traps: skill
`calibration`.
**An IMX219 does not ladder**: exposure fixed at 1600 lines, the sweep is a health check that never
moves the rung. Gates: `components/elotto_camera/CLAUDE.md` — read it before interpreting `/calibrate`.

⛔ **The bias gates nothing and selects nothing**. It is non-stationary per node on a
timescale of minutes, only the SHAPE across a ladder is stable, and the centring subtracts it
anyway. It stays measured and published. ⛔ Do not fit an absolute bias bar — one certified-empty a
healthy node.
⛔ **The sweep ladders the EXPOSURE only**; the gain stays at the sensor's maximum analog gain for
the life of the board — `CONFIG_ELOTTO_CAM_REG_GAIN` 1023, clamped to the chip's ceiling
(`cam_gain_max()`: IMX219 232, OV5647 1023). An IMX219 reading 232 is this rule, not a violation.
- ⚠ **Any sweep that moves any node's exposure is followed by a 60 s settle pause of the whole
  array** (`CAL_SETTLE_AFTER_MS`), nothing measured — a fresh rung trips soft-down on its own.

---

## The per-window log — `GET /camlog` 
**Every node keeps its own** ring of 512 windows (~25 min) — the only place a disturbance can
still be located in time. ⚠ Pull it inside the session, per node; align by `tag`, never by
timestamps. Fields, ring and `rec` record: skill `camlog` — read it before interpreting a reply.

## ⚠ A session LOCKS every node's sensor 
`/expose`, `/linearity` and `/camtest` answer **409 for the whole session**, on slaves as well as
the master. The slave has no session state of its own and derives one from the master's traffic:
`M`/`K` latch it (and the end of a sweep re-stamps it), `A` releases it, 120 s of silence
releases it — ⚠ `SESSION_IDLE_MS` must stay above the 60 s settle pause, which sends nothing.
- ⚠ **OTA uses the same session predicate**: `/update`, `/boot` and `/reboot` (these two not with `?force=1`) answer 409 for the whole session on every
  node (slave: `slave_busy()`, master: `session_running()`). "Abort, then flash" works because `A`
  releases the slave latch.
- ⚠ **The idle release is a deliberate hole**: a long parked phase leaves the latch to expire
  under it. It is kept because without it a master crash would leave every slave locked until
  someone rebooted it.

- ⚠ The same three endpoints refuse a foreign web page (403): allowed are the node itself, a page
  from a numeric address in the node's /24 (the master's `/diag` posts `/expose` to the slaves) and
  a local file (`tools/tune.html`). Opened by host name, the master's page cannot set a slave.

## Darkness — standing rules
Every enclosure is **totally dark, LEDs off**; the entropy is readout noise. A light leak shows as
`mean_px` rising — on any node `GET /linearity` (mean_px
across exp 32/64/128/256, entry exposure restored, 409 during a session) shows `mean_px` growing
with the exposure.
- ⛔ **All nodes on PoE, permanently** (user decision).

---

## Project structure
Modules: `docs/ARCHITECTURE.md`; one file per concern in `main/`.
⚠ Calls go downwards only: web → sensor → archive → pool → stats (a rule, not enforced; lower modules read `g_cfg`, `g_run` and `g_net` directly). Every reader of `results[]` on the HTTP task goes
through `archive.h`, which takes the archive lock.
⚠ Published state is one global per owner, declared in the owner's header; only the owner writes it (except `sensor.c`, which writes the node health fields in `g_net`): `g_cfg` (the
`/start` parameters), `g_ctl` (state, phase, abort, pause, fault — the only one with several writers), `g_run`,
`g_blocks` in `sensor.h` · `g_arch` `archive.h` · `g_pool` `pool.h` · `g_net` `nodes.h` · `g_focus` `focus.h` · `g_eth` `eth.h`.
A per-session field is cleared in its owner's `*_session_begin()`. ⚠ No initialiser on `g_arch`: one would put the
whole 67 KB `results[]` into the firmware image.
File-local traps live next to the code: `main/CLAUDE.md` (webserver sockets, `/diagjson`,
`/expose`, PSRAM, task priority and core) and `components/*/CLAUDE.md`.
⛔ Polling the master during a measuring pass costs measurement — the HTTP task shares the consumer
core. Watch a running session on the SLAVES.
⚠ **Task priority and task CORE are load-bearing** for every task in the measuring path — read
`main/CLAUDE.md` **Resources** before creating or moving one.

All three components are **shared**: the slave repo pulls them via
`EXTRA_COMPONENT_DIRS=../elotto/components`; ota_firmware points at the single elotto_ota directory
(IDF compiles every component it discovers — `components/` would drag the camera into the recovery
image). ⚠ The repos must stay siblings on disk; build, flash and commit them together.

### Wire protocol
Commands, replies and UDP loss handling: **[components/elotto_link/CLAUDE.md](components/elotto_link/CLAUDE.md)**
(loaded when working there; read it before touching the link code in `nodes.c`).

---

## Nodes
Ten boards, all IMX219: master 192.168.178.100 and slave0…slave8. IP/MAC/COM table: skill `flash`.
**Say master/slave0…slave8, never the IP ending.**
⚠ **Two silicon revisions**: slave4 … slave8 are ESP32-P4 rev v3.2, every other node rev v1.3. Support for <3.0 and
≥3.0 is mutually exclusive, so the rev v3.2 boards run their own updater and slave images (`build_rev3`).
⚠ Discovery stops at `MAX_SLAVES` (`MAX_NODES` − 1 = 9); a further answering slave is silently ignored.
⚠ The master's UDP receive mailbox (`CONFIG_LWIP_UDP_RECVMBOX_SIZE`, `sdkconfig.defaults`) must hold
2 × `MAX_SLAVES` replies (a build-time assert in `nodes.c`); raise both together.
⚠ **Node order is DISCOVERY order**, not the slave number, and changes between sessions — the IP
per row (`/status` `nodes[]`, `/diagjson?all=1`) is what names a board; never map by position.

### Extraction — where the rate stands
Extractor rates, the cache autoload, frame quantisation and the extractor rules live in
**[components/elotto_camera/CLAUDE.md](components/elotto_camera/CLAUDE.md)** (loaded when working
there). ⛔ Never change the live extractor without `/camtest` `r10_equal` + `r10l_equal` (RAW10) / `equal` (RAW8)
true on the target.
⚠ Three different Mbit/s figures (production, consumption, used) and the `focus_win_ms`-doubles
signature: `components/elotto_camera/CLAUDE.md` **Rates**.

---

## Build, Flash, Monitor
**Host tests** — `python tools/hosttest/run.py` checks `stats.c`, the block centring, the pool sizes and `start_params.c` on the PC (needs
clang with the MSVC build tools). Run it after touching them.
**Hardware tests** — `python tools/hwtest/run.py --master 192.168.178.100` tests the running array over HTTP (`--only`, `--save`/`--compare`
two firmwares, `--source <LAN ip>` when a VPN takes the route). ⚠ It starts sessions and drops the results in RAM; it refuses while one runs.

**Build** — always through `build.ps1`, which sets the environment and forwards its arguments.
Shell state does not survive between tool calls, and the script must use the **VS Code
extension's** venv (`C:\Espressif\tools\python\v6.0.1\venv`), not `export.ps1`'s, or the build dir
gets pinned to the wrong interpreter and fails with "run 'idf.py fullclean'".

```powershell
.\build.ps1 build                        # master
.\build.ps1 -C ota_firmware build        # updater  (-C selects another project)
.\build.ps1 -C ../elotto_slave build     # slave
```

- `POST /start` returns **409** while a session runs. Abort first.
- ⚠ **Never OTA-flash while a session is running without asking the operator first.**
  Check `/status` `state` — if `running` (or not clearly idle/done/aborted), **ask** before
  aborting or flashing. Do not silently abort a live measurement to push firmware.
- ⚠ **After every OTA, poll `fw_sha` in `/status` until it CHANGES**.
  ⚠ "All nodes run the same code" is a policy, not a fact — `fw_sha` per node is in
  `/diagjson?all=1`.
- Flash commands, boot slots, a node that refuses port 80, USB recovery: skill `flash`.

## Rules
- ⚠ **Never edit sdkconfig manually.** Edit `sdkconfig.defaults`, delete `sdkconfig`, let the build
  regenerate it, verify the diff. Every project has a `sdkconfig.defaults` and sets `IDF_TARGET` in
  its CMakeLists — without both, a regenerate loses settings or fails.
- Target is always esp32p4.
- ⚠ The slave's `sdkconfig.defaults` must keep `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y` **before**
  `ESP32P4_REV_MIN_0=y` — without it the build silently targets rev v3.1 and refuses to boot on
  the v1.3 boards. The rev v3 variant flips exactly this in `sdkconfig.defaults.rev3`.
- Firmware is delivered **over OTA only** in normal workflow.

---

For people: `README.md` and `docs/ARCHITECTURE.md` (data flow, modules, HTTP API). ⚠ Keep them in step with the code; the rules are here.
