# Architecture

How the array turns camera noise into a ranked table, which module does what, and the HTTP API.
Rules for changing the code are in [`CLAUDE.md`](../CLAUDE.md); the wire protocol is in the
[slave README](https://github.com/hpheuer/elotto_slave#protocol-ascii-over-udp-the-slave-only-ever-answers).

## From the camera to the table

```mermaid
flowchart LR
  subgraph node["every node, master included"]
    cam["camera in the dark<br/>IMX219 / OV5647"] --> pair["frame pair<br/>f2 − f1 per pixel"]
    pair --> lsb["lowest bit<br/>of each difference"]
    lsb --> ring["bit ring"]
    ring --> win["one window:<br/>z + window statistics"]
  end
  win -- "UDP reply" --> comb["master combines<br/>Σz / √k"]
  comb --> key["R of this window"]
  key --> pool["scoring:<br/>pick the pool"]
  key --> table["pass:<br/>rank combinations"]
```

1. **Bits.** Two consecutive frames are subtracted pixel by pixel, which cancels the fixed pattern
   of the sensor. The lowest bit of each difference is kept: on a dark IMX219
   bit 1 is already slightly biased and the bits above it mostly repeat the sign. Frame pairs never overlap.
2. **Window.** The master broadcasts one UDP datagram. Every node drops its old bits and measures the
   same number of 224-bit segments. The ones-count gives a binomial z. The same bits also give the
   window statistics below.
3. **Combine.** The master adds the z of the k nodes that answered and divides by √k. A missing reply
   costs that window some gain, not the session. With fewer than half of the active nodes the window
   is void.
4. **Rank.** Every single measurement gets its own key, R, from its own window alone. Combinations and scoring measurements are ranked
   separately; a number's place in the pool comes from the sum of its R.

## The ranking key

R = Σ_c w_c·q_c / √(Σ w_c²), with **Q = (1−λ)·Σa² + λ·(Σa)²** mapped to N(0,1) under chance (`q_c`)

u is one camera's value in units of chance: mean 0 and σ 1 for pure noise. No other measurement enters, so R is final
when the window ends. The master checks every camera's session mean and σ against 0 and 1 (and combined Sync) and reports one that is off.
For two-sided channels (`Z`, `Disp`) `a = u` and Q is mapped to N(0,1) via the exact Barndorff-Nielsen saddlepoint `r*`;
for one-sided channels (`Ser`, `Mau`, `Byt`) `a = max(0, ±u)` per camera and Q is mapped via moment-matched Gamma Wilson–Hilferty,
removing the right skew so channels and varying node counts `k` compare on one scale.
Σa² says how unusual the cameras are one by one; (Σa)² grows only when they deviate the same way, and λ (`lam`, default 0.5) weighs it.
With ten cameras and λ = 0.5 (two-sided): all at +1 gives q = +2.79, one camera alone at 3.16 gives +0.43, five at +1 and five at −1
give −0.59. R is signed: 0 is an ordinary measurement.

| column | what it measures | counts | weight |
|---|---|---|---|
| Z | ones against zeros | both signs | `kz` |
| Disp | window-exact mini-run σ (3200-bit pieces, Wilson–Hilferty z): bursts (`+`) or overly even (`−`) | both signs | `kdisp` |
| Ser | lag-1..4 serial structure (non-cancelling χ²₄, Wilson–Hilferty z) | only + | `kser` |
| Mau | compressibility (Maurer's universal test, bias-conditioned on the window's `p`) | only − | `kmau` |
| Byt | uneven byte frequencies against `p^w·q^(8−w)` | only + | `kbyt` |
| Sync | cameras moving together across 10 time slots inside the window (windows ≥ 0.5 s) | with its sign | `ksync` |

Weights run from 0 to 1, default 1; 0 leaves the channel out. Sync is already one value for all cameras and enters as
its saddlepoint `r*` z. Δn in the tables shows how far the cameras were apart (pooled across the five channels); it is display only.

## A session

```mermaid
stateDiagram-v2
  [*] --> Discover: POST /start
  Discover --> Sweep: slaves answered
  Sweep --> Scoring: cameras checked
  Scoring --> Pass: pool picked
  Pass --> Close: every combination measured once
  Close --> Pass: next measuring pass (mpasses)
  Close --> Sweep: next round (sweeps at most every 15 min)
  Scoring --> [*]: Abort or 72 h
  Pass --> [*]: Abort or 72 h
```

- **Scoring** measures every number `passes` times in random order. The numbers with the largest
  sums form the pool.
- **The pass** measures every combination of the pool `mpasses` times (default 1; `0` = continuous),
  each pass in a fresh random order (never back-to-back at the pass boundary). Every single measurement
  enters `results[]` and the full table; when `mpasses` ≠ 1, `ΣR` also accumulates per combination
  (ranked on `ΣR/√n`, quarantined passes rolled back).
- **Closing the block** (one measuring pass is one block) takes a node that is too loud out of the combine
  (*soft-down*) and records its three most extreme items (*Soft-down origins*). Pass sums carry over across
  passes until more than half of the live nodes reach 20 windows (or are checked at the end of the round if
  at least two nodes reached 20; a sweep between passes drops open sums). The end of a scoring
  pass checks the same (from 40 windows on, carrying bonus passes over) and records the three most
  extreme scoring numbers on the initial trip. Pass blocks and scoring trips keep separate 6-slot
  origin quotas.
- **Drift and the pairwise matrix** run on every window of the session, scoring and pass alike.
- **Compaction** keeps the 1000 best rows in internal RAM and moves the rest to PSRAM.
- Results live in RAM only. *Save* on the page downloads them as one ZIP; the next start or a reboot
  drops them.

## Modules

```mermaid
flowchart TD
  web["web*.c, www/<br/>pages and HTTP"] --> sensor["sensor.c<br/>the session"]
  sensor --> archive["archive.c<br/>rows, ranking"]
  sensor --> nodes["nodes.c<br/>the slaves"]
  sensor --> focus["focus.c<br/>display, pause, log"]
  archive --> pool["pool.c<br/>scoring sums, pool"]
  pool --> stats["stats.c<br/>pure statistics"]
  sensor --> diag["diag.c<br/>independence, drift"]
  sensor --> softdown["softdown.c<br/>loud cameras out"]
  softdown --> archive
  softdown --> nodes
  diag --> stats
  sensor --> scorelog["scorelog.c<br/>scoring measurements"]
  sensor --> camera["elotto_camera"]
  sensor --> gcp["elotto_gcp"]
  nodes --> link["elotto_link"]
  web --> ota["elotto_ota"]
```

Calls go downwards only; this is a convention, and lower modules read the published state (`g_cfg`, `g_run`, `g_net`) directly. The `elotto_*` components are shared with the slave firmware.

| component | task |
|---|---|
| `elotto_camera` | driver, bit extraction, exposure sweep, per-window log |
| `elotto_gcp` | z and the window statistics |
| `elotto_link` | UDP frames, window length, time slots |
| `elotto_ota` | update over HTTP, boot slots, recovery |

**State.** Each module publishes one global block and is the only one to write it: `g_cfg`, `g_run`,
`g_blocks` (session), `g_diag` (diagnostics), `g_arch` (rows), `g_pool`, `g_net` (nodes), `g_focus`, `g_eth`. Only `g_ctl`
(state, phase, abort, pause, fault) has several writers. The HTTP task reads them all.

**Cores.** Bit extraction runs on one core, the session and the web server on the other. Both tasks
are pinned and their priorities matter: without that, the measuring rate halves.

## When something fails

| event | reaction |
|---|---|
| reply lost | the master asks again with the same sequence number; the node repeats its answer |
| command lost | the node says so and that window is void for it; a late window would not be the same one |
| a node loses three windows in a row, by either | it leaves the session and returns with the next one |
| fewer than half of the active nodes in a window | the window is void: not ranked, in no sum |
| camera stops | node reported, dropped and rebooted; it returns with the next session |
| fewer than two nodes left | the session aborts with the reason in `fault` |
| node too loud in a block or scoring check | out of the combine until four consecutive clean checks of either kind; pass-block trips quarantine the rows of every block in that check; both record their 3 furthest measurements under *Soft-down origins* (separate 6-slot quotas) |
| impossible Maurer value (`|Mau| ≥ 1000`) | session aborts, node named in `fault`, window void (indicates memory corruption on that node) |
| firmware unreachable after an update | it never marks itself valid, so the next boot goes back |
| three short boots in a row | the node boots the recovery updater |

## HTTP API

`400` is a refused value, `403` a foreign web page, `409` not possible while a session runs.

### Master

| endpoint | |
|---|---|
| `GET /`, `GET /diag` | the two pages |
| `POST /start?…` | start a session, parameters below |
| `POST /abort` | end it; the measured part stays readable |
| `POST /pause?on=1`, `?on=0` | hold between two windows, continue |
| `GET /status` | state, progress, pass statistics, nodes, parameters, soft-down origins (`trips`), camera-jump top-10 (`wsig`) |
| `GET /extremes` | Top-10; `?sort=key\|z\|disp\|nsd\|ser\|mau\|byt\|sync`, `&dir=high\|low`, `?n=1000` |
| `GET /extremes?score=1`, `?sums=1` | the scoring table; the sums of every scoring |
| `GET /extremes?meas=1`, `&n=100`, `&sort=`, `&dir=`, `&from=0` | single scoring measurements ranked on R or another column; all of them page by page after the session |
| `GET /extremes?combos=1`, `&n=100`, `&sort=score\|sum\|z\|max`, `&dir=`, `&from=0` | combination sums (`ΣR/√n`, `ΣR`, `ΣZ/√n`, `max R`) across Measuring passes (`mpasses` ≠ 1); all of them page by page after the session |
| `GET /extremes?jumps=1` | largest jumps of a camera's σ: a list of suspects, not a ranking |
| `GET /extremes?full=1&from=0` | every item, page by page, after the session |
| `GET /loops`, `?ev=1` | one row per block; the event log |
| `GET /focus` | what is being measured now |
| `GET /diagjson`, `?all=1` | camera health of the master, of all nodes |
| `POST /probe` | look for slaves |

⚠ Polling the master during a session costs measuring time.

### Every node

| endpoint | |
|---|---|
| `GET /camlog` | the last 512 windows of this node |
| `GET /calibrate` | the last sweep |
| `GET /camtest` | self-test of the bit extraction; `?bitscan=<s>` analyses the higher bits |
| `GET /linearity` | brightness over exposure: rising values mean a light leak |
| `POST /expose?exp=<lines>&gain=<0..1023>` | set exposure and/or analog gain (clamped to chip max) until the next sweep |
| `GET /otainfo` | version, checksum and slot of the firmware |
| `POST /update` | write a new image to the other slot and reboot; `?slot=next\|0\|1`, never factory |
| `POST /boot?slot=0\|1\|factory`, `POST /reboot` | choose the next slot (`slot` required); reboot |

`/camtest`, `/linearity`, `/expose`, `/update`, `/boot` and `/reboot` answer `409` for the whole session, on
the slaves too. `/boot` and `/reboot` take `force=1` for a session that hangs.

### Parameters of `/start`

An unknown key or a value out of range answers `400` and changes nothing.

| key | range | default | |
|---|---|---|---|
| `mode` | 0, 1 | 0 | 0 Eurojackpot, 1 = 6 of 49 |
| `run` | 0.2 to 90 s | 5 | window per combination |
| `srun` | 0.2 to 90 s | `run` | window per number |
| `gap` or `gappct` | 0 to 2 s, 0 to 100 % | 40 % | pause between windows (capped at 2 s); not both |
| `maxruns` | 0, 1 to 1000 | 100 | combinations per round; 0 = scoring only |
| `passes` | 1 to 255 | 20 | scoring passes; 0 = endless, only with `maxruns=0` |
| `mpasses` | 1 to 255 | 1 | measuring passes per round; 0 = endless on the first round's pool, only with `maxruns >= 1` |
| `fix` | 0, 2 to 5 (6 of 49: 3 to 6) | 0 | best numbers that are in every combination |
| `kz` `kmau` `kser` `kdisp` `kbyt` `ksync` | 0 to 1 | 1 | weights of the channels, not all 0 |
| `lam` | 0 to 1 | 0.5 | λ, how much agreement of the cameras counts |
| `cal` | 0 to 120000 ms | 10000 | time limit of a sweep; 0 = none |

```
curl -X POST "http://<master>/start?mode=1&run=1&maxruns=50&passes=5"
curl http://<master>/status
```
