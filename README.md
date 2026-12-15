# cec-shield

**Pure HDMI-CEC ACK Shield & LA-5 Responder for rooted LG webOS TVs (Realtek `rtk-cec`).**

Fixes HDMI-CEC volume control freezes, dropped volume presses, and stuck/missing Apple TV volume HUD when using eARC/ARC AVRs or soundbars whose CEC controllers temporarily stop ACKing Logical Address `5` (such as NAD C 700 / BluOS devices using Synopsys DesignWare `dw-hdmi-cec`).

- **Single standalone C binary** (~85 KB, ~4 MB RSS, zero Python or external dependencies — works on webOS 3.5 through 24 even where Python is absent).
- **100% offline pure HDMI-CEC by default** — no IP addresses, no LAN APIs, no hardcoded TV ports, AVR brands, or source devices.
- **Multi-source protection** — shields all connected SIMPLINK HDMI sources simultaneously (e.g., Apple TV remote keeps working even while gaming on Xbox Series X or watching built-in webOS apps).
- **Preserves native TV LA `0`, eARC, and native tvOS volume HUD** with zero extra hardware.
- **Extensible `config.json`** — optionally route missed-key recovery through custom HTTP/HTTPS endpoints (BluOS, Home Assistant, Yamaha MusicCast, etc.) or shell scripts (`exec`), with automatic fallback to pure HDMI-CEC on network failure.

---

## The Root Cause

Many ARC/eARC receivers and soundbars (notably Linux-based units running Synopsys DesignWare `dw-hdmi-cec`, such as NAD C 700) temporarily stop issuing hardware ACKs on Logical Address `5` for **100–900 ms** during rapid volume presses or wake discovery bursts while their controller is busy transmitting its own frames (`50:7a:xx`, `5f:84`, etc.).

The moment an HDMI source like Apple TV (`corercd`) receives a single **NACK** from LA `5`:
1. It assumes the Audio System is gone and disables System Audio Mode.
2. It falls back to sending volume keys to the TV (`LA 0`), which LG webOS ignores in eARC mode.
3. The native tvOS volume HUD freezes or disappears, and volume control stops working until reboot/re-handshake.

---

## How `cec-shield` Solves It

```mermaid
flowchart LR
    SRC["HDMI Sources (Apple TV, Xbox, Shield)"] -->|"45:44 / 45:71"| BUS["HDMI-CEC Wire (Pin 13)"]
    BUS -->|"Native ACK"| AVR["ARC/eARC AVR (LA 5)"]
    BUS -->|"Real-time edge watch (3 RT cores)"| SHIELD["cec-shield (LG Realtek RTD)"]
    SHIELD -->|"If LA 5 NACKs at ~600us: Rescue ACK (4-6us)"| BUS
    SHIELD -->|"Quiet-slot 05:44+45 replay & LA-5 spoof replies"| BUS
```

1. **Dynamic hardware discovery (`platform_rtk.c`):** scans `/sys/bus/platform/drivers/rtk-cec/<hex>.cec` and verifies register layout (`CEC_CR0`, `CEC_RTCR0`, `CEC_RXCR0`, `CEC_TXCR0`) against `/sys/cec/cec_dump_current_setting` (with 30 s cold-boot retry). Safely exits without touching `/dev/mem` on unsupported SoCs.
2. **Wait-free 3-core RT wire monitor (`cec_engine.c`):** pins `SCHED_FIFO` (prio 90, `mlockall`) workers across available cores (auto-scales for 2/3/4+ core TVs) to prevent gaps from 2 ms display VSYNC IRQs (`VGIP`/`DDOMAIN`/`MEMC`).
3. **Microsecond Rescue ACK (`CEC_CR0.cec_mode = 2`):**
   - If the AVR ACKs natively, `cec-shield` does not touch the wire at all.
   - If the AVR drops ACK (early rising edge ~600 µs on Bit 9), `cec-shield` pulls the open-drain CEC line LOW within ~4–6 µs and releases it atomically at 1500 µs. Sources see a valid ACK and never drop System Audio Mode.
4. **Dynamic AVR profile learning (pure CEC):** probes `0x83`, `0x8C`, `0x9F`, `0xA5`, `0x7D`, `0x71` and snoops passive bus traffic (including broadcast frames with inverted ACK polarity) to learn real Physical Address, Vendor ID, CEC Version, Features, SAM status, and live volume.
5. **Coalesced pure-CEC replay + HUD reconciliation:**
   - Native-ACKed presses are never duplicated (and self-calibrate the AVR's average volume step size).
   - Rescued volume/mute keys are coalesced (`+`/`-` cancel out, 1.6 s TTL) and replayed in quiet bus slots as `05:44:<key>` + `05:45` with real hardware `TX_EOM` ACK verification and rescue-collision retry.
   - If the AVR misses `Give Audio Status (0x71)` or discovery queries (`0x83`/`0x8C`/`0x8F`/`0x9F`/`0xA5`/`0x7D`), the TV answers from LA `5` (`CEC_TxCR0.tx_addr_en | tx_addr(5)`) while remaining on LA `0`, then reconciles HUD volume (`RECONCILE 5<src>:7a:<real>`) for Audio-Status-capable sources.
6. **Smart `TV0_FALLBACK`, Rescan-Hold & Fast Wake (`supervisor.c`):**
   - Defers `<src>0:44` safety-net recovery by 380 ms and cancels it if `<src>5:44`, TV `05:44` forwarding, or a real `50:7a` change already occurred (eliminates double-stepping on dual-sender consoles like Xbox Series X).
   - Auto-detects the ARC/eARC port dynamically via `LA 5` across all HDMI ports, checks physical HPD (`hdmiPlugIn`/`connected`), holds shielding across transient webOS `eim` SIMPLINK topology rescans (up to 20 s while cables remain plugged), preserves static AVR identity (`PA`/`VID`/`VER`/`FEAT`) across TV Suspend so wake-up only refreshes dynamic `0x7D`+`0x71` and nudges sources immediately, uses adaptive 400 ms wake polling, and trips a **dead-AVR circuit breaker** + automatic software ARC HPD recovery if LA `5` genuinely stops answering.

---

## Requirements & Compatibility

- **Rooted LG webOS TV** with [webOS Homebrew Channel](https://github.com/webosbrew/webos-homebrew-channel) (SSH + `/var/lib/webosbrew/init.d/`).
- **Realtek `rtk-cec` SoC** (many LG NanoCell, UHD, and Realtek RTD28xx/RTD288o models). LG TVs using non-Realtek SoCs (e.g., LG131x / O20 / O22) are **not** supported by the MMIO rescue engine; `cec-shield --check` verifies compatibility safely before starting.
- **Any ARC/eARC Audio System on LA `5`** and **any HDMI sources** (SIMPLINK enabled on TV).

### Tested Hardware

| LG TV | webOS | SoC / Driver | AVR / Soundbar | HDMI Sources | Status |
|---|---|---|---|---|---|
| LG 86NANO906NA | 5.6.2 (`armv7l`) | Realtek RTD288o (`rtk-cec`, `0x18061e00`) | NAD C 700 (BluOS 4.18) | Apple TV 4K 3rd gen, Xbox Series X | Verified (`nack=0`, `tv0=0`) |

Tested on another LG TV or AVR? Please open a [Compatibility Report](../../issues/new?template=compatibility-report.yml)!

---

## Quick Install (Prebuilt Static Binaries)

SSH into your rooted LG TV as `root` and run:

```sh
curl -fsSL https://raw.githubusercontent.com/itsmepetrov/cec-shield/main/install.sh | sh
```

The installer detects `armv7l` / `aarch64`, downloads the matching static binary from GitHub Releases, runs `cec-shield --check` to verify `rtk-cec` compatibility **before** installing, installs `/var/lib/webosbrew/init.d/67-cec-shield`, and starts the daemon.

### Manual Install

```sh
mkdir -p /var/lib/webosbrew/cec-shield /var/lib/webosbrew/init.d
# Download cec-shield-armv7 (or cec-shield-aarch64) and init.d/67-cec-shield from Releases:
chmod 755 /var/lib/webosbrew/cec-shield/cec-shield /var/lib/webosbrew/init.d/67-cec-shield

# Verify compatibility without starting:
/var/lib/webosbrew/init.d/67-cec-shield check

# Start and inspect status/logs:
/var/lib/webosbrew/init.d/67-cec-shield start
/var/lib/webosbrew/init.d/67-cec-shield status
tail -f /run/cec-shield/events.log
```

### Uninstall / Disable

```sh
/var/lib/webosbrew/init.d/67-cec-shield stop
rm -f /var/lib/webosbrew/init.d/67-cec-shield
rm -rf /var/lib/webosbrew/cec-shield
```

---

## Optional Configuration (`config.json`)

**No configuration file is needed** for default pure-CEC offline operation (`"backend": "cec"`).

To customize routing filters or enable a custom out-of-band HTTP/HTTPS or script backend for missed-key recovery, create `/var/lib/webosbrew/cec-shield/config.json`. Ready-to-use templates are in [`examples/`](examples/):

- [`examples/bluos.json`](examples/bluos.json) — BluOS / NAD XML API (`GET` + regex)
- [`examples/home-assistant.json`](examples/home-assistant.json) — Home Assistant REST API (`POST` + Bearer token + `volume_json_path` + `volume_scale: 100`)
- [`examples/yamaha-musiccast.json`](examples/yamaha-musiccast.json) — Yamaha MusicCast JSON API (`volume_max: 161`)
- [`examples/exec-script.json`](examples/exec-script.json) — Custom command/script (`<cmd> vol_up|vol_down|mute_toggle` printing `<vol> [<mute>]` or JSON to stdout)

| Field | Default | Description |
|---|---|---|
| `backend` | `"cec"` | `"cec"` (pure HDMI-CEC), `"http"` (native POSIX sockets for HTTP, `/usr/bin/curl` for HTTPS), or `"exec"` |
| `fallback_to_cec` | `true` | Automatically fall back to pure-CEC `05:44` replay if an HTTP/exec call fails or times out |
| `tv0_fallback` | `"auto"` | `"auto"` (380 ms deferred safety net with dual-sender suppression) or `"off"` |
| `only_active_input` | `false` | `false` shields all connected SIMPLINK sources simultaneously; `true` restricts to the active HDMI input |
| `auto_hpd_recover` | `true` | Automatically issue a 3 s software HPD LOW→HIGH pulse on the ARC port (`/dev/video12`, `system.arcPort`) if the AVR is plugged in & `external_arc` is active but LA-5 ignores all CEC pings (e.g. after AirPlay or long TV standby); max 2 attempts with 30 s cooldown |
| `exclude_inputs` | `[]` | HDMI input IDs to skip, e.g. `["HDMI_1"]` |
| `exclude_names` | `[]` | Case-insensitive OSD name substrings to skip, e.g. `["playstation"]` |
| `verbose` | `false` | Log every decoded CEC frame to `/run/cec-shield/events.log` (auto-rotated at 64 KiB in RAM) |

---

## Building from Source

The codebase uses zero floating-point math and zero third-party libraries:

```sh
# Universal static ARMv7 binary (recommended — works across all 32-bit LG webOS 3.5..24)
# Requires zig (0.14+) or arm-linux-musleabi-gcc:
make TARGET=armv7-musl OUT=./cec-shield-armv7

# Universal static AArch64 binary (64-bit LG webOS):
make TARGET=aarch64-musl OUT=./cec-shield-aarch64

# Standard Linux cross-GCC / webOS SDK:
make CC=arm-linux-gnueabi-gcc OUT=./cec-shield

# macOS clang + rust-lld using libc/libpthread/librt copied from TV (no Zig/Docker needed):
./build.sh /path/to/tvlibs /path/to/arm-include ./cec-shield
```

### Project Layout

```text
├── src/
│   ├── cec_shield.h       # Shared types and module interfaces
│   ├── main.c             # CLI, PID lock, signals, daemon loop wiring
│   ├── supervisor.c       # Route & recovery supervisor state machine (rescan-hold, fast wake, HPD)
│   ├── cec_engine.c       # 3-core RT ACK shield, decoder, LA-5 TX, AVR learner, atomic CEC replay, breaker
│   ├── platform_rtk.c     # Dynamic Realtek rtk-cec MMIO discovery & register verification
│   ├── webos_route.c      # luna-send route & HPD inspector (any ARC port, multi-source mask + lastUniqueId)
│   ├── config.c           # config.json loader + CLI/env overrides
│   ├── json.c             # Zero-dependency fixed-point JSON DOM parser & serializer
│   ├── ext_backend.c      # Optional HTTP (native socket + curl HTTPS + POSIX regex) & exec worker
│   ├── log.c              # Thread-safe rotating RAM logger
│   └── crt_arm_min.S      # Minimal ARMv7 _start shim for sysroot-free clang+lld builds
├── tests/
│   └── test_supervisor.c  # Deterministic unit tests for route_supervisor_t state transitions
├── init.d/67-cec-shield   # webOSbrew startup hook
├── examples/              # Sample config.json templates
├── install.sh             # One-command TV installer
├── Makefile & build.sh    # Portable build system
└── .github/workflows/     # CI + automatic static ARMv7/AArch64 GitHub Releases
```

---

## Roadmap: Standalone Hardware Dongle (Any TV Brand, No Root)

Because HDMI-CEC (Pin 13) is a **single shared 1-wire open-drain bus** across all HDMI ports on a TV, the exact same `cec-shield` protocol engine can run on a **$4 RP2040 (Raspberry Pi Pico) or ESP32-C3** plugged into **any spare HDMI port** (only 2 wires: Pin 13 CEC + Pin 17 GND, powered by the TV's USB port) — **no video passthrough**, zero impact on 4K/120Hz/DV/VRR/eARC, no TV root, and compatible with **any TV brand** (LG, Samsung, Sony, Hisense, TCL).

*(Note: a standard Linux Raspberry Pi's built-in `vc4-hdmi` CEC controller operates at the frame level and cannot pull Bit 9 LOW at 600 µs; a microcontroller with PIO / direct GPIO open-drain control like RP2040 is ideal.)*

Planned future addition in this repository: `firmware/rp2040/`.

---

## Safety & Disclaimer

This tool writes directly to Realtek CEC MMIO registers (`CEC_CR0`, `CEC_TXCR0`) via `/dev/mem` on rooted LG webOS TVs. It verifies driver binding, register offsets, and pad-test preconditions before touching hardware, restores `CEC_CR0` atomically on every pulse and on exit, and fails safely if the expected `rtk-cec` layout is not present. Use at your own risk.

## License

[MIT](LICENSE)
