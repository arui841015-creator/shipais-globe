[![中文](https://img.shields.io/badge/lang-中文-red)](README.md) [![English](https://img.shields.io/badge/lang-English-blue)](README_EN.md)

# SHIPAIS · Round-Screen Vessel Watch

[![Build](https://github.com/arui841015-creator/shipais-globe/actions/workflows/build.yml/badge.svg)](https://github.com/arui841015-creator/shipais-globe/actions/workflows/build.yml)
[![License: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)
[![Version](https://img.shields.io/badge/version-1.0.1-green.svg)](CHANGELOG.md)

> An **AIS vessel watch** for a 360×360 round-screen ESP32-S3 board: global vessel
> positions plotted on a spherical globe — drag to rotate, five zoom levels, automatic
> clustering in crowded anchorages, tap a vessel for its profile. AIS data comes from the
> 船视宝 (VOC) platform through a LAN relay that tiles the viewport, fetches concurrently,
> and packs **20 bytes per vessel**.

| On device · 50° | Vessel popup | Offline snapshot (`SNAP`) |
|---|---|---|
| ![globe](screenshot/globe_ships.jpg) | ![popup](screenshot/popup.jpg) | ![snapshot](screenshot/snap_globe.jpg) |

The three project documents are written in Chinese:

| Doc | Content |
|---|---|
| **[docs/INSTALL.md](docs/INSTALL.md)** | Install: dependencies, three ways to set up ESP-IDF v5.5, relay, VOC credentials, self-check, cloud deploy |
| **[docs/FLASH.md](docs/FLASH.md)** | Flash: wiring, build, flash, serial pitfalls, two provisioning paths, first-boot checks |
| **[docs/USAGE.md](docs/USAGE.md)** | Usage: status bar, gestures, zoom levels, colour/cluster legend, popup, relay ops, serial commands, troubleshooting |

---

## What it is

A complete, buildable firmware project plus its data relay — not a demo.

| Capability | Detail |
|---|---|
| Spherical rendering | Fully integer fixed-point pipeline, no `sin/cos` on the hot path; full 360×360 frame in **285–300 ms**, 3×3 block degradation while dragging, full-resolution frame on release |
| Five zoom levels | 180° → 50° → 28° → 16° → 9°; double-tap to zoom in, triple-tap to zoom out |
| Dense-area clustering | 12–17 px grid cells: one vessel draws its type arrow, ≥2 draw a cluster disc (radius 3→8 px with count), ≥100 also print the count |
| Vessel-type colours | 9 hue groups (tanker/cargo/passenger/fishing/high-speed/tug/sailing/official/other) with a 1 px dark outline |
| Vessel popup | 18 px nearest-neighbour hit test: name / type / flag / speed + status / data age / length |
| Data path | Tiled fetch with progressive fill (6 tiles synchronously, the rest in the background at 220 ms/tile); device keeps double-buffered 2×2048 vessels |
| Offline fallback | When VOC is unavailable the relay replays a local snapshot and the device labels it `SNAP` |
| Serial debug | Gesture injection, provisioning and screenshots without touching the screen |

```
① firmware (ESP32-S3 round screen) ──WiFi──▶ ② LAN relay (node) ──HTTPS──▶ ③ 船视宝 VOC
```

**Why a relay is mandatory**: VOC caps a single area query at 10 000 nm², while a 16° view is
about 550 000 nm² — a 55× gap. The device can never fetch it directly, so the relay tiles the
viewport (7 056 nm² per tile), fetches concurrently, merges, and compresses the result.

---

## Hardware

Everything here was validated on a **360×360 round-screen ESP32-S3 board**:

| Part | Spec |
|---|---|
| MCU | ESP32-S3 (dual-core Xtensa LX7, 8 MB Octal PSRAM) |
| Storage | 16 MB+ flash |
| Display | 360×360 round IPS, ST77916, QSPI, RGB565 |
| Touch | CST816 capacitive (I2C) |
| Interface | Native USB-Serial/JTAG (flash + console + screenshots, no USB-TTL) |
| Radio | 2.4 GHz WiFi (**no 5 GHz support**) |

> **Want the same board?** Search **"谷仓开发板"** or **"AI李探长"** on Taobao.
> A round panel physically crops its corners, so every UI element must stay inside the safe
> rectangle (`BD_UI_SAFE_*` in `bd_ui.h`) — unlike a rectangular display.

### Porting to other hardware with Vibecoding

This project was built by **vibecoding** (conversational development with an AI coding
assistant), and it ports the same way. Everything board-specific lives in
`components/bd_board/` (about 20 `.c` files plus `board_pins.h`); the application layer in
`main/` only depends on the `bd_*.h` interface and knows no part numbers.

```
Read components/bd_board/ and docs/DEVICE-NET.md, then port the board layer to <your hardware>:
MCU <part>, display <part + bus>, touch <part>. Keep the bd_*.h interfaces unchanged,
only touch the implementations and board_pins.h, then verify the build.
```

---

## Quick start

```bash
git clone https://github.com/arui841015-creator/shipais-globe.git SHIPAIS && cd SHIPAIS

# 1) build & flash (toolchain layout: docs/INSTALL.md §3)
python tools/idfrun.py -B build_shipais build
python tools/idfrun.py -B build_shipais -p COM47 flash

# 2) relay (an always-on machine on the same 2.4 GHz network)
python tools/relay_svc.py start --warm
python tools/relay_svc.py status

# 3) provisioning (cred.txt = two lines: SSID / password)
python tools/shipais_cli.py -p COM47 prov --from-file cred.txt --watch 20
```

---

## Gestures

| Action | Result |
|---|---|
| Drag | Rotate the globe (full-resolution frame and refetch on release) |
| Single tap | Hit a vessel → popup; empty water → nothing |
| **Double tap** | Zoom in one level |
| **Triple tap** | Zoom out one level, down to 180° |
| Tap the bottom capsule | Open the WiFi page |
| Short power press | Close popup / leave WiFi page / sleep on home |

### Status bar

| Text | Meaning |
|---|---|
| `1234 SHIPS` | 1234 vessels in view, tiles fully filled |
| `1234 SHIPS 18%` | Tiles still filling; 18% is coverage, **not "no ships"** |
| `2048+ SHIPS` | Clipped at the per-request cap |
| `NO RELAY` | Relay unreachable or failing |
| `SNAP` | Data replayed from an offline snapshot |

---

## Layout

```
main/                 application: shipais_globe.c (rasteriser) · shipais_net.c (fetch)
                      ui_shipais.c (interaction) · ui_wifi_page.c (provisioning) · shipais_dbg.c
main/assets/          land mask, noise, font bitmaps (in-repo, mapped into flash at build time)
components/bd_board/  board layer: display / touch / audio / WiFi / LVGL port / console / overlay
components/bd_launcher/ app framework: appdata, slot manifest, control centre
relay/                relay: server.js / tiles.js / voc.js / codec.js / hotspots.js
relay/deploy/         systemd / Docker / one-shot installer / packer
tools/                idfrun.py (build & flash) · relay_svc.py (relay daemon)
                      shipais_cli.py (serial cmds / provisioning) · screenshot_recv.py
docs/                 INSTALL / FLASH / USAGE / DEVICE-NET / RELAY-PROTOCOL / VERSIONING
```

**Two-layer boundary**: `main/` uses board capabilities only through `bd_*.h` and never touches
`esp_lcd` / `esp_wifi` / NVS directly; `components/bd_board/` promises that interface upward.

---

## Known limitations

1. **Innermost zoom can't separate vessels inside a harbour**: the land mask is 0.176°/px, which
   spreads to 6–7 screen px per mask pixel at 9°. A vector coastline (`main/assets/coast.bin`) is
   generated but not yet wired into the renderer.
2. **The VOC auth endpoint may be blocked by a WAF** (external dependency); the relay then falls
   back to a snapshot and the device shows `SNAP`.
3. **Port 8765 is plaintext with no auth** — anyone on the LAN can pull data.
4. **The device discovers the relay over UDP broadcast**, so it only works on the same subnet.
5. **Vessel types in the popup are English**: fonts are subsets generated from the source
   character set, so runtime Chinese has no glyphs.

---

## License

Apache-2.0: free for commercial and closed-source use, provided the license and attribution
notices are kept and [`NOTICE`](NOTICE) ships along. Third-party licences (LVGL, fonts, ESP-IDF)
are listed in `NOTICE`.

Vessel data is provided by **船视宝 (VOC)** and requires your own platform credentials.
This repository ships no data and no credentials.
