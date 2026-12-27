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
  comb --> block["block closes:<br/>centre, scale by σ"]
  block --> key["Z*"]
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
   costs that window some gain, not the session.
4. **Block.** One round is one block. When it closes, each node's block mean is subtracted and each
   node is divided by its own σ, so a camera with an offset or a wide spread does not decide the table.
5. **Rank.** Every number and every combination gets one key, Z\*.

## The ranking key

Z\* = √max(0, (γ·Z/σ_z)² + (ζ·max(0, Disp))² + (ε·Ser)² + (β·min(0, Mau))² + (η·max(0, Byt))² ± (α·z_Δ)² ± (κ·Sync)²)

± is the sign of z_Δ or Sync: cameras that agree or move together raise Z\*, cameras that contradict
each other lower it.

| column | what it measures | counts | weight |
|---|---|---|---|
| Z | ones against zeros | both signs | γ `kz`, default 1 |
| Disp | how much the rate of ones wandered inside the window | only + | ζ `kdisp` |
| Ser | neighbouring bits repeating (lags 1 to 4) | both signs | ε `kser` |
| Mau | compressibility (Maurer's universal test) | only − | β `kmau` |
| Byt | uneven byte frequencies | only + | η `kbyt` |
| z_Δ | agreement of the nodes over the five columns above, shown as Δn | with its sign | α `kdn` |
| Sync | cameras moving together inside the window | with its sign | κ `ksync` |

Weights run from 0 to 1. All except `kz` default to 0, which leaves the channel out.

## A session

```mermaid
stateDiagram-v2
  [*] --> Discover: POST /start
  Discover --> Sweep: slaves answered
  Sweep --> Scoring: cameras checked
  Scoring --> Pass: pool picked
  Pass --> Close: every combination measured once
  Close --> Sweep: next round (sweeps at most every 15 min)
  Scoring --> [*]: Abort or 72 h
  Pass --> [*]: Abort or 72 h
```

- **Scoring** measures every number `passes` times in random order. The numbers with the largest
  sums form the pool.
- **The pass** measures every combination of the pool once, in random order.
- **Closing the block** centres it, updates drift and the pairwise matrix, and takes a node that is
  too loud out of the combine (*soft-down*).
- **Compaction** keeps the 1000 best rows in internal RAM and moves the rest to PSRAM.
- Results live in RAM only. *Save* on the page downloads them as one ZIP; the next start or a reboot
  drops them.

## Modules

```mermaid
flowchart TD
  web["web*.c, www/<br/>pages and HTTP"] --> sensor["sensor.c<br/>the session"]
  sensor --> archive["archive.c<br/>rows, centring, ranking"]
  sensor --> nodes["nodes.c<br/>the slaves"]
  sensor --> focus["focus.c<br/>display, pause, log"]
  archive --> pool["pool.c<br/>scoring sums, pool"]
  pool --> stats["stats.c<br/>pure statistics"]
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
`g_blocks` (session), `g_arch` (rows), `g_pool`, `g_net` (nodes), `g_focus`, `g_eth`. Only `g_ctl`
(state, phase, abort, pause, fault) has several writers. The HTTP task reads them all.

**Cores.** Bit extraction runs on one core, the session and the web server on the other. Both tasks
are pinned and their priorities matter: without that, the measuring rate halves.

## When something fails

| event | reaction |
|---|---|
| reply lost | the master asks again with the same sequence number; the node repeats its answer |
| command lost | the node says so and that window is void for it; a late window would not be the same one |
| camera stops | node reported, dropped and rebooted; it returns with the next session |
| fewer than two nodes left | the session aborts with the reason in `fault` |
| node too loud in a block | out of the combine until four clean blocks; affected rows are flagged |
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
| `GET /status` | state, progress, pass statistics, nodes, parameters |
| `GET /extremes` | Top-10; `?sort=key\|z\|disp\|nsd\|ser\|mau\|byt\|sync`, `&dir=high\|low`, `?n=1000` |
| `GET /extremes?score=1`, `?sums=1` | the scoring table; the sums of every scoring |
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
| `POST /expose?exp=<lines>` | set the exposure until the next sweep |
| `GET /otainfo` | version, checksum and slot of the firmware |
| `POST /update` | write a new image to the other slot and reboot |
| `POST /boot?slot=0\|1\|factory`, `POST /reboot` | choose the next slot; reboot |

`/camtest`, `/linearity`, `/expose`, `/update`, `/boot` and `/reboot` answer `409` for the whole session, on
the slaves too. `/boot` and `/reboot` take `force=1` for a session that hangs.

### Parameters of `/start`

An unknown key or a value out of range answers `400` and changes nothing.

| key | range | default | |
|---|---|---|---|
| `mode` | 0, 1 | 0 | 0 Eurojackpot, 1 = 6 of 49 |
| `run` | 0.2 to 22 s | 5 | window per combination |
| `srun` | 0.2 to 22 s | `run` | window per number |
| `gap` or `gappct` | 0 to 10 s, 0 to 100 % | 40 % | pause between windows; not both |
| `maxruns` | 0, 10 to 400 | 100 | combinations per round; 0 = scoring only |
| `passes` | 1 to 100 | 20 | scoring passes; 0 = endless, only with `maxruns=0` |
| `fix` | 0, 2 to 5 (6 of 49: 3 to 6) | 0 | best numbers that are in every combination |
| `kz` `kdn` `kmau` `kser` `kdisp` `kbyt` `ksync` | 0 to 1 | 1, others 0 | weights of the channels |
| `cal` | 0 to 120000 ms | 10000 | time limit of a sweep; 0 = none |

```
curl -X POST "http://<master>/start?mode=1&run=1&maxruns=50&passes=5"
curl http://<master>/status
```
