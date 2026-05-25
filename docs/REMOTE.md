# Remote GPIO Bridge

## Overview

Bramble can expose every GPIO pin change to an external program through a
Unix domain socket using a simple line-based text protocol. This is intended
for hooking the emulator into:

- Hardware-in-the-loop bench tools (real LEDs/buttons driven by a daemon)
- Virtual peripheral panels (UI dashboards, dial gauges, signal scopes)
- Test harnesses written in any language that can speak Unix sockets
- Scripted stimulus / log capture pipelines

The emulator acts as the **server** — it binds and listens on the socket
path you provide, and the peer dials in. Bramble owns the chip and its
pins; exposing them via a server it hosts makes the lifecycle obvious:
start Bramble, then start the peer (or use `-remote-wait` to have Bramble
block until the peer connects).

```
   ┌──────────────────────┐      Unix socket       ┌──────────────┐
   │  bramble (firmware)  │ ──── PIN/OE/STATE ───▶ │   peer app   │
   │      -remote …       │ ◀───── SET / GET ──── │  (connects)  │
   │      (listens)       │                        └──────────────┘
   └──────────────────────┘
```

## Quick Start

1. Launch Bramble first; it creates the socket file and waits for a peer:

```bash
./bramble firmware.uf2 -remote /tmp/bramble.sock
```

2. Connect your peer to the same path (any language; example below).

Optional flags:

| Flag | Meaning |
|------|---------|
| `-remote <path>`        | Host a Unix domain socket at this path |
| `-remote-wait`          | At startup, block in `remote_init()` until a peer attaches (up to 60 s) |
| `-remote-reconnect`     | No longer required — listen mode naturally accepts subsequent peers after a drop. Accepted for backward compatibility. |

If `-remote` is not given, the emulator runs without a remote stream. If
binding the socket fails (e.g. path not writable), the failure is logged
and the emulator continues without remote.

## Wire Format

- **Transport:** `AF_UNIX`, `SOCK_STREAM` (a connected stream socket).
- **Framing:** ASCII lines terminated by `\n`. `\r\n` is tolerated on input.
- **Encoding:** ASCII / UTF-8.
- **Case:** verbs are case-insensitive on input. Bramble always emits
  uppercase verbs.
- **Comments:** any input line whose first non-whitespace character is `#`
  is ignored.
- **Blank lines:** ignored.
- **Numbers:** pin indices are decimal. Values may be `0`, `1`, or any C
  integer literal (`0x`, `0b`, etc.) interpreted as truthy/falsy. Masks
  accept `0x…` hex, `0b…` binary, or decimal.
- **Line length:** at most 256 bytes per line. Oversized lines cause the
  connection to be dropped.

## Events (emulator → peer)

These are emitted by Bramble without solicitation.

### `READY bramble-remote pins=<N>`

Sent immediately after a successful connect / reconnect. `<N>` is the number
of GPIO pins exposed (30 on RP2040, up to 48 on RP2350).

### `PIN <pin> <value>`

Sent whenever a pin's **effective** value changes — that is, what an
oscilloscope clipped to the pad would see:

- For pins configured as **outputs** (`OE=1`), `<value>` is the driven
  output level.
- For pins configured as **inputs** (`OE=0`), `<value>` is the externally
  applied level (i.e. what `gpio_set_input_pin()` was last told).
- Transitions caused by changing direction (e.g. enabling output on a pin
  whose `OUT` register held a value) are also emitted.

`<value>` is `0` or `1`. Initial state is *not* dumped automatically —
issue `DUMP` after `READY` if you need it.

Echo suppression: when the peer sends `SET <pin> …`, Bramble suppresses the
resulting `PIN <pin> …` event for that pin so a peer that naively echoes its
own commands cannot create a feedback loop.

### `BYE`

Sent in reply to a `QUIT` / `BYE` command just before Bramble closes the
socket.

## Commands (peer → emulator)

### `HELLO`

Handshake. Reply: `OK bramble-remote pins=<N>`.

### `PING`

Liveness check. Reply: `PONG`.

### `SET <pin> <value>` *(alias: `IN <pin> <value>`)*

Drives the given pin's **input value** (only observable while the pin is
configured as an input — `OE=0`). Bramble runs the same path as
`gpio_set_input_pin()` so edge / level interrupts fire correctly.

Reply: `OK SET <pin> <value>`
Errors: `ERR usage: SET <pin> <0|1>`

### `GET <pin>`

Reads the effective value of the pin.

Reply: `PIN <pin> <value>`
Errors: `ERR usage: GET <pin>`

### `DUMP`

Streams the current state of every pin, one per line, followed by `END`:

```
PIN 0 0 DIR IN
PIN 1 0 DIR IN
…
PIN 25 1 DIR OUT
…
END
```

### `STATE`

One-line summary of the raw GPIO state registers:

```
STATE OUT=0xXXXXXXXX OE=0xXXXXXXXX IN=0xXXXXXXXX EFF=0xXXXXXXXX
```

- `OUT` — SIO output register
- `OE`  — output-enable mask
- `IN`  — externally applied input register
- `EFF` — effective pin values (output where OE=1, input elsewhere)

### `MASK <hex>`

Atomically sets the input value for pins 0..31 from a 32-bit mask. Bit *n*
of the mask drives input pin *n*. Pins configured as outputs ignore the
update (mask only affects the `gpio_in` shadow register).

Reply: `OK MASK`
Errors: `ERR usage: MASK <hex>`

### `QUIT` / `BYE`

Asks Bramble to close the socket. Bramble replies `BYE` and disconnects.
If `-remote-reconnect` is set, Bramble will then attempt to re-establish
the connection.

### `EXSET <i2c-pin> <value>` / `EXGET <i2c-pin>`

Drive or read an emulated PCA9557 expander pin. The expander is wired to
Bramble's I²C peripheral and emulated internally; these verbs surface the
external pins of that chip to the remote peer (used by picoloader to expose
the GameCube `COVER` and `/ERR` lines).

- `EXSET <pin> <0|1>` — drive the given expander output to `value`.
  Reply: `OK EXSET <pin> <value>`.
- `EXGET <pin>` — read the current effective level of the pin.
  Reply: `EXPIN <pin> <value>`.

Bramble emits an unsolicited `EXPIN <pin> <value>` line whenever an
expander pin changes (the analogue of `PIN` for the GPIO space).

### Error responses

Any unrecognised verb, missing arguments, or invalid pin / value returns a
single line starting with `ERR `. The connection is **not** closed; the
peer can simply retry.

## Example Session

After Bramble connects and the firmware brings GPIO 25 high:

```
←  READY bramble-remote pins=48
→  HELLO
←  OK bramble-remote pins=48
→  DUMP
←  PIN 0 0 DIR IN
←  PIN 1 0 DIR IN
…
←  PIN 25 1 DIR OUT
…
←  END
←  PIN 25 0          # firmware turned LED off
←  PIN 25 1          # …and back on
→  SET 14 1          # peer drives a button press on GPIO 14
←  OK SET 14 1
→  GET 14
←  PIN 14 1
```

(`→` is peer-to-Bramble, `←` is Bramble-to-peer.)

## Reference Peer (Go)

A working peer implementation lives in [`tools/remote-test/`](../tools/remote-test).
The `bramble` Go package wraps the protocol; the included CLI listens on a
socket, prints incoming events, and exposes an interactive prompt for
sending commands.

```bash
cd tools/remote-test
go run . -socket /tmp/bramble.sock
# in another terminal:
./bramble firmware.uf2 -remote /tmp/bramble.sock
```

## Behaviour Notes

- **Connection model.** Bramble dials the socket once at startup. With
  `-remote-wait`, it polls for up to 60 seconds before giving up. With
  `-remote-reconnect`, it keeps retrying after a peer drop.
- **Backpressure.** Outbound writes are non-blocking. If the peer stalls
  long enough to fill the 4 KB tx buffer, Bramble drops further pin events
  until the peer drains its end. A single warning is logged per disconnect.
- **No persistence.** State is held in RAM only. Reconnecting peers should
  issue `DUMP` to resynchronise.
- **Pin range.** Pin indices are 0..29 on RP2040 firmware and 0..47 on
  RP2350 firmware. Out-of-range pins return an `ERR`.
- **Threading.** All socket I/O happens on the main thread alongside the
  existing peripheral pollers, so handlers are free of locking concerns and
  the emulator's timing is unaffected.

## Comparison with `-wire-gpio`

Bramble already has a separate `-wire-gpio` mechanism (see `src/wire.c`).
The two are intentionally distinct:

| Feature              | `-wire-gpio`              | `-remote`                  |
|----------------------|---------------------------|----------------------------|
| Wire format          | Binary frames             | Line-based ASCII           |
| Roles                | First-to-bind = server    | Bramble is client only     |
| Intended peers       | Another Bramble instance  | Any external tool          |
| Reconnect support    | Limited                   | `-remote-reconnect`        |
| Loopback suppression | None                      | Per-pin mute on `SET`      |
| Commands             | Pin events only           | SET/GET/DUMP/STATE/MASK…   |

Use `-wire-gpio` to cross-wire two emulator instances; use `-remote` to
plug Bramble into a tool, dashboard, or harness.
