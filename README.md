# hurra-app

Host-side adapter for the [Hurra binary protocol](https://github.com/VoltCyclone/Hurra-v2).

The primary product is `hurra-bridge` — a small daemon that exposes a
**Ferrum-compatible virtual COM port** while talking to the firmware over
the real serial link. Existing Ferrum-speaking tools (e.g. `ferrum_aim_test.py`)
work unchanged against Hurra firmware.

The underlying `libhurra` library (used internally by the bridge) is also
available for C/C++ projects that want to drive the Hurra protocol directly.

* **Targets**: macOS, Linux, Windows (build matrix in CI).
* **Real-link baud**: 4 Mbps default, matching the firmware's Hurra-build
  default — so `--baud` is usually unnecessary. Arbitrary rates use
  platform-specific custom-baud APIs (IOSSIOSPEED on macOS, `termios2`/BOTHER
  on Linux, `DCB.BaudRate` on Windows).

## Endpoints

At startup the bridge shows an interactive menu and asks which endpoint to expose:

```
Select endpoint:
  1) Virtual COM port  (Ferrum-compatible)
  2) KMBox Net         (UDP)
```

A terminal (TTY) is required to make this selection. Running the bridge
non-interactively — piped, redirected, or in CI — causes it to exit with an
error (`No terminal to choose an endpoint`). This is a breaking change from
prior versions, which auto-started the virtual COM port when stdin was not a
terminal.

### Option 1 — Virtual COM port (Ferrum)

The bridge exposes a PTY (Unix) or virtual COM port pair (Windows) that
Ferrum-speaking tools connect to. See the Quickstart sections below.

### Option 2 — KMBox Net (UDP)

The bridge emulates the device side of the KMBox Net UDP protocol. Client
tools that already speak the KMBox Net protocol (e.g. KMBox Net libraries)
connect by pointing at the host machine's IP and the UDP port set by
`--km-port` (default `16896`). If `--km-mac` is set, clients must present
that 4-byte MAC on connect; the default value `0` means the bridge accepts
any client.

**What works over KMBox Net now:**

* Mouse move, left / right / middle buttons, wheel, and the combined mouse
  report.
* Full keyboard report.
* Reboot.

**Recognized but pending firmware support** (the bridge ACKs these commands
but does not act on them yet):

* `automove` (smoothed/interpolated move), `bezier` move, `monitor`
  (physical-input streaming), and `mask`/`unmask` (blocking physical input).

These features live on the device by design and require new Hurra-v2 firmware
support; they are not emulated on the host.

## Build

Clone with `--recursive`, or run `git submodule update --init`. The Ferrum ASCII
parser is the shared [`ferrum-parser`](https://github.com/VoltCyclone/ferrum-parser)
library in `vendor/ferrum-parser`, the same code the Hurra firmware uses.

```bash
cmake -S . -B build
cmake --build build
```

Produces:

* `build/hurra-bridge` — bridge daemon (primary product)
* `build/libhurra.a`   — static library (or `hurra.lib` on Windows)
* `build/hello`        — minimal smoke-test for the library

On Unix you can also just `make`, which is a thin wrapper around the two
CMake commands.

## Quickstart — macOS / Linux

The bridge owns the real serial port and exposes a pseudo-terminal that
Ferrum-speaking tools connect to. A symlink at `$HOME/.hurra-bridge.tty`
points at whatever PTY slave the kernel allocated, so clients can hardcode
a stable path.

On launch the bridge shows a menu to select the endpoint (see [Endpoints](#endpoints)).
For the Ferrum workflow below, choose option 1 (Virtual COM port).

```bash
# Terminal 1 — bridge (4 Mbaud default; add --baud N only to override).
# --device is optional on Unix: with exactly one serial port present, the
# bridge auto-detects it.
./build/hurra-bridge --device /dev/cu.usbmodem01
#
# hurra-bridge
#
#   ✓ Serial device   /dev/cu.usbmodem01 @ 4 Mbaud
#   ✓ Virtual port    /dev/ttys004
#     └ linked at     /Users/you/.hurra-bridge.tty
#   ✓ Firmware        responding (fw "...")
#
#   Ready. Point your Ferrum tool at /Users/you/.hurra-bridge.tty
#   Press Ctrl-C to stop.
#
# After "Ready" the bridge shows a single live status line that refreshes in
# place (no scrolling):
#   ⠋ running 1m24s · 12,480 moves · link ✓
#
# Terminal 2 — point any ferrum-speaking tool at the symlink
~/code/Hurra-v2/tools/ferrum_aim_test.py --port ~/.hurra-bridge.tty
```

Output is colorized and uses a live status line when stderr is a terminal.
When the output is piped or redirected (not a TTY), or when `NO_COLOR` is set
or `--no-color` is passed, the bridge prints plain, greppable lines instead —
a banner, a periodic status line, and a shutdown summary — with no escape
codes.

If the device can't be opened or the firmware doesn't answer, the bridge
explains what went wrong and what to do about it (e.g. a missing device lists
the serial ports it *did* find; a permissions error suggests the `dialout`
group).

Flags:

| Flag | Default | Description |
|---|---|---|
| `--device PATH` | _auto_ | Real serial device (e.g. `/dev/cu.usbmodem01`, `COM5`). Auto-detected when exactly one port is present (Unix: any serial port; Windows: a WCH CH343 device); pass to override. |
| `--baud N` | `4000000` | Real-link baud rate. |
| `--link PATH` | `$HOME/.hurra-bridge.tty` | Symlink to the PTY slave (Unix only). |
| `--virtual-port NAME` | _auto on Win32_ | com0com COM name the bridge will open. Auto-detected when a com0com pair is present; pass to override. |
| `--timeout-ms N` | `250` | Per-request timeout for get-style commands. |
| `--no-color` | _off_ | Disable colored output (also honors the `NO_COLOR` env var). |
| `--km-port N` | `16896` | UDP port for the KMBox Net endpoint. |
| `--km-bind ADDR` | `0.0.0.0` | Address to bind the KMBox Net UDP socket. |
| `--km-mac HEX` | `0` (any) | 4-byte MAC clients must present on connect; `0` accepts any client. |

## Quickstart — Windows + com0com

Windows has no PTY equivalent, so the bridge requires a pre-configured
[com0com](https://com0com.sourceforge.net/) virtual COM port pair.

1. Install com0com and run `setupc.exe` to create a pair, e.g. `CNCA0 ↔ CNCB0`.
2. Plug in the Hurra device and run the bridge — both COM ports auto-detect:

   ```cmd
   hurra-bridge.exe
   ```

   To override either, pass the flag explicitly:

   ```cmd
   hurra-bridge.exe --device COM5 --virtual-port CNCA0
   ```

3. Point your Ferrum-speaking tool at the other end (`CNCB0`).

The bridge auto-prefixes `\\.\` on COM names that need it (any name with a
numeric suffix ≥10 or a non-`COMx` form like `CNCA0`).

## Ferrum surface (handled by the bridge)

The virtual port speaks the Ferrum **Software API**
([spec](https://docs.xferrum.dev/print.html)). Parsing and reply formats come
from the shared `ferrum-parser` library (v0.3.0); `src/ferrum_parser.c` adds
the session rules and `src/frontend_vcom.c` maps commands onto the device.

### Output

* Echo is **on** by default. For each valid line the bridge sends the line
  as received, `\r\n`, the result (if any), then the prompt `>>> `.
* A line with invalid syntax (unbalanced brackets, text after the closing
  `)`, or any invalid part of a `;` line) gets **no output** and has no
  effect. Blank lines get no output.
* An unknown command, or a known one with arguments it does not accept, is
  echoed with a prompt but does nothing.
* `km.echo(0)` turns echo off at once, so its own line is not echoed; after
  that only results are sent (`1\r\n`). `km.echo(1)` turns it back on, and
  its line is echoed. `km.echo()` reads the state.
* On a `;` line every command runs in order and only the result of the
  last command that produced one is sent.
* Callback lines (`km.<byte>`, `Axes(...)`, `Keys(...)`, ...) always end in
  `\r\n>>> `, even with echo off. One raised while a line is running is
  sent after that line's prompt.

### Commands and what the device does with them

| Commands | On Hurra |
|---|---|
| `km.version`, `ferrum.version` | `kmbox: Ferrum` / `v2.0.5`; `km.version` also re-probes the firmware |
| `km.move`, `m`, `km.left/right/middle/side1/side2`, `km.click`, `km.wheel` | Sent to the firmware |
| `km.lock_ml/mr/mm/ms1/ms2/mx/my/mw` | Physical-input mask (`PHYS_MASK`); state kept on the host for readback |
| `km.lock_mx+/-`, `lock_my+/-`, `lock_mw+/-` | Not supported by the device: setting does nothing; reading returns the whole-axis lock |
| `km.catch_xy([ms], [include_sw])` | Default 1000 ms. Replies at once with the input summed over the **last** `ms`: physical motion from the device's physical-input stream, plus moves the bridge sent when `include_sw` |
| `km.buttons`, `km.axes`, `km.keys` | Physical input from the device's physical-input stream (`CB_PHYS`), change-only for buttons and keys; modifiers appear as keys 224 to 231 |
| `km.down/up/press/multidown/multiup/multipress`, `km.isdown`, `km.mask`, `km.init` | Sent to the firmware. `km.isdown()` with no or an unknown key replies 0. Key masks are kept on the host for readback. `km.init` puts the mouse locks back, because the firmware's INIT also clears them |
| `km.has_mouse`, `km.has_keyboard` / `km.has_controller` | 1 / 0 |
| `km.echo` | Handled by the bridge |
| `ferrum.move_multiplier` | Applied by the bridge to `km.move`, keeping the remainder |
| `ferrum.mouse_rendering`, `no_baseline_frame`, `no_button_release` | Stored and read back; no effect on the device |
| `ferrum.settings_locked` | 0 |
| `km.human` | Hurra extension: humanization level 0 to 3 |

Not available through the Hurra protocol. Each of these gets the reply the
spec gives when the feature or device is missing:

* `km.scale_mx/my/mw[+|-]`: setting does nothing; reading returns `1.0`.
* `device.VID()` / `device.PID()`: the defaults `VID=046d` / `PID=c53f`.
* `km.controller`, `km.controller_axes`, `km.controller_buttons`: no
  controller. Reading gives `(0, 0, 0, 0, 0, 0, 0)`, overrides do nothing,
  and the callbacks can be turned on but never fire.
* `ferrum.output`: stays `0` because the device does not report output
  frames.
* `ferrum.serial_mouse/keyboard/controller[_reset]`: reading sends no reply
  (no device of that type); setting and resetting do nothing.
* `mouse_proxy.start/modify/stop` do nothing. `mouse_proxy.fetch()` returns
  `[  ]`.
* `km.baud` is a Legacy API command and is not in the Software API. It is
  echoed and does nothing.

### Limitations

* The spec turns echo back on, and `ferrum.output` off, when the client
  closes the port. The PTY and com0com back ends cannot see a client close,
  so this does not happen. `ferrum_parser_port_closed()` is there for a
  transport that can.
* Settings (`ferrum.*` tweaks, lock and mask state) are held in memory for
  the life of the bridge and are not saved.
* `km.catch_xy` and the input callbacks need firmware that sends physical
  telemetry (`CB_PHYS`, in Hurra-v2 and Hurra-v3). On older firmware,
  catch_xy counts only software moves and the callbacks stay silent.

## Library (advanced)

If you want to drive the Hurra protocol directly from C without the bridge,
link against `libhurra.a` and `#include <hurra.h>`. The full API surface
covers mouse / keyboard / locks / telemetry / change-only callbacks; see
`examples/hello.c` for a minimal sketch and `include/hurra.h` for the
complete header.

## Platform notes

* **macOS** — the WCH CH34xVCP driver must be installed for ≥1.5 Mbps
  operation with CH343-based USB-UART bridges. Install via WCH's signed DMG.
* **Linux** — non-standard baud (4 Mbps) uses `struct termios2` +
  `ioctl(TCSETS2)` from `<asm/termbits.h>`. Kernel headers are required at
  build time; `ubuntu-latest` runners have them.
* **Windows** — the CH343 driver must be installed and must support 4 Mbps.
  Generic in-box USB-serial drivers may cap at 1.5 Mbps; check
  `SetCommState` failure in that case.

## License

MIT (see [`LICENSE`](LICENSE)). TinyFrame is vendored at
`vendor/TinyFrame/` with its own MIT license.
