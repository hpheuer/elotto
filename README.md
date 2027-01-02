# E-Lotto — GCP Analysis on ESP32-P4

[![CI](https://github.com/hpheuer/elotto/actions/workflows/ci.yml/badge.svg)](https://github.com/hpheuer/elotto/actions/workflows/ci.yml)

Ten ESP32-P4 boards, each with a camera in total darkness, measure the cameras' readout noise together
and rank Eurojackpot and 6-of-49 numbers and combinations by how unusual that noise was, following the
[Global Consciousness Project](https://grokipedia.com/page/Global_Consciousness_Project) method.

> **This cannot predict lottery draws.** The output is an experiment on physical randomness, not a betting tip.
> That ten nodes measure √10 times better than one is **not established**: it needs independent
> cameras. Check `pass_sigma` and the pairwise matrix before reading any table.

## Screenshots

| Start | Session | Results |
|---|---|---|
| ![start](docs/ui_start.png) | ![session](docs/ui_focus.png) | ![results](docs/ui_done.png) |

## How it works

- **Source:** the lowest bit of the difference of two dark frames, per pixel, at maximum analog gain. One camera per node.
- **Measurement:** the master triggers all nodes with one UDP broadcast, and each measures the same window.
  The master combines the answers into one value.
- **Session:** score every number, pick the best as a pool, measure every combination of that pool
  once (or several times, *Measuring passes*), start again. It ends on Abort or after 72 hours.
- **Result:** tables ranked on one key, R, live on the master's web page. *Save* downloads them as
  CSV files in one ZIP. Results live in RAM only.

More in **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)**: data flow, the ranking key, modules, error handling
and the HTTP API.

## What you need

- **Boards:** Waveshare ESP32-P4-ETH with PSRAM, one as master and up to nine as slaves. A master also runs alone.
- **Camera:** an IMX219 per board (OV5647 also works), Raspberry Pi style with the 15-pin cable, in a light-tight
  enclosure with the LEDs off.
- **Network:** all boards in one Ethernet segment, here over PoE. Slaves are found by broadcast; no address is configured.
- **PC:** ESP-IDF v6.0.1.

There are two chip revisions, and each needs its own image: below v3.0 the normal build, from v3.0 on
the `rev3` build. The boot log names the revision.

## Build

Clone both repositories side by side. The slave uses the components of this one:

```
git clone https://github.com/hpheuer/elotto.git
git clone https://github.com/hpheuer/elotto_slave.git
```

With an activated ESP-IDF v6.0.1, in `elotto/`:

```
idf.py build                          # master
idf.py -C ../elotto_slave build       # slave
idf.py -C ota_firmware build          # recovery updater
```

A slave for chip revision 3.0 and later, the same way for `ota_firmware`:

```powershell
$s = (Resolve-Path ..\elotto_slave).Path
idf.py -C $s -B "$s\build_rev3" -D "SDKCONFIG=$s\sdkconfig.rev3" -D "SDKCONFIG_DEFAULTS=$s\sdkconfig.defaults;$s\sdkconfig.defaults.rev3" build
```

`build.ps1` is a wrapper for the author's PC: it sets the tool paths and passes everything on to `idf.py`. Change the
paths at its top to use it.

## Flash

1. **New board, once, over USB:** flash the recovery updater with `idf.py -C ota_firmware -p <port> erase-flash flash`.
2. **From then on over Ethernet:**

```
curl http://<master>/update --data-binary @build/elotto.bin
curl http://<slave>/update  --data-binary @../elotto_slave/build/elotto_slave.bin
curl http://<node>/otainfo
```

The new image runs when `fw_sha` in `/otainfo` has changed. While a session runs, `/update` answers 409. An
image that cannot be reached over the network is dropped at the next boot. Update all nodes together.

## Run

Open `http://<master>/`, set the measuring time and press *Euro-Lotto* or *6 of 49*. `/diag` shows the
health of every node.

⚠ The page names the boards by their address, in `main/www/nodes.js`. Put your own addresses there.

There is no login: anyone in the network can start sessions and flash firmware. Keep it off the internet.

## Tests

| | |
|---|---|
| `python tools/hosttest/run.py` | the statistics, soft-down & origins, pool sizes and `/start` parameters on the PC, against independent calculations. Needs Windows, clang and the MSVC build tools |
| `python tools/hwtest/run.py --master <ip>` | a running array over HTTP: API, cameras, whole sessions, web page. Discards the results in RAM |

## Repository

| | |
|---|---|
| `main/` | master firmware and web page (`www/`) |
| `components/` | camera, statistics, UDP link and update, shared with the slave |
| `ota_firmware/` | recovery updater |
| `tools/` | tests, `tune.html` (exposure and health board), `wintest.py` and `winstat.py` (single windows), LibreOffice macro |
| `docs/` | [ARCHITECTURE.md](docs/ARCHITECTURE.md), screenshots |
| `CLAUDE.md`, `.claude/` | detailed rules for work on the code, written for AI tools |

Slave firmware: [elotto_slave](https://github.com/hpheuer/elotto_slave)

## Authors

| | |
|--|--|
| **[hpheuer](https://github.com/hpheuer)** | Design, hardware, experiment, repository |
| **[Grok](https://x.ai)** (xAI) | Co-author — implementation, OTA validation, docs (Grok Build) |

## License

[MIT](LICENSE)
